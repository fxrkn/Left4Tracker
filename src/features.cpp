#include "features.h"
#include "i18n.h"
#include "util.h"
#include "version.h"

#include <algorithm>

#include <windows.h>
#include <bcrypt.h>
#include <fstream>
#include <sstream>

static std::string Localized(const FeatureInfo& f, const std::string& key) {
    auto it = f.values.find(key + "." + ToLowerAscii(CurrentLocale()));
    if (it != f.values.end() && !it->second.empty()) return it->second;
    it = f.values.find(key);
    return it != f.values.end() ? it->second : std::string();
}

std::string FeatureInfo::Name() const {
    std::string n = Localized(*this, "name");
    return n.empty() ? id : n;
}

std::string FeatureInfo::Description() const { return Localized(*this, "description"); }

static std::string Sha256(std::istream& in) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return {};
    std::string out;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
        char buf[65536];
        while (in.read(buf, sizeof(buf)) || in.gcount() > 0)
            BCryptHashData(hash, (PUCHAR)buf, (ULONG)in.gcount(), 0);
        unsigned char digest[32];
        if (BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
            static const char* hex = "0123456789abcdef";
            for (unsigned char c : digest) { out += hex[c >> 4]; out += hex[c & 15]; }
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return out;
}

std::string FileSha256(const std::string& path) {
    std::ifstream in(Widen(path), std::ios::binary);
    if (!in) return {};
    return Sha256(in);
}

std::string Sha256Hex(const std::string& data) {
    std::istringstream in(data);
    return Sha256(in);
}

// A big file is hashed once for as long as NTFS says it is the same one. Its change time moves on with
// every write, and unlike the modification time a copied or unpacked file can't bring an old one along.
static std::string CachedSha256(const std::string& path) {
    HANDLE h = CreateFileW(Widen(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    FILE_BASIC_INFO basic{};
    bool known = GetFileInformationByHandle(h, &info) &&
                 GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof(basic)) && basic.ChangeTime.QuadPart;
    CloseHandle(h);
    if (!known || (!info.nFileSizeHigh && info.nFileSizeLow < (1u << 20))) return FileSha256(path);
    std::string key;
    for (uint64_t v : {(uint64_t)info.dwVolumeSerialNumber, (uint64_t)info.nFileIndexHigh, (uint64_t)info.nFileIndexLow,
                       (uint64_t)info.nFileSizeHigh, (uint64_t)info.nFileSizeLow,
                       (uint64_t)basic.LastWriteTime.QuadPart, (uint64_t)basic.ChangeTime.QuadPart})
        key += std::to_string(v) + " ";
    static std::map<std::string, std::pair<std::string, std::string>> cache;   // path -> key, hash (main thread)
    std::pair<std::string, std::string>& c = cache[path];
    if (c.first != key || c.second.empty()) c = {key, FileSha256(path)};
    return c.second;
}

// Files that are only read, never run. Everything else in a package with programs (a DLL one loads, say)
// is part of what you allow.
static bool PlainContent(const std::string& lowerName) {
    size_t dot = lowerName.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = lowerName.substr(dot);
    for (const char* e : {".lua", ".po", ".pot", ".ini", ".md", ".txt", ".png", ".jpg"})
        if (ext == e) return true;
    return false;
}

// The other files in the folder and below, as (lower-case path, hash). False if not all of it could be read
// (or it is silly big: a link to somewhere else).
static bool HashFolder(const std::string& dir, const std::string& rel, int depth, int& seen,
                       std::vector<std::pair<std::string, std::string>>& out) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Widen(dir + "\\" + rel + "*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    do {
        std::string name = Narrow(fd.cFileName);
        if (name == "." || name == "..") continue;
        if (++seen > 2000) {
            ok = false;
        } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            ok = depth < 8 && HashFolder(dir, rel + name + "\\", depth + 1, seen, out);
        } else if (!PlainContent(ToLowerAscii(name))) {
            std::string hash = CachedSha256(dir + "\\" + rel + name);
            ok = !hash.empty();
            out.push_back({ToLowerAscii(rel + name), hash});
        }
    } while (ok && FindNextFileW(h, &fd));
    if (ok) ok = GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(h);
    return ok;
}

std::string FeatureInfo::ProgramsHash() const {
    std::string out;
    if (programs.empty()) return out;
    bool ok = true;
    for (const std::string& p : programs) {
        std::string hash = CachedSha256(dir + "\\" + p);
        ok &= !hash.empty();
        out += p + ":" + hash + ",";
    }
    std::vector<std::pair<std::string, std::string>> files;
    int seen = 0;
    ok = HashFolder(dir, "", 0, seen, files) && ok;
    std::sort(files.begin(), files.end());
    std::string list;
    for (const auto& [name, hash] : files) list += name + ":" + hash + "\n";
    std::istringstream in(list);
    out += "files:" + Sha256(in);
    // What couldn't be read can't have been allowed: never the same twice
    static unsigned failures = 0;
    if (!ok) out += ",unreadable:" + std::to_string(GetTickCount64()) + "." + std::to_string(++failures);
    return out;
}

