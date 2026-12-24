/* SPDX-License-Identifier: GPL-2.0-or-later
 * Shared memory of System V, as Audacity uses it to find a copy of itself.
 * Same results on Linux. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define T(ok, ...) do { int ok_ = !!(ok); bad += !ok_; printf(ok_ ? "ok   " : "FAIL "); printf(__VA_ARGS__); puts(""); fflush(stdout); } while (0)

static int attached(int id)
{
	struct shmid_ds ds;
	return shmctl(id, IPC_STAT, &ds) ? -1 : (int)ds.shm_nattch;
}

int main(int argc, char **argv)
{
	if (argc == 3) {   /* the other program: finds it by its key */
		int id = shmget((key_t)atoi(argv[1]), 0, 0600), n = atoi(argv[2]);
		int *m = id < 0 ? (void *)-1 : shmat(id, NULL, 0);
		if (m == (void *)-1)
			return 3;
		if (m[0] != n || m[2500] != ~n)
			return 4;
		m[1] = n + 1;
		return shmdt(m) ? 5 : 0;
	}
	key_t key = 0x4e580000 | (getpid() & 0xffff);
	int id = shmget(key, 10004, IPC_CREAT | IPC_EXCL | 0600);
	T(id >= 0 && shmget(key, 10004, IPC_CREAT | IPC_EXCL | 0600) == -1 && errno == EEXIST, "a segment, and not twice");
	T(attached(id) == 0, "nobody has it yet");
	int *m = shmat(id, NULL, 0);
	T(m != (void *)-1 && !m[0] && !m[2500], "attached, and empty");
	if (m == (void *)-1)
		return 1;
	m[0] = 77;
	m[2500] = ~77;
	int *twice = shmat(id, NULL, SHM_RDONLY);
	T(twice != (void *)-1 && twice[0] == 77 && attached(id) == 2, "attached twice (%d)", attached(id));
	T(!shmdt(twice) && attached(id) == 1 && m[0] == 77, "one of them detached (%d)", attached(id));
	char a[2][16];
	snprintf(a[0], 16, "%d", key);
	snprintf(a[1], 16, "77");
	int st = -1;
	pid_t c = fork();
	if (!c) {
		execl("/proc/self/exe", "sysvshm", a[0], a[1], NULL);
		_exit(9);
	}
	waitpid(c, &st, 0);
	T(!st && m[1] == 78, "another program sees it and writes to it (status %#x)", st);
	T(!shmdt(m) && attached(id) == 0, "detached by all");
	m = shmat(id, NULL, 0);
	T(m != (void *)-1 && m[0] == 77 && m[1] == 78, "the contents stayed");
	c = fork();
	if (!c)
		_exit(m[1] != 78 || (m[2] = 79) != 79);
	waitpid(c, &st, 0);
	T(!st && m[2] == 79, "a fork child has it as well (status %#x)", st);
	T(!shmctl(id, IPC_RMID, NULL) && m[0] == 77, "removed while attached: still there for us");
	T(!shmdt(m) && shmat(id, NULL, 0) == (void *)-1 && (errno == EINVAL || errno == EIDRM), "gone with the last one");
	T(shmdt(&key) == -1 && errno == EINVAL && shmat(-1, NULL, 0) == (void *)-1, "wrong addresses and numbers");
	int s = semget(key, 1, IPC_CREAT | 0600);
	struct sembuf up = { 0, 1, SEM_UNDO }, down = { 0, -1, IPC_NOWAIT };
	T(s >= 0 && !semop(s, &up, 1) && !semop(s, &down, 1) && semop(s, &down, 1) == -1 && errno == EAGAIN && !semctl(s, 0, IPC_RMID),
	  "semaphores");
	printf("SYSVSHM-%s %d failures\n", bad ? "ERROR" : "OK", bad);
	return bad != 0;
}
