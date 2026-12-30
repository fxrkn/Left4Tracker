// The addons package's program: reads the game's addon .vpk files and addonlist.txt, and is the only thing
// that writes that file. One command per run; answers are JSON lines on stdout.
//
//   l4d2-addons.exe <game's bin folder> <command> [...]      names are given as hex of their UTF-8
//     list                               addons, presets, backups, a search in progress
//     conflicts                          files that enabled addons share
//     set <name> 0|1 | all-off
//     preset-save <title> | preset-rename <id> <title> | preset-delete <id>
//     preset-plan <id> | preset-apply <id> <hash from the plan>
//     search-start | search-answer yes|no | search-stop
//     backup-restore <file>
//
// It writes left4dead2\addonlist.txt, and its own presets, backups and search state in
// <Left4Tracker folder>\addons-data (two folders above this program). Never while the game runs.

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"
#include "util.h"
#include "vpk.h"

using json = nlohmann::json;

static const uint32_t kMaxTree = 32u << 20;      // of one addon's directory
static const size_t kMaxFiles = 200000;          // in one addon
static const uint64_t kMaxInfo = 256 * 1024;     // addoninfo.txt
static const uint64_t kMaxList = 4u << 20;       // addonlist.txt and our own files
static const size_t kBackups = 10;

static std::string g_game, g_l4d2, g_data;       // UTF-8 paths

static void Emit(const json& j) {
    std::string s = j.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    fwrite(s.data(), 1, s.size(), stdout);
    fflush(stdout);
}
struct Fail {
    std::string code;
};

// ---------------------------------------------------------------- files

static bool Exists(const std::string& path) { return GetFileAttributesW(Widen(path).c_str()) != INVALID_FILE_ATTRIBUTES; }

