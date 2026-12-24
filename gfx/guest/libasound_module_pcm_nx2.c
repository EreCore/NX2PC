/* SPDX-License-Identifier: GPL-2.0-or-later
 * libasound_module_pcm_nx2.so - ALSA external PCM ioplug plugin for NX2Linux.
 *
 * Bridges standard Linux ALSA audio (aplay, SDL2, Firefox ALSA, Qt Multimedia,
 * GStreamer) straight into Nintendo Switch 2's Horizon audout (48 kHz stereo
 * s16le) via NX2_SYS_AUDIO_OPEN / WRITE / CTL with zero background daemon.
 */
#define _GNU_SOURCE
#define PIC 1
#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <poll.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#define NX2_SYS_AUDIO_OPEN  0x4e5820L
#define NX2_SYS_AUDIO_WRITE 0x4e5821L
#define NX2_SYS_AUDIO_CTL   0x4e5822L
#define NX2_AUDIO_OP_FLUSH  2

struct nx2_pcm {
	snd_pcm_ioplug_t io;
	snd_pcm_uframes_t hw_ptr;
	int running;
	uint64_t start_ns;
	uint64_t frames_sent;
};

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int nx2_pcm_start(snd_pcm_ioplug_t *io)
{
	struct nx2_pcm *p = io->private_data;
	p->running = 1;
	p->start_ns = mono_ns();
	return 0;
}

static int nx2_pcm_stop(snd_pcm_ioplug_t *io)
{
	struct nx2_pcm *p = io->private_data;
	p->running = 0;
	syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_FLUSH, NULL);
	return 0;
}

static snd_pcm_sframes_t nx2_pcm_pointer(snd_pcm_ioplug_t *io)
{
	struct nx2_pcm *p = io->private_data;
	return (snd_pcm_sframes_t)(p->hw_ptr % io->buffer_size);
}

static int nx2_pcm_prepare(snd_pcm_ioplug_t *io)
{
	struct nx2_pcm *p = io->private_data;
	p->hw_ptr = 0;
	p->frames_sent = 0;
	p->running = 0;
	long rc = syscall(NX2_SYS_AUDIO_OPEN, (long)io->rate, (long)io->channels);
	return rc < 0 ? (int)rc : 0;
}

static snd_pcm_sframes_t nx2_pcm_transfer(snd_pcm_ioplug_t *io,
					  const snd_pcm_channel_area_t *areas,
					  snd_pcm_uframes_t offset,
					  snd_pcm_uframes_t size)
{
	struct nx2_pcm *p = io->private_data;
	if (!size)
		return 0;
	const uint8_t *base = (const uint8_t *)areas[0].addr + (areas[0].first / 8u);
	size_t frame_bytes = (size_t)io->channels * 2u;
	const uint8_t *src = base + (size_t)offset * frame_bytes;
	size_t bytes = (size_t)size * frame_bytes;
	long written = syscall(NX2_SYS_AUDIO_WRITE, src, bytes);
	if (written < 0)
		return (snd_pcm_sframes_t)written;
	snd_pcm_uframes_t frames = (snd_pcm_uframes_t)((size_t)written / frame_bytes);
	p->hw_ptr += frames;
	p->frames_sent += frames;
	return (snd_pcm_sframes_t)frames;
}

static int nx2_pcm_drain(snd_pcm_ioplug_t *io)
{
	(void)io;
	syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_FLUSH, NULL);
	return 0;
}

/* There is always room: a transfer waits by itself until the console takes
 * the sound. Programs that poll before they write have to hear that. The
 * module had no descriptor to poll, and they waited for ever (PortAudio). */
static int nx2_pcm_poll_revents(snd_pcm_ioplug_t *io, struct pollfd *pfd, unsigned int n, unsigned short *revents)
{
	(void)io;
	*revents = n && (pfd[0].revents & (POLLERR | POLLNVAL)) ? POLLERR : POLLOUT;
	return 0;
}

static int nx2_pcm_close(snd_pcm_ioplug_t *io)
{
	struct nx2_pcm *p = io->private_data;
	syscall(NX2_SYS_AUDIO_CTL, NX2_AUDIO_OP_FLUSH, NULL);
	close(io->poll_fd);
	free(p);
	return 0;
}

static const snd_pcm_ioplug_callback_t nx2_pcm_cb = {
	.start = nx2_pcm_start,
	.stop = nx2_pcm_stop,
	.pointer = nx2_pcm_pointer,
	.transfer = nx2_pcm_transfer,
	.prepare = nx2_pcm_prepare,
	.drain = nx2_pcm_drain,
	.close = nx2_pcm_close,
	.poll_revents = nx2_pcm_poll_revents,
};

SND_PCM_PLUGIN_DEFINE_FUNC(nx2)
{
	(void)root;
	(void)conf;
	if (stream != SND_PCM_STREAM_PLAYBACK)
		return -EINVAL;
	struct nx2_pcm *p = calloc(1, sizeof(*p));
	if (!p)
		return -ENOMEM;
	p->io.version = SND_PCM_IOPLUG_VERSION;
	p->io.name = "NX2Linux Switch 2 Audio (audout)";
	p->io.callback = &nx2_pcm_cb;
	p->io.private_data = p;
	p->io.poll_fd = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
	p->io.poll_events = POLLIN;
	if (p->io.poll_fd < 0) {
		free(p);
		return -errno;
	}

	int err = snd_pcm_ioplug_create(&p->io, name, stream, mode);
	if (err < 0) {
		close(p->io.poll_fd);
		free(p);
		return err;
	}
	static const unsigned int accesses[] = {
		SND_PCM_ACCESS_RW_INTERLEAVED,
		SND_PCM_ACCESS_MMAP_INTERLEAVED,
	};
	static const unsigned int formats[] = { SND_PCM_FORMAT_S16_LE };
	snd_pcm_ioplug_set_param_list(&p->io, SND_PCM_IOPLUG_HW_ACCESS, 2, accesses);
	snd_pcm_ioplug_set_param_list(&p->io, SND_PCM_IOPLUG_HW_FORMAT, 1, formats);
	snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_CHANNELS, 1, 2);
	snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_RATE, 8000, 48000);
	snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_PERIOD_BYTES, 1024, 16384);
	snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_PERIODS, 2, 16);

	*pcmp = p->io.pcm;
	return 0;
}

SND_PCM_PLUGIN_SYMBOL(nx2);
