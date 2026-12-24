/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include "nx2hw.h"
#include "nx2host.h"
#include "../../horizon/resume.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static int opened, started, opens, closes, fail_init, fail_start, fail_append, stalled;
static float volume;
static uint64_t now;
static AudioOutBuffer *pending[4];
static int count;

uint64_t nx2h_monotonic_ns(void) { return now; }
void svcSleepThread(int64_t ns) { now += ns; }

static AudioTarget active = AudioTarget_Tv, target = AudioTarget_Tv;
static int controls, sessions, sets, deny, fail_set, fail_query;

Result audctlInitialize(void)
{
	controls++;
	if (deny)
		return 4;
	CHECK(!sessions);
	sessions++;
	return 0;
}
void audctlExit(void) { CHECK(sessions == 1); sessions--; }
Result audctlGetActiveOutputTarget(AudioTarget *out)
{
	CHECK(sessions);
	if (fail_query)
		return 5;
	*out = active;
	return 0;
}
Result audctlGetDefaultTarget(AudioTarget *out)
{
	CHECK(sessions);
	if (fail_query)
		return 6;
	*out = target;
	return 0;
}
Result audctlSetDefaultTarget(AudioTarget t, u64 fade_in, u64 fade_out)
{
	CHECK(sessions && t == AudioTarget_Speaker && !fade_in && !fade_out);
	sets++;
	if (fail_set)
		return 7;
	target = t;
	return 0;
}

static void test_route(void)
{
	nx2h_audio_poll_route();
	nx2h_audio_poll_route();
	CHECK(controls == 1 && sets == 1 && target == AudioTarget_Speaker && !sessions && !opens);
	active = AudioTarget_Speaker;
	nx2h_audio_resume();
	nx2h_audio_resume();
	CHECK(sets == 1);
	nx2h_audio_poll_route();
	CHECK(sets == 2 && !opens);
	const AudioTarget keep[] = {AudioTarget_Bluetooth, AudioTarget_Headphone, AudioTarget_UsbOutputDevice};
	for (unsigned i = 0; i < 3; i++) {
		active = keep[i];
		nx2h_audio_resume();
		nx2h_audio_poll_route();
		CHECK(sets == 2 && !sessions);
	}
	fail_query = 1;
	nx2h_audio_resume();
	nx2h_audio_poll_route();
	CHECK(sets == 2 && !sessions);
	fail_query = 0;
	deny = 1;
	int baseline = controls;
	nx2h_audio_resume();
	for (int i = 0; i < 7; i++) {
		nx2h_audio_poll_route();
		now += 500000000;
	}
	CHECK(controls == baseline + 3 && !sessions && !opens);
	deny = 0;
	active = target = AudioTarget_Tv;
	fail_set = 1;
	nx2h_audio_resume();
	nx2h_audio_poll_route();
	nx2h_audio_poll_route();
	CHECK(sets == 3 && !sessions && target == AudioTarget_Tv);
	fail_set = 0;
	now += 500000000;
	nx2h_audio_poll_route();
	CHECK(sets == 4 && !sessions && target == AudioTarget_Speaker && !opens);
}

Result audoutInitialize(void)
{
	CHECK(!opened);
	if (fail_init)
		return 1;
	opens++;
	opened = 1;
	return 0;
}
Result audoutStartAudioOut(void)
{
	CHECK(opened && !started);
	if (fail_start)
		return 2;
	started = 1;
	return 0;
}
Result audoutSetAudioOutVolume(float v) { CHECK(started); volume = v; return 0; }
Result audoutGetReleasedAudioOutBuffer(AudioOutBuffer **buf, u32 *n)
{
	*n = count && !stalled;
	*buf = *n ? pending[--count] : NULL;
	return 0;
}
Result audoutAppendAudioOutBuffer(AudioOutBuffer *buf)
{
	CHECK(started && count < 4 && buf->data_size == 4096);
	for (int i = 0; i < count; i++)
		CHECK(buf != pending[i]);
	if (fail_append)
		return 3;
	pending[count++] = buf;
	return 0;
}
Result audoutContainsAudioOutBuffer(AudioOutBuffer *buf, bool *owned)
{
	*owned = false;
	for (int i = 0; i < count; i++)
		*owned |= buf == pending[i];
	return 0;
}
Result audoutGetAudioOutPlayedSampleCount(u64 *played) { *played = 0; return 0; }
Result audoutStopAudioOut(void) { CHECK(started); started = 0; return 0; }
Result audoutFlushAudioOutBuffers(bool *flushed) { count = 0; *flushed = true; return 0; }
void audoutExit(void)
{
	CHECK(opened && !started && !count);
	opened = 0;
	closes++;
	volume = 0;
}