static bool ReadWhole(const std::string& path, std::string& out, uint64_t max = kMaxList) {
    out.clear();
    HANDLE f = CreateFileW(Widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && (uint64_t)size.QuadPart <= max;
    if (ok) {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = out.empty() || (ReadFile(f, &out[0], (DWORD)out.size(), &got, nullptr) && got == out.size());
    }
    CloseHandle(f);
    return ok;
}

static bool WriteNew(const std::string& path, const std::string& data) {
    HANDLE f = CreateFileW(Widen(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size() && FlushFileBuffers(f);
    CloseHandle(f);
    return ok;
}

static bool Replace(const std::string& tmp, const std::string& path) {
    if (MoveFileExW(Widen(tmp).c_str(), Widen(path).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileW(Widen(tmp).c_str());
    return false;
}

// One of our own files: all or nothing
static void Save(const std::string& path, const std::string& data) {
    CreateDirectoryW(Widen(g_data).c_str(), nullptr);
    if (!WriteNew(path + ".tmp", data) || !Replace(path + ".tmp", path)) throw Fail{"data_folder"};
}

static std::vector<std::string> FilesIn(const std::string& pattern) {
    std::vector<std::string> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Widen(pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(Narrow(fd.cFileName));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end());
    return out;
}

// ---------------------------------------------------------------- text

static bool ValidUtf8(const std::string& s) {
    return s.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0) > 0;
}
static std::wstring FromCodePage(const std::string& s, UINT cp) {
    int n = MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    if (n) MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::string AnyToUtf8(const std::string& s) { return ValidUtf8(s) ? s : Narrow(FromCodePage(s, CP_ACP)); }

// Names compare the way Windows compares file names
static std::string Key(const std::string& utf8) {
    std::wstring w = Widen(utf8);
    if (!w.empty()) CharLowerBuffW(&w[0], (DWORD)w.size());
    std::replace(w.begin(), w.end(), L'/', L'\\');
    return Narrow(w);
}

static std::string Unhex(const std::string& hex) {
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    if (hex.empty() || hex.size() % 2 || hex.size() > 1000) throw Fail{"bad_argument"};
    std::string out;
    for (size_t i = 0; i < hex.size(); i += 2) {
        int a = digit(hex[i]), b = digit(hex[i + 1]);
        if (a < 0 || b < 0 || (!a && !b)) throw Fail{"bad_argument"};
        out += (char)(a * 16 + b);
    }
    if (!ValidUtf8(out)) throw Fail{"bad_argument"};
    return out;
}

static std::string Hash(const std::string& data) {   // FNV-1a: to notice a change, not to prove anything
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : data) h = (h ^ c) * 1099511628211ull;
    char buf[20];
    snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
    return buf;
}

// ---------------------------------------------------------------- addonlist.txt
// The game writes:  "AddonList"\n{\n\t"workshop\123.vpk"\t\t"1"\n ... }\n
// Every byte is kept; only the value between the second pair of quotes is ever changed.

struct ListEntry {
    size_t value, length;   // where its value is in the text
    std::string name;       // UTF-8
};

struct AddonList {
    std::string disk;   // the file's bytes (text is an empty list when there is no file or nothing in it)
    std::string text;
    std::vector<ListEntry> entries;
    std::map<std::string, size_t> byKey;
    size_t close = std::string::npos;   // start of the closing brace's line

    bool On(const std::string& name) const {
        auto it = byKey.find(Key(name));
        if (it == byKey.end()) return true;   // the game turns on what it hasn't listed yet
        const ListEntry& e = entries[it->second];
        return text.compare(e.value, e.length, "0") != 0;
    }
    bool Listed(const std::string& name) const { return byKey.count(Key(name)) != 0; }
};

static bool ParseList(const std::string& text, AddonList& out) {
    out = AddonList();
    out.text = text;
    bool header = false, open = false;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        end = end == std::string::npos ? text.size() : end;
        std::vector<std::pair<size_t, size_t>> quoted;
        size_t first = std::string::npos;
        for (size_t i = at; i < end; ++i) {
            if (first == std::string::npos && !strchr(" \t\r\xEF\xBB\xBF", text[i])) first = i;
            if (text[i] == '"') {
                size_t j = text.find('"', i + 1);
                if (j == std::string::npos || j >= end) break;
                quoted.push_back({i + 1, j - i - 1});
                i = j;
            } else if (text[i] == '/' && i + 1 < end && text[i + 1] == '/') {
                break;
            }
        }
        char c = first == std::string::npos ? 0 : text[first];
        if (c == '{') open = true;
        else if (c == '}' && open) out.close = at;
        else if (quoted.size() == 1 && !open) header = ToLowerAscii(text.substr(quoted[0].first, quoted[0].second)) == "addonlist";
        else if (quoted.size() >= 2 && open && out.close == std::string::npos) {
            std::string name = AnyToUtf8(text.substr(quoted[0].first, quoted[0].second));
            out.byKey[Key(name)] = out.entries.size();
            out.entries.push_back({quoted[1].first, quoted[1].second, name});
        }
        at = end + 1;
    }
    return header && open && out.close != std::string::npos;
}

static std::string ListPath() { return g_l4d2 + "\\addonlist.txt"; }
static const char* kEmptyList = "\"AddonList\"\n{\n}\n";

// The file as it is now. had: it exists. An empty or missing one counts as a list with nothing in it.
static AddonList LoadList(bool* had = nullptr) {
    std::string text;
    bool exists = Exists(ListPath());
    if (had) *had = exists;
    if (exists && !ReadWhole(ListPath(), text)) throw Fail{"cant_read_list"};
    AddonList list;
    if (!ParseList(text.empty() ? kEmptyList : text, list)) throw Fail{"bad_list"};
    list.disk = text;
    return list;
}

// The text with these addons turned on or off; the rest untouched
static std::string Changed(const AddonList& list, const std::map<std::string, bool>& want /* name -> on */) {
    std::vector<std::pair<ListEntry, bool>> change;
    std::string added;
    bool ansi = false;
    for (const ListEntry& e : list.entries) {
        // a file that already holds non-UTF-8 names gets new ones the same way
        size_t line = list.text.rfind('\n', e.value);
        line = line == std::string::npos ? 0 : line + 1;
        ansi |= !ValidUtf8(list.text.substr(line, e.value - line));
    }
    const std::string eol = list.text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    for (const auto& [name, on] : want) {
        if (list.On(name) == on) continue;
        auto it = list.byKey.find(Key(name));
        if (it != list.byKey.end()) {
            change.push_back({list.entries[it->second], on});
            continue;
        }
        std::string bytes = name;
        if (ansi) {
            std::wstring w = Widen(name);
            BOOL lost = FALSE;
            int n = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, w.data(), (int)w.size(), nullptr, 0, nullptr, &lost);
            bytes.assign(n, 0);
            WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, w.data(), (int)w.size(), &bytes[0], n, nullptr, &lost);
            if (lost) throw Fail{"cant_encode"};
        }
        if (bytes.find_first_of("\"\r\n") != std::string::npos) throw Fail{"cant_encode"};
        added += "\t\"" + bytes + "\"\t\t\"" + (on ? "1" : "0") + "\"" + eol;
    }
    std::string out = list.text;
    std::sort(change.begin(), change.end(), [](const auto& a, const auto& b) { return a.first.value > b.first.value; });
    out.insert(list.close, added);   // after every value, so their places stay
    for (const auto& [e, on] : change) out.replace(e.value, e.length, on ? "1" : "0");
    return out;
}

// ---------------------------------------------------------------- the game, backups, writing

static bool GameRunning() {
    std::wstring name = L"left4dead2.exe";
#ifdef ADDONS_TEST
    wchar_t other[128];
    if (GetEnvironmentVariableW(L"ADDONS_TEST_GAME_PROCESS", other, 128)) name = other;
#endif
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return true;   // can't tell: don't write
    PROCESSENTRY32W pe{sizeof(pe)};
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
        found = _wcsicmp(pe.szExeFile, name.c_str()) == 0;
    CloseHandle(snap);
    return found;
}
static void NeedGameClosed() {
    if (GameRunning()) throw Fail{"game_running"};
}

// Backups are named <game>_<date>-<time>-<ms>_<why>.txt, so another game folder's aren't mixed in
static std::string GameTag() { return Hash(Key(g_game)).substr(0, 8); }
static std::vector<std::string> Backups() {   // oldest first
    return FilesIn(g_data + "\\backups\\" + GameTag() + "_*.txt");
}

static void Backup(const std::string& data, const char* why) {
    CreateDirectoryW(Widen(g_data).c_str(), nullptr);
    CreateDirectoryW(Widen(g_data + "\\backups").c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char name[80];
    snprintf(name, sizeof(name), "%s_%04d%02d%02d-%02d%02d%02d-%03d_%s.txt", GameTag().c_str(), t.wYear, t.wMonth,
             t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, why);
    if (!WriteNew(g_data + "\\backups\\" + name, data)) throw Fail{"data_folder"};
    std::vector<std::string> all = Backups();
    for (size_t i = 0; i + kBackups < all.size(); ++i) DeleteFileW(Widen(g_data + "\\backups\\" + all[i]).c_str());
}

static bool BackedUpToday() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    char day[16];
    snprintf(day, sizeof(day), "_%04d%02d%02d-", t.wYear, t.wMonth, t.wDay);
    for (const std::string& f : Backups())
        if (f.find(day) != std::string::npos) return true;
    return false;
}

// Reads the list, lets make() say what it should become, and puts that in its place. If the file changed
// meanwhile, starts over from what is there now. Returns the text the file has afterwards.
template <typename Make>
static std::string WriteList(Make make, const char* backupWhy = nullptr) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        bool had = false;
        AddonList list = LoadList(&had);
        std::string before = list.disk;
        std::string after = make(list);
        if (after == list.text) return before;   // nothing to change: not even a missing file is made
        NeedGameClosed();
        if (had && (backupWhy || !BackedUpToday())) Backup(before, backupWhy ? backupWhy : "day");
        std::string tmp = ListPath() + ".l4t-tmp";
        if (!WriteNew(tmp, after)) throw Fail{"write_failed"};
#ifdef ADDONS_TEST
        // As if the game or another program wrote it between our read and our replace
        char touch[512];
        if (attempt == 0 && GetEnvironmentVariableA("ADDONS_TEST_TOUCH", touch, sizeof(touch))) {
            std::string other;
            ReadWhole(touch, other);
            WriteNew(ListPath(), other);
        }
#endif
        std::string now;
        bool still = Exists(ListPath()) == had && (!had || (ReadWhole(ListPath(), now) && now == before));
        if (!still || GameRunning()) {
            DeleteFileW(Widen(tmp).c_str());
            NeedGameClosed();
            continue;
        }
        if (!Replace(tmp, ListPath())) throw Fail{"write_failed"};
        return after;
    }
    throw Fail{"changed"};
}

