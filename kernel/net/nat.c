/* SPDX-License-Identifier: GPL-2.0-only
 * From Firefox Ounce (gx/nat.c, GPL-2.0, Switch2-Custom-Homebrew-Pack),
 * taken over unchanged except for logging (NX2 diagnostics instead of
 * host_log), the loader-exit hook, which NX2Linux does not have, and the
 * resolver questions: several per flow, matched by DNS id (NX2Linux 0.3.1:
 * glibc asks A and AAAA at once from one port; with one question per flow
 * the second answer was dropped as a duplicate and names failed to resolve,
 * e.g. pacman's parallel downloads); and a thread for what the kernel sends
 * (0.5.5, below).
 *
 * nat.c - a network device for LKL made of host sockets.
 *
 * The kernel's network stack is the guest's (sockets, poll and epoll all stay
 * inside LKL), but a homebrew on Horizon has no network card to give it, only
 * BSD sockets. So this device answers the Ethernet frames of the kernel
 * itself: it is the gateway and every remote machine at once. ARP is answered
 * directly, each UDP flow becomes a host UDP socket, and each TCP connection
 * is terminated here and carried on by a host TCP socket.
 *
 * The TCP side is small because the "wire" to the kernel loses nothing and
 * never reorders: no congestion control, a fixed window, and go-back-N from a
 * timer for the rare frame the kernel drops. Only what POSIX sockets offer is
 * used, so the same file serves the PC and the Switch.
 *
 * The kernel hands over a frame, and asks for the next one, with LKL's only
 * CPU held. Until 0.5.5 it then waited for the lock of the connections, which
 * the poll thread keeps while the console's network service brings the data,
 * milliseconds each time: a download of 15 MB/s took the desktop down to 15
 * pictures a second. Now neither side of the kernel waits: nat_tx only notes
 * the frame, for a thread that does the rest, and nat_rx takes from a row
 * that needs no lock (tools/test-nat-stall.sh).
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <lkl_host.h>
#include "nat.h"
#include "nx2diag.h"
#include "nx2host.h"

/* Says what went wrong, the first few times of each kind: a page that does
 * not load leaves nothing else to tell why. */
#define COMPLAIN(...)                                \
	do {                                         \
		static int said;                     \
		if (said < 6 && ++said)              \
			NX2_LOGW(NET, 14090, "nat: " __VA_ARGS__); \
	} while (0)

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* A browser keeps a hundred connections open and asks for names by the dozen,
 * each question from a port of its own. */
#define MAX_TCP 256
#define MAX_UDP 64
#define QUEUE_FRAMES 512      /* for the kernel; these two are powers of two */
#define SENT_FRAMES 1024      /* from the kernel: more than sixteen connections may send at once */
#define FRAME_MAX 1514
#define MSS 1460
#define TCP_BUFFER 262144
#define TCP_RCVBUF_KB 512     /* the host socket's, below */
#define TCP_SNDBUF_KB 512
#define WINDOW 65535
#define GUEST_WINDOW_MAX 262144
#define RETRANSMIT_MS 400
#define AGAIN_MS 250               /* the longest wait after three equal acks */
#define CONNECT_MS 30000
#define UDP_IDLE_MS 60000

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10

static const uint8_t gateway_mac[6] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };
static const uint8_t guest_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };

enum { T_FREE, T_CONNECTING, T_SYNACK, T_OPEN };

/* Addresses and ports are kept in host byte order. */
struct tcp_conn {
	int state, fd;
	uint32_t remote;
	uint16_t gport, rport;
	uint32_t rcv_nxt;                  /* next byte expected from the guest */
	uint32_t iss, snd_una, snd_nxt;    /* our sequence space, towards the guest */
	uint32_t guest_window;
	uint8_t guest_wscale;              /* RFC 7323 shift from guest SYN (0..14) */
	uint8_t has_wscale;                /* 1 if guest offered Window Scale */
	uint8_t *buf;                      /* from the host, not yet acked: starts at snd_una */
	uint32_t buf_len;
	uint8_t *out;                      /* from the guest, acked, not yet taken by the host */
	uint32_t out_len;                  /* (at most WINDOW: what our window left room for) */
	int host_eof, fin_sent, fin_acked, guest_fin, dup_acks;
	int host_shut;                     /* the guest's FIN passed on to the host */
	uint64_t timer;                    /* last progress, for retransmission */
	uint64_t again;                    /* when it was last sent again from snd_una, */
	uint32_t again_wait;               /* and how long to wait until the next time, ms */
	int backoff;                       /* doubles RETRANSMIT_MS while nothing gets through */
	uint64_t active;                   /* last time anything went either way */
	uint32_t life;                     /* which of the connections this slot has held */
};

struct udp_flow {
	int fd;                            /* -1 when free */
	uint16_t gport;
	uint64_t used;
	/* Questions to the resolver that have no answer yet (by DNS id): asked
	 * again here, sooner than the guest would, since one lost datagram is
	 * a page that does not load. */
	struct dns_q {
		uint8_t question[512];
		uint16_t len, port, id;
		uint8_t asked;             /* times: 0 when the slot is free */
		uint64_t asked_at, first_asked;
	} q[4];
	uint32_t life;                     /* which of the exchanges this slot has held */
};

struct frame {
	uint16_t len;
	uint8_t data[FRAME_MAX];
};

struct nat {
	struct lkl_netdev dev;
	pthread_mutex_t lock;              /* everything but the two rows of frames */
	struct frame *queue;               /* frames for the kernel: put there under the lock, */
	uint32_t put, taken;               /* taken without it (nat_rx, one at a time) */
	struct frame *sent;                /* frames from the kernel (nat_tx, one at a time), */
	uint32_t sent_put, sent_done;      /* done by the thread */
	nx2h_thread_t thread;
	int running, stop;
	uint32_t rx_offered;               /* queued when the poll thread last returned RX */
	uint64_t rx_offered_at;
	int wake_fd;                       /* a UDP socket connected to itself */
	int waiting;                       /* the poll thread is in poll() and nobody woke it yet */
	int look;                          /* there is something new for it to wait for */
	int closing;
	uint32_t dns, dns2;                /* host byte order; dns2 may be 0 */
	uint32_t lives;                    /* connections opened so far */
	uint16_t ip_id;
	struct tcp_conn tcp[MAX_TCP];
	uint16_t window;                   /* in the segments queued now: the connection's */
	uint8_t syn_wscale;                /* echo WScale option in next SYN-ACK */
	struct udp_flow udp[MAX_UDP];
};

