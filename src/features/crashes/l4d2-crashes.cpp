// The crashes package's program: reads the game's crash dumps (left4dead2_crash_*.mdmp in the game folder).
// One command per run; answers are JSON lines on stdout.
//
//   l4d2-crashes.exe <game's bin folder> <command> [name]    names are given as hex of their UTF-8
//     peek              how many dumps, and the newest one's time (only lists the folder)
//     list              what each one says it crashed on
//     details <name>    modules, the stack, the game's own note, and a report to paste into a forum
//     delete <name>     to the Recycle Bin
//     open              the game folder, in Explorer
//
// A dump holds a piece of the game's memory, which is private: nothing of it is printed except the few
// fields named in the code below, and nothing goes to the network. Dumps are not trusted either: every
// offset, count and string is checked against the file, and DbgHelp is not used on them.

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"
#include "util.h"

using json = nlohmann::json;

static const uint64_t kMaxDump = 2048ull << 20;
static const uint32_t kMaxStreams = 256, kMaxModules = 2000, kMaxThreads = 8192, kMaxRanges = 200000;
static const size_t kMaxFrames = 16, kMaxStack = 1u << 20, kMaxDumps = 500;

static std::string g_game;   // the "Left 4 Dead 2" folder
static std::string g_app;    // the Left4Tracker folder

static void Emit(const json& j) {
    std::string s = j.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    fwrite(s.data(), 1, s.size(), stdout);
    fflush(stdout);
}
struct Fail {
    std::string code;
};

// ---------------------------------------------------------------- reading a file a piece at a time

class File {
public:
    explicit File(const std::string& path) {
        h_ = CreateFileW(Widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
        LARGE_INTEGER s{};
        if (Open() && GetFileSizeEx(h_, &s)) size_ = (uint64_t)s.QuadPart;
    }
    ~File() {
        if (Open()) CloseHandle(h_);
    }
    File(const File&) = delete;
    bool Open() const { return h_ != INVALID_HANDLE_VALUE; }
    uint64_t Size() const { return size_; }
    bool Read(uint64_t at, void* out, size_t n) const {
        if (at > size_ || n > size_ - at) return false;
        OVERLAPPED o{};
        o.Offset = (DWORD)at;
        o.OffsetHigh = (DWORD)(at >> 32);
        DWORD got = 0;
        return n == 0 || (ReadFile(h_, out, (DWORD)n, &got, &o) && got == n);
    }
    template <typename T>
    T Get(uint64_t at) const {
        T v{};
        if (!Read(at, &v, sizeof(v))) throw Fail{"damaged"};
        return v;
    }

private:
    HANDLE h_;
    uint64_t size_ = 0;
};

// ---------------------------------------------------------------- the dump

struct Module {
    uint64_t base = 0;
    uint32_t size = 0, stamp = 0;
    std::string path, version;
};

struct Dump {
    uint32_t time = 0;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> streams;   // type -> size, offset
    std::vector<Module> modules, unloaded;
    bool exception = false;
    uint32_t code = 0, thread = 0;
    uint64_t address = 0;
    std::vector<uint64_t> params;
    uint32_t contextSize = 0, contextAt = 0;
    uint64_t virtualUsed = 0, largestFree = 0;   // 0: the dump doesn't say
    bool hasFree = false;
};

static std::string String(const File& f, uint32_t at) {
    uint32_t bytes = f.Get<uint32_t>(at);
    if (bytes > 2080 || bytes % 2) throw Fail{"damaged"};
    std::wstring w(bytes / 2, 0);
    if (!f.Read((uint64_t)at + 4, w.data(), bytes)) throw Fail{"damaged"};
    w.resize(wcsnlen(w.c_str(), w.size()));
    for (wchar_t& c : w)
        if (c < 32 || c == 127) c = L'?';
    return Narrow(w);
}

// A count of records of `each` bytes after `head` bytes of a stream, checked against the stream's size
static uint32_t Records(const std::pair<uint32_t, uint32_t>& stream, uint64_t count, uint32_t head, uint32_t each, uint32_t cap) {
    if (count > cap || head + count * each > stream.first) throw Fail{"damaged"};
    return (uint32_t)count;
}

static Dump ReadDump(const File& f) {
    if (!f.Open()) throw Fail{"cant_read"};
    if (f.Size() < 32 || f.Size() > kMaxDump || f.Get<uint32_t>(0) != 0x504D444D) throw Fail{"not_a_dump"};
    Dump d;
    uint32_t n = f.Get<uint32_t>(8), dir = f.Get<uint32_t>(12);
    d.time = f.Get<uint32_t>(20);
    if (n > kMaxStreams) throw Fail{"damaged"};
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t at = (uint64_t)dir + 12 * i;
        uint32_t type = f.Get<uint32_t>(at), size = f.Get<uint32_t>(at + 4), rva = f.Get<uint32_t>(at + 8);
        if (!type) continue;
        if ((uint64_t)rva + size > f.Size()) throw Fail{"damaged"};
        d.streams.emplace(type, std::make_pair(size, rva));
    }
    auto stream = [&](uint32_t type) -> const std::pair<uint32_t, uint32_t>* {
        auto it = d.streams.find(type);
        return it == d.streams.end() ? nullptr : &it->second;
    };