static void SetAddons(const std::map<std::string, bool>& want, const char* backupWhy = nullptr) {
    WriteList([&](const AddonList& list) { return Changed(list, want); }, backupWhy);
}

// ---------------------------------------------------------------- the addons

struct Addon {
    std::string name;   // as addonlist.txt says it: "x.vpk" or "workshop\123.vpk"
    std::string path;
    uint64_t size = 0;
};

static std::vector<Addon> FindAddons() {
    std::vector<Addon> out;
    for (const char* sub : {"", "workshop\\"}) {
        std::string dir = g_l4d2 + "\\addons\\" + sub;
        for (const std::string& file : FilesIn(dir + "*.vpk")) {
            Addon a;
            a.name = sub + file;
            a.path = dir + file;
            WIN32_FILE_ATTRIBUTE_DATA info{};
            if (GetFileAttributesExW(Widen(a.path).c_str(), GetFileExInfoStandard, &info))
                a.size = (uint64_t)info.nFileSizeHigh << 32 | info.nFileSizeLow;
            out.push_back(a);
        }
    }
    return out;
}

static std::set<std::string> EnabledNames(const std::vector<Addon>& addons, const AddonList& list) {
    std::set<std::string> on;
    for (const Addon& a : addons)
        if (list.On(a.name)) on.insert(a.name);
    return on;
}

