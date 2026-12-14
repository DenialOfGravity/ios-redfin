/*
 * KMV-09: Kernel-internal bridge between IOKit IOAudio2Device (SweetAudio2.cpp)
 * and the BSD/hardware audio drivers (sweet_audio.c, sweet_mic.c, sweet_voicedev.c).
 */
#ifndef _SWEET_AUDIO_ABI_H_
#define _SWEET_AUDIO_ABI_H_

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* sweet_audio.c */
uint32_t sweet_audio_write_speaker(const int16_t *frames, uint32_t count);
void     sweet_audio_write_haptic(const int16_t *samples, uint32_t count);
void     sweet_audio_set_volume(uint32_t below_eighths_db, bool muted);
int      sweet_audio_set_call_route(int route);
extern int sweet_haptic_mode;
extern int sweet_ioaudio2_debug;

/* sweet_mic.c */
void     sweet_mic_kernel_start(void);
void     sweet_mic_kernel_stop(void);
uint32_t sweet_mic_kernel_read(int16_t *out, uint32_t frames);

/* sweet_voicedev.c */
struct sweet_voice_kstate {
	uint32_t call_up;
	uint32_t rate;
	uint32_t frame_samples;
	uint32_t mode;
	uint32_t dl_queued;
	uint32_t ul_queued;
	uint32_t call_count;
};
int      sweet_voicedev_kernel_open(void);
void     sweet_voicedev_kernel_close(void);
uint32_t sweet_voicedev_kernel_dl_read(int16_t *out, uint32_t max_samples);
uint32_t sweet_voicedev_kernel_ul_write(const int16_t *in, uint32_t samples);
int      sweet_voicedev_kernel_set_rate(uint32_t rate);
void     sweet_voicedev_kernel_state(struct sweet_voice_kstate *st);

/* SweetAudio2.cpp (IOKit) */
void     SweetIOAudio2Init(void);
int      SweetIOAudio2SetEnabled(bool on, const char *why);
int      SweetIOAudio2IsEnabled(void);

#ifdef __cplusplus
}
#endif

#endif /* _SWEET_AUDIO_ABI_H_ */
