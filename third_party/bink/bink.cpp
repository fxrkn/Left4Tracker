/*
 * Bink video decoder
 * Copyright (c) 2009 Konstantin Shishkov
 * Copyright (C) 2011 Peter Ross <pross@xvid.org>
 *
 * Bink DSP routines
 * Copyright (c) 2009 Konstantin Shishkov
 *
 * Bink demuxer
 * Copyright (c) 2008-2010 Peter Ross (pross@xvid.org)
 * Copyright (c) 2009 Daniel Verkamp (daniel@drv.nu)
 *
 * Taken from FFmpeg (libavcodec/bink.c, libavcodec/binkdsp.c, libavformat/bink.c)
 * and changed for Left4Tracker: see README.md.
 *
 * This file is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This file is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "bink.h"
#include "binkdata.h"

#include <algorithm>
#include <cstring>

namespace {

enum Source { kBlockTypes, kSubBlockTypes, kColors, kPattern, kXOff, kYOff, kIntraDc, kInterDc, kRun };

enum BlockType { kSkip, kScaled, kMotion, kRunFill, kResidue, kIntra, kFill, kInter, kPatternFill, kRaw };

constexpr uint32_t kAlphaFlag = 0x00100000;
constexpr uint32_t kMaxFrames = 1000000;
constexpr uint32_t kMaxAudioTracks = 256;

uint32_t Rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

int Log2(unsigned v) {
    int n = 0;
    while (v >>= 1) ++n;
    return n;
}

// The 16 fixed Huffman trees as lookup tables, indexed by the next bits of the stream.
struct Vlc {
    struct Entry { uint8_t sym, len; };
    int bits[16];
    Entry table[16][128];
    Vlc() : table{} {
        for (int t = 0; t < 16; ++t) {
            bits[t] = bink_tree_lens[t][15];
            for (int s = 0; s < 16; ++s) {
                int len = bink_tree_lens[t][s];
                for (int i = bink_tree_bits[t][s]; i < (1 << bits[t]); i += 1 << len) table[t][i] = {(uint8_t)s, (uint8_t)len};
            }
        }
    }
};
const Vlc g_vlc;

// ------------------------------------------------------------ DSP (binkdsp.c)

constexpr int kA1 = 2896, kA2 = 2217, kA3 = 3784, kA4 = -5352;

int Mul(int x, int y) { return (int)((unsigned)x * y) >> 11; }

// One 8-point transform: reads src[0], src[step], ... and returns the eight results.
template <typename T>
void Transform(const T* src, int step, int out[8]) {
    const int a0 = src[0] + src[4 * step];
    const int a1 = src[0] - src[4 * step];
    const int a2 = src[2 * step] + src[6 * step];
    const int a3 = Mul(kA1, src[2 * step] - src[6 * step]);
    const int a4 = src[5 * step] + src[3 * step];
    const int a5 = src[5 * step] - src[3 * step];
    const int a6 = src[1 * step] + src[7 * step];
    const int a7 = src[1 * step] - src[7 * step];
    const int b0 = a4 + a6;
    const int b1 = Mul(kA3, a5 + a7);
    const int b2 = Mul(kA4, a5) - b0 + b1;
    const int b3 = Mul(kA1, a6 - a4) - b2;
    const int b4 = Mul(kA2, a7) + b3 - b1;
    out[0] = a0 + a2 + b0;
    out[1] = a1 + a3 - a2 + b2;
    out[2] = a1 - a3 + a2 + b3;
    out[3] = a0 - a2 - b4;
    out[4] = a0 - a2 + b4;
    out[5] = a1 - a3 + a2 - b3;
    out[6] = a1 + a3 - a2 - b2;
    out[7] = a0 + a2 - b0;
}

// The inverse DCT of an 8x8 block; `add` puts it on top of what is there.
void Idct(uint8_t* dst, int stride, const int32_t* block, bool add) {
    int temp[64], out[8];
    for (int i = 0; i < 8; ++i) {
        const int32_t* s = block + i;
        if ((s[8] | s[16] | s[24] | s[32] | s[40] | s[48] | s[56]) == 0) {
            for (int j = 0; j < 8; ++j) temp[i + j * 8] = s[0];
        } else {
            Transform(s, 8, out);
            for (int j = 0; j < 8; ++j) temp[i + j * 8] = out[j];
        }
    }
    for (int i = 0; i < 8; ++i, dst += stride) {
        Transform(temp + 8 * i, 1, out);
        for (int j = 0; j < 8; ++j) {
            int v = (out[j] + 0x7F) >> 8;
            dst[j] = (uint8_t)(add ? dst[j] + v : v);
        }
    }
}

// Doubles an 8x8 block to 16x16
void ScaleBlock(const uint8_t* src, uint8_t* dst, int stride) {
    for (int j = 0; j < 8; ++j, src += 8, dst += 2 * stride)
        for (int i = 0; i < 8; ++i) dst[2 * i] = dst[2 * i + 1] = dst[2 * i + stride] = dst[2 * i + 1 + stride] = src[i];
}

void Copy8x8(uint8_t* dst, const uint8_t* src, int stride) {
    for (int i = 0; i < 8; ++i) memcpy(dst + i * stride, src + i * stride, 8);
}

void FillBlock(uint8_t* dst, int v, int stride, int size) {
    for (int i = 0; i < size; ++i) memset(dst + i * stride, v, size);
}

}   // namespace

// ------------------------------------------------------------ bit reader (least significant bit first)

// Past the end it reads zeros, like FFmpeg's reader on its padded packets.
struct BinkVideo::Bits {
    const uint8_t* data;
    int bytes;
    int pos = 0;

    uint32_t Peek(int n) const {
        int at = pos >> 3;
        uint64_t v = 0;
        if (at + 8 <= bytes) memcpy(&v, data + at, 8);
        else
            for (int i = 0; at + i < bytes && i < 8; ++i) v |= (uint64_t)data[at + i] << (8 * i);
        return (uint32_t)(v >> (pos & 7)) & ((1u << n) - 1);
    }
    void Skip(int n) { pos = std::min(pos + n, bytes * 8 + 8); }
    uint32_t Get(int n) {
        uint32_t v = Peek(n);
        Skip(n);
        return v;
    }
    int Get1() { return (int)Get(1); }
    int Left() const { return bytes * 8 - pos; }
    void Align32() {
        if (pos & 31) Skip(32 - (pos & 31));
    }
    int Huff(const Tree& t) {
        const Vlc::Entry e = g_vlc.table[t.vlc][Peek(g_vlc.bits[t.vlc])];
        Skip(e.len);
        return t.syms[e.sym];
    }
    // A sign bit follows every value that isn't zero
    int Signed(int v) {
        if (!v) return 0;
        int sign = -Get1();
        return (v ^ sign) - sign;
    }
};

// ------------------------------------------------------------ container (libavformat/bink.c)

const char* BinkVideo::Open(std::vector<uint8_t> file) {
    offsets_.clear();
    next_ = 0;
    file_ = std::move(file);
    if (file_.size() > kMaxFileSize) return "the file is bigger than 64 MB";
    if (file_.size() < 48 || memcmp(file_.data(), "BIK", 3) != 0) return "not a Bink 1 video";
    const uint8_t* p = file_.data();
    version_ = (char)p[3];
    if (!version_ || !strchr("fghik", version_)) return "this Bink version isn't supported";

    uint64_t fileSize = (uint64_t)Rd32(p + 4) + 8;
    uint32_t frames = Rd32(p + 8);
    uint32_t w = Rd32(p + 20), h = Rd32(p + 24);
    uint32_t fpsNum = Rd32(p + 28), fpsDen = Rd32(p + 32);
    uint32_t flags = Rd32(p + 36);
    audioTracks_ = Rd32(p + 40);
    if (fileSize > file_.size()) return "the file is cut short";
    if (!frames || frames > kMaxFrames) return "bad frame count";
    if (w < 8 || h < 8 || w > kMaxWidth || h > kMaxHeight) return "bad picture size (the most is 1920x1080)";
    if (!fpsNum || !fpsDen) return "bad frame rate";
    fps_ = (double)fpsNum / fpsDen;
    if (fps_ < 1 || fps_ > 120) return "bad frame rate";
    if (flags & kAlphaFlag) return "videos with transparency aren't supported";
    if (audioTracks_ > kMaxAudioTracks) return "bad audio track count";

    // Audio tracks are only skipped: 12 bytes of header each
    uint64_t at = 44 + (version_ == 'k' ? 4 : 0) + 12ull * audioTracks_;
    uint64_t indexEnd = at + 4ull * frames;
    if (indexEnd > fileSize) return "the file is cut short";
    std::vector<uint32_t> offsets(frames + 1);
    for (uint32_t i = 0; i <= frames; ++i) {
        // bit 0 marks a key frame
        offsets[i] = i < frames ? Rd32(p + at + 4ull * i) & ~1u : (uint32_t)(fileSize & ~1ull);
        if (offsets[i] < indexEnd || offsets[i] > fileSize || (i && offsets[i] <= offsets[i - 1]))
            return "bad frame index";
    }

    width_ = (int)w;
    height_ = (int)h;
    for (int i = 0; i < 3; ++i) {
        // Blocks of 16x16 can hang over the edge when the size in 8x8 blocks is odd, so there is
        // one spare block to the right and below
        int bw = i ? (width_ + 15) >> 4 : (width_ + 7) >> 3;
        int bh = i ? (height_ + 15) >> 4 : (height_ + 7) >> 3;
        stride_[i] = (bw * 8 + 8 + 31) & ~31;
        size_t size = (size_t)stride_[i] * (bh + 1) * 8;
        cur_[i].assign(size, 0);
        prev_[i].assign(size, 0);
    }

    size_t blocks = (size_t)((width_ + 7) >> 3) * ((height_ + 7) >> 3);
    bundleData_.assign(blocks * 64 * kBundles, 0);
    for (int i = 0; i < kBundles; ++i) {
        bundles_[i] = Bundle();
        bundles_[i].data = bundleData_.data() + blocks * 64 * i;
        bundles_[i].end = bundles_[i].data + blocks * 64;
    }
    offsets_ = std::move(offsets);
    return nullptr;
}

// ------------------------------------------------------------ video (libavcodec/bink.c)

bool BinkVideo::ReadTree(Bits& gb, Tree& tree) {
    if (gb.Left() < 4) return false;
    tree.vlc = (int)gb.Get(4);
    if (!tree.vlc) {
        for (int i = 0; i < 16; ++i) tree.syms[i] = (uint8_t)i;
        return true;
    }
    if (gb.Get1()) {
        uint8_t used[16] = {};
        int len = (int)gb.Get(3);
        for (int i = 0; i <= len; ++i) {
            tree.syms[i] = (uint8_t)gb.Get(4);
            used[tree.syms[i]] = 1;
        }
        for (int i = 0; i < 16 && len < 16 - 1; ++i)
            if (!used[i]) tree.syms[++len] = (uint8_t)i;
    } else {
        uint8_t a[16], b[16], *in = a, *out = b;
        int len = (int)gb.Get(2);
        for (int i = 0; i < 16; ++i) in[i] = (uint8_t)i;
        for (int i = 0; i <= len; ++i) {
            int size = 1 << i;
            for (int t = 0; t < 16; t += size << 1) {
                // Merge two neighbouring lists, a bit saying which one gives the next item
                uint8_t* dst = out + t;
                const uint8_t* src = in + t;
                const uint8_t* src2 = src + size;
                int n = size, n2 = size;
                do {
                    if (!gb.Get1()) { *dst++ = *src++; --n; }
                    else { *dst++ = *src2++; --n2; }
                } while (n && n2);
                while (n--) *dst++ = *src++;
                while (n2--) *dst++ = *src2++;
            }
            std::swap(in, out);
        }
        memcpy(tree.syms, in, 16);
    }
    return true;
}

bool BinkVideo::ReadBundle(Bits& gb, int num) {
    if (num == kColors) {
        for (Tree& t : colHigh_)
            if (!ReadTree(gb, t)) return false;
        colLast_ = 0;
    }
    if (num != kIntraDc && num != kInterDc && !ReadTree(gb, bundles_[num].tree)) return false;
    bundles_[num].dec = bundles_[num].ptr = bundles_[num].data;
    return true;
}

// Common start of the readers below: how many values come next. Returns from them when there is
// nothing to do, and fails when that many don't fit the bundle.
#define BINK_COUNT(b, t, size)                  \
    if (!b.dec || b.dec > b.ptr) return true;   \
    int t = (int)gb.Get(b.len);                 \
    if (!t) {                                   \
        b.dec = nullptr;                        \
        return true;                            \
    }                                           \
    if ((size_t)t * size > (size_t)(b.end - b.dec)) return false

bool BinkVideo::ReadRuns(Bits& gb, Bundle& b) {
    BINK_COUNT(b, t, 1);
    uint8_t* end = b.dec + t;
    if (gb.Left() < 1) return false;
    if (gb.Get1()) {
        memset(b.dec, (int)gb.Get(4), t);
        b.dec = end;
    } else {
        while (b.dec < end) *b.dec++ = (uint8_t)gb.Huff(b.tree);
    }
    return true;
}

bool BinkVideo::ReadMotionValues(Bits& gb, Bundle& b) {
    BINK_COUNT(b, t, 1);
    uint8_t* end = b.dec + t;
    if (gb.Left() < 1) return false;
    if (gb.Get1()) {
        memset(b.dec, gb.Signed((int)gb.Get(4)), t);
        b.dec = end;
    } else {
        while (b.dec < end) *b.dec++ = (uint8_t)gb.Signed(gb.Huff(b.tree));
    }
    return true;
}

bool BinkVideo::ReadBlockTypes(Bits& gb, Bundle& b) {
    if (!b.dec || b.dec > b.ptr) return true;
    int t = (int)gb.Get(b.len);
    if (version_ == 'k' && t) t ^= 0xBB;
    if (!t) {
        b.dec = nullptr;
        return true;
    }
    if (t > b.end - b.dec) return false;
    uint8_t* end = b.dec + t;
    if (gb.Left() < 1) return false;
    if (gb.Get1()) {
        memset(b.dec, (int)gb.Get(4), t);
        b.dec = end;
    } else {
        static const int kRunLengths[4] = {4, 8, 12, 32};
        int last = 0;
        while (b.dec < end) {
            int v = gb.Huff(b.tree);
            if (v < 12) {
                last = v;
                *b.dec++ = (uint8_t)v;
            } else {
                int run = kRunLengths[v - 12];
                if (end - b.dec < run) return false;
                memset(b.dec, last, run);
                b.dec += run;
            }
        }
    }
    return true;
}

bool BinkVideo::ReadPatterns(Bits& gb, Bundle& b) {
    BINK_COUNT(b, t, 1);
    uint8_t* end = b.dec + t;
    while (b.dec < end) {
        if (gb.Left() < 2) return false;
        int v = gb.Huff(b.tree);
        v |= gb.Huff(b.tree) << 4;
        *b.dec++ = (uint8_t)v;
    }
    return true;
}

bool BinkVideo::ReadColors(Bits& gb, Bundle& b) {
    BINK_COUNT(b, t, 1);
    uint8_t* end = b.dec + t;
    if (gb.Left() < 1) return false;
    auto color = [&] {
        colLast_ = gb.Huff(colHigh_[colLast_]);
        int v = gb.Huff(b.tree);
        v |= colLast_ << 4;
        if (version_ < 'i') {
            int sign = ((int8_t)v) >> 7;
            v = ((v & 0x7F) ^ sign) - sign;
            v += 0x80;
        }
        return (uint8_t)v;
    };
    if (gb.Get1()) {
        memset(b.dec, color(), t);
        b.dec = end;
    } else {
        while (b.dec < end) {
            if (gb.Left() < 2) return false;
            *b.dec++ = color();
        }
    }
    return true;
}

// 16-bit values: a first one, then groups of eight differences
bool BinkVideo::ReadDcs(Bits& gb, Bundle& b, int hasSign) {
    const int startBits = 11;
    BINK_COUNT(b, len, 2);
    int16_t* dst = (int16_t*)b.dec;
    if (gb.Left() < startBits - hasSign) return false;
    int v = (int)gb.Get(startBits - hasSign);
    if (v && hasSign) v = gb.Signed(v);
    *dst++ = (int16_t)v;
    --len;
    for (int i = 0; i < len; i += 8) {
        int n = std::min(len - i, 8);
        int size = (int)gb.Get(4);
        if (size) {
            for (int j = 0; j < n; ++j) {
                v += gb.Signed((int)gb.Get(size));
                *dst++ = (int16_t)v;
                if (v < -32768 || v > 32767) return false;
            }
        } else {
            for (int j = 0; j < n; ++j) *dst++ = (int16_t)v;
        }
    }
    b.dec = (uint8_t*)dst;
    return true;
}

#undef BINK_COUNT

int BinkVideo::Value(int bundle) {
    Bundle& b = bundles_[bundle];
    if (b.ptr >= b.end) {
        bad_ = true;
        return 0;
    }
    uint8_t v = *b.ptr++;
    return bundle == kXOff || bundle == kYOff ? (int)(int8_t)v : v;
}

int BinkVideo::DcValue(int bundle) {
    Bundle& b = bundles_[bundle];
    if (b.end - b.ptr < 2) {
        bad_ = true;
        return 0;
    }
    int16_t v;
    memcpy(&v, b.ptr, 2);
    b.ptr += 2;
    return v;
}

// A raw block: the next 64 colours as they are
bool BinkVideo::Colors64(uint8_t* dst, int stride) {
    Bundle& b = bundles_[kColors];
    if (b.end - b.ptr < 64) return false;
    for (int i = 0; i < 8; ++i) memcpy(dst + i * stride, b.ptr + i * 8, 8);
    b.ptr += 64;
    return true;
}

// The coefficient lists below can't outgrow their arrays: each entry splits a fixed number of
// times and every one of the 64 positions is given out once.
template <typename Bits>
static int ReadDctCoeffs(Bits& gb, int32_t block[64], int& count, int index[64]) {
    int coefList[128], modeList[128];
    int listStart = 64, listEnd = 64;
    count = 0;
    if (gb.Left() < 4) return -1;

    static const int kFirst[6][2] = {{4, 0}, {24, 0}, {44, 0}, {1, 3}, {2, 3}, {3, 3}};
    for (const auto& f : kFirst) {
        coefList[listEnd] = f[0];
        modeList[listEnd++] = f[1];
    }

    for (int bits = (int)gb.Get(4) - 1; bits >= 0; --bits) {
        auto coefficient = [&](int ccoef) {
            int t;
            if (!bits) {
                t = 1 - (gb.Get1() << 1);
            } else {
                t = (int)(gb.Get(bits) | 1u << bits);
                int sign = -gb.Get1();
                t = (t ^ sign) - sign;
            }
            block[bink_scan[ccoef]] = t;
            index[count++] = ccoef;
        };
        int pos = listStart;
        while (pos < listEnd) {
            if (!(modeList[pos] | coefList[pos]) || !gb.Get1()) {
                ++pos;
                continue;
            }
            int ccoef = coefList[pos];
            int mode = modeList[pos];
            if (mode == 0 || mode == 2) {
                if (mode == 0) {
                    coefList[pos] = ccoef + 4;
                    modeList[pos] = 1;
                } else {
                    coefList[pos] = 0;
                    modeList[pos++] = 0;
                }
                for (int i = 0; i < 4; ++i, ++ccoef) {
                    if (gb.Get1()) {
                        coefList[--listStart] = ccoef;
                        modeList[listStart] = 3;
                    } else {
                        coefficient(ccoef);
                    }
                }
            } else if (mode == 1) {
                modeList[pos] = 2;
                for (int i = 0; i < 3; ++i) {
                    ccoef += 4;
                    coefList[listEnd] = ccoef;
                    modeList[listEnd++] = 2;
                }
            } else {
                coefficient(ccoef);
                coefList[pos] = 0;
                modeList[pos++] = 0;
            }
        }
    }
    return (int)gb.Get(4);   // which quantiser
}

static void Unquantize(int32_t block[64], const int32_t quant[64], int count, const int index[64]) {
    block[0] = (int)((unsigned)block[0] * (unsigned)quant[0]) >> 11;
    for (int i = 0; i < count; ++i) {
        int at = bink_scan[index[i]];
        block[at] = (int)((unsigned)block[at] * (unsigned)quant[index[i]]) >> 11;
    }
}

// The difference left after motion compensation
template <typename Bits>
static void ReadResidue(Bits& gb, int16_t block[64], int masks) {
    int coefList[128], modeList[128];
    int listStart = 64, listEnd = 64;
    int nonZero[64], nonZeroCount = 0;

    static const int kFirst[4][2] = {{4, 0}, {24, 0}, {44, 0}, {0, 2}};
    for (const auto& f : kFirst) {
        coefList[listEnd] = f[0];
        modeList[listEnd++] = f[1];
    }

    for (int mask = 1 << gb.Get(3); mask; mask >>= 1) {
        // Sets a new coefficient; false once all the announced ones were read
        auto coefficient = [&](int ccoef) {
            nonZero[nonZeroCount++] = bink_scan[ccoef];
            int sign = -gb.Get1();
            block[bink_scan[ccoef]] = (int16_t)((mask ^ sign) - sign);
            return --masks >= 0;
        };
        for (int i = 0; i < nonZeroCount; ++i) {
            if (!gb.Get1()) continue;
            int16_t& v = block[nonZero[i]];
            v = (int16_t)(v < 0 ? v - mask : v + mask);
            if (--masks < 0) return;
        }
        int pos = listStart;
        while (pos < listEnd) {
            if (!(coefList[pos] | modeList[pos]) || !gb.Get1()) {
                ++pos;
                continue;
            }
            int ccoef = coefList[pos];
            int mode = modeList[pos];
            if (mode == 0 || mode == 2) {
                if (mode == 0) {
                    coefList[pos] = ccoef + 4;
                    modeList[pos] = 1;
                } else {
                    coefList[pos] = 0;
                    modeList[pos++] = 0;
                }
                for (int i = 0; i < 4; ++i, ++ccoef) {
                    if (gb.Get1()) {
                        coefList[--listStart] = ccoef;
                        modeList[listStart] = 3;
                    } else if (!coefficient(ccoef)) {
                        return;
                    }
                }
            } else if (mode == 1) {
                modeList[pos] = 2;
                for (int i = 0; i < 3; ++i) {
                    ccoef += 4;
                    coefList[listEnd] = ccoef;
                    modeList[listEnd++] = 2;
                }
            } else {
                bool more = coefficient(ccoef);
                coefList[pos] = 0;
                modeList[pos++] = 0;
                if (!more) return;
            }
        }
    }
}

bool BinkVideo::DecodePlane(Bits& gb, int plane, bool chroma) {
    const int stride = stride_[plane];
    const int bw = chroma ? (width_ + 15) >> 4 : (width_ + 7) >> 3;
    const int bh = chroma ? (height_ + 15) >> 4 : (height_ + 7) >> 3;
    const int width = width_ >> (chroma ? 1 : 0);
    const int height = height_ >> (chroma ? 1 : 0);
    uint8_t* const base = cur_[plane].data();
    const uint8_t* const prevBase = prev_[plane].data();

    if (version_ == 'k' && gb.Get1()) {   // the whole plane in one colour
        int fill = (int)gb.Get(8);
        for (int i = 0; i < height; ++i) memset(base + (size_t)i * stride, fill, width);
        gb.Align32();
        return true;
    }

    const int lw = (std::max(width, 8) + 7) & ~7;
    bundles_[kBlockTypes].len = Log2((lw >> 3) + 511) + 1;
    bundles_[kSubBlockTypes].len = Log2((lw >> 4) + 511) + 1;
    bundles_[kColors].len = Log2(bw * 64 + 511) + 1;
    bundles_[kIntraDc].len = bundles_[kInterDc].len = bundles_[kXOff].len = bundles_[kYOff].len =
        Log2((lw >> 3) + 511) + 1;
    bundles_[kPattern].len = Log2((bw << 3) + 511) + 1;
    bundles_[kRun].len = Log2(bw * 48 + 511) + 1;
    for (int i = 0; i < kBundles; ++i)
        if (!ReadBundle(gb, i)) return false;

    // The last place a block can be copied from
    const int refEnd = (bw - 1 + stride * (bh - 1)) * 8;

    int coord[64];
    for (int i = 0; i < 64; ++i) coord[i] = (i & 7) + (i >> 3) * stride;

    bad_ = false;
    uint8_t ublock[64] = {};
    int16_t residue[64];
    int32_t dct[64];
    int coefCount, coefIndex[64], col[2];

    // Copies the 8x8 block the motion values point at in the previous frame
    auto motion = [&](uint8_t* dst, int at) {
        int x = Value(kXOff);
        int y = Value(kYOff);
        int ref = at + x + y * stride;
        if (ref < 0 || ref > refEnd) return false;
        Copy8x8(dst, prevBase + ref, stride);
        return true;
    };
    auto dctBlock = [&](int dc, const int32_t (*quant)[64], uint8_t* dst, int dstStride, bool add) {
        memset(dct, 0, sizeof(dct));
        dct[0] = dc;
        int q = ReadDctCoeffs(gb, dct, coefCount, coefIndex);
        if (q < 0) return false;
        Unquantize(dct, quant[q], coefCount, coefIndex);
        Idct(dst, dstStride, dct, add);
        return true;
    };
    // Runs of colour along one of the fixed scan patterns
    auto runBlock = [&](uint8_t* dst, const int* at) {
        const uint8_t* scan = bink_patterns[gb.Get(4)];
        int i = 0;
        do {
            int run = Value(kRun) + 1;
            i += run;
            if (i > 64) return false;
            if (gb.Get1()) {
                int v = Value(kColors);
                for (int j = 0; j < run; ++j) { int s = *scan++; dst[at ? at[s] : s] = (uint8_t)v; }
            } else {
                for (int j = 0; j < run; ++j) { int s = *scan++; dst[at ? at[s] : s] = (uint8_t)Value(kColors); }
            }
        } while (i < 63);
        if (i == 63) { int s = *scan; dst[at ? at[s] : s] = (uint8_t)Value(kColors); }
        return true;
    };
    auto patternBlock = [&](uint8_t* dst, int dstStride) {
        col[0] = Value(kColors);
        col[1] = Value(kColors);
        for (int i = 0; i < 8; ++i) {
            int v = Value(kPattern);
            for (int j = 0; j < 8; ++j, v >>= 1) dst[i * dstStride + j] = (uint8_t)col[v & 1];
        }
    };

    for (int by = 0; by < bh; ++by) {
        if (!ReadBlockTypes(gb, bundles_[kBlockTypes]) || !ReadBlockTypes(gb, bundles_[kSubBlockTypes]) ||
            !ReadColors(gb, bundles_[kColors]) || !ReadPatterns(gb, bundles_[kPattern]) ||
            !ReadMotionValues(gb, bundles_[kXOff]) || !ReadMotionValues(gb, bundles_[kYOff]) ||
            !ReadDcs(gb, bundles_[kIntraDc], 0) || !ReadDcs(gb, bundles_[kInterDc], 1) ||
            !ReadRuns(gb, bundles_[kRun]))
            return false;

        for (int bx = 0; bx < bw; ++bx) {
            const int at = (by * stride + bx) * 8;
            uint8_t* dst = base + at;
            int type = Value(kBlockTypes);
            // A 16x16 block seen from its second line: already decoded
            if (((by & 1) || (bx & 1)) && type == kScaled) {
                ++bx;
                continue;
            }
            switch (type) {
            case kSkip:
                Copy8x8(dst, prevBase + at, stride);
                break;
            case kScaled: {
                type = Value(kSubBlockTypes);
                if (type == kRunFill) {
                    if (gb.Left() < 4 || !runBlock(ublock, nullptr)) return false;
                } else if (type == kIntra) {
                    if (!dctBlock(DcValue(kIntraDc), bink_intra_quant, ublock, 8, false)) return false;
                } else if (type == kFill) {
                    FillBlock(dst, Value(kColors), stride, 16);
                } else if (type == kPatternFill) {
                    patternBlock(ublock, 8);
                } else if (type == kRaw) {
                    for (int i = 0; i < 64; ++i) ublock[i] = (uint8_t)Value(kColors);
                } else {
                    return false;
                }
                if (type != kFill) ScaleBlock(ublock, dst, stride);
                ++bx;
                break;
            }
            case kMotion:
                if (!motion(dst, at)) return false;
                break;
            case kRunFill:
                if (!runBlock(dst, coord)) return false;
                break;
            case kResidue: {
                if (!motion(dst, at)) return false;
                memset(residue, 0, sizeof(residue));
                int masks = (int)gb.Get(7);
                ReadResidue(gb, residue, masks);
                for (int i = 0; i < 64; ++i) dst[coord[i]] = (uint8_t)(dst[coord[i]] + residue[i]);
                break;
            }
            case kIntra:
                if (!dctBlock(DcValue(kIntraDc), bink_intra_quant, dst, stride, false)) return false;
                break;
            case kFill:
                FillBlock(dst, Value(kColors), stride, 8);
                break;
            case kInter:
                if (!motion(dst, at) || !dctBlock(DcValue(kInterDc), bink_inter_quant, dst, stride, true)) return false;
                break;
            case kPatternFill:
                patternBlock(dst, stride);
                break;
            case kRaw:
                if (!Colors64(dst, stride)) return false;
                break;
            default:
                return false;
            }
            if (bad_) return false;
        }
    }
    gb.Align32();   // the next plane starts on a 32-bit boundary
    return true;
}

bool BinkVideo::DecodeNext() {
    if (offsets_.empty()) return false;
    if (next_ >= Frames()) next_ = 0;
    if (next_ == 0)
        for (auto& p : prev_) std::fill(p.begin(), p.end(), (uint8_t)0);

    // The audio packets come first: skip them
    size_t at = offsets_[next_], end = offsets_[next_ + 1];
    for (uint32_t i = 0; i < audioTracks_; ++i) {
        if (end - at < 4) return false;
        uint32_t size = Rd32(file_.data() + at);
        if (size > end - at - 4) return false;
        at += 4 + (size_t)size;
    }

    Bits gb{file_.data() + at, (int)(end - at)};
    if (version_ >= 'i') gb.Skip(32);
    for (int plane = 0; plane < 3; ++plane) {
        int to = !plane || version_ < 'h' ? plane : plane ^ 3;   // from 'h' on V comes before U
        if (!DecodePlane(gb, to, plane != 0)) return false;
        if (gb.pos >= gb.bytes * 8) break;
    }
    for (int i = 0; i < 3; ++i) cur_[i].swap(prev_[i]);
    ++next_;
    return true;
}
