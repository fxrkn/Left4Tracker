#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// Read-only access to a Valve VPK package (v1/v2): either a "pak01_dir.vpk" with numbered
// archives next to it, or a single-file addon .vpk.
class VpkArchive {
public:
    // maxTree / maxEntries: for files that aren't the game's own
    bool Open(const std::string& path, uint32_t maxTree = 256u << 20, size_t maxEntries = SIZE_MAX);
    bool Complete() const { return complete_; }   // the whole directory could be read
    uint64_t Size(const std::string& path) const;   // of a file inside; 0 if it isn't there
    // Every file in it: its path (lower case), CRC32 and size, from the directory alone
    template <typename Fn>
    void ForEach(Fn fn) const {
        for (const auto& [path, e] : entries_) fn(path, e.crc, (uint64_t)e.preload.size() + e.length);
    }
    bool Read(const std::string& path, std::string& out) const;   // path like "missions/campaign1.txt"
    std::vector<std::string> List(const std::string& dirPrefix, const std::string& ext) const;
    const std::string& FilePath() const { return path_; }

private:
    struct Entry {
        uint16_t archive = 0;
        uint32_t offset = 0;
        uint32_t length = 0;
        uint32_t crc = 0;
        std::string preload;
    };
    std::string path_;
    std::string archiveBase_;   // ".../pak01" for numbered archives
    uint64_t dataStart_ = 0;    // where 0x7FFF (inline) data begins in the dir file
    std::unordered_map<std::string, Entry> entries_;
    bool complete_ = false;
};
