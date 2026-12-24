/* SPDX-License-Identifier: GPL-2.0-or-later
 * recprobe <device>...: what a program does that looks for a microphone. It
 * opens each ALSA device for recording and prepares it; there is none here,
 * so an error has to come, and soon. Then it plays, which has to work: once
 * by writing, once as PortAudio does it, waiting with poll for room. */
#include <alsa/asoundlib.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000; }
static void *watch(void *a) { sleep(10); printf("FAIL %s: no answer after 10 s\nRECPROBE-ERROR\n", *(const char **)a); fflush(stdout); _exit(1); }

static int try_dev(const char *dev, snd_pcm_stream_t dir)
{
	snd_pcm_t *p = NULL;
	int r = snd_pcm_open(&p, dev, dir, 0);
	if (r < 0)
		return r;
	r = snd_pcm_set_params(p, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 200000);
	if (!r && dir == SND_PCM_STREAM_PLAYBACK) {
		static int16_t tone[4800 * 2];
		for (int i = 0; i < 4800; i++)
			tone[2 * i] = tone[2 * i + 1] = (int16_t)(i / 24 % 2 ? 1500 : -1500);
		for (int i = 0; i < 5 && r >= 0; i++)
			r = (int)snd_pcm_writei(p, tone, 4800);
		if (r >= 0)
			r = snd_pcm_drain(p);
	}
	snd_pcm_close(p);
	return r;
}

static int polled(const char *dev)
{
	static int16_t tone[16384 * 2];
	struct pollfd fd[8];
	snd_pcm_uframes_t buffer = 0, period = 0;
	snd_pcm_t *p = NULL;
	int r = snd_pcm_open(&p, dev, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK), written = 0;
	if (r < 0)
		return r;
	r = snd_pcm_set_params(p, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 100000);
	if (r >= 0)
		r = snd_pcm_get_params(p, &buffer, &period);   /* whole periods: only a full buffer starts the sound */
	if (period > 16384)
		r = -EINVAL;
	int n = r < 0 ? 0 : snd_pcm_poll_descriptors(p, fd, 8);
	for (int i = 0; r >= 0 && n > 0 && i < 400 && written < 24000; i++) {
		unsigned short ev = 0;
		if (poll(fd, (nfds_t)n, 1000) <= 0) {
			r = -ETIMEDOUT;
			break;
		}
		snd_pcm_poll_descriptors_revents(p, fd, (unsigned)n, &ev);
		if (!(ev & POLLOUT))
			continue;
		snd_pcm_sframes_t w = snd_pcm_writei(p, tone, period);
		if (w > 0)
			written += (int)w;
		else if (w != -EAGAIN)
			r = (int)w;
	}
	snd_pcm_close(p);
	return r < 0 ? r : written >= 24000 ? 0 : -EIO;
}

int main(int argc, char **argv)
{
	int bad = 0;
	const char *at = "start";
	pthread_t t;
	pthread_create(&t, NULL, watch, &at);
	for (int i = 1; i < argc; i++) {
		at = argv[i];
		long t0 = now_ms();
		int r = try_dev(at, SND_PCM_STREAM_CAPTURE);
		bad += r >= 0;
		printf("%s %s records: %s, %ld ms\n", r < 0 ? "ok  " : "FAIL", at, snd_strerror(r), now_ms() - t0);
		t0 = now_ms();
		r = try_dev(at, SND_PCM_STREAM_PLAYBACK);
		bad += r < 0;
		printf("%s %s plays: %s, %ld ms\n", r < 0 ? "FAIL" : "ok  ", at, snd_strerror(r), now_ms() - t0);
		t0 = now_ms();
		r = polled(at);
		bad += r < 0;
		printf("%s %s plays with poll: %s, %ld ms\n", r < 0 ? "FAIL" : "ok  ", at, snd_strerror(r), now_ms() - t0);
		fflush(stdout);
	}
	printf("RECPROBE-%s\n", bad ? "ERROR" : "OK");
	return bad != 0;
}
