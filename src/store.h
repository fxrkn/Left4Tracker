#pragma once
// The package store: fetches the list and the packages in the background (one job at a time), and on the
// UI thread swaps the new folder in and reloads just that package. Drawn by Settings > Features.

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "packages.h"

struct App;
struct FeatureInfo;

// Sets up a package that was just read the way it is at startup: on if it was on and its programs are
// the ones you allowed.
void ActivateFeature(App& a, FeatureInfo& f);

class PackageStore {
public:
    ~PackageStore() { Stop(); }

    void Opened(App& a);        // the list is on screen: fetch it, at most once an hour
    void Refresh(App& a);       // the button
    void Install(App& a, const Package& p);
    void Remove(App& a, const std::string& id);
    void Poll(App& a);          // every loop, outside an ImGui frame: finishes what the thread did
    void Stop();                // cancels a download and waits for the thread

    bool Busy() const { return thread_.joinable(); }

    // For drawing (UI thread)
    std::vector<Package> list;
    std::string listProblem;                      // translated
    bool fetched = false;                         // the list was read at least once
    bool fetching = false;
    std::string working;                          // id being installed or removed
    std::map<std::string, std::string> problems;  // id -> why the last try failed
    float Progress() const;                       // of the download, 0..1

private:
    void Start(std::function<std::function<void(App&)>()> job);
    void Finish(App& a, const Package& p, const std::string& why);

    std::thread thread_;
    std::mutex mu_;
    std::function<void(App&)> result_;   // what is left to do on the UI thread
    std::atomic<bool> done_{false}, cancel_{false};
    std::atomic<size_t> got_{0};
    size_t expected_ = 0;
    double fetchedAt_ = -1e9;
};
