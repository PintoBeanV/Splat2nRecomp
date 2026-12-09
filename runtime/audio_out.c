/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host audio output and input (game-agnostic), 2026-12-09. SDL3 (SDL3.dll, loaded at run time like input_host.c) plays
 * what the renderer (hle_audio.c) mixes: 48 kHz, 2 channels, float. Settings in config\audio.ini (next to graphics.ini):
 *   [audio] volume = 0..100, device = playback device name (empty = the system default), input = recording device name,
 *           mute_background = 0/1 (mute while another window has the focus).
 * The menu's Audio tab (menu.cpp page_audio) uses the audio_out_* functions below. The game itself never opens the
 * microphone (nn::audio AudioIn is not called); the input device is kept for later use and has a level test.
 * SPLAT_AUDIO=0: no output (the renderer still runs, so game timing does not change). SPLAT_AUDIO_WAV=<file>: also write
 * what is played to a .wav (test aid; at most 10 minutes). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <windows.h>
#include "audio_out.h"

typedef struct { int format, channels, freq; } SpecS;          /* SDL_AudioSpec */
typedef uint32_t DevId;
static struct {
    int (*init)(uint32_t);
    DevId *(*playback)(int *), *(*recording)(int *);
    const char *(*name)(DevId);
    void *(*open)(DevId, const SpecS *, void *, void *);
    int (*resume)(void *);
    int (*put)(void *, const void *, int);
    int (*get)(void *, void *, int);
    int (*queued)(void *), (*available)(void *);
    int (*gain)(void *, float);
    void (*destroy)(void *);
    int (*clear)(void *);
    void (*free)(void *);
} S;
enum { SDL_AUDIO_F32 = 0x8120 };
#define DEV_DEFAULT_PLAYBACK 0xFFFFFFFFu
#define DEV_DEFAULT_RECORDING 0xFFFFFFFEu

static SRWLOCK g_lk = SRWLOCK_INIT;
static int g_ok = -1;                      /* SDL audio loaded and initialized */
static void *g_out, *g_in;                 /* playback / recording streams */
static char g_dev[256], g_indev[256];      /* chosen names ("" = default) */
static int g_vol = 100, g_mute_bg;
static float g_game_vol = 1.0f;            /* nn::audio SetAudioDeviceOutputVolume */
static volatile LONG g_peak_l, g_peak_r, g_in_peak;       /* x 10000 */
static double g_tone_left; static double g_tone_ph;
static FILE *g_wav; static uint32_t g_wav_bytes;
static char g_ini[MAX_PATH];
static int g_disabled;

static int sdl_audio_load(void) {
    HMODULE m = LoadLibraryA("SDL3.dll");
    if (!m) return 0;
#define GP(f, n) (*(FARPROC *)&S.f = GetProcAddress(m, n))
    GP(init, "SDL_InitSubSystem"); GP(playback, "SDL_GetAudioPlaybackDevices"); GP(recording, "SDL_GetAudioRecordingDevices");
    GP(name, "SDL_GetAudioDeviceName"); GP(open, "SDL_OpenAudioDeviceStream"); GP(resume, "SDL_ResumeAudioStreamDevice");
    GP(put, "SDL_PutAudioStreamData"); GP(get, "SDL_GetAudioStreamData"); GP(queued, "SDL_GetAudioStreamQueued");
    GP(available, "SDL_GetAudioStreamAvailable"); GP(gain, "SDL_SetAudioStreamGain"); GP(destroy, "SDL_DestroyAudioStream");
    GP(clear, "SDL_ClearAudioStream"); GP(free, "SDL_free");
#undef GP
    if (!S.init || !S.playback || !S.name || !S.open || !S.resume || !S.put || !S.queued || !S.destroy || !S.free) return 0;
    return S.init(0x10u /* SDL_INIT_AUDIO */) != 0;
}

static void ini_path(void) {
    char exe[MAX_PATH], tmp[MAX_PATH];
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *s = strrchr(exe, '\\'); if (s) *s = 0;
    snprintf(tmp, sizeof tmp, "%s\\..\\config\\audio.ini", exe);
    if (!_fullpath(g_ini, tmp, MAX_PATH)) snprintf(g_ini, sizeof g_ini, "%s", tmp);
}
static void save_settings(void) {
    char v[16]; snprintf(v, sizeof v, "%d", g_vol);
    WritePrivateProfileStringA("audio", "volume", v, g_ini);
    WritePrivateProfileStringA("audio", "device", g_dev, g_ini);
    WritePrivateProfileStringA("audio", "input", g_indev, g_ini);
    WritePrivateProfileStringA("audio", "mute_background", g_mute_bg ? "1" : "0", g_ini);
}