#ifndef NX2_SWITCH2
/* Simulator: NX2SIM_NET_SLOW_US is how long each call of the host's sockets
 * takes. On the console the network service needs milliseconds when it is
 * busy (tools/test-nat-stall.sh). */
static void slow(void)
{
	static int us = -1;

	if (us < 0) {
		const char *e = getenv("NX2SIM_NET_SLOW_US");
		us = e ? atoi(e) : 0;
	}
	if (us)
		nx2h_sleep_ns((uint64_t)us * 1000);
}
#define recv(...) (slow(), recv(__VA_ARGS__))
#define send(...) (slow(), send(__VA_ARGS__))
#endif

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void set_nonblocking(int fd)
{
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

static void wake(struct nat *nat)
{
	char c = 0;

	if (nat->wake_fd >= 0)
		send(nat->wake_fd, &c, 1, MSG_NOSIGNAL);
}

/* frames that wait for the kernel */
static uint32_t queued(struct nat *nat)
{
	return nat->put - __atomic_load_n(&nat->taken, __ATOMIC_ACQUIRE);
}

/* ---------- building frames for the kernel ---------- */

static void put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v); }
static uint16_t get16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }

static uint32_t sum16(const uint8_t *p, size_t len, uint32_t sum)
{
	for (; len > 1; p += 2, len -= 2)
		sum += p[0] << 8 | p[1];
	if (len)
		sum += p[0] << 8;
	return sum;
}

static uint16_t fold(uint32_t sum)
{
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return ~sum;
}

/* The next free slot of the queue, or NULL if the kernel is not keeping up. */
static struct frame *queue_slot(struct nat *nat)
{
	if (queued(nat) == QUEUE_FRAMES)
		return NULL;
	return &nat->queue[nat->put % QUEUE_FRAMES];
}

/* The slot is filled: the kernel may have it. */
static void queue_put(struct nat *nat)
{
	__atomic_store_n(&nat->put, nat->put + 1, __ATOMIC_RELEASE);
}

/* Fills the Ethernet and IPv4 headers of an IPv4 frame whose payload (l4_len
 * bytes at data + 34) is already there, checksums it and queues it. */
static void queue_ip(struct nat *nat, struct frame *f, uint8_t proto, uint32_t src,
		     size_t l4_len)
{
	uint8_t *eth = f->data, *ip = eth + 14, *l4 = ip + 20;
	uint32_t sum;

	memcpy(eth, guest_mac, 6);
	memcpy(eth + 6, gateway_mac, 6);
	put16(eth + 12, 0x0800);
	ip[0] = 0x45;
	ip[1] = 0;
	put16(ip + 2, 20 + l4_len);
	put16(ip + 4, nat->ip_id++);
	put16(ip + 6, 0x4000);             /* don't fragment */
	ip[8] = 64;
	ip[9] = proto;
	put16(ip + 10, 0);
	put32(ip + 12, src);
	put32(ip + 16, NAT_GUEST);
	put16(ip + 10, fold(sum16(ip, 20, 0)));

	sum = sum16(ip + 12, 8, proto + l4_len);
	if (proto == IPPROTO_TCP) {
		put16(l4 + 16, 0);
		put16(l4 + 16, fold(sum16(l4, l4_len, sum)));
	} else {
		uint16_t check;

		put16(l4 + 6, 0);
		check = fold(sum16(l4, l4_len, sum));
		put16(l4 + 6, check ? check : 0xffff);
	}
	f->len = 34 + l4_len;
	queue_put(nat);
}

/* Queues a TCP segment; with options, a SYN-ACK announcing our MSS. Returns 0
 * if the queue was full. */
static int queue_tcp(struct nat *nat, uint32_t remote, uint16_t rport, uint16_t gport,
		     uint32_t seq, uint32_t ack, uint8_t flags, const uint8_t *data, size_t len)
{
	struct frame *f = queue_slot(nat);
	int with_ws = (flags & TH_SYN) && nat->syn_wscale;
	size_t hdr = (flags & TH_SYN) ? (with_ws ? 28 : 24) : 20;
	uint8_t *tcp;

	if (!f)
		return 0;
	tcp = f->data + 34;
	put16(tcp, rport);
	put16(tcp + 2, gport);
	put32(tcp + 4, seq);
	put32(tcp + 8, ack);
	tcp[12] = hdr / 4 << 4;
	tcp[13] = flags;
	put16(tcp + 14, nat->window);
	put16(tcp + 18, 0);
	if (flags & TH_SYN) {
		tcp[20] = 2;               /* maximum segment size */
		tcp[21] = 4;
		put16(tcp + 22, MSS);
		if (with_ws) {
			tcp[24] = 3;       /* RFC 7323 window scale: shift 0 for our receive window */
			tcp[25] = 3;
			tcp[26] = 0;
			tcp[27] = 1;       /* NOP padding to 4-byte boundary */
		}
	}
	if (len)
		memcpy(tcp + hdr, data, len);
	queue_ip(nat, f, IPPROTO_TCP, remote, hdr + len);
	return 1;
}

/* ---------- TCP ---------- */

static void tcp_free(struct tcp_conn *c)
{
	if (c->fd >= 0)
		close(c->fd);
	free(c->buf);
	free(c->out);
	memset(c, 0, sizeof(*c));
	c->fd = -1;
}

/* Tells the guest the connection is gone, and forgets it. */
static void tcp_reset(struct nat *nat, struct tcp_conn *c)
{
	queue_tcp(nat, c->remote, c->rport, c->gport, c->snd_nxt, c->rcv_nxt, TH_RST | TH_ACK,
		  NULL, 0);
	tcp_free(c);
}

/* The window the guest is told: what is left of the room for its data that
 * the host has not taken yet. Each byte acked fills it as much as it moves
 * the window on: its right edge never goes back. */
static void tcp_window(struct nat *nat, struct tcp_conn *c)
{
	nat->window = c ? WINDOW - c->out_len : WINDOW;
	nat->syn_wscale = c ? c->has_wscale : 0;
}

/* What the guest sent and the host could not take yet goes to it now. Returns
 * -1 if the connection is gone. */
