/* SPDX-License-Identifier: GPL-2.0-or-later
 * Switch 2 Horizon OS hardware bridges: WLAN (nifm/wlaninf/
 * NetConnect applet) and Bluetooth (hid + btm:u).
 *
 * Every Horizon service call handles permission/NPDM denials cleanly without
 * crashing the host game, recording the exact Horizon Result for diagnostics.
 */
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <switch/applets/nifm_la.h>

#include "nx2hw.h"
#include "nx2hud.h"
#include "boot_mouse.h"
#include "nx2diag.h"
#include "nx2host.h"

/* Weak hooks into libnx2kernel.a so minimal bring-up probes (nx2probe3/4)
 * that link nx2host without nx2kernel resolve cleanly. */
extern int nx2k_net_up(void) __attribute__((weak));
extern int nx2k_net_start(void) __attribute__((weak));
extern void nx2k_net_guest_config(void) __attribute__((weak));
extern void nx2k_net_refresh_dns(void) __attribute__((weak));

/* Non-blocking boot nifm keepalive request so Horizon OS activates/keeps Wi-Fi
 * up during Mario Kart World / offline game sessions without showing any popup. */
static int net_keepalive_nifm;
static int net_keepalive_req_open;
static NifmRequest net_keepalive_req;

void nx2h_net_keepalive_start(void)
{
	if (net_keepalive_req_open)
		return;
	Result rc = nifmInitialize(NifmServiceType_User);
	if (R_FAILED(rc)) {
		NX2_LOGW(NET, 14045, "nifm keepalive init failed: %#x", rc);
		return;
	}
	net_keepalive_nifm = 1;
	memset(&net_keepalive_req, 0, sizeof(net_keepalive_req));
	rc = nifmCreateRequest(&net_keepalive_req, true);
	if (R_SUCCEEDED(rc)) {
		net_keepalive_req_open = 1;
		Result src = nifmRequestSubmit(&net_keepalive_req);
		NX2_LOGI(NET, 14046, "nifm non-blocking Wi-Fi request submitted (rc=%#x)", src);
	} else {
		NX2_LOGW(NET, 14047, "nifmCreateRequest failed: %#x", rc);
	}
}

void nx2h_net_keepalive_poll(void)
{
	if (!net_keepalive_req_open)
		return;
	NifmRequestState state = NifmRequestState_Invalid;
	Result rc = nifmGetRequestState(&net_keepalive_req, &state);
	Result result = R_SUCCEEDED(rc) ? nifmGetResult(&net_keepalive_req) : rc;
	NX2_LOGI(NET, 14048, "nifm request state=%u rc=%#x result=%#x", (unsigned)state, rc, result);
	if (R_SUCCEEDED(rc) && state == NifmRequestState_Unknown1 && R_FAILED(result)) {
		rc = nifmRequestSubmit(&net_keepalive_req);
		NX2_LOGI(NET, 14049, "nifm resubmit rc=%#x", rc);
	}
}

/* ======================= WLAN / NETWORK (Horizon nifm + wlaninf + NetConnect) ======================= */
/* Reuse the live connection. No profile, DNS or signal scans. */
int nx2h_hud_network(void)
{
	NifmInternetConnectionType type;
	NifmInternetConnectionStatus status;
	u32 bars;
	if (!net_keepalive_nifm || R_FAILED(nifmGetInternetConnectionStatus(&type, &bars, &status)))
		return -1;
	return status == NifmInternetConnectionStatus_Connected ? (int)type : 0;
}

