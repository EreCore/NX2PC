/* SPDX-License-Identifier: GPL-2.0-or-later
 * Sandbox (sim / host) hardware bridge for Audio, WLAN and Bluetooth.
 * Verifies the exact same guest syscalls, ALSA plugin, and CLI tools under QEMU.
 */
#include <arpa/inet.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nx2hw.h"
#include "nx2diag.h"
#include "nx2host.h"

static pthread_mutex_t hw_lock = PTHREAD_MUTEX_INITIALIZER;
static int sim_aud_open;
static uint32_t sim_aud_vol = 100;
static uint32_t sim_aud_peak;
static uint64_t sim_aud_frames;

void nx2h_hw_fini(void)
{
	pthread_mutex_lock(&hw_lock);
	if (sim_aud_open) {
		NX2_LOGI(AUDIO, 18009, "sim audio closed (%llu frames, peak=%u)",
			 (unsigned long long)sim_aud_frames, sim_aud_peak);
		sim_aud_open = 0;
	}
	pthread_mutex_unlock(&hw_lock);
}

long nx2h_audio_open(uint32_t sample_rate, uint32_t channels)
{
	if (!sample_rate || sample_rate > 192000 || (channels != 1 && channels != 2))
		return -22;
	pthread_mutex_lock(&hw_lock);
	if (!sim_aud_open) {
		sim_aud_open = 1;
		NX2_LOGI(AUDIO, 18000, "sim audio sink open (%u Hz, %u ch)", sample_rate, channels);
	}
	pthread_mutex_unlock(&hw_lock);
	return 0;
}

long nx2h_audio_write(const void *pcm, size_t bytes, uint32_t rate, uint32_t channels)
{
	(void)rate;
	if (!pcm || !bytes)
		return 0;
	pthread_mutex_lock(&hw_lock);
	if (!sim_aud_open)
		sim_aud_open = 1;
	const int16_t *s = (const int16_t *)pcm;
	size_t nsamples = bytes / 2u;
	uint32_t peak = 0;
	for (size_t i = 0; i < nsamples; i++) {
		int v = s[i] < 0 ? -s[i] : s[i];
		if ((uint32_t)v > peak)
			peak = (uint32_t)v;
	}
	if (peak > sim_aud_peak)
		sim_aud_peak = peak;
	size_t frame_bytes = (size_t)(channels ? channels : 2u) * 2u;
	if (frame_bytes)
		sim_aud_frames += bytes / frame_bytes;
	pthread_mutex_unlock(&hw_lock);
	return (long)bytes;
}

long nx2h_audio_ctl(int op, void *arg)
{
	pthread_mutex_lock(&hw_lock);
	long ret = 0;
	switch (op) {
	case NX2_AUDIO_OP_INFO: {
		struct nx2_audio_info *info = arg;
		if (!info) { ret = -22; break; }
		memset(info, 0, sizeof(*info));
		info->abi_version = 1;
		info->available = 1;
		info->active = (uint32_t)sim_aud_open;
		info->sample_rate = 48000;
		info->channels = 2;
		info->volume_pct = sim_aud_vol;
		info->peak_abs = sim_aud_peak;
		info->frames_played = sim_aud_frames;
		snprintf(info->backend, sizeof(info->backend), "NX2 SimAudio (48kHz Stereo PCM Sink)");
		break;
	}
	case NX2_AUDIO_OP_SETVOL: {
		uint32_t v = arg ? *(uint32_t *)arg : 100;
		if (v > 100) v = 100;
		sim_aud_vol = v;
		break;
	}
	case NX2_AUDIO_OP_FLUSH:
		break;
	case NX2_AUDIO_OP_CLOSE:
		sim_aud_open = 0;
		break;
	default:
		ret = -22;
		break;
	}
	pthread_mutex_unlock(&hw_lock);
	return ret;
}

long nx2h_net_ctl(int op, void *arg)
{
	if (op == NX2_NET_OP_STATUS) {
		struct nx2_net_status *st = arg;
		if (!st)
			return -22;
		memset(st, 0, sizeof(*st));
		st->abi_version = 1;
		st->guest_net_up = (uint32_t)nx2h_net_ready();
		st->conn_type = 1;
		st->conn_status = getenv("NX2SIM_NO_NET") ? 0u : 4u;
		st->wifi_bars = st->conn_status == 4u ? 3u : 0u;
		st->rssi_dbm = st->conn_status == 4u ? -48 : 0;
		st->wireless_on = 1;
		st->ip_addr = inet_addr("10.0.2.15");
		st->subnet_mask = inet_addr("255.255.255.0");
		st->gateway = inet_addr("10.0.2.2");
		st->dns1 = inet_addr("10.0.2.3");
		snprintf(st->ssid, sizeof(st->ssid), "SimSwitch2-WiFi");
		snprintf(st->profile_name, sizeof(st->profile_name), "Sandbox-NAT");
		snprintf(st->note, sizeof(st->note), "Sandbox network bridge (virtio-net/NAT)");
		return 0;
	}
	if (op == NX2_NET_OP_PROFILES) {
		struct nx2_wifi_profile_list *pl = arg;
		if (!pl)
			return -22;
		memset(pl, 0, sizeof(*pl));
		pl->count = 1;
		pl->items[0].conn_type = 1;
		pl->items[0].auth = 6;
		pl->items[0].enc = 4;
		snprintf(pl->items[0].name, sizeof(pl->items[0].name), "Sandbox-NAT");
		snprintf(pl->items[0].ssid, sizeof(pl->items[0].ssid), "SimSwitch2-WiFi");
		return 0;
	}
	if (op == NX2_NET_OP_CONNECT || op == NX2_NET_OP_APPLET)
		return 0;
	return -22;
}