static int tcp_flush(struct nat *nat, struct tcp_conn *c)
{
	uint32_t before = c->out_len;

	while (c->out_len) {
		ssize_t n = send(c->fd, c->out, c->out_len, MSG_NOSIGNAL);

		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				break;
			tcp_reset(nat, c);
			return -1;
		}
		memmove(c->out, c->out + n, c->out_len - n);
		c->out_len -= n;
	}
	if (!c->out_len && c->guest_fin && !c->host_shut) {
		shutdown(c->fd, SHUT_WR);
		c->host_shut = 1;
	}
	if (!c->out_len && c->guest_fin && c->fin_acked) {
		tcp_free(c);
		return -1;
	}
	/* A window that opens again: the guest may be waiting for it. */
	if (c->out_len < before && (before >= WINDOW - MSS || !c->out_len || before - c->out_len >= 4 * MSS)) {
		tcp_window(nat, c);
		queue_tcp(nat, c->remote, c->rport, c->gport, c->snd_nxt, c->rcv_nxt, TH_ACK, NULL, 0);
	}
	return 0;
}

static void tcp_ack(struct nat *nat, struct tcp_conn *c)
{
	queue_tcp(nat, c->remote, c->rport, c->gport, c->snd_nxt, c->rcv_nxt, TH_ACK, NULL, 0);
}

/* Sends what the guest's window allows of the buffered data, then our FIN. */
static void tcp_output(struct nat *nat, struct tcp_conn *c)
{
	if (c->state != T_OPEN)
		return;
	for (;;) {
		uint32_t off = c->snd_nxt - c->snd_una, len;

		if (off >= c->buf_len || off >= c->guest_window)
			break;
		len = c->buf_len - off;
		if (len > MSS)
			len = MSS;
		if (len > c->guest_window - off)
			len = c->guest_window - off;
		if (!queue_tcp(nat, c->remote, c->rport, c->gport, c->snd_nxt, c->rcv_nxt,
			       TH_ACK | TH_PSH, c->buf + off, len))
			return;
		c->snd_nxt += len;
	}
	if (c->host_eof && !c->fin_sent && c->snd_nxt - c->snd_una == c->buf_len &&
	    queue_tcp(nat, c->remote, c->rport, c->gport, c->snd_nxt, c->rcv_nxt,
		      TH_FIN | TH_ACK, NULL, 0)) {
		c->fin_sent = 1;
		c->snd_nxt++;
	}
}

static struct tcp_conn *tcp_find(struct nat *nat, uint16_t gport, uint32_t remote, uint16_t rport)
{
	for (int i = 0; i < MAX_TCP; i++) {
		struct tcp_conn *c = &nat->tcp[i];

		if (c->state != T_FREE && c->gport == gport && c->remote == remote &&
		    c->rport == rport)
			return c;
	}
	return NULL;
}

/* The host has no socket left to give (Horizon has a couple of dozen for a
 * program): the connection nothing has gone through for longest is closed to
 * make room, if it has been quiet for a while. A browser keeps connections
 * open in case it needs them again and opens another when one is gone. */
#define QUIET_MS 4000

static int tcp_evict(struct nat *nat)
{
	struct tcp_conn *oldest = NULL;
	uint64_t now = now_ms();

	for (int i = 0; i < MAX_TCP; i++) {
		struct tcp_conn *c = &nat->tcp[i];

		if (c->state == T_OPEN && !c->buf_len && now - c->active >= QUIET_MS &&
		    (!oldest || c->active < oldest->active))
			oldest = c;
	}
	if (!oldest)
		return 0;
	tcp_reset(nat, oldest);
	return 1;
}

static void tcp_open(struct nat *nat, uint16_t gport, uint32_t remote, uint16_t rport,
		     uint32_t seq, uint32_t window, const uint8_t *opts, size_t opts_len)
{
	struct sockaddr_in sa = { 0 };
	struct tcp_conn *c = NULL;

	for (int i = 0; i < MAX_TCP && !c; i++)
		if (nat->tcp[i].state == T_FREE)
			c = &nat->tcp[i];
	if (c) {
		c->buf = malloc(TCP_BUFFER);
		c->fd = c->buf ? socket(AF_INET, SOCK_STREAM, 0) : -1;
		if (c->buf && c->fd < 0 && tcp_evict(nat))
			c->fd = socket(AF_INET, SOCK_STREAM, 0);
	}
	if (!c || c->fd < 0) {
		/* No room for it now: nothing is answered, and the guest asks
		 * again in a second, when there may be. Refusing would be an
		 * error on the page. */
		if (!c)
			COMPLAIN("%d connections at once, one more waits\n", MAX_TCP);
		else
			COMPLAIN("no socket for a connection (error %d)\n", errno);
		if (c)
			tcp_free(c);
		return;
	}
	set_nonblocking(c->fd);
	/* Room to receive before the connection is made (its window scale is
	 * chosen then): the console's sockets keep the 32 KB they start with
	 * (host_nx.c), and a download had 32 KB in flight, 4.5 MB/s at 7 ms
	 * from a server, where the Wi-Fi gives three times that.
	 * GX_NET_RCVBUF=<KB>: another size; 0, the system's. */
	{
		static int kb = -1;
		int bytes;

		if (kb < 0) {
			const char *e = getenv("GX_NET_RCVBUF");

			kb = e ? atoi(e) : TCP_RCVBUF_KB;
		}
		bytes = kb << 10;
		if (kb > 0 && setsockopt(c->fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes)))
			COMPLAIN("receive buffer of %d KB refused (error %d)\n", kb, errno);
	}
	/* And to send: they start with 16 KB (host_nx.c), 16 KB in flight, an
	 * upload of 2.5 Mbit/s at 44 ms from a server. GX_NET_SNDBUF=<KB>. */
	{
		static int kb = -1;
		int bytes;

		if (kb < 0) {
			const char *e = getenv("GX_NET_SNDBUF");

			kb = e ? atoi(e) : TCP_SNDBUF_KB;
		}
		bytes = kb << 10;
		if (kb > 0 && setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)))
			COMPLAIN("send buffer of %d KB refused (error %d)\n", kb, errno);
	}
#ifdef NX2_SWITCH2
	sa.sin_len = sizeof(sa);
