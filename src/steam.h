#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Db;

// HTTPS GET with WinHTTP; status is the HTTP status code.
// followRedirects false: a 3xx comes back as its status (and its address in location). A body over maxBytes
// fails. progress is told how much has come; returning false stops the download.
bool HttpGet(const std::string& url, std::string& body, unsigned long& status, bool followRedirects = true,
             size_t maxBytes = 64u << 20, std::string* location = nullptr,
             const std::function<bool(size_t)>& progress = {});
// A picture file (jpg, png...) as RGBA pixels, up to 1024 x 1024
bool DecodeImageBytes(const std::string& bytes, std::vector<uint8_t>& rgba, int& w, int& h);
struct ID3D11Device;
struct ID3D11ShaderResourceView;

// Fetches public Steam profile data (summary, bans, L4D2 hours) in the background.
class SteamFetcher {
public:
    ~SteamFetcher() { Stop(); }
    // selfId: your SteamID64, for the friends list (0: skip it).
    void Start(Db* db, const std::string& apiKey, uint64_t selfId);
    void Stop();
    void SetKey(const std::string& apiKey);
    void Enqueue(uint64_t sid);
    std::string LastError();
    size_t Pending();
    void RefreshFriendsSoon();
    void SetBanCheckDays(int days);   // ban watch: how often everyone is asked again (0: never)
    void CheckBansNow();              // everyone once, also when it is off
    std::string FriendsStatus();

private:
    void Run();
    void FetchFriends(const std::string& key);
    void CheckBans(const std::string& key);
    Db* db_ = nullptr;
    uint64_t selfId_ = 0;
    int64_t nextFriends_ = 0;
    int banDays_ = 1;
    int64_t bansNow_ = 0;          // CheckBansNow was asked for at this time (0: no, or done)
    int64_t nextBans_ = 0;         // ban watch: when to ask for the next players
    std::string friendsStatus_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<uint64_t> queue_;
    std::unordered_set<uint64_t> queued_;
    std::string key_;
    std::string error_;
};

// Downloads avatars (kept in the database) and turns them into D3D11 textures.
class AvatarCache {
public:
    ~AvatarCache();
    void Start(Db* db);
    void Stop();
    // Returns the texture, or nullptr while it is still loading.
    ID3D11ShaderResourceView* Get(uint64_t sid, const std::string& url);
    // Call once per frame on the render thread.
    void Upload(ID3D11Device* device);

private:
    struct Entry {
        std::string url;
        ID3D11ShaderResourceView* srv = nullptr;
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        bool ready = false;
        bool failed = false;
    };
    void Run();
    Db* db_ = nullptr;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::pair<uint64_t, std::string>> queue_;
    std::unordered_map<uint64_t, Entry> entries_;
};
