/* SPDX-License-Identifier: GPL-2.0-or-later
 * The guest's network: a virtio-net device of the kernel whose other end is
 * the NAT of host sockets (nat.c, from Firefox Ounce), added after the
 * kernel is up (virtio-mmio hotplug), so the boot path stays as it was.
 * 10.0.2.15/24, gateway 10.0.2.2, resolver 10.0.2.3 (forwarded to the
 * host's). Time: SNTP from the host side sets the guest's wall clock.
 */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <lkl.h>
#include <lkl_host.h>

#include "nat.h"
#include "nx2diag.h"
#include "nx2host.h"
#include "nx2kernel.h"

static struct lkl_netdev *nd;
static int net_id = -1;

int nx2k_net_start(void)
{
	if (net_id >= 0)
		return 0;
	uint32_t dns = 0, dns2 = 0;
	NX2_OP(NET, 14000, "host sockets");
	int rc = nx2h_net_init(&dns, &dns2);
	if (rc) {
		NX2_LOGW(NET, 14001, "no host network: %s", nx2h_strerror(rc));
		return rc;
	}
	if (!dns) {
		dns = inet_addr("1.1.1.1");
		dns2 = inet_addr("8.8.8.8");
	} else if (!dns2) {
		dns2 = inet_addr("1.1.1.1");
	}
	uint8_t mac[6];
	NX2_OP(NET, 14002, "nat_create");
	nd = nat_create(dns, dns2, mac);
	if (!nd)
		return NX2H_ENOMEM;
	struct lkl_netdev_args args;
	memset(&args, 0, sizeof(args));
	args.mac = mac;
	NX2_OP(NET, 14003, "lkl_netdev_add (virtio-mmio hotplug)");
	int id = lkl_netdev_add(nd, &args);
	if (id < 0) {
		NX2_LOGE(NET, 14004, "network device not added: %d", id);
		lkl_netdev_free(nd);
		nd = NULL;
		return NX2H_EINVAL;
	}
	int ifindex = lkl_netdev_get_ifindex(id);
	int r = ifindex < 0 ? ifindex : lkl_if_up(ifindex);
	if (!r)
		r = lkl_if_set_ipv4(ifindex, htonl(NAT_GUEST), NAT_PREFIX);
	if (!r)
		r = lkl_set_ipv4_gateway(htonl(NAT_GATEWAY));
	if (r) {
		NX2_LOGE(NET, 14005, "network not configured: %d", r);
		lkl_netdev_remove(id);
		lkl_netdev_free(nd);
		nd = NULL;
		return NX2H_EINVAL;
	}
	net_id = id;
	char a[20], b[20];
	struct in_addr d1 = { dns }, d2 = { dns2 };
	snprintf(a, sizeof(a), "%s", inet_ntoa(d1));
	snprintf(b, sizeof(b), "%s", dns2 ? inet_ntoa(d2) : "-");
	NX2_LOGI(NET, 14006, "network up: ifindex=%d 10.0.2.15/24 via 10.0.2.2, resolver 10.0.2.3 -> %s, %s", ifindex, a, b);
	return 0;
}

void nx2k_net_stop(void)
{
	if (net_id < 0)
		return;
	NX2_OP(SHUTDOWN, 30110, "network device off");
	/* lkl_netdev_remove() unbinds the device from its driver through a sysfs
	 * that it mounts on /sysfs. The guest's root is read-only by now and has
	 * no such folder: the device stayed bound, its memory was freed all the
	 * same and the kernel wrote to it once more at the halt. A tmpfs as the
	 * root has room for the folder; nobody opens another path after this. */
	long r = lkl_sys_mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
	if (!r)
		r = lkl_sys_chroot("/tmp");
	if (r)
		NX2_LOGW(SHUTDOWN, 30111, "network device: no root of its own (%ld)", r);
	lkl_netdev_remove(net_id);
	lkl_netdev_free(nd);
	nd = NULL;
	net_id = -1;
}

int nx2k_net_up(void) { return net_id >= 0; }