// addoninfo.txt in whatever it was saved as, to UTF-8
static std::string DecodeInfo(const std::string& raw) {
    auto utf16 = [&](size_t skip, bool big) {
        std::wstring w;
        for (size_t i = skip; i + 1 < raw.size(); i += 2) {
            unsigned char a = raw[i], b = raw[i + 1];
            w += (wchar_t)(big ? a << 8 | b : b << 8 | a);
        }
        return Narrow(w);
    };
    if (raw.size() >= 2 && raw.compare(0, 2, "\xFF\xFE") == 0) return utf16(2, false);
    if (raw.size() >= 2 && raw.compare(0, 2, "\xFE\xFF") == 0) return utf16(2, true);
    if (raw.size() >= 4 && !raw[1] && !raw[3]) return utf16(0, false);
    if (raw.compare(0, 3, "\xEF\xBB\xBF") == 0) return AnyToUtf8(raw.substr(3));
    return AnyToUtf8(raw);
}

// One line, no control characters, not endless
static std::string Clean(std::string s) {
    for (char& c : s)
        if ((unsigned char)c < 32 || c == 127) c = ' ';
    s = Trim(s);
    if (s.size() > 200) {
        size_t n = 200;
        while (n && (s[n] & 0xC0) == 0x80) --n;
        s.resize(n);
    }
    return s;
}

// The three values of addoninfo.txt we show, wherever they sit in it
static std::map<std::string, std::string> ParseInfo(const std::string& text) {
    std::vector<std::pair<bool, std::string>> tokens;   // quoted?, text
    for (size_t i = 0; i < text.size() && tokens.size() < 4000; ++i) {
        char c = text[i];
        if (strchr(" \t\r\n", c)) continue;
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            i = std::min(text.find('\n', i), text.size() - 1);
        } else if (c == '"') {
            size_t j = std::min(text.find('"', i + 1), text.size());
            tokens.push_back({true, text.substr(i + 1, j - i - 1)});
            i = j;
        } else if (c == '{' || c == '}') {
            tokens.push_back({false, std::string(1, c)});
        } else {
            size_t j = i;
            while (j < text.size() && !strchr(" \t\r\n\"{}", text[j])) ++j;
            tokens.push_back({false, text.substr(i, j - i)});
            i = j - 1;
        }
    }
    std::map<std::string, std::string> out;
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
        std::string key = ToLowerAscii(tokens[i].second);
        if (key != "addontitle" && key != "addonauthor" && key != "addonversion") continue;
        const auto& value = tokens[i + 1];
        if (!value.first && (value.second == "{" || value.second == "}")) continue;
        out.emplace(key, Clean(value.second));
        ++i;
    }
    return out;
}

static bool OpenAddon(const Addon& a, VpkArchive& vpk) { return vpk.Open(a.path, kMaxTree, kMaxFiles) && vpk.Complete(); }

static std::string WorkshopId(const std::string& name) {
    if (Key(name).rfind("workshop\\", 0) != 0) return "";
    std::string id = name.substr(9, name.size() - 13);
    return !id.empty() && id.size() <= 20 && id.find_first_not_of("0123456789") == std::string::npos ? id : "";
}

// ---------------------------------------------------------------- presets and the search, as saved

static json LoadJson(const std::string& path, const char* bad) {
    std::string text;
    if (!Exists(path)) return json::object();
    if (!ReadWhole(path, text)) throw Fail{bad};
    json j = json::parse(text, nullptr, false);
    if (!j.is_object()) throw Fail{bad};
    return j;
}
static std::string Dump(const json& j) { return j.dump(1, ' ', false, json::error_handler_t::replace); }

static std::string PresetsPath() { return g_data + "\\presets.json"; }
static std::string SearchPath() { return g_data + "\\search-" + GameTag() + ".json"; }

// Checked as it is read: a damaged file is reported, never written over
static json LoadPresets() {
    json j = LoadJson(PresetsPath(), "bad_presets");
    if (!j.contains("presets")) j["presets"] = json::array();
    if (!j.contains("next")) j["next"] = 1;
    if (!j["presets"].is_array() || !j["next"].is_number_integer()) throw Fail{"bad_presets"};
    for (const json& p : j["presets"]) {
        bool ok = p.is_object() && p.contains("id") && p["id"].is_number_integer() && p.contains("name") &&
                  p["name"].is_string();
        for (const char* key : {"on", "off"}) {
            ok = ok && p.contains(key) && p[key].is_array();
            if (ok)
                for (const json& n : p[key]) ok = ok && n.is_string();
        }
        if (!ok) throw Fail{"bad_presets"};
    }
    return j;
}

static bool Searching() { return Exists(SearchPath()); }
static void NeedNoSearch() {
    if (Searching()) throw Fail{"search_active"};
}

// ---------------------------------------------------------------- list

static void EmitSearch(const json& s) {
    json out = {{"t", "search"}, {"phase", s.at("phase")}, {"total", s.at("original").size()},
                {"suspects", s.at("suspects").size()}, {"off", s.at("off").size()}, {"step", s.at("step")}};
    if (s.at("suspects").size() == 1) out["name"] = s.at("suspects")[0];
    Emit(out);
}

