#include "sound.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// A .wav file in memory: 16 bit mono, a high note and then a lower one, each fading out
static std::vector<uint8_t> Notes(int volume) {
    const uint32_t rate = 22050, perNote = rate * 14 / 100, count = perNote * 2, bytes = count * 2;
    std::vector<uint8_t> wav(44 + bytes);
    auto put = [&](size_t at, uint32_t v, int n) { memcpy(&wav[at], &v, n); };
    memcpy(&wav[0], "RIFF", 4);
    put(4, 36 + bytes, 4);
    memcpy(&wav[8], "WAVEfmt ", 8);
    put(16, 16, 4);
    put(20, 1, 2);            // PCM
    put(22, 1, 2);            // mono
    put(24, rate, 4);
    put(28, rate * 2, 4);
    put(32, 2, 2);
    put(34, 16, 2);
    memcpy(&wav[36], "data", 4);
    put(40, bytes, 4);
    const double peak = 16000.0 * std::clamp(volume, 0, 100) / 100.0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t at = i % perNote;
        double pitch = i < perNote ? 880.0 : 660.0;
        double fade = std::min(1.0, at / (rate * 0.005)) * (1.0 - (double)at / perNote);   // no clicks
        put(44 + i * 2, (uint16_t)(int16_t)(peak * fade * sin(6.283185307179586 * pitch * at / rate)), 2);
    }
    return wav;
}

void PlayWarningSound(int volume) {
    static std::vector<uint8_t> wav;   // Windows reads it while it plays
    PlaySoundW(nullptr, nullptr, 0);
    wav = Notes(volume);
#ifdef UI_TEST
    // Test builds: note it down instead of making noise
    if (const char* log = getenv("TRACKER_TEST_SOUNDLOG")) {
        FILE* f = nullptr;
        if (!fopen_s(&f, log, "ab") && f) {
            fprintf(f, "sound volume=%d\n", volume);
            fclose(f);
        }
        if (!fopen_s(&f, (std::string(log) + ".wav").c_str(), "wb") && f) {
            fwrite(wav.data(), 1, wav.size(), f);
            fclose(f);
        }
        return;
    }
#endif
    PlaySoundW((LPCWSTR)wav.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}