    if (auto s = stream(7))   // system info
        if (s->first >= 2 && f.Get<uint16_t>(s->second) != 0) throw Fail{"not_32bit"};

    auto s = stream(4);
    if (!s) throw Fail{"damaged"};
    uint32_t count = Records(*s, f.Get<uint32_t>(s->second), 4, 108, kMaxModules);
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t at = (uint64_t)s->second + 4 + 108ull * i;
        Module m;
        m.base = f.Get<uint64_t>(at);
        m.size = f.Get<uint32_t>(at + 8);
        m.stamp = f.Get<uint32_t>(at + 16);
        m.path = String(f, f.Get<uint32_t>(at + 20));
        if (f.Get<uint32_t>(at + 24) == 0xFEEF04BD) {
            uint32_t hi = f.Get<uint32_t>(at + 32), lo = f.Get<uint32_t>(at + 36);
            if (hi || lo) {
                char v[48];
                snprintf(v, sizeof(v), "%u.%u.%u.%u", hi >> 16, hi & 0xffff, lo >> 16, lo & 0xffff);
                m.version = v;
            }
        }
        d.modules.push_back(std::move(m));
    }

    if ((s = stream(14))) {   // modules that had been unloaded
        uint32_t head = f.Get<uint32_t>(s->second), each = f.Get<uint32_t>(s->second + 4ull);
        if (head < 12 || head > s->first || each < 24 || each > 256) throw Fail{"damaged"};
        uint32_t total = Records(*s, f.Get<uint32_t>(s->second + 8ull), head, each, kMaxModules);
        for (uint32_t i = 0; i < total; ++i) {
            uint64_t at = (uint64_t)s->second + head + (uint64_t)each * i;
            Module m;
            m.base = f.Get<uint64_t>(at);
            m.size = f.Get<uint32_t>(at + 8);
            m.stamp = f.Get<uint32_t>(at + 16);
            m.path = String(f, f.Get<uint32_t>(at + 20));
            d.unloaded.push_back(std::move(m));
        }
    }

    if ((s = stream(6))) {
        if (s->first < 168) throw Fail{"damaged"};
        uint64_t at = s->second;
        d.exception = true;
        d.thread = f.Get<uint32_t>(at);
        d.code = f.Get<uint32_t>(at + 8);
        d.address = f.Get<uint64_t>(at + 24);
        uint32_t params = std::min(f.Get<uint32_t>(at + 32), 15u);
        for (uint32_t i = 0; i < params; ++i) d.params.push_back(f.Get<uint64_t>(at + 40 + 8 * i));
        d.contextSize = f.Get<uint32_t>(at + 160);
        d.contextAt = f.Get<uint32_t>(at + 164);
    }

    // The process's memory counters: how much of its address space was taken
    if ((s = stream(22)) && s->first >= 88 && (f.Get<uint16_t>(s->second + 2ull) & 2))
        d.virtualUsed = f.Get<uint64_t>(s->second + 80ull);

    // The largest free piece of address space, when the dump has the memory map
    if ((s = stream(16))) {
        uint32_t head = f.Get<uint32_t>(s->second), each = f.Get<uint32_t>(s->second + 4ull);
        if (head < 16 || head > s->first || each < 48 || each > 256) throw Fail{"damaged"};
        uint32_t total = Records(*s, f.Get<uint64_t>(s->second + 8ull), head, each, kMaxRanges);
        for (uint32_t i = 0; i < total; ++i) {
            uint64_t at = (uint64_t)s->second + head + (uint64_t)each * i;
            if (f.Get<uint32_t>(at + 32) != 0x10000) continue;   // MEM_FREE
            uint64_t base = f.Get<uint64_t>(at), size = f.Get<uint64_t>(at + 24);
            if (base < 0xFFFF0000ull) d.largestFree = std::max(d.largestFree, std::min(size, 0x100000000ull - base));
            d.hasFree = true;
        }
    }
    return d;
}

