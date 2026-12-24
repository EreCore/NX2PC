/* SPDX-License-Identifier: GPL-2.0-or-later
 * A file without a name goes from one program to another: filled through a
 * mapping, sent, closed, and unmapped last. The contents are there, however
 * the other one looks at them and whenever it does. Same results on Linux. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define T(ok, ...) do { int ok_ = !!(ok); bad += !ok_; printf(ok_ ? "ok   " : "FAIL "); printf(__VA_ARGS__); puts(""); fflush(stdout); } while (0)

static void send_fd(int s, int fd)
{
	char c = 1, b[CMSG_SPACE(sizeof(int))] = { 0 };
	struct iovec v = { &c, 1 };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = b, .msg_controllen = sizeof(b) };
	struct cmsghdr *h = CMSG_FIRSTHDR(&m);
	h->cmsg_level = SOL_SOCKET;
	h->cmsg_type = SCM_RIGHTS;
	h->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(h), &fd, sizeof(fd));
	if (sendmsg(s, &m, 0) != 1)
		_exit(9);
}

static int recv_fd(int s)
{
	char c, b[CMSG_SPACE(sizeof(int))];
	struct iovec v = { &c, 1 };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = b, .msg_controllen = sizeof(b) };
	int fd = -1;
	if (recvmsg(s, &m, MSG_CMSG_CLOEXEC) == 1 && CMSG_FIRSTHDR(&m))
		memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&m)), sizeof(fd));
	return fd;
}

static uint32_t word(size_t i, unsigned seed) { return (uint32_t)i * 2654435761u ^ seed; }

static size_t wrong(const uint32_t *w, size_t n, unsigned seed)
{
	size_t bad_words = 0;
	for (size_t i = 0; i < n; i++)
		bad_words += w[i] != word(i, seed);
	return bad_words;
}

enum { SHARED, PRIVATE, READ, SEALED_PRIVATE, READONLY_READ, LATE, HOWS };
static const char *const names[] = { "shared mapping", "private mapping", "pread", "sealed, then a private mapping",
				     "read through a read-only descriptor", "half a second later, shared" };

static int make(int unlinked)
{
	if (!unlinked)
		return memfd_create("picture", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	char name[] = "/root/shmsend-XXXXXX";
	int fd = mkstemp(name);
	unlink(name);
	return fd;
}

static void one(int how, size_t len, int unlinked, int write_after_close)
{
	int s[2], go[2];
	unsigned seed = (unsigned)(how * 77 + len + (size_t)unlinked);
	size_t n = len / 4;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) || pipe(go))
		exit(2);
	pid_t c = fork();
	if (!c) {
		/* another program, not a guest in this one's memory */
		char a[6][24];
		snprintf(a[0], 24, "%d", s[1]);
		snprintf(a[1], 24, "%d", go[1]);
		snprintf(a[2], 24, "%zu", len);
		snprintf(a[3], 24, "%u", seed);
		snprintf(a[4], 24, "%d", unlinked);
		snprintf(a[5], 24, "%d", write_after_close);
		execl("/proc/self/exe", "shmsend", "send", a[0], a[1], a[2], a[3], a[4], a[5], NULL);
		execl("/usr/local/bin/shmsend", "shmsend", "send", a[0], a[1], a[2], a[3], a[4], a[5], NULL);
		_exit(8);
	}
	close(s[1]);
	close(go[1]);
	int fd = recv_fd(s[0]);
	char x;
	if (read(go[0], &x, 1) != 1)       /* it has closed and unmapped everything */
		x = 0;
	if (how == LATE)
		usleep(500000);
	size_t w = (size_t)-1;
	struct stat st = { 0 };
	fstat(fd, &st);
	if (how == READ || how == READONLY_READ) {
		uint32_t *b = malloc(len);
		if (how == READONLY_READ) {
			char l[40];
			snprintf(l, sizeof(l), "/proc/self/fd/%d", fd);
			int r = open(l, O_RDONLY | O_CLOEXEC);
			close(fd);
			fd = r;
		}
		size_t got = 0;
		for (ssize_t r; got < len && (r = pread(fd, (char *)b + got, len - got, (off_t)got)) > 0; got += (size_t)r)
			;
		w = got == len ? wrong(b, n, seed) : (size_t)-2;
		free(b);
	} else {
		if (how == SEALED_PRIVATE && fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL))
			perror("seal");
		uint32_t *m = mmap(NULL, len, PROT_READ, how == SHARED || how == LATE ? MAP_SHARED : MAP_PRIVATE, fd, 0);
		w = m == MAP_FAILED ? (size_t)-3 : wrong(m, n, seed);
		if (m != MAP_FAILED)
			munmap(m, len);
		/* and once more by reading: the file has it for good */
		uint32_t last = 0;
		if (!w && (pread(fd, &last, 4, (off_t)(n - 1) * 4) != 4 || last != word(n - 1, seed)))
			w = (size_t)-4;
	}
	close(fd);
	close(s[0]);
	close(go[0]);
	int status = -1;
	waitpid(c, &status, 0);
	T(x == 1 && !status && !w && st.st_size == (off_t)len, "%zu KiB, %s%s: %s (%zd wrong, sender %#x)", len >> 10,
	  unlinked ? "deleted file" : "memfd", write_after_close ? ", filled after closing" : "", names[how], (ssize_t)w, status);
}

static int sender(char **a)
{
	int s = atoi(a[0]), go = atoi(a[1]), after = atoi(a[5]);
	size_t len = strtoul(a[2], NULL, 10), n = len / 4;
	unsigned seed = (unsigned)strtoul(a[3], NULL, 10);
	int fd = make(atoi(a[4])), extra = dup(fd);
	if (fd < 0 || ftruncate(fd, (off_t)len))
		return 3;
	uint32_t *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED)
		return 4;
	for (size_t i = 0; i < n && !after; i++)
		m[i] = word(i, seed);
	send_fd(s, fd);
	close(extra);
	close(fd);
	for (size_t i = 0; i < n && after; i++)
		m[i] = word(i, seed);
	munmap(m, len);
	return write(go, "\1", 1) != 1;
}

int main(int argc, char **argv)
{
	if (argc == 8 && !strcmp(argv[1], "send"))
		return sender(argv + 2);
	for (int how = 0; how < HOWS; how++)
		for (int unlinked = 0; unlinked < 2; unlinked++)
			if (!(unlinked && how == SEALED_PRIVATE)) {
				one(how, 6430, unlinked, 0);
				one(how, 5154840, unlinked, how & 1);
			}
	/* many that nobody asks for do not pile up */
	long before = 0, after = 0;
	for (int k = 0; k < 2; k++) {
		for (int i = 0; i < 60 && k; i++) {
			int fd = memfd_create("lost", MFD_CLOEXEC);
			char *m = ftruncate(fd, 4 << 20) ? MAP_FAILED : mmap(NULL, 4 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			close(fd);
			if (m != MAP_FAILED) {
				memset(m, i + 1, 4 << 20);
				munmap(m, 4 << 20);
			}
		}
		FILE *f = fopen("/proc/meminfo", "r");
		char l[128];
		while (f && fgets(l, sizeof(l), f))
			if (sscanf(l, "MemAvailable: %ld", k ? &after : &before) == 1)
				break;
		if (f)
			fclose(f);
	}
	T(before - after < 100 * 1024, "60 of 4 MiB that nobody asks for: %ld MiB less than before", (before - after) >> 10);
	printf("SHMSEND-%s %d failures\n", bad ? "ERROR" : "OK", bad);
	return bad != 0;
}
