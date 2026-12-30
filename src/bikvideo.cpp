#include "bikvideo.h"
#include "../third_party/bink/bink.h"
#include "i18n.h"
#include "util.h"

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstring>

// The decoder's reasons, listed again so they get into the translation template
static const char* const kDecoderReasons[] = {
    N_("the file is bigger than 64 MB"), N_("not a Bink 1 video"), N_("this Bink version isn't supported"),
    N_("the file is cut short"), N_("bad frame count"), N_("bad picture size (the most is 1920x1080)"),
    N_("bad frame rate"), N_("videos with transparency aren't supported"), N_("bad audio track count"),
    N_("bad frame index")};

// Reads the whole file and closes it. Anything but a normal file of a sensible size is refused.
static const char* ReadVideoFile(const std::string& path, std::vector<uint8_t>& data) {
    HANDLE f = CreateFileW(Widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return N_("can't open the file");
    const char* why = nullptr;
    LARGE_INTEGER size{};
    DWORD got = 0;
    if (GetFileType(f) != FILE_TYPE_DISK || !GetFileSizeEx(f, &size)) why = N_("can't open the file");
    else if ((uint64_t)size.QuadPart > BinkVideo::kMaxFileSize) why = kDecoderReasons[0];
    else {
        data.resize((size_t)size.QuadPart);
        if (!ReadFile(f, data.data(), (DWORD)data.size(), &got, nullptr) || got != data.size())
            why = N_("can't read the file");
    }
    CloseHandle(f);
    return why;
}

static uint8_t Clamp(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// yuv420p -> RGBA with the BT.601 matrix, as ffmpeg takes these files
static void ToRgba(const BinkVideo& v, std::vector<uint8_t>& out) {
    const int w = v.Width(), h = v.Height();
    const bool full = v.FullRange();
    const int yMul = full ? 256 : 298, yOff = full ? 0 : 16;
    const int rv = full ? 359 : 409, gu = full ? 88 : 100, gv = full ? 183 : 208, bu = full ? 454 : 516;
    out.resize((size_t)w * h * 4);
    for (int row = 0; row < h; ++row) {
        const uint8_t* y = v.Plane(0) + (size_t)row * v.Stride(0);
        const uint8_t* u = v.Plane(1) + (size_t)(row / 2) * v.Stride(1);
        const uint8_t* w2 = v.Plane(2) + (size_t)(row / 2) * v.Stride(2);
        uint8_t* p = out.data() + (size_t)row * w * 4;
        for (int x = 0; x < w; ++x, p += 4) {
            int c = (y[x] - yOff) * yMul + 128, d = u[x / 2] - 128, e = w2[x / 2] - 128;
            p[0] = Clamp((c + rv * e) >> 8);
            p[1] = Clamp((c - gu * d - gv * e) >> 8);
            p[2] = Clamp((c + bu * d) >> 8);
            p[3] = 255;
        }
    }
}

void BikVideo::Run(std::string path) {
    std::vector<uint8_t> file, rgba;
    BinkVideo video;
    const char* why = ReadVideoFile(path, file);
    if (!why) why = video.Open(std::move(file));
    std::unique_lock<std::mutex> lk(mu_);
    if (why) {
        error_ = why;
        return;
    }
    using Clock = std::chrono::steady_clock;
    const auto step = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / video.Fps()));
    auto due = Clock::now();
    while (!quit_) {
        if (paused_) {
            wake_.wait(lk, [this] { return quit_ || !paused_; });
            due = Clock::now();
            continue;
        }
        lk.unlock();
        bool ok = video.DecodeNext();
        if (ok) ToRgba(video, rgba);
        lk.lock();
        if (!ok) {
            error_ = N_("the video is damaged");
            ready_.clear();
            readyW_ = readyH_ = 0;
            fresh_ = true;
            return;
        }
        ready_.swap(rgba);
        readyW_ = video.Width();
        readyH_ = video.Height();
        fresh_ = true;
        due = std::max(due + step, Clock::now());   // a slow machine plays slower, it doesn't race to catch up
        wake_.wait_until(lk, due, [this] { return quit_ || paused_; });
    }
}

void BikVideo::EndThread() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        quit_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
    quit_ = false;
    ready_.clear();
    ready_.shrink_to_fit();
    upload_.clear();
    upload_.shrink_to_fit();
    readyW_ = readyH_ = 0;
    fresh_ = false;
    error_.clear();
}

void BikVideo::Stop() {
    EndThread();
    path_.clear();
    if (view_) { view_->Release(); view_ = nullptr; }
    if (texture_) { texture_->Release(); texture_ = nullptr; }
    texW_ = texH_ = 0;
}

void BikVideo::Play(const std::string& path) {
    if (path == path_) return;
    // Between two videos the texture stays, so the old picture shows until the new one is ready
    if (path.empty()) {
        Stop();
        return;
    }
    EndThread();
    path_ = path;
    thread_ = std::thread(&BikVideo::Run, this, path);
}

void BikVideo::SetPaused(bool paused) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (paused_ == paused) return;
        paused_ = paused;
    }
    wake_.notify_all();
}

std::string BikVideo::Error() {
    std::lock_guard<std::mutex> lk(mu_);
    return error_;
}

ID3D11ShaderResourceView* BikVideo::Frame(ID3D11Device* device, ID3D11DeviceContext* context) {
    int w = 0, h = 0;
    bool fresh = false, failed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        failed = !error_.empty();
        if (fresh_) {
            upload_.swap(ready_);
            w = readyW_;
            h = readyH_;
            fresh_ = false;
            fresh = w > 0;
        }
    }
    if (failed) return nullptr;
    if (fresh && (w != texW_ || h != texH_)) {
        if (view_) { view_->Release(); view_ = nullptr; }
        if (texture_) { texture_->Release(); texture_ = nullptr; }
        texW_ = texH_ = 0;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateTexture2D(&d, nullptr, &texture_))) return nullptr;
        if (FAILED(device->CreateShaderResourceView(texture_, nullptr, &view_))) return nullptr;
        texW_ = w;
        texH_ = h;
    }
    if (fresh && texture_) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(context->Map(texture_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            for (int y = 0; y < h; ++y)
                memcpy((uint8_t*)m.pData + (size_t)y * m.RowPitch, upload_.data() + (size_t)y * w * 4, (size_t)w * 4);
            context->Unmap(texture_, 0);
        }
    }
    return view_;
}