/* a device id by name; 0 if not found */
static DevId find_dev(int rec, const char *name) {
    if (!name || !name[0]) return 0;
    int n = 0; DevId *ids = rec ? S.recording(&n) : S.playback(&n), r = 0;
    for (int i = 0; ids && i < n; i++) { const char *nm = S.name(ids[i]); if (nm && !strcmp(nm, name)) { r = ids[i]; break; } }
    if (ids) S.free(ids);
    return r;
}
static void open_out(void) {                /* g_lk held */
    if (g_out) { S.destroy(g_out); g_out = NULL; }
    if (g_disabled) return;
    SpecS sp = {SDL_AUDIO_F32, 2, 48000};
    DevId id = find_dev(0, g_dev);
    g_out = S.open(id ? id : DEV_DEFAULT_PLAYBACK, &sp, NULL, NULL);
    if (!g_out && id) g_out = S.open(DEV_DEFAULT_PLAYBACK, &sp, NULL, NULL);      /* the saved device is gone: the default */
    if (g_out) S.resume(g_out);
    printf("audio_out: playback on %s%s\n", g_dev[0] ? g_dev : "the system default device", g_out ? "" : ": FAILED (no sound)");
    fflush(stdout);
}

static void wav_close(void);
static void wav_exit(const char *dir) { (void)dir; AcquireSRWLockExclusive(&g_lk); wav_close(); ReleaseSRWLockExclusive(&g_lk); }
int audio_out_init(void) {
    AcquireSRWLockExclusive(&g_lk);
    if (g_ok < 0) {
        ini_path();
        g_vol = GetPrivateProfileIntA("audio", "volume", 100, g_ini); if (g_vol < 0) g_vol = 0; if (g_vol > 100) g_vol = 100;
        GetPrivateProfileStringA("audio", "device", "", g_dev, sizeof g_dev, g_ini);
        GetPrivateProfileStringA("audio", "input", "", g_indev, sizeof g_indev, g_ini);
        g_mute_bg = GetPrivateProfileIntA("audio", "mute_background", 0, g_ini) != 0;
        const char *e = getenv("SPLAT_AUDIO"); g_disabled = e && *e == '0';
        g_ok = sdl_audio_load();
        if (!g_ok) { printf("audio_out: SDL3 audio not available: no sound\n"); fflush(stdout); }
        else open_out();
        const char *w = getenv("SPLAT_AUDIO_WAV");
        if (w && *w && (g_wav = fopen(w, "wb")) != NULL) { uint8_t hdr[44] = {0}; fwrite(hdr, 1, 44, g_wav); void rt_at_exit(void (*fn)(const char *)); rt_at_exit(wav_exit); }
    }
    int ok = g_ok > 0;
    ReleaseSRWLockExclusive(&g_lk);
    return ok;
}

static void wav_close(void) {
    if (!g_wav) return;
    uint32_t r = 48000, ch = 2, br = r * ch * 4, sz = g_wav_bytes;
    uint8_t h[44]; memcpy(h, "RIFF", 4); uint32_t t = 36 + sz; memcpy(h + 4, &t, 4); memcpy(h + 8, "WAVEfmt ", 8);
    t = 16; memcpy(h + 16, &t, 4); uint16_t fmt = 3, c = 2, ba = 8, bits = 32; memcpy(h + 20, &fmt, 2); memcpy(h + 22, &c, 2);
    memcpy(h + 24, &r, 4); memcpy(h + 28, &br, 4); memcpy(h + 32, &ba, 2); memcpy(h + 34, &bits, 2); memcpy(h + 36, "data", 4); memcpy(h + 40, &sz, 4);
    (void)ch; fseek(g_wav, 0, SEEK_SET); fwrite(h, 1, 44, g_wav); fclose(g_wav); g_wav = NULL;
}
void audio_out_shutdown(void) { AcquireSRWLockExclusive(&g_lk); wav_close(); ReleaseSRWLockExclusive(&g_lk); }

static int focused(void) {
    HWND f = GetForegroundWindow(); DWORD pid = 0;
    if (f) GetWindowThreadProcessId(f, &pid);
    return pid == GetCurrentProcessId();
}

