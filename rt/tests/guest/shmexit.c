/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A program changes a file through a shared mapping and ends without
 * munmap() or msync(). The file must have the change however it ends:
 * exit() with other threads (whichever of them is the last to leave, the
 * kernel has given it SIGKILL) and kill -9. While that signal is pending,
 * every write to a file breaks off with -EINTR (mem 3047). And it must have
 * it when the descriptor was closed right after mmap(), as most programs do
 * (mem 3044), on the disk as on /tmp and /dev/shm. A program that only reads
 * and ends later must not bring back what the file held before, and the
 * end of a program that mapped a file since deleted must leave the new file
 * of that name alone, also if it got the same inode number. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define LEN (1 << 20)

static void *sleeper(void *arg)
{
	(void)arg;
	for (;;)
		pause();
	return NULL;
}

/* the process that changes the file; it is started anew (exec), as fork
 * alone would let it run in its parent's memory */
enum { KILLED = 1, CLOSED = 2, UNMAPS = 4, SYNCS = 8, READS = 16, STAYS = KILLED | UNMAPS | SYNCS | READS };

static int writer(const char *path, uint32_t mark, int threads, int how)
{
	int fd = open(path, (how & READS ? O_RDONLY : O_RDWR) | O_CLOEXEC);
	uint32_t *m = fd < 0 ? MAP_FAILED : mmap(NULL, LEN, how & READS ? PROT_READ : PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED || ((how & CLOSED) && close(fd)))
		return 20;
	for (int i = 0; i < threads; i++) {
		pthread_t t;
		if (pthread_create(&t, NULL, sleeper, NULL))
			return 21;
	}
	usleep(100000);                 /* they sleep in the kernel */
	for (size_t i = 0; i < LEN / 4 && !(how & READS); i++)
		m[i] = mark + (uint32_t)i;
	if ((how & UNMAPS) && munmap(m, LEN))
		return 22;
	if ((how & SYNCS) && msync(m, LEN, MS_SYNC))
		return 23;
	puts("written");
	fflush(stdout);
	while (how & STAYS)
		pause();                /* the file is looked at before the end */
	exit(0);
}

static int lost(const char *path, uint32_t mark)
{
	static uint32_t buf[LEN / 4];
	int fd = open(path, O_RDONLY | O_CLOEXEC), bad = 0;
	if (fd < 0 || read(fd, buf, LEN) != LEN)
		return -1;
	close(fd);
	for (size_t i = 0; i < LEN / 4; i++)
		bad += buf[i] != mark + (uint32_t)i;
	return bad;
}

/* starts a writer; it has done its work when this returns */
static pid_t start(const char *self, const char *path, uint32_t mark, int threads, int how)
{
	int p[2];
	char a[16], b[16], c[16], line[16];
	snprintf(a, sizeof(a), "%u", mark);
	snprintf(b, sizeof(b), "%d", threads);
	snprintf(c, sizeof(c), "%d", how);
	if (pipe2(p, O_CLOEXEC))
		return -1;
	pid_t pid = fork();
	if (!pid) {
		dup2(p[1], 1);
		execl(self, self, path, a, b, c, (char *)NULL);
		_exit(30);
	}
	close(p[1]);
	ssize_t n = read(p[0], line, sizeof(line));
	close(p[0]);
	return n > 0 ? pid : -1;
}

static int ends(pid_t pid, int how)
{
	int st = -1, want = how & STAYS ? SIGKILL : 0;
	if (pid > 0 && want)
		kill(pid, SIGKILL);
	if (pid > 0)
		waitpid(pid, &st, 0);
	if (st != want)
		printf("shmexit: writer %d ended with %#x\n", (int)pid, st);
	return st == want;
}

static int fresh(const char *path)
{
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	return fd < 0 || ftruncate(fd, LEN) || close(fd);
}

static int round_trip(const char *self, const char *path, uint32_t mark, int threads, int how)
{
	if (fresh(path))
		return -2;
	pid_t pid = start(self, path, mark, threads, how);
	int early = how & (UNMAPS | SYNCS) ? lost(path, mark) : 0;
	if (!ends(pid, how))
		return -3;
	return early ? early : lost(path, mark);
}

static int put(const char *path, uint32_t mark)
{
	static uint32_t buf[LEN / 4];
	int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	for (size_t i = 0; i < LEN / 4; i++)
		buf[i] = mark + (uint32_t)i;
	return fd < 0 || pwrite(fd, buf, LEN, 0) != LEN || close(fd);
}

/* One program reads the file through a mapping all the time, a second one
 * changes it through another and ends, then it is changed by write(). */
static int reader_stays(const char *self, const char *path, uint32_t mark)
{
	if (fresh(path))
		return -2;
	pid_t reader = start(self, path, 0, 0, READS | CLOSED), pid = start(self, path, mark, 0, CLOSED);
	int first = ends(pid, 0) ? lost(path, mark) : -3;
	if (put(path, mark + 0x80000u) || !ends(reader, READS))
		return -4;
	return first ? first : lost(path, mark + 0x80000u);
}

static int same_inode;

static int replaced(const char *self, const char *path, uint32_t mark)
{
	struct stat a, b;
	if (fresh(path))
		return -2;
	pid_t pid = start(self, path, mark, 0, CLOSED | KILLED);
	if (stat(path, &a) || unlink(path) || put(path, mark + 0x80000u) || stat(path, &b))
		return -4;
	same_inode += a.st_ino == b.st_ino;
	return ends(pid, KILLED) ? lost(path, mark + 0x80000u) : -3;
}

int main(int argc, char **argv)
{
	if (argc == 5)
		return writer(argv[1], (uint32_t)strtoul(argv[2], NULL, 10), atoi(argv[3]), atoi(argv[4]));
	static const struct { const char *name; int threads, how; } way[] = {
		{ "exit, one thread", 0, 0 },
		{ "exit, 9 threads", 8, 0 },
		{ "kill -9, one thread", 0, KILLED },
		{ "kill -9, 9 threads", 8, KILLED },
		{ "closed, exit", 0, CLOSED },
		{ "closed, kill -9, 9 threads", 8, CLOSED | KILLED },
		{ "closed, munmap", 0, CLOSED | UNMAPS },
		{ "closed, msync", 0, CLOSED | SYNCS },
	};
	static const char *const paths[] = { "/root/shmexit.bin", "/tmp/shmexit.bin", "/dev/shm/shmexit.bin" };
	enum { WAYS = sizeof(way) / sizeof(way[0]), PATHS = sizeof(paths) / sizeof(paths[0]) };
	int bad = 0, all = 0;
	for (int r = 0; r < 2; r++)
		for (int f = 0; f < PATHS; f++)
			for (int i = 0; i < WAYS + 2; i++) {
				uint32_t mark = 0x10000000u + (uint32_t)++all * 0x100000u;
				int n = i < WAYS ? round_trip(argv[0], paths[f], mark, way[i].threads, way[i].how)
					 : i == WAYS ? reader_stays(argv[0], paths[f], mark) : replaced(argv[0], paths[f], mark);
				if (n)
					printf("shmexit: %s: %s: %d of %d words lost\n", paths[f],
					       i < WAYS ? way[i].name : i == WAYS ? "a reader stays" : "replaced", n, LEN / 4);
				bad += n != 0;
			}
	for (int f = 0; f < PATHS; f++)
		unlink(paths[f]);
	printf("%s %d of %d (%d new files with the old inode number)\n", bad ? "SHMEXIT-LOST" : "SHMEXIT-OK",
	       bad ? bad : all, all, same_inode);
	return bad != 0;
}
