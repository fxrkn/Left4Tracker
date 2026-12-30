#include "store.h"
#include "app.h"
#include "i18n.h"
#include "steam.h"
#include "util.h"
#include "version.h"

#include <objbase.h>

#include <algorithm>
#include <fstream>
#include <sstream>

static const char* kCatalogUrl = "https://raw.githubusercontent.com/" TRACKER_REPO "/main/catalog.json";

void ActivateFeature(App& a, FeatureInfo& f) {
    if (!f.impl) return;
    // A program that changed since you allowed it keeps the package off until you allow it again
    f.allowed = f.programs.empty() || a.cfg.Get(f.id + ".allowed") == f.ProgramsHash();
    f.on = a.cfg.GetBool(f.id + ".enabled", false) && f.allowed;
    if (f.on) f.impl->Start(a);
}

static std::string FeaturesDir(const App& a) { return a.dataDir + "\\features"; }

static int FeatureIndex(const App& a, const std::string& id) {
    for (int i = 0; i < (int)a.features.size(); ++i)
        if (a.features[i].id == id) return i;
    return -1;
}

// Takes a package out of the list (stopped, its script closed) without touching the others
static void Unload(App& a, const std::string& id) {
    int i = FeatureIndex(a, id);
    if (i < 0) return;
    if (a.features[i].impl) a.features[i].impl->Stop(a);
    a.features.erase(a.features.begin() + i);
}

// Reads a package's folder again and puts it back in the list, in the folders' order
static void Load(App& a, const std::string& dir) {
    FeatureInfo f;
    if (!ReadFeatureInfo(dir, f) || f.id.empty() || FeatureIndex(a, f.id) >= 0) return;
    if (f.problem.empty()) f.impl = MakeLuaFeature(f);
    auto at = std::find_if(a.features.begin(), a.features.end(),
                           [&](const FeatureInfo& o) { return ToLowerAscii(o.dir) > ToLowerAscii(f.dir); });
    at = a.features.insert(at, std::move(f));
    ActivateFeature(a, *at);
}

// Changes one package in the list. The page's selection stays on the same package; a question that was
// open about "its programs?" is dropped, as its number may now mean another one.
template <typename Change>
static void ChangeList(App& a, const std::string& select, Change change) {
    std::string selected = a.featureSel >= 0 && a.featureSel < (int)a.features.size() ? a.features[a.featureSel].id : "";
    a.featureAsk = -1;
    change();
    int i = FeatureIndex(a, select.empty() ? selected : select);
    a.featureSel = std::max(i, 0);
}

// One request for packages.cpp's redirect check
static HttpRequest Request(std::atomic<size_t>* got, const std::atomic<bool>* cancel) {
    return [got, cancel](const std::string& url, std::string& body, unsigned long& status, std::string& location) {
        if (*cancel) return false;
        return HttpGet(url, body, status, false, kMaxZipBytes, &location, [got, cancel](size_t n) {
            *got = n;
            return !*cancel;
        });
    };
}

#ifdef UI_TEST
static std::string TestEnv(const char* name) {
    char buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return n && n < sizeof(buf) ? buf : "";
}
static bool ReadLocal(const std::string& path, std::string& out) {
    std::ifstream in(Widen(path), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return (bool)in;
}
#endif

void PackageStore::Start(std::function<std::function<void(App&)>()> job) {
    done_ = false;
    thread_ = std::thread([this, job] {
        HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);   // for the Recycle Bin
        std::function<void(App&)> result;
        try {
            result = job();
        } catch (...) {
            result = [](App& a) { a.store.listProblem = Tr(N_("Something went wrong (out of memory?).")); };
        }
        if (SUCCEEDED(com)) CoUninitialize();
        std::lock_guard<std::mutex> lk(mu_);
        result_ = std::move(result);
        done_ = true;
    });
}

void PackageStore::Poll(App& a) {
#ifdef UI_TEST
    // Test builds: install or remove a package by itself, once the list is there
    static std::string install = TestEnv("TRACKER_TEST_INSTALL"), remove = TestEnv("TRACKER_TEST_REMOVE");
    if (!install.empty() || !remove.empty()) Opened(a);
    if (fetched && !Busy()) {
        for (const Package& p : list)
            if (p.id == install) {
                install.clear();
                Install(a, p);
                break;
            }
        if (!Busy() && !remove.empty()) {
            Remove(a, remove);
            remove.clear();
        }
    }
#endif
    if (!thread_.joinable() || !done_) return;
    thread_.join();
    std::function<void(App&)> result;
    {
        std::lock_guard<std::mutex> lk(mu_);
        result.swap(result_);
    }
    fetching = false;
    working.clear();
    if (result) result(a);   // may start the next job
}

void PackageStore::Stop() {
    cancel_ = true;
    if (thread_.joinable()) thread_.join();
    cancel_ = false;
}

float PackageStore::Progress() const { return expected_ ? std::min(1.0f, (float)got_ / expected_) : 0.0f; }

void PackageStore::Opened(App& a) {
    if (NowSec() - fetchedAt_ > 3600) Refresh(a);
}