long nx2h_net_ctl(int op, void *arg)
{
	if (op == NX2_NET_OP_STATUS) {
		struct nx2_net_status *st = arg;
		if (!st)
			return -22;
		memset(st, 0, sizeof(*st));
		st->abi_version = 1;
		st->guest_net_up = nx2k_net_up ? (uint32_t)nx2k_net_up() : 0u;
		Result rc = nifmInitialize(NifmServiceType_User);
		st->nifm_rc = (uint32_t)rc;
		if (R_SUCCEEDED(rc)) {
			bool wl = false;
			if (R_SUCCEEDED(nifmIsWirelessCommunicationEnabled(&wl)))
				st->wireless_on = wl ? 1u : 0u;
			NifmInternetConnectionType ct = 0;
			u32 bars = 0;
			NifmInternetConnectionStatus cs = 0;
			Result s_rc = nifmGetInternetConnectionStatus(&ct, &bars, &cs);
			st->nifm_rc = s_rc;
			if (R_SUCCEEDED(s_rc)) {
				st->conn_type = (uint32_t)ct;
				st->wifi_bars = bars;
				st->conn_status = (uint32_t)cs;
			}
			u32 ip = 0, mask = 0, gw = 0, d1 = 0, d2 = 0;
			Result ip_rc = nifmGetCurrentIpConfigInfo(&ip, &mask, &gw, &d1, &d2);
			NX2_LOGI(NET, 14050, "nifm status rc=%#x type=%u conn=%u ip_rc=%#x ip_present=%d",
				 s_rc, (unsigned)ct, (unsigned)cs, ip_rc, ip != 0);
			if (R_SUCCEEDED(ip_rc)) {
				st->ip_addr = ip;
				st->subnet_mask = mask;
				st->gateway = gw;
				st->dns1 = d1;
				st->dns2 = d2;
			} else if (R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) && ip) {
				st->ip_addr = ip;
			}
			NifmNetworkProfileData prof;
			memset(&prof, 0, sizeof(prof));
			if (R_SUCCEEDED(nifmGetCurrentNetworkProfile(&prof))) {
				size_t slen = prof.wireless_setting_data.ssid_len;
				if (slen >= sizeof(st->ssid)) slen = sizeof(st->ssid) - 1;
				if (slen > 0) {
					memcpy(st->ssid, prof.wireless_setting_data.ssid, slen);
					st->ssid[slen] = 0;
				}
				snprintf(st->profile_name, sizeof(st->profile_name), "%.63s", prof.network_name);
			}
			nifmExit();
		}
		Result wrc = wlaninfInitialize();
		st->wlaninf_rc = (uint32_t)wrc;
		if (R_SUCCEEDED(wrc)) {
			s32 rssi = 0;
			if (R_SUCCEEDED(wlaninfGetRSSI(&rssi)))
				st->rssi_dbm = (int32_t)rssi;
			wlaninfExit();
		}
		snprintf(st->note, sizeof(st->note),
			 "Horizon nifm:u + virtio-net/NAT (Wi-Fi managed by Horizon OS, use nx2-wifi select)");
		return 0;
	}

	if (op == NX2_NET_OP_PROFILES) {
		struct nx2_wifi_profile_list *pl = arg;
		if (!pl)
			return -22;
		memset(pl, 0, sizeof(*pl));
		Result rc = nifmInitialize(NifmServiceType_User);
		pl->last_rc = (uint32_t)rc;
		if (R_FAILED(rc))
			return -1;
		NifmNetworkProfileBasicInfo raw[NX2_MAX_WIFI_PROFILES];
		s32 total = 0;
		rc = nifmEnumerateNetworkProfiles(NifmNetworkProfileType_User, raw, NX2_MAX_WIFI_PROFILES, &total);
		pl->last_rc = (uint32_t)rc;
		if (R_SUCCEEDED(rc)) {
			if (total > NX2_MAX_WIFI_PROFILES) total = NX2_MAX_WIFI_PROFILES;
			for (s32 i = 0; i < total; i++) {
				memcpy(pl->items[i].uuid, &raw[i].uuid, 16);
				pl->items[i].conn_type = (uint32_t)raw[i].connection_type;
				pl->items[i].auth = (uint32_t)raw[i].authentication;
				pl->items[i].enc = (uint32_t)raw[i].encryption;
				snprintf(pl->items[i].name, sizeof(pl->items[i].name), "%.63s", raw[i].network_name);
				size_t sl = raw[i].ssid_len;
				if (sl >= sizeof(pl->items[i].ssid)) sl = sizeof(pl->items[i].ssid) - 1;
				memcpy(pl->items[i].ssid, raw[i].ssid, sl);
				pl->items[i].ssid[sl] = 0;
			}
			pl->count = (uint32_t)total;
		}
		nifmExit();
		return R_SUCCEEDED(rc) ? 0 : -1;
	}

	if (op == NX2_NET_OP_CONNECT || op == NX2_NET_OP_APPLET) {
		Result rc = nifmInitialize(NifmServiceType_User);
		if (R_SUCCEEDED(rc)) {
			NifmRequest req;
			memset(&req, 0, sizeof(req));
			rc = nifmCreateRequest(&req, true);
			if (R_SUCCEEDED(rc)) {
				if (op == NX2_NET_OP_CONNECT && arg) {
					Uuid u;
					memcpy(&u, arg, sizeof(u));
					int nonzero = 0;
					for (size_t i = 0; i < sizeof(u); i++)
						if (((uint8_t *)&u)[i]) nonzero = 1;
					if (nonzero)
						nifmRequestSetNetworkProfileId(&req, u);
				}
				rc = nifmRequestSubmitAndWait(&req);
				if (op == NX2_NET_OP_APPLET || R_FAILED(rc)) {
					/* Launch Switch 2 native Internet/Wi-Fi selection LibraryApplet */
					Result arc = nifmLaHandleNetworkRequestResult(&req);
					NX2_LOGI(NET, 14040, "nifm NetConnect applet result=%#x (req=%#x)", arc, rc);
					rc = arc;
				}
				nifmRequestClose(&req);
			}
			nifmExit();
		}
		if (nx2k_net_up && nx2k_net_start && nx2k_net_guest_config) {
			if (!nx2k_net_up()) {
				if (nx2k_net_start() == 0)
					nx2k_net_guest_config();
			} else if (nx2k_net_refresh_dns) {
				nx2k_net_refresh_dns();
			}
		}
		return R_SUCCEEDED(rc) ? 0 : -(int)(rc & 0x7fff);
	}

	return -22;
}

