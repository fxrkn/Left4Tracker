#include "packages.h"
#include "features.h"
#include "i18n.h"
#include "util.h"
#include "version.h"

#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <ctime>
#include <fstream>
#include <set>
#include <sstream>

#include "json.hpp"
#include "../third_party/miniz/miniz.h"

using json = nlohmann::json;

static const char* kRecord = "store.ini";   // the store's note in a folder it unpacked
static const char* kReleases = "https://github.com/" TRACKER_REPO "/releases/download/";

// ---------------------------------------------------------------- names

// CON, NUL, COM1 ... are devices in every folder, with any extension
static bool ReservedName(const std::string& part) {
    std::string base = ToLowerAscii(part.substr(0, part.find('.')));
    while (!base.empty() && base.back() == ' ') base.pop_back();
    if (base == "con" || base == "prn" || base == "aux" || base == "nul" || base == "conin$" || base == "conout$")
        return true;
    return base.size() == 4 && (base.rfind("com", 0) == 0 || base.rfind("lpt", 0) == 0) && isdigit((unsigned char)base[3]);
}

// ---------------------------------------------------------------- versions

bool ValidVersion(const std::string& v) {
    if (v.empty() || v.size() > 32 || v.front() == '.' || v.back() == '.' || v.find("..") != std::string::npos) return false;
    return v.find_first_not_of("0123456789.") == std::string::npos;
}

int CompareVersions(const std::string& a, const std::string& b) {
    std::istringstream x(a), y(b);
    for (;;) {
        std::string p, q;
        bool more = (bool)std::getline(x, p, '.');
        more = (bool)std::getline(y, q, '.') || more;
        if (!more) return 0;
        long long m = atoll(p.c_str()), n = atoll(q.c_str());
        if (m != n) return m < n ? -1 : 1;
    }
}

bool Offers(const std::string& id, const std::string& installed, const std::string& catalog) {
    if (!installed.empty()) return ValidVersion(installed) && CompareVersions(catalog, installed) > 0;
    // A package without a version is one of the releases from before feature.ini had one, or a copy of the
    // repository's from then. Only a later release is surely newer than those.
    static const char* const kLastWithout[][2] = {{"lobbies", "0.1.0"}, {"discord", "0.2.0"}};
    for (const auto& l : kLastWithout)
        if (id == l[0]) return CompareVersions(catalog, l[1]) > 0;
    return false;
}

// ---------------------------------------------------------------- the catalog

static std::string Text(const json& j, const char* key, size_t max) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return {};
    std::string s = it->get<std::string>();
    return s.size() > max ? std::string() : s;
}

static std::vector<std::string> Texts(const json& j, const char* key, bool& ok) {
    std::vector<std::string> out;
    auto it = j.find(key);
    if (it == j.end()) return out;
    if (!it->is_array() || it->size() > 16) { ok = false; return out; }
    for (const json& v : *it) {
        if (!v.is_string() || v.get<std::string>().size() > 100) { ok = false; break; }
        out.push_back(ToLowerAscii(v.get<std::string>()));
    }
    return out;
}

static bool LocalSource(const std::string& url) {
#ifdef UI_TEST
    // Test builds with their own catalog file may install zips from disk
    return url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0 && GetEnvironmentVariableA("TRACKER_TEST_CATALOG", nullptr, 0) > 0;
#else
    (void)url;
    return false;
#endif
}

std::string ParseCatalog(const std::string& text, std::vector<Package>& out) {
    out.clear();
    const char* bad = N_("The package list is damaged.");
    if (text.size() > kMaxCatalogBytes) return Tr(bad);
    try {
        json root = json::parse(text, nullptr, false);
        if (!root.is_object() || !root.contains("packages") || !root["packages"].is_array()) return Tr(bad);
        std::set<std::string> ids;
        for (const json& j : root["packages"]) {
            if (out.size() >= 100 || !j.is_object()) continue;
            Package p;
            bool ok = true;
            p.id = Text(j, "id", 64);
            p.version = Text(j, "version", 32);
            p.minTracker = Text(j, "min_tracker", 32);
            p.url = Text(j, "url", 500);
            p.sha256 = ToLowerAscii(Text(j, "sha256", 64));
            auto size = j.find("size");
            if (size != j.end() && size->is_number_unsigned()) p.size = size->get<uint64_t>();
            for (auto it = j.begin(); it != j.end(); ++it)
                if (it.key().rfind("name", 0) == 0 || it.key().rfind("description", 0) == 0)
                    p.values[it.key()] = Text(j, it.key().c_str(), 500);
            p.network = Texts(j, "network", ok);
            p.programs = Texts(j, "programs", ok);
            auto flag = [&](const char* key) {
                auto it = j.find(key);
                if (it == j.end()) return false;
                if (!it->is_boolean()) { ok = false; return false; }
                return it->get<bool>();
            };
            p.servers = flag("servers");
            p.discord = flag("discord");
            ok = ok && ValidPackageId(p.id) && !ReservedName(p.id) && ValidVersion(p.version) &&
                 (p.minTracker.empty() || ValidVersion(p.minTracker)) && p.size > 0 && p.size <= kMaxZipBytes &&
                 p.sha256.size() == 64 && p.sha256.find_first_not_of("0123456789abcdef") == std::string::npos &&
                 (AllowedDownloadUrl(p.url) || LocalSource(p.url));
            if (ok && ids.insert(p.id).second) out.push_back(std::move(p));
        }
    } catch (...) {
        out.clear();
        return Tr(bad);
    }
    return {};
}