static std::string Lower(const std::string& s) {
    std::wstring w = Widen(s);
    if (!w.empty()) CharLowerBuffW(&w[0], (DWORD)w.size());
    std::replace(w.begin(), w.end(), L'/', L'\\');
    return Narrow(w);
}
static std::string Leaf(const std::string& path) {
    size_t cut = path.find_last_of("\\/");
    return cut == std::string::npos ? path : path.substr(cut + 1);
}
static std::string Folder(const std::string& path) {
    size_t cut = path.find_last_of("\\/");
    return cut == std::string::npos ? "" : path.substr(0, cut);
}
static std::string Hex(uint64_t v) {
    char buf[20];
    snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)v);
    return buf;
}

static const Module* At(const std::vector<Module>& modules, uint64_t address) {
    for (const Module& m : modules)
        if (address >= m.base && address - m.base < m.size) return &m;
    return nullptr;
}

// ---------------------------------------------------------------- whose module it is

// The folder the dumped game ran from, as the dump says it
static std::string GameFolderIn(const Dump& d) {
    for (const Module& m : d.modules)
        if (Lower(Leaf(m.path)) == "left4dead2.exe") return Lower(Folder(m.path));
    return "";
}

static const char* Owner(const Dump& d, const Module& m) {
    std::string p = Lower(m.path), game = GameFolderIn(d);
    if (!game.empty() && p.rfind(game + "\\", 0) == 0 && p.find("..") == std::string::npos) return "game";
    if (p.size() > 11 && p.compare(1, 10, ":\\windows\\") == 0) return "windows";
    if (p.find(":\\programdata\\microsoft\\windows defender\\") == 1) return "windows";
    for (const Module& s : d.modules)
        if (Lower(Leaf(s.path)) == "steamclient.dll" && p.rfind(Lower(Folder(s.path)) + "\\", 0) == 0) return "steam";
    return "other";
}

static bool GraphicsDriver(const std::string& file) {
    std::string f = Lower(file);
    for (const char* prefix : {"nvd3d", "nvwgf", "nvoglv", "atiumd", "amdxx", "atidxx", "igdumd", "igd9", "igc32"})
        if (f.rfind(prefix, 0) == 0) return true;
    return false;
}

// ---------------------------------------------------------------- the game's files as they are installed

// The file a module was loaded from, as far as it may be opened here. A game module is looked for under the
// game folder given to us; anything else only on a local drive: a dump's paths are only text, and could
// point anywhere, a network share too.
static std::string OnDisk(const Dump& d, const Module& m) {
    std::string game = GameFolderIn(d), p = Lower(m.path);
    if (p.find("..") != std::string::npos || p.size() < 4 || p.find(':', 2) != std::string::npos) return "";
    if (!game.empty() && p.rfind(game + "\\", 0) == 0) return g_game + "\\" + p.substr(game.size() + 1);
    if (p[1] != ':' || p[2] != '\\' || GetDriveTypeW(Widen(p.substr(0, 3)).c_str()) != DRIVE_FIXED) return "";
    return p;
}
struct Image {
    uint32_t stamp = 0, size = 0;
    bool largeAddress = false;
    struct Section {
        uint32_t rva, size, at;
        bool code;
    };
    std::vector<Section> sections;
};