#endif
	sa.sin_family = AF_INET;
	sa.sin_port = htons(rport);
	/* DNS libraries retry truncated UDP answers over TCP to the same virtual IP. */
	sa.sin_addr.s_addr = htonl(remote == NAT_DNS && rport == 53 ? nat->dns :
				  remote == NAT_GATEWAY ? INADDR_LOOPBACK : remote);
	c->state = T_CONNECTING;
	c->gport = gport;
	c->remote = remote;
	c->rport = rport;
	c->rcv_nxt = seq + 1;
	c->guest_window = window;
	c->guest_wscale = 0;
	c->has_wscale = 0;
	for (size_t i = 0; i < opts_len;) {
		uint8_t kind = opts[i];

		if (kind == 0)
			break;
		if (kind == 1) {
			i++;
			continue;
		}
		if (i + 1 >= opts_len)
			break;
		uint8_t olen = opts[i + 1];

		if (olen < 2 || i + olen > opts_len)
			break;
		if (kind == 3 && olen == 3) {
			c->guest_wscale = opts[i + 2] <= 14 ? opts[i + 2] : 14;
			c->has_wscale = 1;
		}
		i += olen;
	}
	c->timer = c->active = now_ms();
	c->life = ++nat->lives;
	nat->look = 1;
	if (connect(c->fd, (struct sockaddr *)&sa, sizeof(sa)) && errno != EINPROGRESS) {
		COMPLAIN("cannot connect to %u.%u.%u.%u:%u (error %d)\n", remote >> 24, remote >> 16 & 255,
			 remote >> 8 & 255, remote & 255, rport, errno);
		tcp_reset(nat, c);
	}
}

/* A segment from the guest. */
static void tcp_input(struct nat *nat, uint32_t remote, const uint8_t *tcp, size_t len)
{
	uint16_t gport = get16(tcp), rport = get16(tcp + 2);
	uint32_t seq = get32(tcp + 4), ack = get32(tcp + 8);
	size_t hdr = (tcp[12] >> 4) * 4;
	uint8_t flags = tcp[13];
	uint32_t window = get16(tcp + 14);
	struct tcp_conn *c = tcp_find(nat, gport, remote, rport);
	size_t data_len;

	tcp_window(nat, c);
	if (hdr < 20 || hdr > len)
		return;
	data_len = len - hdr;

	if (!c) {
		if ((flags & (TH_SYN | TH_ACK | TH_RST)) == TH_SYN)
			tcp_open(nat, gport, remote, rport, seq, window, tcp + 20, hdr - 20);
		else if (!(flags & TH_RST))
			queue_tcp(nat, remote, rport, gport, (flags & TH_ACK) ? ack : 0,
				  seq + data_len + !!(flags & (TH_SYN | TH_FIN)), TH_RST | TH_ACK,
				  NULL, 0);
		return;
	}
	if (flags & TH_RST) {
		tcp_free(c);
		return;
	}
	if (!(flags & TH_SYN) && c->has_wscale) {
		uint64_t scaled = (uint64_t)window << c->guest_wscale;

		window = scaled > GUEST_WINDOW_MAX ? GUEST_WINDOW_MAX : (uint32_t)scaled;
	}
	c->active = now_ms();
	if (flags & TH_SYN) {
		/* Its SYN again: ours got lost, or the host is still connecting. */
		if (c->state == T_SYNACK)
			queue_tcp(nat, remote, rport, gport, c->iss, c->rcv_nxt, TH_SYN | TH_ACK,
				  NULL, 0);
		return;
	}
	if (c->state == T_CONNECTING || !(flags & TH_ACK))
		return;

	if (c->state == T_SYNACK) {
		if (ack != c->iss + 1)
			return;
		c->state = T_OPEN;
		c->snd_una = c->snd_nxt = ack;
		c->timer = now_ms();
	} else if (ack - c->snd_una > 0 && ack - c->snd_una <= c->snd_nxt - c->snd_una) {
		uint32_t acked = ack - c->snd_una;

		if (c->fin_sent && acked > c->buf_len) {
			c->fin_acked = 1;
			acked = c->buf_len;
		}
		memmove(c->buf, c->buf + acked, c->buf_len - acked);
		if (c->buf_len == TCP_BUFFER)
			nat->look = 1;     /* it did not listen to this one */
		c->buf_len -= acked;
		c->snd_una = ack;
		c->dup_acks = 0;
		c->backoff = 0;
		c->again_wait = 0;
		c->timer = now_ms();
	} else if (ack == c->snd_una && !data_len && window && window == c->guest_window &&
		   c->snd_nxt != c->snd_una && ++c->dup_acks >= 3 && now_ms() - c->again >= c->again_wait) {
		/* It is missing something: send again from what it acked, at once
		 * (frames get lost in bunches here). But when that did not help and
		 * it is still missing the same, wait 2, 4, 8 ... ms before the next
		 * time. A guest short of socket memory throws the segment away
		 * again and answers every other one with one more of these: the two
		 * went on like that for good, in the kernel, and the program that
		 * had to read the data never ran (Switch 2, session 65, Firefox
		 * with many connections; tools/test-nat-pressure.sh). */
		c->snd_nxt = c->snd_una;
		c->fin_sent = c->fin_acked;
		c->dup_acks = 0;
		c->again = now_ms();
		c->again_wait = c->again_wait ? c->again_wait * 2 : 2;
		if (c->again_wait > AGAIN_MS)
			c->again_wait = AGAIN_MS;
	}
	c->guest_window = window;

	if (data_len || (flags & TH_FIN)) {
		size_t taken = 0;

		if (seq == c->rcv_nxt && data_len && !c->guest_fin) {
			ssize_t n = 0;
			size_t keep;

			/* To the host at once if nothing waits before it; what
			 * it does not take waits here, acked, as long as the
			 * window we gave leaves room. Not acked (the guest
			 * sends it again): only what goes past that. */
			if (!c->out_len) {
				n = send(c->fd, tcp + hdr, data_len, MSG_NOSIGNAL);
				if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
					tcp_reset(nat, c);
					return;
				}
				if (n < 0)
					n = 0;
			}
			keep = data_len - n;
			if (keep > WINDOW - c->out_len)
				keep = WINDOW - c->out_len;
			if (keep && !c->out)
				c->out = malloc(WINDOW);
			if (!c->out)
				keep = 0;
			if (keep) {
				if (!c->out_len)
					nat->look = 1;
				memcpy(c->out + c->out_len, tcp + hdr + n, keep);
				c->out_len += keep;
			}
			taken = n + keep;
			c->rcv_nxt += taken;
		}
		if ((flags & TH_FIN) && seq + data_len == c->rcv_nxt && taken == data_len &&
		    !c->guest_fin) {
			c->rcv_nxt++;
			c->guest_fin = 1;
			if (!c->out_len) {
				shutdown(c->fd, SHUT_WR);
				c->host_shut = 1;
			}
		}
		tcp_window(nat, c);
		tcp_ack(nat, c);
	}
	if (c->guest_fin && c->fin_acked && !c->out_len) {
		tcp_free(c);
		return;
	}
	tcp_output(nat, c);
}