/* n stereo frames of float samples in the 16-bit range (+-32768) */
void audio_out_push(const float *lr, int n) {
    if (n <= 0) return;
    float buf[2 * 1024]; if (n > 1024) n = 1024;
    float k = (float)g_vol / 100.0f * g_game_vol / 32768.0f;
    if (g_mute_bg && !focused()) k = 0;
    float pl = 0, pr = 0;
    for (int i = 0; i < n; i++) {
        float l = lr[2 * i] * k, r = lr[2 * i + 1] * k;
        if (g_tone_left > 0) { float s = 0.2f * (float)sin(g_tone_ph); g_tone_ph += 2 * 3.14159265358979 * 440.0 / 48000.0; g_tone_left -= 1.0 / 48000.0; l += s * (float)g_vol / 100.0f; r += s * (float)g_vol / 100.0f; }
        if (l > 1) l = 1; if (l < -1) l = -1; if (r > 1) r = 1; if (r < -1) r = -1;
        buf[2 * i] = l; buf[2 * i + 1] = r;
        if (fabsf(l) > pl) pl = fabsf(l); if (fabsf(r) > pr) pr = fabsf(r);
    }
    LONG ol = g_peak_l, or_ = g_peak_r;      /* meter: peak hold with a slow fall (read by the menu) */
    InterlockedExchange(&g_peak_l, (LONG)(pl * 10000) > ol * 97 / 100 ? (LONG)(pl * 10000) : ol * 97 / 100);
    InterlockedExchange(&g_peak_r, (LONG)(pr * 10000) > or_ * 97 / 100 ? (LONG)(pr * 10000) : or_ * 97 / 100);
    AcquireSRWLockExclusive(&g_lk);
    if (g_out) S.put(g_out, buf, n * 8);
    if (g_wav && g_wav_bytes < 48000u * 8u * 600u) { fwrite(buf, 8, (size_t)n, g_wav); g_wav_bytes += (uint32_t)n * 8u; }
    ReleaseSRWLockExclusive(&g_lk);
}
/* milliseconds of sound queued for the device (-1 = no device: the renderer keeps its own clock) */
int audio_out_queued_ms(void) {
    AcquireSRWLockShared(&g_lk);
    int q = g_out ? S.queued(g_out) : -1;
    ReleaseSRWLockShared(&g_lk);
    return q < 0 ? -1 : q / 384;            /* 48000 frames x 8 bytes / 1000 */
}
void audio_out_set_game_volume(float v) { g_game_vol = v < 0 ? 0 : v > 1 ? 1 : v; }

/* ---------------------------------------------------------------- settings (menu) */
int audio_out_available(void) { return g_ok > 0; }
int audio_out_volume(void) { return g_vol; }
void audio_out_set_volume(int v) { g_vol = v < 0 ? 0 : v > 100 ? 100 : v; save_settings(); }
int audio_out_mute_background(void) { return g_mute_bg; }
void audio_out_set_mute_background(int on) { g_mute_bg = on != 0; save_settings(); }
const char *audio_out_device(int input) { return input ? g_indev : g_dev; }
int audio_out_list(int input, char names[][128], int max) {
    if (g_ok <= 0) return 0;
    int n = 0, k = 0; DevId *ids = input ? (S.recording ? S.recording(&n) : NULL) : S.playback(&n);
    for (int i = 0; ids && i < n && k < max; i++) { const char *nm = S.name(ids[i]); if (nm) { snprintf(names[k], 128, "%s", nm); k++; } }
    if (ids) S.free(ids);
    return k;
}
void audio_out_set_device(int input, const char *name) {
    AcquireSRWLockExclusive(&g_lk);
    snprintf(input ? g_indev : g_dev, 256, "%s", name ? name : "");
    if (!input && g_ok > 0) open_out();
    if (input && g_in) { S.destroy(g_in); g_in = NULL; }
    save_settings();
    ReleaseSRWLockExclusive(&g_lk);
}
void audio_out_test_tone(void) { g_tone_left = 0.6; g_tone_ph = 0; }
float audio_out_peak(int ch) { return (float)(ch ? g_peak_r : g_peak_l) / 10000.0f; }

/* microphone test: open the input device while the menu asks (on = 1), read its level */
float audio_out_input_level(int on) {
    if (g_ok <= 0 || !S.recording || !S.get) return 0;
    AcquireSRWLockExclusive(&g_lk);
    if (!on) { if (g_in) { S.destroy(g_in); g_in = NULL; } ReleaseSRWLockExclusive(&g_lk); return 0; }
    if (!g_in) {
        SpecS sp = {SDL_AUDIO_F32, 1, 48000};
        DevId id = find_dev(1, g_indev);
        g_in = S.open(id ? id : DEV_DEFAULT_RECORDING, &sp, NULL, NULL);
        if (g_in) S.resume(g_in);
    }
    float pk = 0;
    if (g_in) {
        float b[1024]; int got;
        while ((got = S.get(g_in, b, sizeof b)) > 0) for (int i = 0; i < got / 4; i++) if (fabsf(b[i]) > pk) pk = fabsf(b[i]);
    }
    LONG o = g_in_peak, nv = (LONG)(pk * 10000) > o * 9 / 10 ? (LONG)(pk * 10000) : o * 9 / 10;
    g_in_peak = nv;
    ReleaseSRWLockExclusive(&g_lk);
    return (float)nv / 10000.0f;
}