static bool ReadImage(const File& f, Image& out) {
    try {
        if (!f.Open() || f.Get<uint16_t>(0) != 0x5A4D) return false;
        uint32_t pe = f.Get<uint32_t>(0x3C);
        if (f.Get<uint32_t>(pe) != 0x4550) return false;
        uint16_t sections = f.Get<uint16_t>(pe + 6ull), optional = f.Get<uint16_t>(pe + 20ull);
        out.stamp = f.Get<uint32_t>(pe + 8ull);
        out.largeAddress = (f.Get<uint16_t>(pe + 22ull) & 0x20) != 0;
        out.size = f.Get<uint32_t>(pe + 24ull + 56);
        if (sections > 96) return false;
        for (uint32_t i = 0; i < sections; ++i) {
            uint64_t at = (uint64_t)pe + 24 + optional + 40ull * i;
            out.sections.push_back({f.Get<uint32_t>(at + 12), f.Get<uint32_t>(at + 16), f.Get<uint32_t>(at + 20),
                                    (f.Get<uint32_t>(at + 36) & 0x20000000) != 0});
        }
        return true;
    } catch (const Fail&) {
        return false;
    }
}

// Whether the instruction before this return address is a call: 1 yes, 0 no, -1 can't tell
static int CalledFrom(const Dump& d, const Module& m, uint32_t rva) {
    std::string path = OnDisk(d, m);
    if (path.empty()) return -1;
    File f(path);
    Image image;
    if (!ReadImage(f, image) || image.stamp != m.stamp || image.size != m.size) return -1;
    for (const auto& s : image.sections) {
        if (rva < s.rva || rva - s.rva >= s.size) continue;
        if (!s.code || rva - s.rva < 7) return 0;
        unsigned char b[7];   // the bytes right before it: b[7 - n] is n back
        if (!f.Read((uint64_t)s.at + (rva - s.rva) - 7, b, 7)) return -1;
        auto call = [&](int n) { return b[7 - n]; };
        bool yes = call(5) == 0xE8 ||                                                    // call rel32
                   (call(6) == 0xFF && (call(5) == 0x15 || (call(5) & 0xF8) == 0x90)) ||   // call [x] / [reg+disp32]
                   (call(2) == 0xFF && ((call(1) & 0xF8) == 0xD0 || ((call(1) & 0xF8) == 0x10 && call(1) != 0x14 && call(1) != 0x15))) ||
                   (call(3) == 0xFF && (((call(2) & 0xF8) == 0x50 && call(2) != 0x54) || call(2) == 0x14)) ||
                   (call(4) == 0xFF && call(3) == 0x54) || (call(7) == 0xFF && call(6) == 0x94);
        return yes;
    }
    return 0;
}

// Addresses on the crashed thread's stack that look like places a function would return to. Without symbols
// this is not a call chain (old values are left on a stack too), which is why they are only "seen on the
// stack". A value counts when the module's own file, the same build, has a call just before it; for game
// files that changed since the crash, where that can't be checked, it counts and is marked.
static json StackSeen(const File& f, const Dump& d) {
    json frames = json::array();
    auto it = d.streams.find(3);
    if (it == d.streams.end() || d.contextSize < 204 || (uint64_t)d.contextAt + d.contextSize > f.Size()) return frames;
    uint32_t esp = f.Get<uint32_t>(d.contextAt + 196ull);
    uint32_t count = Records(it->second, f.Get<uint32_t>(it->second.second), 4, 48, kMaxThreads);
    uint64_t start = 0, size = 0, rva = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t at = (uint64_t)it->second.second + 4 + 48ull * i;
        if (f.Get<uint32_t>(at) != d.thread) continue;
        start = f.Get<uint64_t>(at + 24);
        size = f.Get<uint32_t>(at + 32);
        rva = f.Get<uint32_t>(at + 36);
    }
    if (esp < start || esp - start >= size) return frames;
    size_t n = (size_t)std::min<uint64_t>(size - (esp - start), kMaxStack) / 4;
    std::vector<uint32_t> words(n);
    if (!f.Read(rva + (esp - start), words.data(), n * 4)) return frames;
    std::set<uint32_t> seen;
    int looked = 0;
    for (uint32_t v : words) {
        if (frames.size() >= kMaxFrames || looked > 400) break;
        const Module* m = At(d.modules, v);
        if (!m || v - m->base < 0x1000 || !seen.insert(v).second) continue;
        ++looked;
        int called = CalledFrom(d, *m, (uint32_t)(v - m->base));
        if (called == 0 || (called < 0 && std::string(Owner(d, *m)) != "game")) continue;
        frames.push_back({{"module", Leaf(m->path)}, {"offset", Hex(v - m->base)}, {"checked", called == 1}, {"owner", Owner(d, *m)}});
    }
    return frames;
}

