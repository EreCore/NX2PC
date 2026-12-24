/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2-audio - Switch 2 audio status, volume, test chime, and PipeWire FIFO sink.
 *
 * Usage:
 *   nx2-audio info
 *   nx2-audio vol [0-100]
 *   nx2-audio test          (plays 440 Hz stereo chime via ALSA default -> audout)
 *   nx2-audio --daemon      (bridges /run/nx2linux/audio.fifo -> Switch 2 audout)
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../host/include/nx2hw.h"

static volatile sig_atomic_t stop_flag;
static void on_sig(int s) { (void)s; stop_flag = 1; }

static int cmd_info(void)
{
	struct nx2_audio_info ai;
	memset(&ai, 0, sizeof(ai));
	if (syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_INFO, &ai) != 0) {
		fprintf(stderr, "nx2-audio: audio bridge syscall failed\n");
		return 1;
	}
	printf("backend=%s\navailable=%u\nactive=%u\nsample_rate=%u\nchannels=%u\nvolume=%u%%\nframes_played=%llu\npeak=%u\nlast_rc=%#x\n",
	       ai.backend, ai.available, ai.active, ai.sample_rate, ai.channels,
	       ai.volume_pct, (unsigned long long)ai.frames_played, ai.peak_abs, ai.last_rc);
	return 0;
}

static int cmd_vol(int argc, char **argv)
{
	if (argc >= 3) {
		int v = atoi(argv[2]);
		if (v < 0) v = 0;
		if (v > 100) v = 100;
		uint32_t uv = (uint32_t)v;
		if (syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_SETVOL, &uv) != 0)
			return 1;
		printf("volume=%u%%\n", uv);
		return 0;
	}
	struct nx2_audio_info ai;
	if (syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_INFO, &ai) != 0)
		return 1;
	printf("volume=%u%%\n", ai.volume_pct);
	return 0;
}

static int cmd_test(void)
{
	snd_pcm_t *pcm = NULL;
	int err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
	if (err < 0) {
		fprintf(stderr, "nx2-audio: snd_pcm_open(default) failed: %s\n", snd_strerror(err));
		return 1;
	}
	err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
				 2, 48000, 1, 100000);
	if (err < 0) {
		fprintf(stderr, "nx2-audio: snd_pcm_set_params failed: %s\n", snd_strerror(err));
		snd_pcm_close(pcm);
		return 2;
	}
	const int total_frames = 14400; /* 0.30 s @ 48 kHz */
	int16_t buf[1024 * 2];
	int pos = 0;
	while (pos < total_frames) {
		int n = total_frames - pos;
		if (n > 1024) n = 1024;
		for (int i = 0; i < n; i++) {
			double t = (double)(pos + i) / 48000.0;
			double env = (pos + i < 1200) ? ((double)(pos + i) / 1200.0)
				   : (pos + i > total_frames - 2400) ? ((double)(total_frames - (pos + i)) / 2400.0)
				   : 1.0;
			double f = (pos + i < total_frames / 2) ? 440.0 : 554.37; /* A4 -> C#5 chime */
			int16_t s = (int16_t)(sin(2.0 * 3.141592653589793 * f * t) * 12000.0 * env);
			buf[i * 2] = s;
			buf[i * 2 + 1] = s;
		}
		snd_pcm_sframes_t w = snd_pcm_writei(pcm, buf, (snd_pcm_uframes_t)n);
		if (w < 0) {
			fprintf(stderr, "nx2-audio: snd_pcm_writei failed: %s\n", snd_strerror((int)w));
			snd_pcm_close(pcm);
			return 3;
		}
		pos += (int)w;
	}
	snd_pcm_drain(pcm);
	snd_pcm_close(pcm);

	struct nx2_audio_info ai;
	memset(&ai, 0, sizeof(ai));
	syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_INFO, &ai);
	printf("OK played=%d frames via ALSA->%s (total_frames=%llu peak=%u)\n",
	       total_frames, ai.backend, (unsigned long long)ai.frames_played, ai.peak_abs);
	return (ai.frames_played >= (uint64_t)total_frames && ai.peak_abs > 1000) ? 0 : 4;
}

static int cmd_daemon(void)
{
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);
	mkdir("/run/nx2linux", 0755);
	const char *fifo = "/run/nx2linux/audio.fifo";
	unlink(fifo);
	if (mkfifo(fifo, 0666) != 0 && errno != EEXIST) {
		perror("mkfifo");
		return 1;
	}
	int fd = open(fifo, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		perror("open fifo");
		return 1;
	}
	uint8_t buf[4096];
	int opened = 0;
	int idle_ticks = 0;
	while (!stop_flag) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, 500);
		if (pr > 0 && (pfd.revents & POLLIN)) {
			ssize_t n = read(fd, buf, sizeof(buf));
			if (n > 0) {
				if (!opened) {
					if (syscall(NX2_SYS_AUDIO_OPEN, 48000, 2) == 0)
						opened = 1;
				}
				if (opened)
					syscall(NX2_SYS_AUDIO_WRITE, buf, (size_t)n);
				idle_ticks = 0;
			}
		} else if (opened) {
			if (++idle_ticks >= 10) { /* 5 s silence -> release audout cleanly */
				syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_CLOSE, NULL);
				opened = 0;
				idle_ticks = 0;
			}
		}
	}
	if (opened)
		syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_CLOSE, NULL);
	close(fd);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "--daemon"))
		return cmd_daemon();
	if (argc >= 2 && !strcmp(argv[1], "test"))
		return cmd_test();
	if (argc >= 2 && !strcmp(argv[1], "vol"))
		return cmd_vol(argc, argv);
	return cmd_info();
}