static uint32_t g_usb_kbd_present;
static uint32_t g_usb_kbd_events;
static uint32_t g_usb_mouse_present;
static uint32_t g_usb_mouse_events;
static uint32_t g_touch_events;

/* ======================= BLUETOOTH (Horizon HID + btm:u BLE) ======================= */
long nx2h_bt_ctl(int op, void *arg)
{
	if (op == NX2_BT_OP_STATUS) {
		struct nx2_bt_status *st = arg;
		if (!st)
			return -22;
		memset(st, 0, sizeof(*st));
		st->abi_version = 1;
		for (int i = 0; i < 8; i++) {
			if (hidGetNpadStyleSet(HidNpadIdType_No1 + i))
				st->hid_controllers++;
		}
		if (hidGetNpadStyleSet(HidNpadIdType_Handheld))
			st->hid_controllers++;
		st->hid_kb_present = __atomic_load_n(&g_usb_kbd_present, __ATOMIC_ACQUIRE);
		st->hid_mouse_present = __atomic_load_n(&g_usb_mouse_present, __ATOMIC_ACQUIRE);

		Result rc = btmuInitialize();
		st->btmu_rc = (uint32_t)rc;
		if (R_SUCCEEDED(rc)) {
			st->btmu_available = 1;
			BtdrvBleConnectionInfo ci[4];
			u8 total = 0;
			Result state_rc = btmuBleGetConnectionState(ci, 4, &total);
			if (R_SUCCEEDED(state_rc))
				st->ble_connected = total;
			btmuExit();
			snprintf(st->note, sizeof(st->note), "btm:u opened, BLE state rc=%#x", state_rc);
			NX2_LOGI(INPUT, 16402, "btm:u init=0 BLE state rc=%#x count=%u", state_rc, st->ble_connected);
		} else {
			snprintf(st->note, sizeof(st->note), "btm:u init failed rc=%#x", rc);
			NX2_LOGW(INPUT, 16403, "btm:u init failed rc=%#x", rc);
		}
		return 0;
	}

	if (op == NX2_BT_OP_SCAN) {
		struct nx2_bt_scan_result *sr = arg;
		if (!sr)
			return -22;
		memset(sr, 0, sizeof(*sr));
		Result rc = btmuInitialize();
		sr->last_rc = (uint32_t)rc;
		if (R_FAILED(rc)) {
			NX2_LOGI(INPUT, 16401, "btmuInitialize failed: %#x", rc);
			return -1; /* -EPERM */
		}
		BtdrvBleAdvertisePacketParameter param;
		memset(&param, 0, sizeof(param));
		rc = btmuGetBleScanFilterParameter(0xFFFF, &param);
		if (R_SUCCEEDED(rc))
			rc = btmuStartBleScanForGeneral(param);
		if (R_SUCCEEDED(rc)) {
			svcSleepThread(2000000000LL); /* 2.0s BLE scan window */
			BtdrvBleScanResult res[NX2_MAX_BT_SCAN];
			u8 total = 0;
			rc = btmuGetBleScanResultsForGeneral(res, NX2_MAX_BT_SCAN, &total);
			btmuStopBleScanForGeneral();
			if (R_SUCCEEDED(rc)) {
				if (total > NX2_MAX_BT_SCAN) total = NX2_MAX_BT_SCAN;
				for (u8 i = 0; i < total; i++) {
					memcpy(sr->items[i].addr, res[i].addr.address, 6);
					sr->items[i].rssi = 0;
					snprintf(sr->items[i].name, sizeof(sr->items[i].name), "BLE-%02X:%02X:%02X:%02X:%02X:%02X",
						 res[i].addr.address[0], res[i].addr.address[1],
						 res[i].addr.address[2], res[i].addr.address[3],
						 res[i].addr.address[4], res[i].addr.address[5]);
				}
				sr->count = total;
			}
		}
		sr->last_rc = (uint32_t)rc;
		btmuExit();
		return R_SUCCEEDED(rc) ? 0 : -5;
	}

	return -22;
}