// The note the game writes about itself for Steam's crash reports, found in the dumped memory. Only these
// of its lines are taken, and only if they look as they should: it also has the command line, the server's
// address and paths, which stay in the file.
static json GameNote(const File& f) {
    static const char kStart[] = "Crash\nUptime( ";
    const size_t kChunk = 1u << 20, kKeep = 4096;
    std::string buf, note;
    for (uint64_t at = 0; at < f.Size() && note.empty();) {
        size_t n = (size_t)std::min<uint64_t>(kChunk, f.Size() - at), old = buf.size();
        buf.resize(old + n);
        if (!f.Read(at, &buf[old], n)) break;
        at += n;
        size_t found = buf.find(kStart);
        if (found != std::string::npos && (at == f.Size() || buf.size() - found >= kKeep))
            note = buf.substr(found, kKeep);
        else if (found != std::string::npos)
            buf.erase(0, found);   // the rest of it is in the next piece
        else if (buf.size() > 64)
            buf.erase(0, buf.size() - 64);
    }
    json out = json::object();
    note.resize(strnlen(note.c_str(), note.size()));
    auto line = [&](const char* key, const char* allowed, size_t max) -> std::string {
        size_t a = note.find(std::string("\n") + key);
        if (a == std::string::npos) return "";
        a += 1 + strlen(key);
        size_t b = note.find('\n', a);
        if (b == std::string::npos || b - a > max) return "";
        std::string v = Trim(note.substr(a, b - a));
        return v.find_first_not_of(allowed) == std::string::npos ? v : "";
    };
    if (note.empty()) return out;
    const char* digits = "0123456789.";
    const char* word = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    const char* text = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.() ";
    std::string uptime = line("Uptime( ", "0123456789. )", 32);
    if (!uptime.empty()) out["uptime"] = (long long)std::min(atof(uptime.c_str()), 1e9);
    out["map"] = line("Map:", word, 64);
    out["build"] = line("Build:", digits, 12);
    std::string net = line("Net:", "0123456789.:NotConected ", 32);
    if (!net.empty()) out["on_server"] = net != "Not Connected";
    out["gpu"] = line("driver: Driver Name:", text, 80);
    out["driver"] = line("Driver Version:", digits, 32);
    return out;
}

// ---------------------------------------------------------------- what is said about one dump

static std::string When(uint64_t unix) {
    ULARGE_INTEGER u;
    u.QuadPart = (unix + 11644473600ull) * 10000000ull;
    FILETIME ft{u.LowPart, u.HighPart};
    SYSTEMTIME utc, local;
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) return "";
    char buf[32];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d", local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute);
    return buf;
}

static const char* Kind(const Dump& d) {
    if (!d.exception) return "none";
    switch (d.code) {
        case 0xC0000005: {
            if (d.params.size() < 2) return "access";
            bool null = d.params[1] < 0x10000;
            if (d.params[0] == 8) return null ? "call_null" : "execute";
            if (d.params[0] == 1) return null ? "write_null" : "write";
            return null ? "read_null" : "read";
        }
        case 0xC00000FD: return "stack_overflow";
        case 0xC000001D: return "illegal";
        case 0xC0000096: return "privileged";
        case 0xC0000094: case 0xC000008E: return "divide";
        case 0x80000003: return "breakpoint";
        case 0xE06D7363: return "cpp";
        case 0xC0000374: return "heap";
        case 0xC0000409: return "fastfail";
        case 0xC0000017: case 0xC000012D: return "no_memory";
        case 0xC0000006: return "page";
    }
    return "other";
}

