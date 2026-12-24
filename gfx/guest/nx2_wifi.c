/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2-wifi - Switch 2 WLAN status, saved profiles, and Horizon NetConnect selector.
 *
 * Usage:
 *   nx2-wifi [status]    Show active Wi-Fi SSID, signal, IP/DNS & guest NAT state
 *   nx2-wifi profiles    List Switch 2 saved Wi-Fi profiles (via Horizon nifm:u)
 *   nx2-wifi select      Open Horizon's native Wi-Fi / Internet selection applet
 *   nx2-wifi up          Ensure guest virtio-net/NAT bridge is active
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../host/include/nx2hw.h"

static const char *ip_str(uint32_t ip, char buf[20])
{
	struct in_addr a = { .s_addr = ip };
	snprintf(buf, 20, "%s", ip ? inet_ntoa(a) : "-");
	return buf;
}

static int cmd_status(void)
{
	struct nx2_net_status st;
	memset(&st, 0, sizeof(st));
	if (syscall(NX2_SYS_NET_CTL, NX2_NET_OP_STATUS, &st) != 0) {
		fprintf(stderr, "nx2-wifi: status syscall failed\n");
		return 1;
	}
	struct ifaddrs *list = NULL;
	if (getifaddrs(&list) == 0) {
		for (struct ifaddrs *i = list; i; i = i->ifa_next) {
			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || (i->ifa_flags & IFF_LOOPBACK))
				continue;
			const struct sockaddr_in *a = (const struct sockaddr_in *)i->ifa_addr;
			printf("guest_ipv4=%s/%s\n", i->ifa_name, inet_ntoa(a->sin_addr));
		}
		freeifaddrs(list);
	} else {
		perror("getifaddrs");
	}
	char ip[20], gw[20], d1[20], d2[20];
	const char *ctype = st.conn_type == 1 ? "Wi-Fi" : st.conn_type == 2 ? "Ethernet" : "None";
	const char *cstat = st.conn_status == 4 ? "Connected" : st.conn_status ? "Connecting" : "Offline";
	printf("guest_net=%s\nconnection=%s (%s)\nssid=%s\nprofile=%s\nsignal_bars=%u/3\nrssi_dbm=%d\n"
	       "host_ip=%s\ngateway=%s\ndns1=%s\ndns2=%s\nnifm_rc=%#x\nwlaninf_rc=%#x\nnote=%s\n",
	       st.guest_net_up ? "up" : "down",
	       ctype, cstat,
	       st.ssid[0] ? st.ssid : "-",
	       st.profile_name[0] ? st.profile_name : "-",
	       st.wifi_bars, st.rssi_dbm,
	       ip_str(st.ip_addr, ip), ip_str(st.gateway, gw),
	       ip_str(st.dns1, d1), ip_str(st.dns2, d2),
	       st.nifm_rc, st.wlaninf_rc, st.note);
	return 0;
}

static int cmd_profiles(void)
{
	struct nx2_wifi_profile_list pl;
	memset(&pl, 0, sizeof(pl));
	long rc = syscall(NX2_SYS_NET_CTL, NX2_NET_OP_PROFILES, &pl);
	if (rc != 0) {
		printf("profiles=0 (nifmEnumerateNetworkProfiles rc=%#x)\n", pl.last_rc);
		return 0;
	}
	printf("profiles=%u\n", pl.count);
	for (uint32_t i = 0; i < pl.count; i++) {
		printf("  [%u] name=%s ssid=%s type=%u auth=%u enc=%u\n",
		       i, pl.items[i].name, pl.items[i].ssid[0] ? pl.items[i].ssid : "-",
		       pl.items[i].conn_type, pl.items[i].auth, pl.items[i].enc);
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "profiles"))
		return cmd_profiles();
	if (argc >= 2 && !strcmp(argv[1], "select")) {
		long rc = syscall(NX2_SYS_NET_CTL, NX2_NET_OP_APPLET, NULL);
		printf("applet_rc=%ld\n", rc);
		return cmd_status();
	}
	if (argc >= 2 && (!strcmp(argv[1], "up") || !strcmp(argv[1], "connect"))) {
		long rc = syscall(NX2_SYS_NET_CTL, NX2_NET_OP_CONNECT, NULL);
		printf("connect_rc=%ld\n", rc);
		return cmd_status();
	}
	return cmd_status();
}