/* The host side of a connection has something to say. */
static void tcp_host_event(struct nat *nat, struct tcp_conn *c, int revents)
{
	if (c->state == T_CONNECTING) {
		int error = 0;
		socklen_t len = sizeof(error);

		if (!(revents & (POLLOUT | POLLERR | POLLHUP | POLLNVAL)))
			return;
		if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &error, &len) || error ||
		    (revents & (POLLERR | POLLHUP | POLLNVAL))) {
			COMPLAIN("connection to %u.%u.%u.%u:%u failed (error %d, events %#x)\n",
				 c->remote >> 24, c->remote >> 16 & 255, c->remote >> 8 & 255,
				 c->remote & 255, c->rport, error, revents);
			tcp_reset(nat, c);
			return;
		}
		/* Any initial sequence number will do on a private wire. */
		c->iss = (uint32_t)now_ms() * 2654435761u + c->gport;
		c->snd_una = c->iss;
		c->snd_nxt = c->iss + 1;
		c->state = T_SYNACK;
		c->timer = now_ms();
		queue_tcp(nat, c->remote, c->rport, c->gport, c->iss, c->rcv_nxt, TH_SYN | TH_ACK,
			  NULL, 0);
		return;
	}
	tcp_window(nat, c);
	if (c->state == T_OPEN && c->out_len && (revents & (POLLOUT | POLLERR | POLLHUP)) &&
	    tcp_flush(nat, c))
		return;
	if (c->state == T_OPEN && !c->host_eof && c->buf_len < TCP_BUFFER) {
		ssize_t n = recv(c->fd, c->buf + c->buf_len, TCP_BUFFER - c->buf_len, 0);

		if (n > 0) {
			if (!c->buf_len)
				c->timer = now_ms();
			c->active = now_ms();
			c->buf_len += n;
		} else if (n == 0) {
			c->host_eof = 1;
		} else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
			tcp_reset(nat, c);
			return;
		}
		tcp_output(nat, c);
	}
}

/* Questions to the resolver that have waited a while are asked again. */
static void udp_timers(struct nat *nat, uint64_t now)
{
	for (int i = 0; i < MAX_UDP; i++) {
		struct udp_flow *f = &nat->udp[i];
		struct sockaddr_in sa = { 0 };

		if (f->fd < 0)
			continue;
		for (int k = 0; k < 4; k++) {
			struct dns_q *q = &f->q[k];

			if (!q->asked || now - q->asked_at < (q->asked == 1 ? 300 : 1000))
				continue;
			/* Two UDP attempts without a reply. Signal truncation to the
			 * stub resolver. Never invent resource records or an address. */
			if (q->asked >= 2 && q->port == 53 && q->len >= 12) {
				struct frame *slot = queue_slot(nat);
				if (slot && q->len <= FRAME_MAX - 42) {
					uint8_t *udp = slot->data + 34;
					put16(udp, 53);
					put16(udp + 2, f->gport);
					put16(udp + 4, 8 + q->len);
					memcpy(udp + 8, q->question, q->len);
					udp[10] |= 0x82;  /* QR + TC */
					queue_ip(nat, slot, IPPROTO_UDP, NAT_DNS, 8 + q->len);
					q->asked = 0;
					continue;
				}
			}
			if (q->asked >= 5) {
				COMPLAIN("a name got no answer in %u ms\n", (unsigned)(now - q->first_asked));
				q->asked = 0;
				continue;
			}
			q->asked++;
			q->asked_at = now;
#ifdef NX2_SWITCH2
			sa.sin_len = sizeof(sa);
#endif
			sa.sin_family = AF_INET;
			sa.sin_port = htons(q->port);
			sa.sin_addr.s_addr = htonl(nat->dns);
			sendto(f->fd, q->question, q->len, MSG_NOSIGNAL, (struct sockaddr *)&sa, sizeof(sa));
			if (nat->dns2) {
				sa.sin_addr.s_addr = htonl(nat->dns2);
				sendto(f->fd, q->question, q->len, MSG_NOSIGNAL, (struct sockaddr *)&sa, sizeof(sa));
			}
		}
	}
}

static void tcp_timers(struct nat *nat, uint64_t now)
{
	for (int i = 0; i < MAX_TCP; i++) {
		struct tcp_conn *c = &nat->tcp[i];

		tcp_window(nat, c);
		if (c->state == T_CONNECTING && now - c->timer > CONNECT_MS) {
			tcp_reset(nat, c);
		} else if (c->state == T_SYNACK && now - c->timer > RETRANSMIT_MS) {
			c->timer = now;
			queue_tcp(nat, c->remote, c->rport, c->gport, c->iss, c->rcv_nxt,
				  TH_SYN | TH_ACK, NULL, 0);
		} else if (c->state == T_OPEN) {
			if (c->snd_nxt != c->snd_una && now - c->timer > (uint64_t)RETRANSMIT_MS << c->backoff) {
				c->timer = now;
				c->snd_nxt = c->snd_una;
				c->fin_sent = c->fin_acked;
				if (c->backoff < 2)
					c->backoff++;
			} else if (c->snd_nxt == c->snd_una && c->buf_len && !c->guest_window && now - c->timer > RETRANSMIT_MS) {
				/* Its window was shut, and the news that it opened may
				 * have got lost: an old byte's place, it answers that. */
				c->timer = now;
				queue_tcp(nat, c->remote, c->rport, c->gport, c->snd_una - 1, c->rcv_nxt, TH_ACK, NULL, 0);
			}
			tcp_output(nat, c);
		}
	}
}

/* ---------- UDP ---------- */

static struct udp_flow *udp_flow(struct nat *nat, uint16_t gport)
{
	struct udp_flow *f = NULL, *oldest = &nat->udp[0];