// ---------------------------------------------------------------- downloads

bool AllowedDownloadUrl(const std::string& url) {
    if (url.size() > 500 || url.rfind(kReleases, 0) != 0) return false;
    std::string rest = url.substr(strlen(kReleases));
    if (rest.empty() || rest.find("..") != std::string::npos || rest.find("//") != std::string::npos) return false;
    for (char c : rest)
        if (!isalnum((unsigned char)c) && !strchr("._-/", c)) return false;
    return true;
}

bool AllowedRedirectUrl(const std::string& url) {
    if (url.size() > 4000 || url.rfind("https://", 0) != 0) return false;
    for (unsigned char c : url)
        if (c <= ' ' || c >= 127 || c == '\\') return false;
    // WinHTTP's own parser, the one the connection uses, so the check and the connection can't disagree
    std::wstring w = Widen(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256];
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.dwUserNameLength = uc.dwPasswordLength = 1;
    if (!WinHttpCrackUrl(w.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS || uc.nPort != 443 ||
        uc.dwUserNameLength || uc.dwPasswordLength)
        return false;
    std::string name = ToLowerAscii(Narrow(std::wstring(host, uc.dwHostNameLength)));
    if (name == "release-assets.githubusercontent.com" || name == "objects.githubusercontent.com") return true;
    return AllowedDownloadUrl(url);
}

std::string DownloadRelease(const std::string& first, const HttpRequest& request, std::string& body) {
    std::string url = first;
    if (!AllowedDownloadUrl(url)) return Tr(N_("The download address isn't a release of Left4Tracker on GitHub."));
    for (int hop = 0; hop < 5; ++hop) {
        unsigned long status = 0;
        std::string location;
        if (!request(url, body, status, location)) return Tr(N_("The download failed (no connection to GitHub, or too big)."));
        if (status == 200) return {};
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308)
            return Fmt(Tr(N_("GitHub answered %d.")).c_str(), (int)status);
        if (!AllowedRedirectUrl(location)) return Tr(N_("GitHub sent the download somewhere else: stopped."));
        url = location;
    }
    return Tr(N_("GitHub sent the download somewhere else: stopped."));
}

// ---------------------------------------------------------------- folders

static bool Exists(const std::string& path) { return GetFileAttributesW(Widen(path).c_str()) != INVALID_FILE_ATTRIBUTES; }

static bool IsLink(const std::string& path) {
    DWORD at = GetFileAttributesW(Widen(path).c_str());
    return at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_REPARSE_POINT);
}