// "a, b c" -> {"a", "b", "c"}
static std::vector<std::string> List(const std::string& s) {
    std::vector<std::string> out;
    std::string item;
    std::istringstream in(s);
    while (in >> item) {
        while (!item.empty() && item.back() == ',') item.pop_back();
        size_t comma;
        while ((comma = item.find(',')) != std::string::npos) {
            if (comma) out.push_back(item.substr(0, comma));
            item.erase(0, comma + 1);
        }
        if (!item.empty()) out.push_back(item);
    }
    return out;
}

static bool PlainName(const std::string& s, const char* extra) {
    if (s.empty() || s.size() > 64 || s[0] == '.') return false;
    for (char c : s)
        if (!isalnum((unsigned char)c) && !strchr(extra, c)) return false;
    return true;
}

bool ValidPackageId(const std::string& id) { return PlainName(id, "_-") && ToLowerAscii(id) == id; }

bool ReadFeatureInfo(const std::string& dir, FeatureInfo& f) {
    f = FeatureInfo();
    f.dir = dir;
    std::ifstream in(Widen(dir + "\\feature.ini"));
    if (!in) return false;   // not a package folder
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (first && line.rfind("\xEF\xBB\xBF", 0) == 0) line = line.substr(3);
        first = false;
        line = Trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        f.values[ToLowerAscii(Trim(line.substr(0, eq)))] = Trim(line.substr(eq + 1));
    }
    if (f.values["version"].empty()) {
        // Releases from before feature.ini had a version: the store notes which one it unpacked
        std::ifstream record(Widen(dir + "\\store.ini"));
        while (std::getline(record, line))
            if (line.rfind("version = ", 0) == 0) f.values["version"] = Trim(line.substr(10));
    }
    std::string id = ToLowerAscii(f.values["id"]);
    if (!PlainName(id, "_-")) {
        f.problem = "feature.ini needs an id (letters, digits, _ and -)";
        return true;
    }
    f.id = id;
    for (const std::string& host : List(f.values["network"])) f.network.push_back(ToLowerAscii(host));
    std::string servers = ToLowerAscii(f.values["servers"]);
    f.servers = servers == "yes" || servers == "1" || servers == "true";
    f.discord = f.values["discord"];   // the application id from discord.com/developers
    if (!f.discord.empty() &&
        (f.discord.size() < 15 || f.discord.size() > 25 || f.discord.find_first_not_of("0123456789") != std::string::npos))
        f.problem = "discord: " + f.discord + " isn't a Discord application id (only digits)";
    for (const std::string& p : List(f.values["programs"])) {
        // Only .exe files right in its folder
        if (!PlainName(p, "_-.") || ToLowerAscii(p).size() < 5 || ToLowerAscii(p).substr(p.size() - 4) != ".exe")
            f.problem = "programs: " + p + " isn't a program name";
        else if (GetFileAttributesW(Widen(f.dir + "\\" + p).c_str()) == INVALID_FILE_ATTRIBUTES)
            f.problem = p + " is missing from its folder";
        else
            f.programs.push_back(p);
    }
    // min_tracker = 0.2.0: what it uses came in that version
    int need[3] = {0, 0, 0};
    if (!f.values["min_tracker"].empty() &&
        sscanf_s(f.values["min_tracker"].c_str(), "%d.%d.%d", &need[0], &need[1], &need[2]) >= 2) {
        int have[3] = {TRACKER_VERSION_MAJOR, TRACKER_VERSION_MINOR, TRACKER_VERSION_PATCH};
        if (std::lexicographical_compare(have, have + 3, need, need + 3))
            f.problem = "needs Left4Tracker " + f.values["min_tracker"] + " or newer";
    }
    if (f.problem.empty() && GetFileAttributesW(Widen(f.dir + "\\main.lua").c_str()) == INVALID_FILE_ATTRIBUTES)
        f.problem = "main.lua is missing";
    return true;
}

std::string LoadFeatures(const std::string& dir, std::vector<FeatureInfo>& out) {
    out.clear();
    std::string problems;
    auto problem = [&](const std::string& folder, const std::string& text) {
        problems += (problems.empty() ? "" : "\n") + folder + ": " + text;
    };
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Widen(dir + "\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        std::string folder = Narrow(fd.cFileName);
        FeatureInfo f;
        if (!ReadFeatureInfo(dir + "\\" + folder, f)) continue;
        if (f.id.empty()) {
            problem(folder, f.problem);
            continue;
        }
        bool duplicate = false;
        for (const FeatureInfo& o : out) duplicate |= o.id == f.id;
        if (duplicate) {
            problem(folder, "another package has the id " + f.id);
            continue;
        }
        if (f.problem.empty()) f.impl = MakeLuaFeature(f);
        out.push_back(std::move(f));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return problems;
}
