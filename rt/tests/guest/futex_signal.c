/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A process leader waiting on a host futex must notice a guest signal
 * even if nobody changes the futex word. Keep the old runtime test bounded. */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	if (argc == 2) {
		int word = 0;
		struct timespec deadline = {3, 0};
		if (write(atoi(argv[1]), "x", 1) != 1)
			return 2;
		syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &deadline, NULL, 0);
		return 3;
	}
	int ready[2], st;
	if (pipe(ready))
		return 4;
	char fd[32], c;
	snprintf(fd, sizeof(fd), "%d", ready[1]);
	pid_t pid = fork();
	if (pid < 0)
		return 5;
	if (!pid) {
		execl(argv[0], argv[0], fd, NULL);
		_exit(6);
	}
	close(ready[1]);
	if (read(ready[0], &c, 1) != 1)
		return 7;
	close(ready[0]);
	usleep(150000);
	if (kill(pid, SIGTERM))
		return 8;
	for (int i = 0; i < 50; i++) {
		if (waitpid(pid, &st, WNOHANG) == pid) {
			if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGTERM)
				return 9;
			printf("FUTEX-SIGNAL-OK (~%d ms)\n", i * 20);
			return 0;
		}
		usleep(20000);
	}
	fprintf(stderr, "Guest SIGTERM missed for over 1 s\n");
	waitpid(pid, &st, 0);
	return 10;
}