// Where it crashed, and how to tell that another dump crashed at the same place
static json Summary(const Dump& d) {
    json j = {{"code", Hex(d.code)}, {"kind", Kind(d)}};
    if (d.exception) {
        const Module* m = At(d.modules, d.address);
        const Module* gone = m ? nullptr : At(d.unloaded, d.address);
        const Module* at = m ? m : gone;
        if (at) {
            j["module"] = Leaf(at->path);
            j["offset"] = Hex(d.address - at->base);
            j["module_id"] = Hex(at->stamp) + "-" + Hex(at->size);
            j["module_date"] = When(at->stamp).substr(0, 10);
            j["owner"] = Owner(d, *at);
            if (gone) j["unloaded"] = true;
        } else {
            j["offset"] = Hex(d.address);
        }
    }
    for (const Module& m : d.modules)
        if (Lower(Leaf(m.path)) == "engine.dll") {
            j["engine_date"] = When(m.stamp).substr(0, 10);
            std::string path = OnDisk(d, m);
            Image image;
            if (!path.empty() && ReadImage(File(path), image)) j["current"] = image.stamp == m.stamp;
        }
    if (d.virtualUsed) {
        // A 32-bit program has 2 GB of addresses, or 4 if its exe says it can take them, as this game's does
        Image exe;
        bool large = d.virtualUsed > 0x80000000ull || (ReadImage(File(g_game + "\\left4dead2.exe"), exe) && exe.largeAddress);
        uint64_t limit = large ? 0x100000000ull : 0x80000000ull;
        j["used_mb"] = d.virtualUsed >> 20;
        j["limit_mb"] = limit >> 20;
        j["out_of_memory"] = d.virtualUsed + (limit >> 3) >= limit || (d.hasFree && d.largestFree < (32u << 20)) ||
                             std::string(Kind(d)) == "no_memory";
    }
    return j;
}

// ---------------------------------------------------------------- the dumps there are

struct Found {
    std::string name, path;
    uint64_t size = 0, modified = 0;
};

// left4dead2_crash_*.mdmp: the game pads its numbers with spaces, so nothing in between is checked
static bool DumpName(const std::string& name) {
    std::string n = Lower(name);
    return n.size() > 22 && n.size() <= 200 && n.rfind("left4dead2_crash_", 0) == 0 &&
           n.compare(n.size() - 5, 5, ".mdmp") == 0 && n.find_first_of("\\/:*?\"<>|") == std::string::npos;
}

static std::vector<Found> FindDumps() {
    std::vector<Found> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Widen(g_game + "\\left4dead2_crash_*.mdmp").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        std::string name = Narrow(fd.cFileName);
        if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || !DumpName(name)) continue;
        ULARGE_INTEGER t;
        t.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        t.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        Found f;
        f.name = name;
        f.path = g_game + "\\" + name;
        f.size = (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        f.modified = t.QuadPart / 10000000 > 11644473600ull ? t.QuadPart / 10000000 - 11644473600ull : 0;
        out.push_back(f);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    // newest first
    std::sort(out.begin(), out.end(), [](const Found& a, const Found& b) {
        return a.modified != b.modified ? a.modified > b.modified : a.name > b.name;
    });
    if (out.size() > kMaxDumps) out.resize(kMaxDumps);
    return out;
}

static json Describe(const Found& found) {
    json j;
    uint64_t time = found.modified;
    try {
        File f(found.path);
        Dump d = ReadDump(f);
        j = Summary(d);
        if (d.time) time = d.time;
    } catch (const Fail& e) {
        j = {{"error", e.code}};
    }
    j["name"] = found.name;
    j["size"] = found.size;
    j["time"] = time;
    j["date"] = When(time);
    return j;
}

static std::string SameKey(const json& j) {
    if (!j.contains("module_id")) return "";
    return Lower(j.value("module", "")) + "+" + j.value("offset", "") + "@" + j.value("module_id", "");
}

static void List() {
    std::vector<Found> dumps = FindDumps();
    std::string addons = g_app + "\\features\\addons\\feature.ini";
    Emit({{"t", "count"}, {"n", dumps.size()}, {"addons_package", GetFileAttributesW(Widen(addons).c_str()) != INVALID_FILE_ATTRIBUTES}});
    for (const Found& f : dumps) {
        json j = Describe(f);
        j["t"] = "dump";
        j["same_key"] = SameKey(j);
        Emit(j);
    }
}