// Deletes a folder the store made itself. A link in it is removed, never followed.
static void DeleteTree(const std::string& dir) {
    if (!IsLink(dir)) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(Widen(dir + "\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                std::wstring name = fd.cFileName;
                if (name == L"." || name == L"..") continue;
                std::wstring path = Widen(dir) + L"\\" + name;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
                    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(path.c_str());
                else if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryW(path.c_str());
                else DeleteTree(Narrow(path));
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    RemoveDirectoryW(Widen(dir).c_str());
}

// Every file below dir as (path in it -> SHA-256). False: a link, or too much to be the store's.
static bool ListFiles(const std::string& dir, const std::string& rel, int depth, std::map<std::string, std::string>& out,
                      bool& linked) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Widen(dir + "\\" + rel + "*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    do {
        std::string name = Narrow(fd.cFileName);
        if (name == "." || name == "..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            linked = true;
            ok = false;
        } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            ok = depth < 10 && ListFiles(dir, rel + name + "\\", depth + 1, out, linked);
        } else if (!rel.empty() || ToLowerAscii(name) != kRecord) {
            std::string hash = out.size() < 2 * kMaxZipEntries ? FileSha256(dir + "\\" + rel + name) : std::string();
            ok = !hash.empty();
            out[ToLowerAscii(rel + name)] = hash;
        }
    } while (ok && FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

static bool ReadRecord(const std::string& dir, std::map<std::string, std::string>& files) {
    std::ifstream in(Widen(dir + "\\" + kRecord));
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        if (line.empty() || line[0] == ';' || eq == std::string::npos) continue;
        std::string key = Trim(line.substr(0, eq)), val = Trim(line.substr(eq + 1));
        if (key == "file" && val.size() > 65 && files.size() < 2 * kMaxZipEntries) files[val.substr(65)] = val.substr(0, 64);
    }
    return true;
}

FolderState InspectFolder(const std::string& dir) {
    if (!Exists(dir)) return FolderState::Missing;
    if (IsLink(dir)) return FolderState::Linked;
    std::map<std::string, std::string> recorded, now;
    bool hasRecord = ReadRecord(dir, recorded);
    bool linked = false;
    bool listed = ListFiles(dir, "", 0, now, linked);
    if (linked) return FolderState::Linked;
    if (!hasRecord) return FolderState::ByHand;
    return listed && now == recorded ? FolderState::Untouched : FolderState::Changed;
}

std::string InstalledVersion(const std::string& dir) {
    FeatureInfo f;
    return ReadFeatureInfo(dir, f) ? f.values["version"] : std::string();
}

std::string CheckReplace(const std::string& featuresDir, const Package& p) {
    std::string dir = featuresDir + "\\" + p.id;
    FolderState state = InspectFolder(dir);
    if (state == FolderState::Missing) return {};
    if (state == FolderState::Linked)
        return Tr(N_("Its folder is (or has) a link to somewhere else: update it by hand."));
    FeatureInfo f;
    if (!ReadFeatureInfo(dir, f) || f.id != p.id)
        return Tr(N_("A folder with its name is already in features and isn't this package."));
    if (state == FolderState::Changed)
        return Tr(N_("Its files were changed by hand. Move or remove the folder first, so nothing of yours is lost."));
    if (!Offers(p.id, InstalledVersion(dir), p.version))
        return Tr(N_("The installed version is the same or may be newer."));
    return {};
}

// ---------------------------------------------------------------- the zip

// The parts of an entry's path, if it is one that can only end up inside the package's folder.
// Archivers on Windows write "\" between the parts, others "/"; both in one name is a trick.
static bool SplitName(const std::string& name, std::vector<std::string>& parts, bool& folder) {
    parts.clear();
    if (name.empty() || name.size() > 160) return false;
    if (name.find('/') != std::string::npos && name.find('\\') != std::string::npos) return false;
    for (unsigned char c : name)
        if (c < ' ' || c >= 127 || strchr("<>:\"|?*", c)) return false;
    folder = name.back() == '/' || name.back() == '\\';
    std::string part;
    for (size_t i = 0; i <= name.size() - (folder ? 1 : 0); ++i) {
        if (i < name.size() - (folder ? 1 : 0) && name[i] != '/' && name[i] != '\\') {
            part += name[i];
            continue;
        }
        // "" is an absolute path or a doubled separator; "." and ".." and names Windows would shorten
        if (part.empty() || part.back() == '.' || part.back() == ' ' || ReservedName(part)) return false;
        parts.push_back(part);
        part.clear();
    }
    return !parts.empty() && parts.size() <= 8;
}

struct Sink {
    HANDLE file;
    uint64_t* total;
    const std::atomic<bool>* cancel;
};

// Counts what really comes out: the sizes the zip states prove nothing
static size_t WriteEntry(void* opaque, mz_uint64, const void* data, size_t n) {
    Sink& s = *(Sink*)opaque;
    *s.total += n;
    if (*s.total > kMaxUnpackedBytes || (s.cancel && *s.cancel)) return 0;
    DWORD written = 0;
    return WriteFile(s.file, data, (DWORD)n, &written, nullptr) && written == n ? n : 0;
}

static std::string Unpack(mz_zip_archive& zip, const Package& p, const std::string& to, const std::atomic<bool>* cancel) {
    const char* unsafe = N_("Refused: the zip has a file name or entry that isn't safe.");
    mz_uint count = mz_zip_reader_get_num_files(&zip);
    if (!count || count > kMaxZipEntries) return Tr(N_("Refused: the zip has no files or too many."));
    std::set<std::string> files, folders;
    uint64_t stated = 0, total = 0;
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat st;
        char name[512];
        mz_uint length = mz_zip_reader_get_filename(&zip, i, name, sizeof(name));
        if (!mz_zip_reader_file_stat(&zip, i, &st) || !length || length > sizeof(name) || strlen(name) + 1 != length)
            return Tr(unsafe);
        std::vector<std::string> parts;
        bool folder = false;
        if (!SplitName(name, parts, folder) || parts[0] != p.id) return Tr(unsafe);
        folder = folder || (st.m_external_attr & 0x10);
        // Unix file type: only plain files and folders (no symlinks). 0x400: a Windows reparse point
        unsigned type = (st.m_external_attr >> 16) & 0xF000;
        if ((type && type != 0x8000 && type != 0x4000) || (st.m_external_attr & 0x400)) return Tr(unsafe);
        if ((st.m_bit_flag & 1) || st.m_is_encrypted || !st.m_is_supported) return Tr(unsafe);
        stated += st.m_uncomp_size;
        if (st.m_uncomp_size > kMaxUnpackedBytes || stated > kMaxUnpackedBytes)
            return Tr(N_("Refused: it unpacks to more than 64 MB."));
        if (parts.size() == 1) {
            if (!folder || st.m_uncomp_size) return Tr(unsafe);   // a file outside the package's folder
            continue;
        }
        std::string path = to, key;
        for (size_t k = 1; k < parts.size(); ++k) {
            key += (k > 1 ? "\\" : "") + ToLowerAscii(parts[k]);
            path += "\\" + parts[k];
            if (k + 1 < parts.size() || folder) {
                if (files.count(key)) return Tr(unsafe);
                if (folders.insert(key).second && !CreateDirectoryW(Widen(path).c_str(), nullptr))
                    return Tr(N_("Couldn't write into the features folder."));
            }
        }
        if (folder) {
            if (st.m_uncomp_size) return Tr(unsafe);
            continue;
        }
        if (key == kRecord || folders.count(key) || !files.insert(key).second) return Tr(unsafe);
        // CREATE_NEW: two names Windows takes for the same file (like a short 8.3 name) can't overwrite
        HANDLE h = CreateFileW(Widen(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return Tr(N_("Couldn't write into the features folder."));
        Sink sink{h, &total, cancel};
        bool ok = mz_zip_reader_extract_to_callback(&zip, i, WriteEntry, &sink, 0) != 0;
        CloseHandle(h);
        if (cancel && *cancel) return Tr(N_("Cancelled."));
        if (total > kMaxUnpackedBytes) return Tr(N_("Refused: it unpacks to more than 64 MB."));
        if (!ok) return Tr(N_("Refused: the zip is damaged."));
    }
    return {};
}

// The unpacked package must be the one the catalog describes, and want no more than it showed
static std::string CheckUnpacked(const Package& p, const std::string& dir) {
    FeatureInfo f;
    if (!ReadFeatureInfo(dir, f) || f.id != p.id) return Tr(N_("Refused: the zip holds a different package."));
    if (!f.problem.empty()) return f.problem;
    auto in = [](const std::vector<std::string>& list, const std::string& s) {
        return std::find(list.begin(), list.end(), ToLowerAscii(s)) != list.end();
    };
    bool more = (f.servers && !p.servers) || (!f.discord.empty() && !p.discord);
    for (const std::string& h : f.network) more |= !in(p.network, h);
    for (const std::string& e : f.programs) more |= !in(p.programs, e);
    if (more) return Tr(N_("Refused: it wants to do more than the package list says."));
    const std::string& v = f.values["version"];
    if (!v.empty() && v != p.version) return Tr(N_("Refused: its version isn't the one in the package list."));
    return {};
}

std::string PreparePackage(const std::string& featuresDir, const Package& p, const std::string& data,
                           const std::atomic<bool>* cancel) {
    if (!ValidPackageId(p.id) || ReservedName(p.id)) return Tr(N_("Refused: the zip holds a different package."));
    if (data.size() != p.size || data.size() > kMaxZipBytes)
        return Tr(N_("The download's size is wrong: not installed."));
    if (Sha256Hex(data) != p.sha256) return Tr(N_("The download's checksum is wrong: not installed."));
    std::string why = CheckReplace(featuresDir, p);
    if (!why.empty()) return why;

    CreateDirectoryW(Widen(featuresDir).c_str(), nullptr);
    std::string temp = featuresDir + "\\.new-" + p.id;
    DeleteTree(temp);
    if (!CreateDirectoryW(Widen(temp).c_str(), nullptr)) return Tr(N_("Couldn't write into the features folder."));
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, data.data(), data.size(), 0)) why = Tr(N_("Refused: the zip is damaged."));
    else {
        why = Unpack(zip, p, temp, cancel);
        mz_zip_reader_end(&zip);
    }
    if (why.empty()) why = CheckUnpacked(p, temp);
    if (why.empty()) {
        std::map<std::string, std::string> files;
        bool linked = false;
        bool ok = ListFiles(temp, "", 0, files, linked);
        std::ofstream out(Widen(temp + "\\" + kRecord), std::ios::trunc);
        out << "; Written by Left4Tracker when it installed this package. With it an update can tell\n"
            << "; whether you changed a file by hand, and then leaves the folder alone.\n"
            << "version = " << p.version << "\n";
        for (const auto& [name, hash] : files) out << "file = " << hash << " " << name << "\n";
        out.close();
        if (!ok || !out) why = Tr(N_("Couldn't write into the features folder."));
    }
    if (!why.empty()) DeleteTree(temp);
    return why;
}

