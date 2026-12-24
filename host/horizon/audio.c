/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <switch.h>

#include "nx2hw.h"
#include "nx2hud.h"
#include "nx2host.h"
#include "nx2diag.h"

/* ======================= AUDIO (Horizon audout 48kHz Stereo s16le) ======================= */
#define AUD_RATE 48000u
#define AUD_CH 2u
#define AUD_BUFS 4
#define AUD_BUF_FRAMES 1024u                          /* 21.3 ms per buffer */
#define AUD_BUF_BYTES (AUD_BUF_FRAMES * AUD_CH * 2u)  /* 4096 bytes (exact page!) */

static Mutex aud_lock;
/* Only the two pending flags are shared with the applet callback. */
static int aud_resume_pending;
static int route_pending = 1; /* also select the speaker on startup */
static uint64_t aud_retry_at;
static int aud_open;
static int aud_prepared;
static uint32_t aud_vol_pct = 100;
static uint32_t aud_last_rc;
static uint32_t aud_peak_abs;
static uint64_t aud_frames_played;
static AudioOutBuffer aud_bufs[AUD_BUFS];
static void *aud_mem[AUD_BUFS];
static int aud_queued[AUD_BUFS];
static int aud_cur_idx;
static size_t aud_cur_fill;

void nx2h_audio_resume(void)
{
	__atomic_store_n(&aud_resume_pending, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&route_pending, 1, __ATOMIC_RELEASE);
}

/* S83 consumed PCM despite silent speakers. Select the
 * default target independently of the stream, even on an idle desktop.
 * Same audctl operation as Force Internal Speakers v1.0.0-ounce. Never
 * change a volume, unmute, or redirect personal/external audio devices. */
static int select_speaker(void)
{
	Result rc = audctlInitialize();
	if (R_FAILED(rc)) {
		NX2_LOGW(AUDIO, 18014, "audctl unavailable rc=%#x", rc);
		return -1;
	}
	AudioTarget active = AudioTarget_Invalid, before = AudioTarget_Invalid;
	AudioTarget after = AudioTarget_Invalid;
	Result ar = audctlGetActiveOutputTarget(&active);
	Result br = audctlGetDefaultTarget(&before);
	AudioTarget route = R_SUCCEEDED(ar) && active != AudioTarget_Invalid ? active : before;
	int ok = 0;
	if (route == AudioTarget_Speaker || route == AudioTarget_Tv ||
	    (route == AudioTarget_Invalid && (R_SUCCEEDED(ar) || R_SUCCEEDED(br)))) {
		/* Reassert even if the cached default already says Speaker. */
		rc = audctlSetDefaultTarget(AudioTarget_Speaker, 0, 0);
		Result readback = audctlGetDefaultTarget(&after);
		ok = R_SUCCEEDED(rc) && (R_FAILED(readback) || after == AudioTarget_Speaker);
		NX2_LOGI(AUDIO, 18015, "audctl active=%d/%#x default=%d/%#x set speaker rc=%#x default=%d/%#x",
			 active, ar, before, br, rc, after, readback);
	} else {
		ok = R_SUCCEEDED(ar) || R_SUCCEEDED(br);
		NX2_LOGI(AUDIO, 18016, "audctl preserved active=%d/%#x default=%d/%#x", active, ar, before, br);
	}
	audctlExit();
	return ok ? 0 : -1;
}

/* Single consumer: startup, then the watch thread (or the serialized
 * message loop if thread creation failed). Bound delayed service retries. */
void nx2h_audio_poll_route(void)
{
	static unsigned attempts;
	static uint64_t retry_at;
	if (__atomic_exchange_n(&route_pending, 0, __ATOMIC_ACQ_REL)) {
		attempts = 3;
		retry_at = 0;
	}
	if (!attempts || nx2h_monotonic_ns() < retry_at)
		return;
	if (!select_speaker())
		attempts = 0;
	else if (--attempts)
		retry_at = nx2h_monotonic_ns() + 500000000ULL;
}

