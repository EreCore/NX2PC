/* SPDX-License-Identifier: GPL-2.0-or-later
 * S80: a fork with a busy sibling must not share the parent's heap.
 * A later exec with siblings in ppoll must replace the image safely. */
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static atomic_int ready, stop;

static void *compute(void *arg)
{
	ready++;
	while (!atomic_load(&stop))
		;
	return NULL;
}

static void *wait_in_kernel(void *arg)
{
	ready++;
	poll(NULL, 0, 10000);
	_exit(10);
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "replaced"))
		return 42;

	pthread_t worker;
	if (pthread_create(&worker, NULL, compute, NULL))
		return 1;
	while (!ready)
		usleep(1000);
	pid_t child = fork();
	if (!child)
		_exit(2);
	int refused = child < 0 && errno == EAGAIN;
	stop = 1;
	if (pthread_join(worker, NULL) || !refused)
		return 3;

	ready = 0;
	for (int i = 0; i < 3; i++)
		if (pthread_create(&worker, NULL, wait_in_kernel, NULL))
			return 4;
	while (ready != 3)
		usleep(1000);
	usleep(100000);
	execl(argv[0], argv[0], "replaced", NULL);
	return 5;
}