/* ======================= INPUT STATUS & SD DIAG REPORT SAVE ======================= */

void nx2h_input_note_usb_kbd(int present, uint32_t events_delta)
{
	__atomic_store_n(&g_usb_kbd_present, present ? 1u : 0u, __ATOMIC_RELEASE);
	if (events_delta)
		__atomic_fetch_add(&g_usb_kbd_events, events_delta, __ATOMIC_RELAXED);
}

void nx2h_input_note_usb_mouse(int present, uint32_t events_delta)
{
	__atomic_store_n(&g_usb_mouse_present, present ? 1u : 0u, __ATOMIC_RELEASE);
	if (events_delta)
		__atomic_fetch_add(&g_usb_mouse_events, events_delta, __ATOMIC_RELAXED);
}

void nx2h_input_note_touch(uint32_t events_delta)
{
	if (events_delta)
		__atomic_fetch_add(&g_touch_events, events_delta, __ATOMIC_RELAXED);
}

static Mutex usbhs_lock;

static int usbhs_state;       /* 0=untried, 1=open, -1=unavailable */
static uint32_t usbhs_err_rc;

/* Native HID has priority. Only the graphics loop owns the fallback and may
 * acquire an otherwise unclaimed boot mouse. Never take over a keyboard,
 * controller or an interface already owned by Horizon. */
static UsbHsClientIfSession mouse_if;
static UsbHsClientEpSession mouse_ep;
static uint8_t *mouse_pages;
static uint32_t packet_len;
static uint64_t next_mouse_probe;
static int mouse_open;

void nx2_boot_mouse_close(void)
{
	if (mouse_open)
		usbHsEpClose(&mouse_ep);
	if (usbHsIfIsActive(&mouse_if))
		usbHsIfClose(&mouse_if);
	mouse_open = 0;
	free(mouse_pages);
	mouse_pages = NULL;
}

static Result post_mouse(unsigned i)
{
	uint32_t id;
	armDCacheFlush(mouse_pages + 4096 * i, 4096);
	return usbHsEpPostBufferAsync(&mouse_ep, mouse_pages + 4096 * i, packet_len, i, &id);
}