static void aud_drain_released_locked(void)
{
	if (!aud_open)
		return;
	AudioOutBuffer *rel = NULL;
	u32 cnt = 0;
	for (int n = 0; n < AUD_BUFS; n++) {
		Result rc = audoutGetReleasedAudioOutBuffer(&rel, &cnt);
		if (R_FAILED(rc)) {
			aud_last_rc = rc;
			return;
		}
		if (!cnt || !rel)
			return;
		for (int i = 0; i < AUD_BUFS; i++) {
			if (&aud_bufs[i] == rel) {
				aud_queued[i] = 0;
				break;
			}
		}
	}
}

static int aud_prepare_buffers_locked(void)
{
	if (aud_prepared)
		return 0;
	for (int i = 0; i < AUD_BUFS; i++) {
		size_t sz = (AUD_BUF_BYTES + 0xfffu) & ~0xfffu;
		aud_mem[i] = aligned_alloc(0x1000, sz);
		if (!aud_mem[i]) {
			for (int j = 0; j < i; j++) {
				free(aud_mem[j]);
				aud_mem[j] = NULL;
			}
			return -12;
		}
		memset(aud_mem[i], 0, sz);
		aud_bufs[i].next = NULL;
		aud_bufs[i].buffer = aud_mem[i];
		aud_bufs[i].buffer_size = sz;
		aud_bufs[i].data_size = AUD_BUF_BYTES;
		aud_bufs[i].data_offset = 0;
		aud_queued[i] = 0;
	}
	aud_prepared = 1;
	return 0;
}

/* The played counter measures consumption by audout. It does not show
 * whether the applet or the selected output is muted downstream. */
static void aud_log_route_locked(void)
{
#if defined(NX2_DEV_BUILD) && defined(NX2_SWITCH2)
	float main_vol = -1, device_vol = -1, stream_vol = -1;
	Result app = appletGetExpectedMasterVolume(&main_vol, NULL);
	Result stream = audoutGetAudioOutVolume(&stream_vol);
	AudioDeviceName device = {0};
	Result route = auddevInitialize();
	if (R_SUCCEEDED(route)) {
		route = auddevGetActiveAudioDeviceName(&device);
		if (R_SUCCEEDED(route))
			route = auddevGetAudioDeviceOutputVolume(&device, &device_vol);
		auddevExit();
	}
	NX2_LOGI(AUDIO, 18013, "stream=%d%% rc=%#x applet=%d%% rc=%#x device=%.48s vol=%d%% rc=%#x",
		 (int)(100 * stream_vol), stream, (int)(100 * main_vol), app,
		 device.name, (int)(100 * device_vol), route);
#endif
}

static int aud_start_locked(void)
{
	if (aud_open)
		return 0;
	int pr = aud_prepare_buffers_locked();
	if (pr)
		return pr;
	Result rc = audoutInitialize();
	aud_last_rc = (uint32_t)rc;
	if (R_FAILED(rc)) {
		NX2_LOGW(AUDIO, 18001, "audoutInitialize failed: %#x", rc);
		return -19; /* -ENODEV */
	}
	if (audoutGetSampleRate() != AUD_RATE || audoutGetChannelCount() != AUD_CH ||
	    audoutGetPcmFormat() != PcmFormat_Int16) {
		NX2_LOGW(AUDIO, 18002, "audout unsupported native format: rate=%u ch=%u fmt=%d",
			 audoutGetSampleRate(), audoutGetChannelCount(), (int)audoutGetPcmFormat());
		audoutExit();
		return -22;
	}
	rc = audoutStartAudioOut();
	aud_last_rc = (uint32_t)rc;
	if (R_FAILED(rc)) {
		NX2_LOGW(AUDIO, 18003, "audoutStartAudioOut failed: %#x", rc);
		audoutExit();
		return -5;
	}
	rc = audoutSetAudioOutVolume((float)aud_vol_pct / 100.0f);
	if (R_FAILED(rc)) {
		aud_last_rc = rc;
		NX2_LOGW(AUDIO, 18004, "audout volume rc=%#x", rc);
	}
	for (int i = 0; i < AUD_BUFS; i++)
		aud_queued[i] = 0;
	aud_cur_idx = 0;
	aud_cur_fill = 0;
	aud_open = 1;
	NX2_LOGI(AUDIO, 18000, "Switch 2 audout active: 48000 Hz stereo s16le (%d x %u B buffers, vol=%u%%)",
		 AUD_BUFS, AUD_BUF_BYTES, aud_vol_pct);
	return 0;
}