static json LoadSearch() {
    json s = LoadJson(SearchPath(), "bad_search");
    bool ok = s.contains("phase") && s["phase"].is_string() && s.contains("step") && s["step"].is_number_integer() &&
              s.contains("had") && s["had"].is_boolean() && s.contains("wrote") && s["wrote"].is_string();
    for (const char* key : {"original", "suspects", "off"}) {
        ok = ok && s.contains(key) && s[key].is_array();
        if (ok)
            for (const json& n : s[key]) ok = ok && n.is_string();
    }
    if (!ok) throw Fail{"bad_search"};
    return s;
}

static void List() {
    std::vector<Addon> addons = FindAddons();
    std::string listState = "ok";
    AddonList list;
    try {
        bool had = false;
        list = LoadList(&had);
        if (!had) listState = "missing";
    } catch (const Fail& f) {
        listState = f.code;
    }
    Emit({{"t", "count"}, {"n", addons.size()}, {"list", listState}, {"running", GameRunning()}});
    for (const Addon& a : addons) {
        VpkArchive vpk;
        std::map<std::string, std::string> info;
        bool ok = OpenAddon(a, vpk);
        std::string raw;
        if (ok && vpk.Size("addoninfo.txt") <= kMaxInfo && vpk.Read("addoninfo.txt", raw)) info = ParseInfo(DecodeInfo(raw));
        json j = {{"t", "addon"}, {"name", a.name}, {"size", a.size}, {"on", list.On(a.name)}};
        if (!ok) j["bad"] = true;
        if (!info["addontitle"].empty()) j["title"] = info["addontitle"];
        if (!info["addonauthor"].empty()) j["author"] = info["addonauthor"];
        if (!info["addonversion"].empty()) j["version"] = info["addonversion"];
        std::string id = WorkshopId(a.name);
        if (!id.empty()) j["workshop"] = id;
        Emit(j);
    }
    try {
        json presets = LoadPresets();
        for (const json& p : presets["presets"])
            Emit({{"t", "preset"}, {"id", p["id"]}, {"name", p["name"]}, {"on", p["on"].size()}, {"off", p["off"].size()}});
    } catch (const Fail& f) {
        Emit({{"t", "error"}, {"code", f.code}});
    }
    std::vector<std::string> backups = Backups();
    for (auto it = backups.rbegin(); it != backups.rend(); ++it) Emit({{"t", "backup"}, {"file", *it}});
    if (Searching()) {
        try {
            EmitSearch(LoadSearch());
        } catch (const Fail&) {
            Emit({{"t", "search"}, {"phase", "damaged"}});
        }
    }
}

// ---------------------------------------------------------------- conflicts

// Files that say nothing about a clash: every addon has them, or the game makes them
static bool Noise(const std::string& path) {
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return true;   // addoninfo.txt, addonimage.*, readme...
    std::string file = path.substr(slash + 1);
    if (file.rfind("readme", 0) == 0 || file == "thumbs.db" || file == "desktop.ini" || file == ".ds_store") return true;
    size_t dot = file.find_last_of('.');
    std::string ext = dot == std::string::npos ? "" : file.substr(dot);
    return ext == ".cache" || ext == ".bak" || ext == ".psd" || ext == ".vmf" || ext == ".log";
}

static const char* Kind(const std::string& p) {
    auto in = [&](const char* prefix) { return p.rfind(prefix, 0) == 0; };
    auto has = [&](const char* part) { return p.find(part) != std::string::npos; };
    if (in("sound/")) {
        if (in("sound/music/")) return "music";
        if (has("/weapons/")) return "weapon_sound";
        if (in("sound/player/survivor/")) return "survivor_sound";
        for (const char* z : {"sound/npc/", "sound/player/boomer/", "sound/player/charger/", "sound/player/hunter/",
                              "sound/player/jockey/", "sound/player/smoker/", "sound/player/spitter/", "sound/player/tank/"})
            if (in(z)) return "infected_sound";
        return "sound";
    }
    if (in("models/") || in("materials/")) {
        if (has("materials/vgui/")) return "ui";
        if (has("/weapons/") || has("/w_models/") || has("/v_models/")) return "weapon";
        if (has("/survivors/")) return "survivor";
        if (has("/infected/")) return "infected";
        return in("models/") ? "model" : "texture";
    }
    if (in("scripts/vscripts/")) return "script";
    if (in("scripts/")) return has("hudlayout") || has("mod_textures") || has("hudanimations") ? "ui" : "script";
    if (in("resource/")) return "ui";
    if (in("maps/") || in("missions/") || in("modes/")) return "map";
    if (in("particles/")) return "effect";
    if (in("cfg/")) return "config";
    return "other";
}