static int open_boot_mouse(void)
{
	UsbHsInterfaceFilter filter = {
		.Flags = UsbHsInterfaceFilterFlags_bInterfaceClass | UsbHsInterfaceFilterFlags_bInterfaceSubClass |
			 UsbHsInterfaceFilterFlags_bInterfaceProtocol,
		.bInterfaceClass = 3, .bInterfaceSubClass = 1, .bInterfaceProtocol = 2,
	};
	UsbHsInterface avail[2];
	s32 count = 0;
	Result rc = usbHsQueryAvailableInterfaces(&filter, avail, sizeof(avail), &count);
	if (R_FAILED(rc) || count < 1)
		return 0;
	rc = usbHsAcquireUsbIf(&mouse_if, avail);
	if (R_FAILED(rc))
		goto fail;
	struct usb_endpoint_descriptor desc = { 0 };
	for (int i = 0; i < 15; i++) {
		desc = mouse_if.inf.inf.input_endpoint_descs[i];
		if ((desc.bEndpointAddress & 0x80) && (desc.bmAttributes & 3) == 3 &&
		    desc.wMaxPacketSize >= 3 && desc.wMaxPacketSize <= 64)
			break;
		desc.wMaxPacketSize = 0;
	}
	if (!desc.wMaxPacketSize)
		goto fail;
	mouse_pages = aligned_alloc(4096, 4 * 4096);
	if (!mouse_pages)
		goto fail;
	packet_len = desc.wMaxPacketSize;
	u32 sent = 0;
	/* SET_PROTOCOL(Boot). Report-protocol bytes can contain IDs or 16-bit axes. */
	rc = usbHsIfCtrlXfer(&mouse_if, 0x21, 0x0b, 0, mouse_if.inf.inf.interface_desc.bInterfaceNumber,
			     0, mouse_pages, &sent);
	if (R_FAILED(rc))
		goto fail;
	rc = usbHsIfOpenUsbEp(&mouse_if, &mouse_ep, 4, packet_len, &desc);
	if (R_FAILED(rc))
		goto fail;
	mouse_open = 1;
	for (unsigned i = 0; i < 4; i++) {
		rc = post_mouse(i);
		if (R_FAILED(rc))
			goto fail;
	}
	NX2_LOGI(INPUT, 16024, "usb:hs boot mouse interrupt IN ready, packet=%u", packet_len);
	return 1;
fail:
	NX2_LOGW(INPUT, 16025, "usb:hs boot mouse open failed rc=%#x", rc);
	nx2_boot_mouse_close();
	return 0;
}

/* Return -1 when not acquired, zero when idle, otherwise up to four packets. */
int nx2_boot_mouse_read(struct nx2_mouse_packet *packets, int hid_active)
{
	if (hid_active) {
		if (mouse_open)
			nx2_boot_mouse_close();
		return -1;
	}
	uint64_t now = nx2h_monotonic_ns();
	if (!mouse_open) {
		if (now < next_mouse_probe)
			return -1;
		next_mouse_probe = now + 2000000000ULL;
		mutexLock(&usbhs_lock);
		int opened = usbhs_state == 1 && open_boot_mouse();
		mutexUnlock(&usbhs_lock);
		if (!opened)
			return -1;
	}
	if (now >= next_mouse_probe) {
		next_mouse_probe = now + 2000000000ULL;
		UsbHsInterface acquired[4];
		s32 total = 0;
		Result state = usbHsQueryAcquiredInterfaces(acquired, sizeof(acquired), &total);
		int match = 0;
		for (int i = 0; R_SUCCEEDED(state) && i < total && i < 4; i++)
			match |= acquired[i].inf.ID == usbHsIfGetID(&mouse_if);
		if (!match) {
			nx2_boot_mouse_close();
			return -1;
		}
	}
	Event *ev = usbHsEpGetXferEvent(&mouse_ep);
	if (R_FAILED(eventWait(ev, 0)))
		return 0;
	eventClear(ev);
	UsbHsXferReport report[4];
	u32 count = 0;
	Result rc = usbHsEpGetXferReport(&mouse_ep, report, 4, &count);
	if (R_FAILED(rc) || count > 4)
		goto lost;
	for (u32 i = 0; i < count; i++) {
		UsbHsXferReport *r = &report[i];
		rc = r->res;
		if (R_FAILED(rc) || r->id >= 4 || r->transferredSize > packet_len)
			goto lost;
		uint8_t *buf = mouse_pages + 4096 * r->id;
		armDCacheFlush(buf, 4096);
		if (nx2_mouse_decode(buf, r->transferredSize, &packets[i]))
			goto lost;
		rc = post_mouse((unsigned)r->id);
		if (R_FAILED(rc))
			goto lost;
	}
	return (int)count;
lost:
	NX2_LOGW(INPUT, 16026, "usb:hs mouse disconnected or report failed rc=%#x", rc);
	nx2_boot_mouse_close();
	next_mouse_probe = now + 2000000000ULL;
	return -1;
}

