/* SPDX-License-Identifier: GPL-2.0-or-later
 * exitwait - guest test: the process ends (exit(3) or abort()) while
 * another thread is blocked in poll() without timeout. The process must end
 * at once with its own status (3, or killed by SIGABRT). */
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int pfd[2];
static void *blocker(void *arg)
{
	struct pollfd p = { pfd[0], POLLIN, 0 };
	poll(&p, 1, -1);
	return NULL;
}
int main(int argc, char **argv)
{
	pthread_t a, b;
	pipe(pfd);
	pthread_create(&a, NULL, blocker, NULL);
	pthread_create(&b, NULL, blocker, NULL);
	usleep(300000);
	if (argc > 1 && !strcmp(argv[1], "abort"))
		abort();
	exit(3);
}