	for (int i = 0; i < MAX_UDP; i++) {
		if (nat->udp[i].fd >= 0 && nat->udp[i].gport == gport)
			return &nat->udp[i];
		if (nat->udp[i].fd < 0 && !f)
			f = &nat->udp[i];
		if (nat->udp[i].used < oldest->used)
			oldest = &nat->udp[i];
	}
	if (!f) {
		if (now_ms() - oldest->used < 5000)
			COMPLAIN("%d UDP exchanges at once, the oldest is dropped\n", MAX_UDP);
		f = oldest;
		close(f->fd);
	}
	f->fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (f->fd < 0 && tcp_evict(nat))
		f->fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (f->fd < 0) {
		COMPLAIN("no socket for UDP (error %d)\n", errno);
		return NULL;
	}
	set_nonblocking(f->fd);
	f->gport = gport;
	f->life = ++nat->lives;
	nat->look = 1;
	memset(f->q, 0, sizeof(f->q));
	return f;
}

static void udp_input(struct nat *nat, uint32_t remote, const uint8_t *udp, size_t len)
{
	struct sockaddr_in sa = { 0 };
	struct udp_flow *f;

	if (len < 8 || get16(udp + 4) < 8 || get16(udp + 4) > len)
		return;
	f = udp_flow(nat, get16(udp));
	if (!f)
		return;
	f->used = now_ms();
#ifdef NX2_SWITCH2
	sa.sin_len = sizeof(sa);
#endif
	sa.sin_family = AF_INET;
	sa.sin_port = htons(get16(udp + 2));
	if (remote == NAT_DNS) {
		size_t size = get16(udp + 4) - 8;

		/* To both resolvers of the host, and kept to ask again. */
		if (size >= 12 && size <= sizeof(f->q[0].question)) {
			uint16_t id = get16(udp + 8);
			struct dns_q *q = NULL;
			for (int k = 0; k < 4 && !q; k++)   /* the guest asking the same again */
				if (f->q[k].asked && f->q[k].id == id)
					q = &f->q[k];
			for (int k = 0; k < 4 && !q; k++)
				if (!f->q[k].asked)
					q = &f->q[k];
			if (!q) {   /* four waiting already: the oldest gives way */
				q = &f->q[0];
				for (int k = 1; k < 4; k++)
					if (f->q[k].first_asked < q->first_asked)
						q = &f->q[k];
			}
			memcpy(q->question, udp + 8, size);
			q->len = (uint16_t)size;
			q->port = get16(udp + 2);
			q->id = id;
			q->asked = 1;
			q->asked_at = q->first_asked = f->used;
		}
		if (nat->dns2) {
			sa.sin_addr.s_addr = htonl(nat->dns2);
			sendto(f->fd, udp + 8, size, MSG_NOSIGNAL, (struct sockaddr *)&sa, sizeof(sa));
		}
		remote = nat->dns;
	} else if (remote == NAT_GATEWAY) {
		remote = INADDR_LOOPBACK;
	}
	sa.sin_addr.s_addr = htonl(remote);
	if (sendto(f->fd, udp + 8, get16(udp + 4) - 8, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		static unsigned errors;
		if (errors++ < 8)
			COMPLAIN("UDP send port %u failed errno=%d\n", ntohs(sa.sin_port), errno);
	}
}

static void udp_host_event(struct nat *nat, struct udp_flow *f)
{
	for (;;) {
		struct frame *slot = queue_slot(nat);
		struct sockaddr_in sa;
		socklen_t sa_len = sizeof(sa);
		uint32_t remote;
		uint8_t *udp;
		ssize_t n;

		if (!slot)
			return;
		udp = slot->data + 34;
		n = recvfrom(f->fd, udp + 8, FRAME_MAX - 42, 0, (struct sockaddr *)&sa, &sa_len);
		if (n < 0)
			return;
		remote = ntohl(sa.sin_addr.s_addr);
		if ((remote == nat->dns || (nat->dns2 && remote == nat->dns2)) && ntohs(sa.sin_port) == 53) {
			remote = NAT_DNS;
			struct dns_q *q = NULL;
			if (n >= 2)
				for (int k = 0; k < 4 && !q; k++)
					if (f->q[k].asked && f->q[k].id == get16(udp + 8))
						q = &f->q[k];
			if (q) {
				uint64_t took = now_ms() - q->first_asked;

				if (took > 700)
					COMPLAIN("a name took %u ms to resolve (asked %d times)\n",
						 (unsigned)took, q->asked);
				q->asked = 0;
			} else {
				continue;   /* answered already (the other resolver, or a repeat) */
			}
		}
		else if (remote == INADDR_LOOPBACK)
			remote = NAT_GATEWAY;
		put16(udp, ntohs(sa.sin_port));
		put16(udp + 2, f->gport);
		put16(udp + 4, 8 + n);
		queue_ip(nat, slot, IPPROTO_UDP, remote, 8 + n);
		f->used = now_ms();
	}
}

/* ---------- the device ---------- */

static void arp_input(struct nat *nat, const uint8_t *frame, size_t len)
{
	struct frame *f;
	uint8_t *arp;

	/* A request for anyone but the guest itself: we are everyone. */
	if (len < 42 || get16(frame + 20) != 1 || get32(frame + 38) == NAT_GUEST ||
	    !(f = queue_slot(nat)))
		return;
	memcpy(f->data, frame + 6, 6);
	memcpy(f->data + 6, gateway_mac, 6);
	put16(f->data + 12, 0x0806);
	arp = f->data + 14;
	memcpy(arp, frame + 14, 6);        /* hardware and protocol types, sizes */
	put16(arp + 6, 2);                 /* reply */
	memcpy(arp + 8, gateway_mac, 6);
	memcpy(arp + 14, frame + 38, 4);   /* the address asked for */
	memcpy(arp + 18, frame + 22, 10);  /* back to the asker */
	f->len = 42;
	queue_put(nat);
}

/* A frame from the guest; lock held. */
static void guest_frame(struct nat *nat, const struct frame *f)
{
	const uint8_t *frame = f->data, *ip = frame + 14;
	size_t len = f->len, ihl, ip_len;

	if (get16(frame + 12) == 0x0806) {
		arp_input(nat, frame, len);
	} else if (get16(frame + 12) == 0x0800 && (ip[0] >> 4) == 4) {
		ihl = (ip[0] & 15) * 4;
		ip_len = get16(ip + 2);
		/* Whole datagrams only: nothing the guest sends needs fragments. */
		if (ihl >= 20 && ip_len >= ihl && ip_len <= len - 14 && !(get16(ip + 6) & 0x3fff)) {
			if (ip[9] == IPPROTO_TCP && ip_len - ihl >= 20)
				tcp_input(nat, get32(ip + 16), ip + ihl, ip_len - ihl);
			else if (ip[9] == IPPROTO_UDP)
				udp_input(nat, get32(ip + 16), ip + ihl, ip_len - ihl);
		}
	}
}

/* After work of others than the poll thread: must it look again? Lock held.
 * It is told once each time it waits. */
static int needs_look(struct nat *nat)
{
	int yes = nat->waiting && (nat->look || queued(nat));

	nat->look = 0;
	if (yes)
		nat->waiting = 0;
	return yes;
}

/* The thread for what the kernel sends. */
static void from_kernel(void *arg)
{
	struct nat *nat = arg;

	for (;;) {
		uint32_t put = __atomic_load_n(&nat->sent_put, __ATOMIC_ACQUIRE);
		int look;

		if (nat->sent_done == put) {
			if (__atomic_load_n(&nat->stop, __ATOMIC_ACQUIRE))
				return;
			nx2h_wait_on_address(&nat->sent_put, put, 1000000000LL);
			continue;
		}
		pthread_mutex_lock(&nat->lock);
		/* Not all at once: the poll thread wants the lock as well. */
		for (int i = 0; i < 64 && nat->sent_done != put; i++) {
			guest_frame(nat, &nat->sent[nat->sent_done % SENT_FRAMES]);
			__atomic_store_n(&nat->sent_done, nat->sent_done + 1, __ATOMIC_RELEASE);
		}
		look = needs_look(nat);
		pthread_mutex_unlock(&nat->lock);
		if (look)
			wake(nat);
	}
}

/* Without the thread nat_tx does its work itself, in the kernel's context. It
 * must not wait there without bound: that froze the whole guest once the
 * lock's holder needed LKL's CPU in turn. TCP sends a dropped frame again. */
static int lock_bounded(struct nat *nat)
{
	uint64_t t0 = nx2h_monotonic_ns();

	while (pthread_mutex_trylock(&nat->lock)) {
		if (nx2h_monotonic_ns() - t0 > 50000000ULL)
			return 0;
		nx2h_sleep_ns(200000);
	}
	return 1;
}

/* Both run with LKL's CPU held, and one at a time for each: virtio has a lock
 * for either direction. */
static int nat_tx(struct lkl_netdev *nd, struct iovec *iov, int cnt)
{
	struct nat *nat = (struct nat *)nd;
	uint32_t at = nat->sent_put;
	struct frame *f = &nat->sent[at % SENT_FRAMES];
	int room = at - __atomic_load_n(&nat->sent_done, __ATOMIC_ACQUIRE) < SENT_FRAMES;
	size_t len = 0, total = 0;

	for (int i = 0; i < cnt; i++) {
		size_t n = iov[i].iov_len;

		total += n;
		if (n > FRAME_MAX - len)
			n = FRAME_MAX - len;
		if (room)
			memcpy(f->data + len, iov[i].iov_base, n);
		len += n;
	}
	if (len < 34 || total > FRAME_MAX)
		return total;
	if (!room) {   /* like a network card that is not kept up with */
		COMPLAIN("%d frames from Linux wait, one is dropped\n", SENT_FRAMES);
		return total;
	}
	f->len = len;
	if (nat->running) {
		__atomic_store_n(&nat->sent_put, at + 1, __ATOMIC_RELEASE);
		nx2h_wake_address(&nat->sent_put, 1);
	} else if (lock_bounded(nat)) {
		guest_frame(nat, f);
		int look = needs_look(nat);
		pthread_mutex_unlock(&nat->lock);
		if (look)
			wake(nat);
	} else {
		COMPLAIN("lock busy for 50 ms, a frame from Linux is dropped\n");
	}
	return total;
}

static int nat_rx(struct lkl_netdev *nd, struct iovec *iov, int cnt)
{
	struct nat *nat = (struct nat *)nd;
	uint32_t at = nat->taken;
	const struct frame *f = &nat->queue[at % QUEUE_FRAMES];
	size_t done = 0;
	int len;

	if (at == __atomic_load_n(&nat->put, __ATOMIC_ACQUIRE))
		return -1;
	len = f->len;
	for (int i = 0; i < cnt && done < f->len; i++) {
		size_t n = f->len - done < iov[i].iov_len ? f->len - done : iov[i].iov_len;

		memcpy(iov[i].iov_base, f->data + done, n);
		done += n;
	}
	__atomic_store_n(&nat->taken, at + 1, __ATOMIC_RELEASE);
	return len;
}

/* Waits for the host sockets and turns what they bring into frames. */

static int nat_poll(struct lkl_netdev *nd)
{
	struct nat *nat = (struct nat *)nd;
	struct pollfd fds[1 + MAX_TCP + MAX_UDP];
	/* What each entry was when the lock was dropped: it may be gone after,
	 * and another in its place with the same descriptor, since the host
	 * gives out the lowest free one. A connection that was just opened was
	 * then told what the socket of the one before it had to say, and taken
	 * for connected: its first bytes were lost, which a TLS handshake does
	 * not survive. */
	struct { int index, fd; uint32_t life; } who[1 + MAX_TCP + MAX_UDP];

	pthread_mutex_lock(&nat->lock);
	for (;;) {
		uint64_t now = now_ms();
		int n = 0, ready;

		/* This thread waits in poll(), not in a wait of the host layer
		 * that would send it away after a fatal error: look here. */
		if (nat->closing || nx2h_fatal_requested()) {
			pthread_mutex_unlock(&nat->lock);
			return LKL_DEV_NET_POLL_HUP;
		}
		tcp_timers(nat, now);
		udp_timers(nat, now);
		/* Frames wait for the kernel. Offer them again only if it took some
		 * since the last offer, or after a few milliseconds: while the guest
		 * has no RX buffers free, returning at once kept this thread spinning.
		 * The guest's RX refill delivers queued frames itself (virtio notify,
		 * nat_rx). */
		uint32_t have = queued(nat);

		if (have && (have != nat->rx_offered || now - nat->rx_offered_at >= 4)) {
			nat->rx_offered = have;
			nat->rx_offered_at = now;
			pthread_mutex_unlock(&nat->lock);
			return LKL_DEV_NET_POLL_RX;
		}
		int room = have < QUEUE_FRAMES;

		fds[n].fd = nat->wake_fd;
		fds[n].events = POLLIN;
		who[n++].index = -1;
		for (int i = 0; i < MAX_TCP; i++) {
			struct tcp_conn *c = &nat->tcp[i];
			short events = c->state == T_CONNECTING ? POLLOUT :
				       (c->state == T_OPEN && !c->host_eof &&
					c->buf_len < TCP_BUFFER && room) ? POLLIN : 0;

			if (c->state == T_OPEN && c->out_len)
				events |= POLLOUT;

			if (!events)
				continue;
			fds[n].fd = c->fd;
			fds[n].events = events;
			who[n].index = i;
			who[n].life = c->life;
			who[n++].fd = c->fd;
		}
		for (int i = 0; i < MAX_UDP; i++) {
			struct udp_flow *f = &nat->udp[i];

			if (f->fd >= 0 && now - f->used > UDP_IDLE_MS) {
				close(f->fd);
				f->fd = -1;
			}
			/* a full queue: what the socket brings could not be stored */
			if (f->fd < 0 || !room)
				continue;
			fds[n].fd = f->fd;
			fds[n].events = POLLIN;
			who[n].index = MAX_TCP + i;
			who[n].life = f->life;
			who[n++].fd = f->fd;
		}

		nat->waiting = 1;
		nat->look = 0;
		pthread_mutex_unlock(&nat->lock);
		/* Short, in case the socket that wakes us does not: frames then
		 * wait for the next look. */
		ready = poll(nat->wake_fd >= 0 ? fds : fds + 1, nat->wake_fd >= 0 ? n : n - 1,
			     have ? 4 : nat->wake_fd >= 0 ? 20 : 5);
		if (ready > 0 && nat->wake_fd >= 0 && fds[0].revents) {
			char drain[64];

			recv(nat->wake_fd, drain, sizeof(drain), 0);
		}
		pthread_mutex_lock(&nat->lock);
		nat->waiting = 0;
		if (ready <= 0)
			continue;
		for (int k = 1; k < n; k++) {
			int i = who[k].index;

			if (!fds[k].revents)
				continue;
			if (i < MAX_TCP) {
				if (nat->tcp[i].state != T_FREE && nat->tcp[i].fd == who[k].fd &&
				    nat->tcp[i].life == who[k].life)
					tcp_host_event(nat, &nat->tcp[i], fds[k].revents);
			} else if (nat->udp[i - MAX_TCP].fd == who[k].fd &&
				   nat->udp[i - MAX_TCP].life == who[k].life) {
				udp_host_event(nat, &nat->udp[i - MAX_TCP]);
			}
		}
	}
}

static void nat_poll_hup(struct lkl_netdev *nd)
{
	struct nat *nat = (struct nat *)nd;

	pthread_mutex_lock(&nat->lock);
	nat->closing = 1;
	wake(nat);
	pthread_mutex_unlock(&nat->lock);
}

static void nat_free(struct lkl_netdev *nd)
{
	struct nat *nat = (struct nat *)nd;

	if (nat->running) {
		__atomic_store_n(&nat->stop, 1, __ATOMIC_RELEASE);
		nx2h_wake_address(&nat->sent_put, 1);
		nx2h_thread_join(nat->thread);
	}
	for (int i = 0; i < MAX_TCP; i++)
		if (nat->tcp[i].state != T_FREE)
			tcp_free(&nat->tcp[i]);
	for (int i = 0; i < MAX_UDP; i++)
		if (nat->udp[i].fd >= 0)
			close(nat->udp[i].fd);
	if (nat->wake_fd >= 0)
		close(nat->wake_fd);
	free(nat->queue);
	free(nat->sent);
	free(nat);
}

static struct lkl_dev_net_ops nat_ops = {
	.tx = nat_tx,
	.rx = nat_rx,
	.poll = nat_poll,
	.poll_hup = nat_poll_hup,
	.free = nat_free,
};

/* A UDP socket on the loopback connected to itself: what poll() can wait on
 * together with the other sockets, where there are no pipes. */
static int wake_socket(void)
{
	struct sockaddr_in sa = { 0 };
	socklen_t len = sizeof(sa);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0)
		return -1;
#ifdef NX2_SWITCH2
	sa.sin_len = sizeof(sa);
#endif
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) ||
	    getsockname(fd, (struct sockaddr *)&sa, &len) ||
	    connect(fd, (struct sockaddr *)&sa, sizeof(sa))) {
		close(fd);
		return -1;
	}
	set_nonblocking(fd);
	return fd;
}