// ---------------------------------------------------------------- replacing and removing

// A program that was just ended, or a virus scanner, can hold the folder for a moment
static bool Rename(const std::string& from, const std::string& to) {
    for (int i = 0;; ++i) {
        if (MoveFileW(Widen(from).c_str(), Widen(to).c_str())) return true;
        if (i == 20) return false;
        Sleep(100);
    }
}

std::string SwapPackage(const std::string& featuresDir, const std::string& id) {
    std::string dir = featuresDir + "\\" + id, temp = featuresDir + "\\.new-" + id, old = featuresDir + "\\.old-" + id;
    const char* busy = N_("Its folder is in use (a file is open, or a program in it still runs): the old one stays.");
    if (Exists(old)) DisposeOld(featuresDir, id);
    bool had = Exists(dir);
    if (!Exists(temp) || Exists(old) || (had && IsLink(dir)) || (had && !Rename(dir, old))) {
        DeleteTree(temp);
        return Tr(busy);
    }
    if (!Rename(temp, dir)) {
        if (had) Rename(old, dir);
        DeleteTree(temp);
        return Tr(busy);
    }
    return {};
}

static bool RecycleBin(const std::string& path) {
    // Only a fixed disk has a Recycle Bin for sure: elsewhere Windows would delete for good
    wchar_t volume[MAX_PATH];
    std::wstring w = Widen(path);
    if (!GetVolumePathNameW(w.c_str(), volume, MAX_PATH) || GetDriveTypeW(volume) != DRIVE_FIXED) return false;
    w.push_back(L'\0');   // a list of names, ended by an empty one
    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE;
    op.pFrom = w.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI | FOF_WANTNUKEWARNING;
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted && !Exists(path);
}

