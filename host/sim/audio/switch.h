/* SPDX-License-Identifier: GPL-2.0-or-later
 * Private to test_audio_resume. No console headers in the simulator. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <pthread.h>
typedef uint32_t Result, u32;
typedef uint64_t u64;
typedef pthread_mutex_t Mutex;
#define mutexLock pthread_mutex_lock
#define mutexUnlock pthread_mutex_unlock
#define R_SUCCEEDED(rc) ((rc) == 0)
#define R_FAILED(rc) ((rc) != 0)
enum { PcmFormat_Int16 = 2 };
typedef struct AudioOutBuffer {
	struct AudioOutBuffer *next;
	void *buffer;
	u64 buffer_size, data_size, data_offset;
} AudioOutBuffer;

static inline void armDCacheFlush(void *p, u64 n) {}
static inline u32 audoutGetSampleRate(void) { return 48000; }
static inline u32 audoutGetChannelCount(void) { return 2; }
static inline int audoutGetPcmFormat(void) { return PcmFormat_Int16; }
void svcSleepThread(int64_t ns);
Result audoutInitialize(void);
Result audoutStartAudioOut(void);
Result audoutSetAudioOutVolume(float v);
Result audoutGetReleasedAudioOutBuffer(AudioOutBuffer **buf, u32 *count);
Result audoutAppendAudioOutBuffer(AudioOutBuffer *buf);
Result audoutContainsAudioOutBuffer(AudioOutBuffer *buf, bool *owned);
Result audoutGetAudioOutPlayedSampleCount(u64 *played);
Result audoutStopAudioOut(void);
Result audoutFlushAudioOutBuffers(bool *flushed);
void audoutExit(void);

typedef enum {
	AudioTarget_Invalid, AudioTarget_Speaker, AudioTarget_Headphone,
	AudioTarget_Tv, AudioTarget_UsbOutputDevice, AudioTarget_Bluetooth
} AudioTarget;
Result audctlInitialize(void);
void audctlExit(void);
Result audctlGetActiveOutputTarget(AudioTarget *target);
Result audctlGetDefaultTarget(AudioTarget *target);
Result audctlSetDefaultTarget(AudioTarget target, u64 fade_in, u64 fade_out);