void nx2k_net_refresh_dns(void)
{
	if (net_id < 0 || !nd)
		return;
	uint32_t dns = 0, dns2 = 0;
	if (nx2h_net_init(&dns, &dns2) != 0)
		return;
	if (!dns) {
		dns = inet_addr("1.1.1.1");
		dns2 = inet_addr("8.8.8.8");
	} else if (!dns2) {
		dns2 = inet_addr("1.1.1.1");
	}
	nat_set_dns(nd, dns, dns2);
	char a[20], b[20];
	struct in_addr d1 = { dns }, d2 = { dns2 };
	snprintf(a, sizeof(a), "%s", inet_ntoa(d1));
	snprintf(b, sizeof(b), "%s", dns2 ? inet_ntoa(d2) : "-");
	NX2_LOGI(NET, 14009, "NAT DNS refreshed -> %s, %s", a, b);
}

/* pacman 7 confines its download process with Landlock and a seccomp
 * filter; LKL has neither (landlock_create_ruleset: ENOSYS) and pacman then
 * refuses to download ("switching to sandbox user 'alpm' failed"). Its own
 * options for such kernels are switched on; downloads still run as 'alpm'. */
static void pacman_sandbox_options(void)
{
	char buf[16384];
	int fd = (int)lkl_sys_open("/etc/pacman.conf", LKL_O_RDONLY, 0);
	if (fd < 0)
		return;
	long n = lkl_sys_read(fd, buf, sizeof(buf) - 1);
	lkl_sys_close(fd);
	if (n <= 0 || n >= (long)sizeof(buf) - 1)
		return;
	buf[n] = 0;
	int changed = 0;
	static const char *const opt[2] = { "DisableSandboxFilesystem", "DisableSandboxSyscalls" };
	for (int i = 0; i < 2; i++) {
		char commented[64];
		snprintf(commented, sizeof(commented), "\n#%s\n", opt[i]);
		char *p = strstr(buf, commented);
		if (p) {   /* "#Opt" -> " Opt" would leave a space; shift the rest left by one */
			memmove(p + 1, p + 2, strlen(p + 2) + 1);
			changed = 1;
		}
	}
	if (!changed)
		return;
	fd = (int)lkl_sys_open("/etc/pacman.conf.nx2", LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
	if (fd < 0)
		return;
	long len = (long)strlen(buf);
	long w = lkl_sys_write(fd, buf, (size_t)len);
	lkl_sys_fsync(fd);
	lkl_sys_close(fd);
	if (w == len && !lkl_sys_rename("/etc/pacman.conf.nx2", "/etc/pacman.conf"))
		NX2_LOGI(NET, 14008, "/etc/pacman.conf: DisableSandboxFilesystem, DisableSandboxSyscalls (no Landlock/seccomp in LKL)");
	else
		lkl_sys_unlink("/etc/pacman.conf.nx2");
}

/* the guest's /etc/resolv.conf points at the NAT's resolver (call after the
 * host task's chroot into the guest root) */
void nx2k_net_guest_config(void)
{
	/* Socket memory, in pages: Linux gives itself a sixteenth of its memory,
	 * 30 MiB here, and a browser with sixty connections runs against that
	 * and gets its data a second time. */
	static const char tcp_mem[] = "16384 24576 32768\n";
	int mem = (int)lkl_sys_open("/proc/sys/net/ipv4/tcp_mem", LKL_O_WRONLY, 0);
	if (mem >= 0) {
		lkl_sys_write(mem, tcp_mem, sizeof(tcp_mem) - 1);
		lkl_sys_close(mem);
	}
	static const char want[] = "# NX2Linux: the resolver of the NAT (forwarded to the host's)\nnameserver 10.0.2.3\n";
	char have[256] = "";
	int fd = (int)lkl_sys_open("/etc/resolv.conf", LKL_O_RDONLY, 0);
	if (fd >= 0) {
		long n = lkl_sys_read(fd, have, sizeof(have) - 1);
		have[n > 0 ? n : 0] = 0;
		lkl_sys_close(fd);
	}
	pacman_sandbox_options();
	if (!strcmp(have, want))
		return;
	lkl_sys_unlink("/etc/resolv.conf");   /* also a symlink to a resolver daemon's file */
	fd = (int)lkl_sys_open("/etc/resolv.conf", LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
	if (fd >= 0) {
		lkl_sys_write(fd, want, sizeof(want) - 1);
		lkl_sys_close(fd);
		NX2_LOGI(NET, 14007, "/etc/resolv.conf -> 10.0.2.3");
	}
}

/* SNTP (RFC 4330) from the host side: one question to each address of the
 * server until one answers. Sets the guest's wall clock offset. */
int nx2k_time_sync(const char *server, int64_t *offset_ns)
{
	struct addrinfo hints, *res = NULL, numeric;
	struct sockaddr_in sin;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	NX2_OP(TIME, 15000, "sntp %s", server);
	int own = 0;
	memset(&sin, 0, sizeof(sin));
	if (inet_aton(server, &sin.sin_addr)) {
		/* an address: no resolver needed (on the console a system service) */
#ifdef NX2_SWITCH2
		sin.sin_len = sizeof(sin);
#endif
		sin.sin_family = AF_INET;
		sin.sin_port = htons(123);
		memset(&numeric, 0, sizeof(numeric));
		numeric.ai_family = AF_INET;
		numeric.ai_addr = (struct sockaddr *)&sin;
		numeric.ai_addrlen = sizeof(sin);
		res = &numeric;
		own = 1;
	} else if (getaddrinfo(server, "123", &hints, &res) || !res) {
		NX2_LOGW(TIME, 15001, "sntp: %s not resolved", server);
		return -1;
	}
	int ok = -1;
	for (struct addrinfo *ai = res; ai && ok; ai = ai->ai_next) {
		int fd = socket(AF_INET, SOCK_DGRAM, 0);
		if (fd < 0) {
			NX2_LOGW(TIME, 15007, "SNTP socket errno=%d", errno);
			break;
		}
		unsigned char p[48] = { 0x23 };   /* LI 0, version 4, mode 3 (client) */
		int64_t t1 = nx2h_wall_ns();
		unsigned char cookie[8];
		nx2h_random(cookie, sizeof(cookie));
		memcpy(p + 40, cookie, sizeof(cookie));
		if (!connect(fd, ai->ai_addr, ai->ai_addrlen) && send(fd, p, sizeof(p), 0) == sizeof(p)) {
			struct pollfd pf = { fd, POLLIN, 0 };
			if (poll(&pf, 1, 1200) == 1 && (pf.revents & POLLIN) &&
			    recv(fd, p, sizeof(p), 0) == sizeof(p) && (p[0] & 7) == 4 && (p[0] >> 6) != 3 &&
			    p[1] && p[1] < 16 && !memcmp(cookie, p + 24, sizeof(cookie))) {
				int64_t t4 = nx2h_wall_ns();
				/* transmit timestamp: seconds since 1900 + fraction */
				uint32_t s = (uint32_t)p[40] << 24 | p[41] << 16 | p[42] << 8 | p[43];
				uint32_t f = (uint32_t)p[44] << 24 | p[45] << 16 | p[46] << 8 | p[47];
				int64_t server_ns = ((int64_t)s - 2208988800LL) * 1000000000LL + (int64_t)(((uint64_t)f * 1000000000ULL) >> 32);
				if (server_ns < 1767225600000000000LL) {
					close(fd);
					continue;
				}
				int64_t off = server_ns + (t4 - t1) / 2 - t4;
				nx2k_set_wall_offset(off);
				if (offset_ns)
					*offset_ns = off;
				char ip[20];
				snprintf(ip, sizeof(ip), "%s", inet_ntoa(((struct sockaddr_in *)ai->ai_addr)->sin_addr));
				NX2_LOGI(TIME, 15002, "clock set from %s (%s, stratum %d): host clock off by %.3f s, round trip %.0f ms",
					 server, ip, p[1], off / 1e9, (t4 - t1) / 1e6);
				ok = 0;
			}
		} else {
			NX2_LOGW(TIME, 15008, "SNTP connect/send errno=%d", errno);
		}
		close(fd);
	}
	if (!own)
		freeaddrinfo(res);
	if (ok)
		NX2_LOGW(TIME, 15003, "sntp: no answer from %s", server);
	return ok;
}