bool (*g_recycle)(const std::string&) = RecycleBin;

bool DisposeOld(const std::string& featuresDir, const std::string& id) {
    std::string old = featuresDir + "\\.old-" + id;
    FolderState state = InspectFolder(old);
    if (state == FolderState::Missing) return false;
    if (state == FolderState::Untouched) {
        DeleteTree(old);
        return false;
    }
    if (state == FolderState::Linked || !g_recycle(old))
        // Kept where the tracker doesn't read it, for you to look at
        MoveFileW(Widen(old).c_str(), Widen(featuresDir + "\\.kept-" + id + "-" + std::to_string(time(nullptr))).c_str());
    return true;
}

std::string RemovePackageFolder(const std::string& dir) {
    if (!Exists(dir)) return {};
    if (InspectFolder(dir) == FolderState::Linked)
        return Tr(N_("Its folder is (or has) a link to somewhere else: remove it by hand."));
    // Renaming it and back shows that nothing holds it, before any of it is moved
    std::string probe = dir + ".removing";
    if (!Rename(dir, probe) || !Rename(probe, dir))
        return Tr(N_("Its folder is in use (a file is open, or a program in it still runs): not removed."));
    if (!g_recycle(dir)) return Tr(N_("Couldn't move it to the Recycle Bin. You can delete the folder by hand."));
    return {};
}

void CleanupPackages(const std::string& featuresDir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Widen(featuresDir + "\\.*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::string> fresh, old;
    do {
        std::string name = Narrow(fd.cFileName);
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (name.rfind(".new-", 0) == 0 && ValidPackageId(name.substr(5))) fresh.push_back(name);
        if (name.rfind(".old-", 0) == 0 && ValidPackageId(name.substr(5))) old.push_back(name.substr(5));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (const std::string& id : old) {
        // Stopped between the two renames: the old one comes back
        if (!Exists(featuresDir + "\\" + id))
            MoveFileW(Widen(featuresDir + "\\.old-" + id).c_str(), Widen(featuresDir + "\\" + id).c_str());
        else
            DisposeOld(featuresDir, id);
    }
    for (const std::string& name : fresh) DeleteTree(featuresDir + "\\" + name);
}
