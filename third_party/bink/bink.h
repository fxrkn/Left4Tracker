// Bink 1 video decoder (video only), cut out of FFmpeg: see README.md.
// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Decodes a .bik held in memory to yuv420p, one frame after another. The input is treated as
// untrusted: every size, offset and index is checked, and a damaged file only gives an error.
class BinkVideo {
public:
    static constexpr int kMaxWidth = 1920, kMaxHeight = 1080;
    static constexpr size_t kMaxFileSize = 64 * 1024 * 1024;

    // Takes the whole file. Returns nullptr, or why it can't be played (English).
    const char* Open(std::vector<uint8_t> file);

    int Width() const { return width_; }
    int Height() const { return height_; }
    int Frames() const { return (int)offsets_.size() - 1; }
    double Fps() const { return fps_; }
    bool FullRange() const { return version_ == 'k'; }   // else TV range (16-235)

    // Decodes the next frame, going back to the first after the last. False: the data is damaged.
    bool DecodeNext();

    // The frame DecodeNext() made: plane 0 is Y (Width x Height), 1 U and 2 V (half of it, rounded up)
    const uint8_t* Plane(int i) const { return prev_[i].data(); }
    int Stride(int i) const { return stride_[i]; }

private:
    struct Tree { int vlc; uint8_t syms[16]; };
    struct Bundle {
        int len = 0;               // bits of the "how many values follow" field
        Tree tree{};
        uint8_t* data = nullptr;
        uint8_t* end = nullptr;
        uint8_t* dec = nullptr;    // not yet filled part; null when the bundle is finished
        uint8_t* ptr = nullptr;    // not yet used part
    };
    static constexpr int kBundles = 9;
    struct Bits;

    bool ReadTree(Bits& gb, Tree& tree);
    bool ReadBundle(Bits& gb, int num);
    bool ReadRuns(Bits& gb, Bundle& b);
    bool ReadMotionValues(Bits& gb, Bundle& b);
    bool ReadBlockTypes(Bits& gb, Bundle& b);
    bool ReadPatterns(Bits& gb, Bundle& b);
    bool ReadColors(Bits& gb, Bundle& b);
    bool ReadDcs(Bits& gb, Bundle& b, int hasSign);
    int Value(int bundle);
    int DcValue(int bundle);
    bool Colors64(uint8_t* dst, int stride);
    bool DecodePlane(Bits& gb, int plane, bool chroma);

    std::vector<uint8_t> file_;
    std::vector<uint32_t> offsets_;   // frame i is [offsets_[i], offsets_[i+1])
    int width_ = 0, height_ = 0;
    double fps_ = 0;
    char version_ = 0;
    uint32_t audioTracks_ = 0;
    int next_ = 0;

    std::vector<uint8_t> cur_[3], prev_[3];
    int stride_[3] = {};

    std::vector<uint8_t> bundleData_;
    Bundle bundles_[kBundles];
    Tree colHigh_[16]{};
    int colLast_ = 0;
    bool bad_ = false;   // a bundle ran out while a plane was being built
};