int main(void)
{
	int16_t pcm[2048] = {0, 1234};
	struct nx2_audio_info info;
	uint32_t vol = 37;
	test_route();
	CHECK(!nx2_resume_gap(100, 200000100));
	CHECK(!nx2_resume_gap(200, 100));
	CHECK(!nx2_resume_gap(0, 1999999999));
	CHECK(nx2_resume_gap(45000000000ULL, 65318000000ULL));
	nx2h_audio_resume();
	CHECK(!opens);
	CHECK(!nx2h_audio_ctl(NX2_AUDIO_OP_SETVOL, &vol));
	CHECK(!nx2h_audio_open(48000, 2));
	CHECK(nx2h_audio_write(pcm, sizeof pcm, 48000, 2) == sizeof pcm);
	CHECK(nx2h_audio_write(pcm, 48, 48000, 2) == 48);
	nx2h_audio_resume();
	nx2h_audio_resume();
	CHECK(opens == 1 && closes == 0);
	CHECK(nx2h_audio_write(pcm, sizeof pcm, 48000, 2) == sizeof pcm);
	CHECK(opens == 2 && closes == 1 && count == 1 && volume == 0.37f);
	CHECK(!nx2h_audio_ctl(NX2_AUDIO_OP_INFO, &info));
	CHECK(info.peak_abs == 1234 && info.frames_played == 2048);
	/* A late service after resume must not spin or stay permanently closed. */
	fail_init = 1;
	nx2h_audio_resume();
	CHECK(nx2h_audio_write(pcm, sizeof pcm, 48000, 2) < 0 && !opened);
	fail_init = 0;
	CHECK(nx2h_audio_write(pcm, sizeof pcm, 48000, 2) < 0 && !opened);
	now += 250000000;
	fail_start = 1;
	CHECK(nx2h_audio_write(pcm, sizeof pcm, 48000, 2) < 0 && !opened);
	fail_start = 0;
	now += 250000000;
	CHECK(nx2h_audio_write(pcm, sizeof pcm, 48000, 2) == sizeof pcm && volume == 0.37f);
	stalled = 1;
	for (int i = 0; i < 3; i++)
		CHECK(nx2h_audio_write(pcm, sizeof pcm, 48000, 2) == sizeof pcm);
	uint64_t before = now;
	CHECK(nx2h_audio_write(pcm, sizeof pcm, 48000, 2) < 0 && !opened && now - before < 100000000);
	stalled = 0;
	now += 100000000;
	fail_append = 1;
	CHECK(nx2h_audio_write(pcm, sizeof pcm, 48000, 2) < 0 && !opened);
	fail_append = 0;
	now += 100000000;
	CHECK(nx2h_audio_write(pcm, sizeof pcm, 48000, 2) == sizeof pcm && count == 1);
	/* Another program opens the sound with 44.1 kHz, mono: the first one's
	 * sound still goes out as it is, the other's in 48 kHz stereo. */
	int16_t tone[2048];
	for (int i = 0; i < 2048; i++)
		tone[i] = (int16_t)(i * 7 % 3000);
	CHECK(!nx2h_audio_open(44100, 1));
	CHECK(nx2h_audio_write(tone, sizeof tone, 48000, 2) == sizeof tone && !memcmp(pending[count - 1]->buffer, tone, sizeof tone));
	CHECK(nx2h_audio_write(tone, sizeof tone, 0, 0) == sizeof tone && !memcmp(pending[count - 1]->buffer, tone, sizeof tone));
	CHECK(!nx2h_audio_ctl(NX2_AUDIO_OP_INFO, &info));
	uint64_t frames = info.frames_played;
	for (int i = 0; i < 45; i++)   /* 45 * 980 samples = one second, 48000 frames */
		CHECK(nx2h_audio_write(tone, 980 * 2, 44100, 1) == 980 * 2);
	CHECK(!nx2h_audio_ctl(NX2_AUDIO_OP_FLUSH, NULL) && !nx2h_audio_ctl(NX2_AUDIO_OP_INFO, &info));
	CHECK(info.frames_played - frames >= 48000 && info.frames_played - frames < 48000 + 1024);
	nx2h_audio_fini();
	nx2h_audio_resume();
	CHECK(!opened && opens == closes);
	return 0;
}
