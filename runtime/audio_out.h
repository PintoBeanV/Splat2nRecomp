/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host audio output / input (audio_out.c): SDL3, 48 kHz stereo float; settings in config\audio.ini. */
#ifndef AUDIO_OUT_H
#define AUDIO_OUT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int audio_out_init(void);                       /* 1 = a device can play */
void audio_out_shutdown(void);
void audio_out_push(const float *lr, int n);    /* n stereo frames, samples in the 16-bit range */
int audio_out_queued_ms(void);                  /* -1 = no device */
void audio_out_set_game_volume(float v);        /* the game's own output volume (0..1) */
/* settings (menu Audio tab) */
int audio_out_available(void);
int audio_out_volume(void);                     /* 0..100 */
void audio_out_set_volume(int v);
int audio_out_mute_background(void);
void audio_out_set_mute_background(int on);
const char *audio_out_device(int input);        /* "" = the system default */
int audio_out_list(int input, char names[][128], int max);
void audio_out_set_device(int input, const char *name);
void audio_out_test_tone(void);
float audio_out_peak(int ch);                   /* 0..1, what is being played */
float audio_out_input_level(int on);            /* microphone test: 0..1; on = 0 closes the device */
#ifdef __cplusplus
}
#endif
#endif
