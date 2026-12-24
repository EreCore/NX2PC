/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2-bt - Switch 2 Bluetooth status (Horizon HID + btm:u BLE) & BLE scanner.
 *
 * Usage:
 *   nx2-bt [status]   Show Horizon BT HID controllers/KB/mouse, BT Audio note & btm:u state
 *   nx2-bt scan       Run a 2-second BLE scan via Horizon btm:u (if game NPDM permits)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../host/include/nx2hw.h"

static int cmd_status(void)
{
	struct nx2_bt_status st;
	memset(&st, 0, sizeof(st));
	if (syscall(NX2_SYS_BT_CTL, NX2_BT_OP_STATUS, &st) != 0) {
		fprintf(stderr, "nx2-bt: status syscall failed\n");
		return 1;
	}
	printf("hid_controllers=%u\nhid_keyboard=%u\nhid_mouse=%u\nbtmu_available=%u\nbtmu_rc=%#x\nble_connected=%u\nnote=%s\n",
	       st.hid_controllers, st.hid_kb_present, st.hid_mouse_present,
	       st.btmu_available, st.btmu_rc, st.ble_connected, st.note);
	return 0;
}

static int cmd_scan(void)
{
	struct nx2_bt_scan_result sr;
	memset(&sr, 0, sizeof(sr));
	long rc = syscall(NX2_SYS_BT_CTL, NX2_BT_OP_SCAN, &sr);
	if (rc != 0) {
		printf("scan_failed rc=%ld horizon_rc=%#x\n", rc, sr.last_rc);
		return 1;
	}
	printf("ble_devices=%u\n", sr.count);
	for (uint32_t i = 0; i < sr.count; i++) {
		const uint8_t *a = sr.items[i].addr;
		printf("  [%u] %02X:%02X:%02X:%02X:%02X:%02X  rssi=%d dBm  %s\n",
		       i, a[0], a[1], a[2], a[3], a[4], a[5], (int)sr.items[i].rssi, sr.items[i].name);
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "scan"))
		return cmd_scan();
	return cmd_status();
}