// ---------------------------------------------------------------- one dump in full

static std::string PlainKind(const std::string& kind) {
    static const std::map<std::string, std::string> words = {
        {"read", "read from an address that isn't there"}, {"write", "wrote to an address that isn't there"},
        {"execute", "ran into an address that isn't code"}, {"read_null", "read through an empty pointer"},
        {"write_null", "wrote through an empty pointer"}, {"call_null", "called through an empty pointer"},
        {"access", "access violation"}, {"stack_overflow", "stack overflow"}, {"illegal", "illegal instruction"},
        {"privileged", "privileged instruction"}, {"divide", "division error"}, {"breakpoint", "the game stopped itself"},
        {"cpp", "unhandled C++ exception"}, {"heap", "damaged heap"}, {"fastfail", "failed a security check"},
        {"no_memory", "out of memory"}, {"page", "a file or the page file couldn't be read"},
        {"none", "no exception recorded"}, {"other", "other exception"}};
    auto it = words.find(kind);
    return it == words.end() ? kind : it->second;
}

// Short, and safe to paste anywhere: no paths, names of people or addresses, only file names of modules
static std::string Report(const json& s, const json& note, int same, int total, const json& others) {
    std::string r = "Left 4 Dead 2 crash (read with Left4Tracker)\n";
    r += "Date: " + s.value("date", "") + "\n";
    std::string build = note.value("build", "");
    r += "Game build: " + (build.empty() ? "unknown" : build);
    if (s.contains("engine_date")) r += ", engine.dll of " + s.value("engine_date", "");
    r += "\n";
    if (s.value("kind", "") != "none") {
        r += "Crashed at: " + (s.contains("module") ? s.value("module", "") + "+" + s.value("offset", "")
                                                    : "address " + s.value("offset", "") + " (in no module)");
        if (s.contains("module_date")) r += " (module of " + s.value("module_date", "") + ")";
        r += "\n";
        r += "Exception: " + s.value("code", "") + ", " + PlainKind(s.value("kind", "")) + "\n";
    } else {
        r += "Exception: none recorded\n";
    }
    if (s.contains("used_mb"))
        r += "Address space in use: " + std::to_string(s.value("used_mb", 0)) + " of " + std::to_string(s.value("limit_mb", 0)) + " MB\n";
    r += "Same crash place: " + std::to_string(same) + " of " + std::to_string(total) + " dump(s)\n";
    if (!others.empty()) {
        r += "Modules from outside the game and Windows: ";
        for (size_t i = 0; i < others.size() && i < 40; ++i) r += (i ? ", " : "") + others[i].value("file", "");
        if (others.size() > 40) r += ", ...";
        r += "\n";
    }
    return r;
}

static Found Find(const std::string& name) {
    for (const Found& f : FindDumps())
        if (f.name == name) return f;
    throw Fail{"no_dump"};
}

static void Details(const std::string& name) {
    Found found = Find(name);
    File f(found.path);
    Dump d = ReadDump(f);
    json s = Summary(d);
    s["date"] = When(d.time ? d.time : found.modified);
    int same = 0, older = 0, total = 0;
    std::string key = SameKey(s), place = Lower(s.value("module", "")) + "+" + s.value("offset", "");
    for (const Found& other : FindDumps()) {
        ++total;
        json o = Describe(other);
        if (!key.empty() && SameKey(o) == key) ++same;
        else if (!key.empty() && Lower(o.value("module", "")) + "+" + o.value("offset", "") == place) ++older;
    }
    same = std::max(same, 1);

    json others = json::array();
    for (const Module& m : d.modules) {
        std::string owner = Owner(d, m);
        if (owner == "game" || owner == "windows") continue;
        others.push_back({{"file", Leaf(m.path)}, {"folder", Folder(m.path)}, {"version", m.version}, {"steam", owner == "steam"}});
    }
    json note = GameNote(f);

    // Where the crash was, and what was on the stack
    std::string module = s.value("module", "");
    json j = s;
    j["t"] = "details";
    j["name"] = name;
    j["same"] = same;
    j["total"] = total;
    j["same_place_other_build"] = older;
    for (const Module& m : d.modules)
        if (!module.empty() && At(d.modules, d.address) == &m) j["module_version"] = m.version;
    j["driver_crash"] = GraphicsDriver(module);
    j["frames"] = StackSeen(f, d);
    j["others"] = others;
    j["note"] = note;
    j["report"] = Report(s, note, same, total, others);
#ifdef CRASHES_TEST
    json all = json::array();
    for (const Module& m : d.modules)
        all.push_back({{"base", m.base}, {"size", m.size}, {"stamp", m.stamp}, {"file", Leaf(m.path)}, {"version", m.version}});
    j["modules"] = all;
#endif
    Emit(j);
}