static int probe_usbhs_hid(unsigned protocol, uint32_t *out_rc)
{
	mutexLock(&usbhs_lock);
	if (usbhs_state == 0) {
		Result rc = usbHsInitialize();
		if (R_SUCCEEDED(rc)) {
			usbhs_state = 1;
		} else {
			usbhs_state = -1;
			usbhs_err_rc = (uint32_t)rc;
		}
	}
	int found = 0;
	uint32_t last_rc = usbhs_err_rc;
	if (usbhs_state == 1) {
		UsbHsInterfaceFilter flt;
		memset(&flt, 0, sizeof(flt));
		flt.Flags = UsbHsInterfaceFilterFlags_bInterfaceClass |
			    UsbHsInterfaceFilterFlags_bInterfaceSubClass |
			    UsbHsInterfaceFilterFlags_bInterfaceProtocol;
		flt.bInterfaceClass = 0x03;     /* HID */
		flt.bInterfaceSubClass = 0x01;  /* Boot */
		flt.bInterfaceProtocol = protocol;  /* 1 keyboard, 2 mouse */
		UsbHsInterface ifs[4];
		s32 total = 0;
		Result rc = usbHsQueryAllInterfaces(&flt, ifs, sizeof(ifs), &total);
		last_rc = (uint32_t)rc;
		if (R_SUCCEEDED(rc) && total > 0)
			found = 1;
	}
	mutexUnlock(&usbhs_lock);
	if (out_rc)
		*out_rc = last_rc;
	return found;
}

long nx2h_input_status(struct nx2_input_status *out)
{
	if (!out)
		return -22;
	memset(out, 0, sizeof(*out));
	out->abi_version = 1;
	for (int i = 0; i < 8; i++) {
		if (hidGetNpadStyleSet(HidNpadIdType_No1 + i))
			out->controllers++;
	}
	if (hidGetNpadStyleSet(HidNpadIdType_Handheld))
		out->controllers++;

	uint32_t usbhs_rc = 0;
	int hs_kbd = probe_usbhs_hid(1, &usbhs_rc);
	uint32_t mouse_rc = 0;
	int hs_mouse = probe_usbhs_hid(2, &mouse_rc);
	out->usbhs_rc = usbhs_rc;
	if (usbhs_rc == 0) {
		/* Authoritative live USB HID boot-keyboard enumeration: supports plug & unplug. */
		__atomic_store_n(&g_usb_kbd_present, hs_kbd ? 1u : 0u, __ATOMIC_RELEASE);
		out->usb_kbd_present = hs_kbd ? 1u : 0u;
	} else {
		/* Fallback when game NPDM lacks usb:hs: driven by live HID key events. */
		out->usb_kbd_present = __atomic_load_n(&g_usb_kbd_present, __ATOMIC_ACQUIRE) ? 1u : 0u;
	}
	out->usb_kbd_events = __atomic_load_n(&g_usb_kbd_events, __ATOMIC_RELAXED);

	HidMouseState ms;
	int m_conn = 0;
	if (hidGetMouseStates(&ms, 1) >= 1 && (ms.attributes & HidMouseAttribute_IsConnected))
		m_conn = 1;
	out->usb_mouse_present = (hs_mouse || m_conn || __atomic_load_n(&g_usb_mouse_present, __ATOMIC_ACQUIRE)) ? 1u : 0u;
	out->usb_mouse_events = __atomic_load_n(&g_usb_mouse_events, __ATOMIC_RELAXED);
	out->touch_events = __atomic_load_n(&g_touch_events, __ATOMIC_RELAXED);
	snprintf(out->note, sizeof(out->note), "HID mouse=%d USB boot mouse=%d rc=%#x kbd_rc=%#x",
		 m_conn, hs_mouse, mouse_rc, usbhs_rc);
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
	char path[384], tmp[400];
	snprintf(path, sizeof(path), "%s/%s", nx2h_diag_dir(), filename);
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f)
		return -5;
	size_t w = len ? fwrite(data, 1, len, f) : 0;
	int bad = fflush(f);
	if (fclose(f) || bad || w != len) {
		remove(tmp);
		return -5;
	}
	remove(path);
	if (rename(tmp, path) != 0) {
		remove(tmp);
		return -5;
	}
	NX2_LOGI(BOOT, 2450, "saved diagnostic report %s (%zu B)", path, len);
	return (long)len;
}

void nx2h_hw_fini(void)
{
	mutexLock(&usbhs_lock);
	nx2_boot_mouse_close();
	if (usbhs_state == 1) {
		usbHsExit();
		usbhs_state = 0;
	}
	mutexUnlock(&usbhs_lock);
	if (net_keepalive_req_open) {
		nifmRequestClose(&net_keepalive_req);
		net_keepalive_req_open = 0;
	}
	if (net_keepalive_nifm) {
		nifmExit();
		net_keepalive_nifm = 0;
	}
	nx2h_audio_fini();
}