void PackageStore::Refresh(App&) {
    if (Busy()) return;
    fetchedAt_ = NowSec();
    fetching = true;
    Start([this]() -> std::function<void(App&)> {
        std::string body, location, why;
        unsigned long status = 0;
        bool reached = false;
#ifdef UI_TEST
        std::string file = TestEnv("TRACKER_TEST_CATALOG");
        if (!file.empty()) {
            status = ReadLocal(file, body) ? 200 : 404;
            reached = true;
        } else
#endif
            reached = HttpGet(kCatalogUrl, body, status, false, kMaxCatalogBytes, &location, [this](size_t) { return !cancel_; });
        std::vector<Package> packages;
        if (!reached) why = Tr(N_("Couldn't reach GitHub. Check your connection and try again."));
        else if (status == 404) why = Tr(N_("The package list isn't published yet. Try again later."));
        else if (status != 200) why = Fmt(Tr(N_("GitHub answered %d.")).c_str(), (int)status);
        else why = ParseCatalog(body, packages);
        return [packages = std::move(packages), why](App& a) {
            a.store.listProblem = why;
            if (why.empty()) {   // a failed refresh keeps the list there was
                a.store.list = packages;
                a.store.fetched = true;
            }
        };
    });
}

void PackageStore::Install(App& a, const Package& p) {
    if (Busy()) return;
    problems.erase(p.id);
    int i = FeatureIndex(a, p.id);
    if (i >= 0 && ToLowerAscii(a.features[i].dir) != ToLowerAscii(FeaturesDir(a) + "\\" + p.id)) {
        problems[p.id] = Tr(N_("It is installed in a folder with another name: update it by hand."));
        return;
    }
    working = p.id;
    got_ = 0;
    expected_ = (size_t)p.size;
    std::string dir = FeaturesDir(a);
    Start([this, p, dir]() -> std::function<void(App&)> {
        std::string zip, why = CheckReplace(dir, p);
        if (why.empty()) {
#ifdef UI_TEST
            if (p.url.rfind("https://", 0) != 0) {
                if (!ReadLocal(p.url, zip)) why = "can't read " + p.url;
            } else
#endif
                why = DownloadRelease(p.url, Request(&got_, &cancel_), zip);
        }
        if (cancel_) why = Tr(N_("Cancelled."));
        if (why.empty()) why = PreparePackage(dir, p, zip, &cancel_);
        return [this, p, why](App& a) { Finish(a, p, why); };
    });
}

// UI thread: the new folder is ready next to the old one. Stop the package, swap, load it again.
void PackageStore::Finish(App& a, const Package& p, const std::string& why) {
    std::string dir = FeaturesDir(a), own = dir + "\\" + p.id;
    std::string error = why;
    if (error.empty()) error = CheckReplace(dir, p);   // the folder may have changed during the download
    bool fresh = InspectFolder(own) == FolderState::Missing;
    if (error.empty()) {
        ChangeList(a, p.id, [&] {
            Unload(a, p.id);
            // Installing never turns a package on, whatever config.ini remembers from an earlier one
            if (fresh) a.cfg.SetBool(p.id + ".enabled", false);
            error = SwapPackage(dir, p.id);
            Load(a, own);
        });
    }
    if (!error.empty()) {
        problems[p.id] = error;
        return;
    }
    SaveConfigSoon(a);
    int i = FeatureIndex(a, p.id);
    std::string name = i >= 0 ? a.features[i].Name() : p.id;
    bool asks = i >= 0 && !a.features[i].on && !a.features[i].allowed && a.cfg.GetBool(p.id + ".enabled", false);
    if (asks) Toast(a, Fmt(T("%s is updated. Its programs changed: turn it on again to allow them."), name.c_str()));
    else if (fresh) Toast(a, Fmt(T("%s is installed. Turn it on in the list."), name.c_str()));
    else Toast(a, Fmt(T("%s is updated."), name.c_str()));
    // The old folder: deleted, or to the Recycle Bin when it wasn't one of the store's
    working = p.id;
    expected_ = 0;
    std::string id = p.id;
    Start([dir, id]() -> std::function<void(App&)> {
        bool byHand = DisposeOld(dir, id);
        return [byHand](App& a) {
            if (byHand) Toast(a, T("The folder you had installed by hand is in the Recycle Bin."));
        };
    });
}

void PackageStore::Remove(App& a, const std::string& id) {
    int i = FeatureIndex(a, id);
    if (Busy() || i < 0) return;
    problems.erase(id);
    working = id;
    expected_ = 0;
    std::string dir = a.features[i].dir;
    // Stopped first, or its programs would keep the folder
    if (a.features[i].impl) a.features[i].impl->Stop(a);
    a.features[i].on = false;
    Start([id, dir]() -> std::function<void(App&)> {
        std::string why = RemovePackageFolder(dir);
        return [id, dir, why](App& a) {
            ChangeList(a, "", [&] {
                Unload(a, id);
                if (!why.empty()) Load(a, dir);   // still there: back as it was
            });
            if (!why.empty()) {
                a.store.problems[id] = why;
                return;
            }
            a.cfg.SetBool(id + ".enabled", false);
            SaveConfigSoon(a);
            Toast(a, T("Removed. Its folder is in the Recycle Bin."));
        };
    });
}
