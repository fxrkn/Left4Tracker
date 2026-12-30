#pragma once
#include <d3d11.h>

#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Plays a Bink video in a loop for the window background. A thread of its own reads the file (and
// closes it right away: the game needs its files), decodes at the video's frame rate and makes RGBA;
// only the UI thread touches Direct3D.
class BikVideo {
public:
    ~BikVideo() { Stop(); }

    void Play(const std::string& path);   // empty: off. The same path again changes nothing
    void SetPaused(bool paused);          // paused: nothing is decoded
    void Stop();                          // ends the thread and frees the texture

    // The newest frame as a texture, or null while there is none
    ID3D11ShaderResourceView* Frame(ID3D11Device* device, ID3D11DeviceContext* context);
    int Width() const { return texW_; }
    int Height() const { return texH_; }
    std::string Error();                  // why the file doesn't play (English, marked for translation), or empty

private:
    void Run(std::string path);
    void EndThread();

    std::string path_;
    std::thread thread_;
    std::mutex mu_;                       // guards everything up to the texture
    std::condition_variable wake_;
    bool quit_ = false, paused_ = false;
    std::vector<uint8_t> ready_;          // newest converted frame, not yet uploaded when fresh_
    int readyW_ = 0, readyH_ = 0;
    bool fresh_ = false;
    std::string error_;

    std::vector<uint8_t> upload_;         // UI thread's own copy of the frame
    ID3D11Texture2D* texture_ = nullptr;
    ID3D11ShaderResourceView* view_ = nullptr;
    int texW_ = 0, texH_ = 0;
};