// The game runs these from every addon that has one (server.dll: "Loading addon script"), and leaves them
// out of its own "File %s collides in VPKs" warning (gameui.dll)
static bool AddonScript(const std::string& p) {
    for (const char* name : {"mapspawn", "scriptedmode", "director_base", "response_testbed"})
        if (p == "scripts/vscripts/" + std::string(name) + "_addon.nut") return true;
    return false;
}

static void Conflicts() {
    std::vector<Addon> addons = FindAddons();
    AddonList list = LoadList();
    std::vector<Addon> on;
    for (const Addon& a : addons)
        if (list.On(a.name)) on.push_back(a);
    struct Copy {
        int addon;
        uint32_t crc;
        uint64_t size;
    };
    std::map<std::string, std::vector<Copy>> files;
    Emit({{"t", "count"}, {"n", on.size()}});
    int unreadable = 0;
    for (int i = 0; i < (int)on.size(); ++i) {
        VpkArchive vpk;
        if (!OpenAddon(on[i], vpk)) ++unreadable;
        else
            vpk.ForEach([&](const std::string& path, uint32_t crc, uint64_t size) {
                std::string p = path;
                std::replace(p.begin(), p.end(), '\\', '/');
                if (!Noise(p)) files[p].push_back({i, crc, size});
            });
        Emit({{"t", "read"}});
    }
    struct Group {
        std::vector<std::pair<std::string, int>> files;    // path, 0 identical / 1 the copies differ / 2 addon script
        std::map<std::string, int> kinds;                  // of the differing ones (of all, if none differ)
        std::map<std::string, int> allKinds;
        int differ = 0, harmless = 0;                      // harmless: addon scripts that differ
    };
    std::map<std::vector<int>, Group> groups;
    for (const auto& [path, copies] : files) {
        if (copies.size() < 2) continue;
        std::vector<int> who;
        bool differ = false;
        for (const Copy& c : copies) {
            if (who.empty() || who.back() != c.addon) who.push_back(c.addon);   // "a/b" and "a\b" in one
            differ |= c.crc != copies[0].crc || c.size != copies[0].size;
        }
        if (who.size() < 2) continue;
        Group& g = groups[who];
        int how = !differ ? 0 : AddonScript(path) ? 2 : 1;
        g.files.push_back({AnyToUtf8(path), how});
        ++g.allKinds[Kind(path)];
        if (how == 1) ++g.differ, ++g.kinds[Kind(path)];
        if (how == 2) ++g.harmless;
    }
    std::vector<std::pair<std::vector<int>, const Group*>> order;
    for (const auto& [who, g] : groups) order.push_back({who, &g});
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.second->differ > b.second->differ; });
    size_t sent = 0;
    for (const auto& [who, g] : order) {
        if (++sent > 500) break;
        json names = json::array(), list = json::array();
        for (int i : who) names.push_back(on[i].name);
        for (int how : {1, 2, 0})
            for (const auto& [path, h] : g->files)
                if (h == how && list.size() < 200) list.push_back({path, h == 1, h == 2});
        Emit({{"t", "group"}, {"addons", names}, {"differ", g->differ}, {"harmless", g->harmless},
              {"same", (int)g->files.size() - g->differ - g->harmless},
              {"kinds", g->differ ? g->kinds : g->allKinds}, {"files", list}});
    }
    Emit({{"t", "conflicts"}, {"groups", order.size()}, {"unreadable", unreadable}});
}

// ---------------------------------------------------------------- presets

static json* FindPreset(json& presets, const std::string& id) {
    for (json& p : presets["presets"])
        if (std::to_string(p["id"].get<long long>()) == id) return &p;
    throw Fail{"no_preset"};
}

static std::string PresetName(const std::string& hex) {
    std::string name = Clean(Unhex(hex));
    if (name.empty()) throw Fail{"bad_argument"};
    return name;
}

// What applying a preset would change. Addons it doesn't know stay as they are.
struct Plan {
    std::map<std::string, bool> want;
    std::vector<std::string> on, off, missing, newer;
};
static Plan MakePlan(const json& preset, const std::vector<Addon>& addons, const AddonList& list) {
    std::map<std::string, std::string> present;   // key -> name on disk
    for (const Addon& a : addons) present[Key(a.name)] = a.name;
    Plan plan;
    std::set<std::string> known;
    for (bool on : {true, false})
        for (const json& n : preset[on ? "on" : "off"]) {
            std::string name = n.get<std::string>(), key = Key(name);
            known.insert(key);
            auto it = present.find(key);
            if (it == present.end()) {
                if (on) plan.missing.push_back(name);
                continue;
            }
            if (list.On(it->second) == on) continue;
            plan.want[it->second] = on;
            (on ? plan.on : plan.off).push_back(it->second);
        }
    for (const Addon& a : addons)
        if (!known.count(Key(a.name))) plan.newer.push_back(a.name);
    return plan;
}