struct lkl_netdev *nat_create(uint32_t dns, uint32_t dns2, uint8_t mac[6])
{
	struct nat *nat = calloc(1, sizeof(*nat));

	if (!nat)
		return NULL;
	nat->queue = malloc(QUEUE_FRAMES * sizeof(*nat->queue));
	nat->sent = malloc(SENT_FRAMES * sizeof(*nat->sent));
	if (!nat->queue || !nat->sent) {
		free(nat->queue);
		free(nat->sent);
		free(nat);
		return NULL;
	}
	pthread_mutex_init(&nat->lock, NULL);
	nat->dev.ops = &nat_ops;
	nat->dns = ntohl(dns);
	nat->dns2 = dns2 == dns ? 0 : ntohl(dns2);
	nat->wake_fd = wake_socket();
	for (int i = 0; i < MAX_TCP; i++)
		nat->tcp[i].fd = -1;
	for (int i = 0; i < MAX_UDP; i++)
		nat->udp[i].fd = -1;
	memcpy(mac, guest_mac, 6);
	nat->running = !nx2h_thread_create(&nat->thread, from_kernel, nat, NULL, 256 * 1024, -1);
	if (!nat->running)
		NX2_LOGW(NET, 14093, "no thread for the network: frames are handled in the kernel's context");
	return &nat->dev;
}

void nat_set_dns(struct lkl_netdev *nd, uint32_t dns, uint32_t dns2)
{
	if (!nd || !dns)
		return;
	struct nat *nat = (struct nat *)nd;
	pthread_mutex_lock(&nat->lock);
	nat->dns = ntohl(dns);
	nat->dns2 = (dns2 && dns2 != dns) ? ntohl(dns2) : 0;
	pthread_mutex_unlock(&nat->lock);
}
