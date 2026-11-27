// Host audio: waveOut playback (windowed builds) and optional WAV recording.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <string>
#include <vector>
#include "rt.h"

std::string g_record_wav;

namespace {
FILE* wav;
uint32_t wav_bytes;

void wav_write_header() {
    uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0};
    uint32_t rate = 44100, bps = 44100 * 4, riff = 36 + wav_bytes;
    memcpy(h + 4, &riff, 4);
    memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &bps, 4);
    h[32] = 4; h[34] = 16;
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &wav_bytes, 4);
    fseek(wav, 0, SEEK_SET);
    fwrite(h, 1, 44, wav);
    fseek(wav, 0, SEEK_END);
}

void wav_close() {
    if (!wav) return;
    wav_write_header();
    fclose(wav);
    wav = nullptr;
}

#ifndef DD2_HEADLESS_ONLY
constexpr int NBUF = 12;
HWAVEOUT wo;
WAVEHDR hdr[NBUF];
std::vector<int16_t> bufs[NBUF];
bool wo_ok;

void wo_open() {
    WAVEFORMATEX f{};
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = 2;
    f.nSamplesPerSec = 44100;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = 44100 * 4;
    wo_ok = waveOutOpen(&wo, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR;
    for (auto& h : hdr) h.dwFlags = WHDR_DONE;
}
#endif
}  // namespace

void host_audio_push(const int16_t* stereo, int frames) {
    if (frames <= 0) return;
    if (!g_record_wav.empty()) {
        if (!wav) {
            wav = fopen(g_record_wav.c_str(), "wb");
            if (wav) { wav_bytes = 0; wav_write_header(); atexit(wav_close); }
        }
        if (wav) { fwrite(stereo, 4, (size_t)frames, wav); wav_bytes += (uint32_t)frames * 4; }
    }
#ifndef DD2_HEADLESS_ONLY
    if (g_cfg.headless) return;
    static bool opened;
    if (!opened) { opened = true; wo_open(); }
    if (!wo_ok) return;
    // Find a finished buffer; if all are queued (running ahead), drop this block.
    int queued = 0, slot = -1;
    for (int i = 0; i < NBUF; i++) {
        if (hdr[i].dwFlags & WHDR_DONE) { if (slot < 0) slot = i; }
        else queued++;
    }
    if (slot < 0 || queued > 6) return;
    WAVEHDR& h = hdr[slot];
    if (h.dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(wo, &h, sizeof h);
    bufs[slot].assign(stereo, stereo + frames * 2);
    // Prime with silence on (re)start so playback does not underrun instantly.
    if (queued == 0) bufs[slot].insert(bufs[slot].begin(), (size_t)frames * 2 * 2, 0);
    h = WAVEHDR{};
    h.lpData = (LPSTR)bufs[slot].data();
    h.dwBufferLength = (DWORD)(bufs[slot].size() * 2);
    waveOutPrepareHeader(wo, &h, sizeof h);
    waveOutWrite(wo, &h, sizeof h);
#endif
}
