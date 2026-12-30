#pragma once
// The package store's rules: the catalog, where a download may come from, unpacking a zip that isn't
// trusted, and replacing or removing a package's folder. No UI and no network here (store.cpp has those),
// so all of it can be tested with hostile input.

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

constexpr size_t kMaxCatalogBytes = 1 << 20;
constexpr size_t kMaxZipBytes = 32 << 20;
constexpr uint64_t kMaxUnpackedBytes = 64 << 20;
constexpr unsigned kMaxZipEntries = 500;

struct Package {
    std::string id, version, minTracker, url, sha256;
    uint64_t size = 0;
    std::map<std::string, std::string> values;   // name, name.tr, description, description.tr ...
    std::vector<std::string> network, programs;
    bool servers = false, discord = false;       // what it may do at most
};

// Entries that aren't complete or safe are left out. Returns why the catalog is no use, or "".
std::string ParseCatalog(const std::string& text, std::vector<Package>& out);

// "1.2.3" style versions: -1, 0 or 1. Neither may be empty.
int CompareVersions(const std::string& a, const std::string& b);
bool ValidVersion(const std::string& v);
// Whether `catalog` may replace an installed package of version `installed` ("": it doesn't say).
bool Offers(const std::string& id, const std::string& installed, const std::string& catalog);

// The first address of a download: a release file of this repository on github.com.
bool AllowedDownloadUrl(const std::string& url);
// Where GitHub may send it on to.
bool AllowedRedirectUrl(const std::string& url);
// One request without following redirects. False: no connection (or cancelled, or the body is too big).
using HttpRequest = std::function<bool(const std::string& url, std::string& body, unsigned long& status,
                                       std::string& location)>;
// Downloads a release file, checking every hop. Returns why it failed, or "".
std::string DownloadRelease(const std::string& url, const HttpRequest& request, std::string& body);

enum class FolderState {
    Missing,
    Untouched,   // the store put it there and nothing changed since
    ByHand,      // no record of the store's
    Changed,     // the store put it there and files were changed, added or removed
    Linked       // a junction or symlink, or one inside
};
FolderState InspectFolder(const std::string& dir);
// feature.ini's version, else the one the store recorded, else "".
std::string InstalledVersion(const std::string& dir);

// Why features\<id> may not be replaced by this catalog version, or "".
std::string CheckReplace(const std::string& featuresDir, const Package& p);
// Checks the zip and unpacks it to features\.new-<id>. Returns why it was refused, or "".
std::string PreparePackage(const std::string& featuresDir, const Package& p, const std::string& zip,
                           const std::atomic<bool>* cancel = nullptr);
// Puts features\.new-<id> in place of features\<id>, which becomes .old-<id>. On failure the old one stays.
std::string SwapPackage(const std::string& featuresDir, const std::string& id);
// Gets rid of .old-<id>: deleted if the store put it there, otherwise to the Recycle Bin (or kept).
// Returns true if something made by hand went to the Recycle Bin or was kept.
bool DisposeOld(const std::string& featuresDir, const std::string& id);
// Moves a package folder to the Recycle Bin. Returns why it couldn't, or "".
std::string RemovePackageFolder(const std::string& dir);
// At start: finishes or undoes what a crash or a closed tracker left.
void CleanupPackages(const std::string& featuresDir);

// Tests replace this so they don't fill the Recycle Bin.
extern bool (*g_recycle)(const std::string& path);