long nx2h_bt_ctl(int op, void *arg)
{
	if (op == NX2_BT_OP_STATUS) {
		struct nx2_bt_status *st = arg;
		if (!st)
			return -22;
		memset(st, 0, sizeof(*st));
		st->abi_version = 1;
		st->hid_controllers = 1;
		st->hid_kb_present = 1;
		st->hid_mouse_present = 1;
		st->btmu_available = 1;
		snprintf(st->note, sizeof(st->note), "Sandbox Bluetooth bridge (HID + simulated btm:u BLE)");
		return 0;
	}
	if (op == NX2_BT_OP_SCAN) {
		struct nx2_bt_scan_result *sr = arg;
		if (!sr)
			return -22;
		memset(sr, 0, sizeof(*sr));
		sr->count = 1;
		sr->items[0].addr[0] = 0x98;
		sr->items[0].addr[1] = 0xb6;
		sr->items[0].addr[2] = 0xe9;
		sr->items[0].addr[3] = 0x06;
		sr->items[0].addr[4] = 0x02;
		sr->items[0].addr[5] = 0x01;
		sr->items[0].rssi = -54;
		snprintf(sr->items[0].name, sizeof(sr->items[0].name), "Switch2-ProCon-Sim");
		return 0;
	}
	return -22;
}

static uint32_t sim_kbd_present;
static uint32_t sim_kbd_events;
static uint32_t sim_mouse_present = 1;
static uint32_t sim_mouse_events;
static uint32_t sim_touch_events;

void nx2h_net_keepalive_start(void) {}

void nx2h_input_note_usb_kbd(int present, uint32_t events_delta)
{
	if (present)
		sim_kbd_present = 1;
	sim_kbd_events += events_delta;
}

void nx2h_input_note_usb_mouse(int present, uint32_t events_delta)
{
	sim_mouse_present = present ? 1u : 0u;
	sim_mouse_events += events_delta;
}

void nx2h_input_note_touch(uint32_t events_delta)
{
	sim_touch_events += events_delta;
}

long nx2h_input_status(struct nx2_input_status *out)
{
	if (!out)
		return -22;
	memset(out, 0, sizeof(*out));
	out->abi_version = 1;
	const char *env_kbd = getenv("NX2SIM_USB_KBD");
	uint32_t kbd = env_kbd ? (uint32_t)(atoi(env_kbd) != 0) : sim_kbd_present;
	out->usb_kbd_present = kbd;
	out->usb_kbd_events = sim_kbd_events;
	out->usb_mouse_present = sim_mouse_present;
	out->usb_mouse_events = sim_mouse_events;
	out->controllers = 1;
	out->touch_events = sim_touch_events;
	snprintf(out->note, sizeof(out->note), "Sandbox HID (kbd=%u mouse=%u)", kbd, sim_mouse_present);
	return 0;
}

static int valid_diag_filename(const char *name)
{
	if (!name || !*name)
		return 0;
	size_t n = 0;
	for (const char *p = name; *p; p++, n++) {
		unsigned char c = (unsigned char)*p;
		if (n >= 96)
			return 0;
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
			return 0;
	}
	if (name[0] == '.' || strstr(name, "..") != NULL)
		return 0;
	return 1;
}

long nx2h_diag_save(const char *filename, const void *data, size_t len)
{
	if (!valid_diag_filename(filename) || (!data && len > 0) || len > (512u * 1024u))
		return -22;
	const char *dir = nx2h_diag_dir();
	if (!dir || !*dir)
		return -5;
	char path[384], tmp[400];
	snprintf(path, sizeof(path), "%s/%s", dir, filename);
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f)
		return -5;
	size_t w = len ? fwrite(data, 1, len, f) : 0;
	fflush(f);
	fclose(f);
	if (w != len) {
		remove(tmp);
		return -5;
	}
	if (rename(tmp, path) != 0) {
		remove(tmp);
		return -5;
	}
	NX2_LOGI(BOOT, 2450, "saved diagnostic report %s (%zu B)", path, len);
	return (long)len;
}

/* ---- performance overlay (sandbox): process CPU time, no audio/network ---- */
#include <time.h>
#include <unistd.h>
#include "nx2hud.h"
int nx2h_hud_audio(void) { return -1; }
int nx2h_hud_network(void) { return -1; }
int nx2h_hud_cpu(uint64_t now, int *per_core)
{
	static uint64_t last_now, last_cpu;
	struct timespec ts;
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
	uint64_t cpu = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
	uint64_t elapsed = now - last_now, used = cpu - last_cpu;
	int first = !last_now;
	last_now = now;
	last_cpu = cpu;
	if (per_core)
		for (int k = 0; k < 8; k++)
			per_core[k] = -1;
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	if (first || !elapsed || n < 1)
		return -1;
	double load = 100.0 * used / elapsed / n;
	return load > 100 ? 100 : (int)(load + 0.5);
}
