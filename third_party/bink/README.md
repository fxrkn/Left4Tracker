# Bink 1 video decoder

A small, self-contained copy of the parts of [FFmpeg](https://ffmpeg.org) that are needed to play the
game's menu videos (`.bik`) behind the window. FFmpeg itself is not built or shipped.

**From release tag `n7.1`** of https://github.com/FFmpeg/FFmpeg:

| Here | From |
| --- | --- |
| `bink.cpp`, `bink.h` | `libavcodec/bink.c`, `libavcodec/binkdsp.c`, `libavformat/bink.c` |
| `binkdata.h` | `libavcodec/binkdata.h`, unchanged |
| `COPYING.LGPLv2.1` | the same |

License: LGPL 2.1 or later (the copyright notices are at the top of the files).

## What was changed

- One C++ class (`BinkVideo`) instead of FFmpeg's codec and demuxer interfaces; it works on a file held
  in memory.
- Video only: audio tracks are skipped.
- Bink versions `f`, `g`, `h`, `i` and `k`. Version `b` and videos with an alpha channel are refused.
- The few things taken from FFmpeg's `get_bits`, VLC, `hpeldsp` and `blockdsp` code (bit reader, Huffman
  lookup tables, block copy and fill) are written anew here.
- The file is treated as untrusted: sizes, offsets and indexes are checked, pictures are limited to
  1920x1080 and files to 64 MB, and a damaged frame stops the video with an error.

For the game's five menu videos the output was compared with FFmpeg's: all 1800 frames are bit-exact.