// ---------------------------------------------------------------- delete, open

static void Delete(const std::string& name) {
    Found found = Find(name);   // a dump directly in the game folder, or nothing
#ifdef CRASHES_TEST
    // Test builds never touch the real Recycle Bin
    wchar_t bin[MAX_PATH];
    if (!GetEnvironmentVariableW(L"CRASHES_TEST_BIN", bin, MAX_PATH)) throw Fail{"cant_recycle"};
    if (!MoveFileW(Widen(found.path).c_str(), (std::wstring(bin) + L"\\" + Widen(found.name)).c_str())) throw Fail{"cant_recycle"};
#else
    // Only where there is a Recycle Bin to take it: never deleted for good
    wchar_t root[MAX_PATH];
    std::wstring from = Widen(found.path);
    if (!GetVolumePathNameW(from.c_str(), root, MAX_PATH) || GetDriveTypeW(root) != DRIVE_FIXED) throw Fail{"cant_recycle"};
    from.push_back(L'\0');   // the list ends with two
    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI | FOF_WANTNUKEWARNING;
    if (SHFileOperationW(&op) != 0 || op.fAnyOperationsAborted) throw Fail{"cant_recycle"};
#endif
}

// ----------------------------------------------------------------

static std::string Unhex(const std::string& hex) {
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    if (hex.empty() || hex.size() % 2 || hex.size() > 1000) throw Fail{"bad_argument"};
    std::string out;
    for (size_t i = 0; i < hex.size(); i += 2) {
        int a = digit(hex[i]), b = digit(hex[i + 1]);
        if (a < 0 || b < 0 || (!a && !b)) throw Fail{"bad_argument"};
        out += (char)(a * 16 + b);
    }
    return out;
}

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc < 3) throw Fail{"bad_argument"};
        std::string bin = Narrow(argv[1]);
        while (!bin.empty() && (bin.back() == '\\' || bin.back() == '/')) bin.pop_back();
        g_game = Folder(bin);
        if (g_game.empty() || GetFileAttributesW(Widen(g_game).c_str()) == INVALID_FILE_ATTRIBUTES) throw Fail{"no_game"};
        wchar_t self[MAX_PATH * 4];
        DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH * 4);
        g_app = Folder(Folder(Folder(Narrow(std::wstring(self, n)))));   // <app>\features\crashes\this.exe
        std::string cmd = Narrow(argv[2]);
        if (cmd == "peek") {
            std::vector<Found> dumps = FindDumps();
            Emit({{"t", "peek"}, {"count", dumps.size()}, {"newest", dumps.empty() ? 0 : dumps[0].modified}});
        } else if (cmd == "list") {
            List();
        } else if (cmd == "details" && argc > 3) {
            Details(Unhex(Narrow(argv[3])));
        } else if (cmd == "delete" && argc > 3) {
            Delete(Unhex(Narrow(argv[3])));
        } else if (cmd == "open") {
            ShellExecuteW(nullptr, L"explore", Widen(g_game).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else {
            throw Fail{"bad_argument"};
        }
        Emit({{"t", "done"}});
        return 0;
    } catch (const Fail& f) {
        Emit({{"t", "error"}, {"code", f.code}});
    } catch (const std::exception&) {
        Emit({{"t", "error"}, {"code", "failed"}});
    }
    return 1;
}