static void aud_close_locked(int restart)
{
	if (aud_open) {
		audoutStopAudioOut();
		bool flushed = false;
		audoutFlushAudioOutBuffers(&flushed);
		/* Wait until Horizon returns ownership of all queued buffers before audoutExit */
		for (int attempt = 0; attempt < (restart ? 4 : 80); attempt++) {
			aud_drain_released_locked();
			int pending = 0;
			for (int i = 0; i < AUD_BUFS; i++) {
				if (!aud_queued[i])
					continue;
				bool owned = true;
				Result rc = audoutContainsAudioOutBuffer(&aud_bufs[i], &owned);
				if (R_SUCCEEDED(rc) && !owned)
					aud_queued[i] = 0;
				else
					pending = 1;
			}
			if (!pending)
				break;
			svcSleepThread(5000000LL);
		}
		audoutExit();
		aud_open = 0;
		aud_cur_fill = 0;
		NX2_LOGI(AUDIO, 18009, "Switch 2 audout closed (%llu stereo frames submitted)",
			 (unsigned long long)aud_frames_played);
	}
}

/* Reopen lazily: no IPC on the applet callback, no device taken for an
 * idle desktop. OnResume and InFocus may arrive in the same message batch.
 * The separate audctl path can restore the route before PCM arrives. */
static int aud_ensure_open_locked(void)
{
	if (__atomic_exchange_n(&aud_resume_pending, 0, __ATOMIC_ACQ_REL)) {
		NX2_LOGI(AUDIO, 18010, "resume: renewing audout (was open=%d)", aud_open);
		aud_close_locked(1);
		aud_retry_at = 0;
	}
	if (aud_open)
		return 0;
	if (nx2h_monotonic_ns() < aud_retry_at)
		return -11;
	int rc = aud_start_locked();
	if (rc)
		aud_retry_at = nx2h_monotonic_ns() + 250000000ULL;
	return rc;
}

static int aud_recover_locked(const char *reason)
{
	NX2_LOGW(AUDIO, 18011, "resetting audout: %s rc=%#x", reason, aud_last_rc);
	aud_close_locked(1);
	aud_retry_at = nx2h_monotonic_ns() + 100000000ULL;
	return -5;
}

static int aud_submit_current_locked(void)
{
	if (aud_cur_fill == 0)
		return 0;
	if (aud_cur_fill < AUD_BUF_BYTES)
		memset((uint8_t *)aud_mem[aud_cur_idx] + aud_cur_fill, 0, AUD_BUF_BYTES - aud_cur_fill);
	aud_bufs[aud_cur_idx].data_size = AUD_BUF_BYTES;
	aud_bufs[aud_cur_idx].data_offset = 0;
	armDCacheFlush(aud_mem[aud_cur_idx], AUD_BUF_BYTES);
	Result rc = audoutAppendAudioOutBuffer(&aud_bufs[aud_cur_idx]);
	aud_last_rc = (uint32_t)rc;
	if (R_FAILED(rc))
		return aud_recover_locked("append");
	aud_queued[aud_cur_idx] = 1;
	aud_frames_played += aud_cur_fill / 4u;
	aud_cur_fill = 0;
	return 0;
}

