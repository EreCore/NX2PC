/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2hw - Host hardware driver bridge (Audio, WLAN/Network, Bluetooth).
 *
 * Switch 2 (host/horizon/audio.c and hw_horizon.c):
 *   - Audio:     Horizon audout (48 kHz stereo s16le, 0x1000-aligned buffers,
 *                lazy acquire + safe drain on shutdown)
 *   - WLAN/Net:  Horizon nifm:u (SSID, signal bars, IP/DNS, saved profiles,
 *                Horizon NetConnect applet) + wlan:inf (RSSI if permitted)
 *   - Bluetooth: Horizon hid (BT controllers/keyboards/mice) + btm:u (BLE scan
 *                & connection state if permitted by host game NPDM)
 *
 * Sandbox (host/sim/hw_sim.c):
 *   - Functional audio PCM sink (measures frames/peak/RMS/volume for tests),
 *     simulated WLAN status & profiles, and simulated Bluetooth status/scan.
 */
#ifndef NX2HW_H
#define NX2HW_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Guest syscall numbers (served by rt/sys/dispatch.c) */
#define NX2_SYS_AUDIO_OPEN   0x4e5820L
#define NX2_SYS_AUDIO_WRITE  0x4e5821L
#define NX2_SYS_AUDIO_CTL    0x4e5822L
#define NX2_SYS_NET_CTL      0x4e5824L
#define NX2_SYS_BT_CTL       0x4e5825L
#define NX2_SYS_INPUT_STATUS 0x4e5826L
#define NX2_SYS_DIAG_SAVE    0x4e5827L
#define NX2_SYS_PROF_CTL     0x4e5828L

/* Audio control ops */
enum {
	NX2_AUDIO_OP_INFO  = 0,
	NX2_AUDIO_OP_SETVOL = 1,
	NX2_AUDIO_OP_FLUSH = 2,
	NX2_AUDIO_OP_CLOSE = 3,
};

struct nx2_audio_info {
	uint32_t abi_version;
	uint32_t available;      /* 1 if backend exists */
	uint32_t active;         /* 1 if audout currently open/playing */
	uint32_t sample_rate;    /* native host rate (48000) */
	uint32_t channels;       /* native channels (2) */
	uint32_t volume_pct;     /* 0..100 */
	uint32_t last_rc;        /* Horizon Result or 0 */
	uint32_t peak_abs;       /* peak abs(sample) seen in last writes (0..32767) */
	uint64_t frames_played;  /* total stereo frames submitted */
	char backend[64];
};

/* WLAN / Network control ops */
enum {
	NX2_NET_OP_STATUS   = 0,
	NX2_NET_OP_PROFILES = 1,
	NX2_NET_OP_CONNECT  = 2,
	NX2_NET_OP_APPLET   = 3,
};

struct nx2_net_status {
	uint32_t abi_version;
	uint32_t guest_net_up;   /* 1 if virtio-net/NAT active in LKL */
	uint32_t conn_type;      /* 0=none, 1=wifi, 2=ethernet */
	uint32_t conn_status;    /* 0=offline, 1..3=connecting, 4=connected */
	uint32_t wifi_bars;      /* 0..3 */
	int32_t  rssi_dbm;       /* e.g. -52, or 0 if wlan:inf unavailable */
	uint32_t wireless_on;
	uint32_t ip_addr;        /* IPv4 network byte order */
	uint32_t subnet_mask;
	uint32_t gateway;
	uint32_t dns1;
	uint32_t dns2;
	uint32_t nifm_rc;        /* Horizon Result from nifm */
	uint32_t wlaninf_rc;     /* Horizon Result from wlan:inf */
	char ssid[64];
	char profile_name[64];
	char note[128];
};

#define NX2_MAX_WIFI_PROFILES 16
struct nx2_wifi_profile {
	uint8_t uuid[16];
	uint32_t conn_type;
	uint32_t auth;
	uint32_t enc;
	char name[64];
	char ssid[40];
};

struct nx2_wifi_profile_list {
	uint32_t count;
	uint32_t last_rc;
	struct nx2_wifi_profile items[NX2_MAX_WIFI_PROFILES];
};

/* Bluetooth control ops */
enum {
	NX2_BT_OP_STATUS = 0,
	NX2_BT_OP_SCAN   = 1,
};

struct nx2_bt_status {
	uint32_t abi_version;
	uint32_t hid_controllers;  /* connected Switch 2 BT/wired controllers via hid */
	uint32_t hid_kb_present;
	uint32_t hid_mouse_present;
	uint32_t btmu_available;   /* 1 if Horizon btm:u service opened */
	uint32_t btmu_rc;          /* exact Horizon Result from btmuInitialize */
	uint32_t ble_connected;    /* active BLE connections via btm:u */
	char note[192];
};

#define NX2_MAX_BT_SCAN 10
struct nx2_bt_device {
	uint8_t addr[6];
	int8_t rssi;
	uint8_t pad;
	char name[64];
};

struct nx2_bt_scan_result {
	uint32_t count;
	uint32_t last_rc;
	struct nx2_bt_device items[NX2_MAX_BT_SCAN];
};

/* Live hardware input status (USB keyboard/mouse, controllers, touch) for Smart OSK & NX2 Test */
struct nx2_input_status {
	uint32_t abi_version;
	uint32_t usb_kbd_present;    /* 1 if physical USB keyboard detected/active */
	uint32_t usb_kbd_events;     /* total USB keyboard key transitions seen */
	uint32_t usb_mouse_present;  /* 1 if physical USB mouse connected/active */
	uint32_t usb_mouse_events;   /* total USB mouse motion/button events seen */
	uint32_t controllers;        /* connected Switch 2 Npad controllers */
	uint32_t touch_events;       /* total touchscreen events seen */
	uint32_t usbhs_rc;           /* optional usb:hs query result (0 if ok or skipped) */
	char note[96];
};

/* Host-side implementations */
void nx2h_hw_fini(void);
void nx2h_audio_resume(void);
void nx2h_audio_poll_route(void);
void nx2h_audio_fini(void);
void nx2h_net_keepalive_start(void);
void nx2h_net_keepalive_poll(void);
long nx2h_audio_open(uint32_t sample_rate, uint32_t channels);
/* rate and channels are those of the calling program (0: 48 kHz, 2) */
long nx2h_audio_write(const void *pcm, size_t bytes, uint32_t rate, uint32_t channels);
long nx2h_audio_ctl(int op, void *arg);
long nx2h_net_ctl(int op, void *arg);
long nx2h_bt_ctl(int op, void *arg);
long nx2h_input_status(struct nx2_input_status *out);
void nx2h_input_note_usb_kbd(int present, uint32_t events_delta);
void nx2h_input_note_usb_mouse(int present, uint32_t events_delta);
void nx2h_input_note_touch(uint32_t events_delta);
long nx2h_diag_save(const char *filename, const void *data, size_t len);

#ifdef __cplusplus
}
#endif
#endif