static void PresetCommand(const std::string& cmd, const std::vector<std::string>& args) {
    json presets = LoadPresets();
    if (cmd == "preset-save") {
        std::string name = PresetName(args.at(0));
        if (presets["presets"].size() >= 100) throw Fail{"too_many_presets"};
        AddonList list = LoadList();
        json on = json::array(), off = json::array();
        for (const Addon& a : FindAddons()) (list.On(a.name) ? on : off).push_back(a.name);
        long long id = presets["next"].get<long long>();
        presets["next"] = id + 1;
        presets["presets"].push_back({{"id", id}, {"name", name}, {"on", on}, {"off", off}});
        Save(PresetsPath(), Dump(presets));
    } else if (cmd == "preset-rename") {
        (*FindPreset(presets, args.at(0)))["name"] = PresetName(args.at(1));
        Save(PresetsPath(), Dump(presets));
    } else if (cmd == "preset-delete") {
        json* p = FindPreset(presets, args.at(0));
        presets["presets"].erase(presets["presets"].begin() + (p - &presets["presets"][0]));
        Save(PresetsPath(), Dump(presets));
    } else if (cmd == "preset-plan") {
        NeedNoSearch();
        json& p = *FindPreset(presets, args.at(0));
        bool had = false;
        AddonList list = LoadList(&had);
        Plan plan = MakePlan(p, FindAddons(), list);
        Emit({{"t", "plan"}, {"id", p["id"]}, {"hash", Hash(list.text)}, {"on", plan.on}, {"off", plan.off},
              {"missing", plan.missing}, {"newer", plan.newer}});
    } else {   // preset-apply
        NeedNoSearch();
        NeedGameClosed();
        json& p = *FindPreset(presets, args.at(0));
        std::vector<Addon> addons = FindAddons();
        // Only what was shown: if the list changed since the plan, look again
        WriteList([&](const AddonList& list) {
            if (Hash(list.text) != args.at(1)) throw Fail{"changed"};
            return Changed(list, MakePlan(p, addons, list).want);
        });
    }
}

// ---------------------------------------------------------------- finding the culprit
// All off first (is it an addon at all?), then halves of the suspects off, then the one left on by itself
// (does it do it alone?). The set from before is put back at the end, or on Stop.

static std::vector<std::string> Strings(const json& j) { return j.get<std::vector<std::string>>(); }

// Turns on exactly these of the addons that were on before the search, and remembers what was written
static void SearchStep(json& s, const std::vector<std::string>& off, const std::string& phase, const char* backup = nullptr) {
    json previous = Exists(SearchPath()) ? LoadSearch() : json();
    s["off"] = off;
    s["phase"] = phase;
    s["step"] = s["step"].get<int>() + 1;
    std::set<std::string> gone(off.begin(), off.end());
    std::map<std::string, bool> want;
    for (const std::string& n : Strings(s["original"])) want[n] = !gone.count(n);
    // The state goes to disk first: whatever happens next, the set from before is known
    Save(SearchPath(), Dump(s));
    try {
        s["wrote"] = Hash(WriteList([&](const AddonList& list) { return Changed(list, want); }, backup));
    } catch (const Fail&) {
        if (previous.is_null()) DeleteFileW(Widen(SearchPath()).c_str());
        else Save(SearchPath(), Dump(previous));
        throw;
    }
    Save(SearchPath(), Dump(s));
}

// Puts the set from before back and ends the search
static void Restore(const json& s) {
    std::string original;
    bool exact = s["had"].get<bool>() && ReadWhole(SearchPath() + ".orig", original);
    WriteList([&](const AddonList& list) {
        // Nothing else touched it since our last write: the file exactly as it was
        if (exact && Hash(list.text) == s["wrote"].get<std::string>()) return original;
        std::map<std::string, bool> want;
        for (const std::string& n : Strings(s["original"])) want[n] = true;
        return Changed(list, want);
    });
    DeleteFileW(Widen(SearchPath()).c_str());
    DeleteFileW(Widen(SearchPath() + ".orig").c_str());
}

static void Finish(const json& s, const char* result, const std::string& name) {
    Restore(s);
    Emit({{"t", "result"}, {"kind", result}, {"name", name}});
}

static void Halve(json& s) {
    std::vector<std::string> suspects = Strings(s["suspects"]);
    suspects.resize((suspects.size() + 1) / 2);
    SearchStep(s, suspects, "half");
}