static int aud_pick_free_buf_locked(void)
{
	/* Four 21 ms buffers. Bound the wait even if the release event
	 * never fires after sleep. Do not block the PipeWire loop for seconds. */
	for (int tries = 0; tries < 25; tries++) {
		aud_drain_released_locked();
		for (int i = 0; i < AUD_BUFS; i++) {
			int idx = (aud_cur_idx + i) % AUD_BUFS;
			if (!aud_queued[idx]) {
				aud_cur_idx = idx;
				return 0;
			}
		}
		if (__atomic_load_n(&aud_resume_pending, __ATOMIC_ACQUIRE))
			break;
		svcSleepThread(2000000LL);
	}
	return aud_recover_locked("no buffer released");
}

long nx2h_audio_open(uint32_t sample_rate, uint32_t channels)
{
	if (!sample_rate || sample_rate > 192000 || (channels != 1 && channels != 2))
		return -22;
	mutexLock(&aud_lock);
	int rc = aud_ensure_open_locked();
	mutexUnlock(&aud_lock);
	return rc;
}

/* The format comes with every call. It was one setting for all: after a
 * program with 44.1 kHz, PipeWire's sound of all others was too slow and too
 * low until the next start (Audacity). */
long nx2h_audio_write(const void *pcm, size_t bytes, uint32_t rate, uint32_t channels)
{
	const uint32_t aud_in_rate = rate ? rate : AUD_RATE, aud_in_ch = channels ? channels : AUD_CH;
	if (!pcm || !bytes)
		return 0;
	mutexLock(&aud_lock);
	int rc = aud_ensure_open_locked();
	if (rc) {
		mutexUnlock(&aud_lock);
		return rc;
	}
	const int16_t *in = (const int16_t *)pcm;
	size_t frame_bytes = (size_t)aud_in_ch * 2u;
	size_t in_frames = bytes / frame_bytes;
	if (!in_frames) {
		mutexUnlock(&aud_lock);
		return 0;
	}

	uint32_t peak = 0;
	if (aud_in_rate == AUD_RATE && aud_in_ch == AUD_CH) {
		/* Fast zero-resample path: 48 kHz stereo s16le */
		const uint8_t *src = (const uint8_t *)pcm;
		size_t left = in_frames * 4u;
		for (size_t i = 0; i < in_frames * 2u; i++) {
			int v = in[i] < 0 ? -in[i] : in[i];
			if ((uint32_t)v > peak) peak = (uint32_t)v;
		}
		while (left > 0) {
			if (aud_queued[aud_cur_idx] && aud_pick_free_buf_locked() != 0)
				break;
			size_t space = AUD_BUF_BYTES - aud_cur_fill;
			size_t take = left < space ? left : space;
			memcpy((uint8_t *)aud_mem[aud_cur_idx] + aud_cur_fill, src, take);
			aud_cur_fill += take;
			src += take;
			left -= take;
			if (aud_cur_fill >= AUD_BUF_BYTES) {
				if (aud_submit_current_locked() != 0)
					break;
				aud_cur_idx = (aud_cur_idx + 1) % AUD_BUFS;
			}
		}
		int aud_error = !aud_open;
		if (peak > aud_peak_abs) aud_peak_abs = peak;
		size_t written = in_frames * 4u - left;
		mutexUnlock(&aud_lock);
		return aud_error ? -5 : (long)written;
	}

	/* Simple linear resampler / mono-to-stereo upmixer for non-48kHz callers */
	uint64_t out_frames = ((uint64_t)in_frames * AUD_RATE + aud_in_rate - 1) / aud_in_rate;
	for (uint64_t o = 0; o < out_frames; o++) {
		if (aud_queued[aud_cur_idx] && aud_pick_free_buf_locked() != 0)
			break;
		size_t si = (size_t)((o * aud_in_rate) / AUD_RATE);
		if (si >= in_frames) si = in_frames - 1;
		int16_t l = (aud_in_ch == 1) ? in[si] : in[si * 2];
		int16_t r = (aud_in_ch == 1) ? in[si] : in[si * 2 + 1];
		int av = l < 0 ? -l : l;
		if ((uint32_t)av > peak) peak = (uint32_t)av;
		av = r < 0 ? -r : r;
		if ((uint32_t)av > peak) peak = (uint32_t)av;
		int16_t *dst = (int16_t *)((uint8_t *)aud_mem[aud_cur_idx] + aud_cur_fill);
		dst[0] = l;
		dst[1] = r;
		aud_cur_fill += 4u;
		if (aud_cur_fill >= AUD_BUF_BYTES) {
			if (aud_submit_current_locked() != 0)
				break;
			aud_cur_idx = (aud_cur_idx + 1) % AUD_BUFS;
		}
	}
	if (peak > aud_peak_abs) aud_peak_abs = peak;
	long result = aud_open ? (long)(in_frames * frame_bytes) : -5;
	mutexUnlock(&aud_lock);
	return result;
}

#if defined(NX2_SWITCH2)
/* Never wait on a pending audio buffer or call audout from the HUD. */
int nx2h_hud_audio(void)
{
	static int last = -1;   /* only the HUD's thread comes here */
	if (mutexTryLock(&aud_lock)) {
		last = aud_open ? AUD_RATE : 0;
		mutexUnlock(&aud_lock);
	}
	return last;   /* busy: a program is just writing */
}
#endif

long nx2h_audio_ctl(int op, void *arg)
{
	mutexLock(&aud_lock);
	long ret = 0;
	switch (op) {
	case NX2_AUDIO_OP_INFO: {
		struct nx2_audio_info *info = arg;
		if (!info) { ret = -22; break; }
		memset(info, 0, sizeof(*info));
		if (aud_open) {
			aud_log_route_locked();
			u64 played = 0;
			Result rc = audoutGetAudioOutPlayedSampleCount(&played);
			NX2_LOGI(AUDIO, 18012, "audout played=%llu rc=%#x submitted=%llu",
				 (unsigned long long)played, rc, (unsigned long long)aud_frames_played);
		}
		info->abi_version = 1;
		info->available = 1;
		info->active = (uint32_t)aud_open;
		info->sample_rate = AUD_RATE;
		info->channels = AUD_CH;
		info->volume_pct = aud_vol_pct;
		info->last_rc = aud_last_rc;
		info->peak_abs = aud_peak_abs;
		info->frames_played = aud_frames_played;
		snprintf(info->backend, sizeof(info->backend), "Horizon audout (Switch 2 Speaker/HDMI/BT-Audio)");
		break;
	}
	case NX2_AUDIO_OP_SETVOL: {
		uint32_t v = arg ? *(uint32_t *)arg : 100;
		if (v > 100) v = 100;
		aud_vol_pct = v;
		if (aud_open)
			audoutSetAudioOutVolume((float)v / 100.0f);
		break;
	}
	case NX2_AUDIO_OP_FLUSH:
		if (aud_open && aud_cur_fill > 0) {
			if (!aud_queued[aud_cur_idx] || aud_pick_free_buf_locked() == 0) {
				ret = aud_submit_current_locked();
				if (!ret)
					aud_cur_idx = (aud_cur_idx + 1) % AUD_BUFS;
			}
		}
		break;
	case NX2_AUDIO_OP_CLOSE:
		aud_close_locked(0);
		break;
	default:
		ret = -22;
		break;
	}
	mutexUnlock(&aud_lock);
	return ret;
}

void nx2h_audio_fini(void)
{
	mutexLock(&aud_lock);
	aud_close_locked(0);
	if (aud_prepared) {
		for (int i = 0; i < AUD_BUFS; i++) {
			if (!aud_queued[i] && aud_mem[i]) {
				free(aud_mem[i]);
				aud_mem[i] = NULL;
			}
		}
		aud_prepared = 0;
	}
	mutexUnlock(&aud_lock);
}