static void SearchCommand(const std::string& cmd, const std::vector<std::string>& args) {
    NeedGameClosed();
    if (cmd == "search-start") {
        NeedNoSearch();
        bool had = false;
        AddonList list = LoadList(&had);
        std::set<std::string> on = EnabledNames(FindAddons(), list);
        if (on.empty()) throw Fail{"nothing_on"};
        std::vector<std::string> names(on.begin(), on.end());
        Save(SearchPath() + ".orig", had ? list.text : "");
        json s = {{"original", names}, {"suspects", names}, {"off", json::array()}, {"phase", "alloff"},
                  {"step", 0}, {"had", had}, {"wrote", ""}};
        SearchStep(s, names, "alloff", "search");
        EmitSearch(s);
        return;
    }
    if (!Searching()) throw Fail{"no_search"};
    json s = LoadSearch();
    if (cmd == "search-stop") {
        Restore(s);
        return;
    }
    const std::string answer = args.at(0);
    if (answer != "yes" && answer != "no") throw Fail{"bad_argument"};
    const bool broken = answer == "yes";
    const std::string phase = s["phase"].get<std::string>();
    std::vector<std::string> suspects = Strings(s["suspects"]), original = Strings(s["original"]);
    if (suspects.empty()) throw Fail{"bad_search"};
    if (phase == "alloff") {
        if (broken) return Finish(s, "not_addon", "");
        if (suspects.size() == 1) return Finish(s, "found", suspects[0]);
        Halve(s);
    } else if (phase == "half") {
        std::vector<std::string> off = Strings(s["off"]), rest;
        std::set<std::string> gone(off.begin(), off.end());
        for (const std::string& n : suspects)
            if (broken != (gone.count(n) != 0)) rest.push_back(n);   // still broken: it's among those left on
        if (rest.empty()) throw Fail{"bad_search"};
        s["suspects"] = rest;
        if (rest.size() > 1) Halve(s);
        else {
            std::vector<std::string> others;
            for (const std::string& n : original)
                if (n != rest[0]) others.push_back(n);
            SearchStep(s, others, "confirm");
        }
    } else {
        return Finish(s, broken ? "found" : "together", suspects[0]);
    }
    EmitSearch(s);
}

// ----------------------------------------------------------------

static void Run(const std::string& cmd, const std::vector<std::string>& args) {
    if (cmd == "list") return List();
    if (cmd == "conflicts") return Conflicts();
    // Everything below changes something: one at a time
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\Left4Tools-addons");
    if (!mutex || WaitForSingleObject(mutex, 10000) == WAIT_TIMEOUT) throw Fail{"busy"};
    if (cmd == "set") {
        NeedNoSearch();
        NeedGameClosed();
        std::string name = Unhex(args.at(0));
        for (const Addon& a : FindAddons())
            if (Key(a.name) == Key(name)) return SetAddons({{a.name, args.at(1) == "1"}});
        throw Fail{"no_addon"};
    }
    if (cmd == "all-off") {
        NeedNoSearch();
        NeedGameClosed();
        std::map<std::string, bool> want;
        for (const Addon& a : FindAddons()) want[a.name] = false;
        return SetAddons(want);
    }
    if (cmd.rfind("preset-", 0) == 0) return PresetCommand(cmd, args);
    if (cmd.rfind("search-", 0) == 0) return SearchCommand(cmd, args);
    if (cmd == "backup-restore") {
        NeedNoSearch();
        NeedGameClosed();
        std::vector<std::string> all = Backups();
        std::string data;
        AddonList parsed;
        if (std::find(all.begin(), all.end(), args.at(0)) == all.end()) throw Fail{"no_backup"};
        if (!ReadWhole(g_data + "\\backups\\" + args.at(0), data) || !ParseList(data, parsed)) throw Fail{"bad_backup"};
        WriteList([&](const AddonList&) { return data; }, "restore");
        return;
    }
    throw Fail{"bad_argument"};
}

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc < 3) throw Fail{"bad_argument"};
        std::string bin = Narrow(argv[1]);
        while (!bin.empty() && (bin.back() == '\\' || bin.back() == '/')) bin.pop_back();
        size_t cut = bin.find_last_of("\\/");
        if (cut == std::string::npos) throw Fail{"no_game"};
        g_game = bin.substr(0, cut);
        g_l4d2 = g_game + "\\left4dead2";
        if (!Exists(g_l4d2)) throw Fail{"no_game"};
        wchar_t self[MAX_PATH * 4];
        DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH * 4);
        std::string app = Narrow(std::wstring(self, n));
        for (int i = 0; i < 3; ++i) app.resize(app.find_last_of('\\'));   // <app>\features\addons\this.exe
        g_data = app + "\\addons-data";
        std::vector<std::string> args;
        for (int i = 3; i < argc; ++i) args.push_back(Narrow(argv[i]));
        Run(Narrow(argv[2]), args);
        Emit({{"t", "done"}});
        return 0;
    } catch (const Fail& f) {
        Emit({{"t", "error"}, {"code", f.code}});
    } catch (const std::exception&) {
        Emit({{"t", "error"}, {"code", "failed"}});
    }
    return 1;
}
