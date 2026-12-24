/* SPDX-License-Identifier: GPL-2.0-or-later
 * Hardware check of fault isolation (docs/BRIDGE.md, HW test plan):
 * a child process faults in guest code; NX2PC must kill only that
 * process (SIGSEGV/SIGILL in its wait status) and keep running.
 *   faultiso [segv|ill|abort]   prints the child's wait status */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "segv";
	pid_t pid = fork();
	if (pid < 0) {
		perror("fork");
		return 2;
	}
	if (pid == 0) {
		if (!strcmp(mode, "ill"))
			__asm__ volatile(".inst 0x00000000");   /* permanently undefined */
		else if (!strcmp(mode, "abort"))
			abort();
		else
			*(volatile int *)16 = 42;              /* data abort near NULL */
		_exit(0);
	}
	int st = 0;
	if (waitpid(pid, &st, 0) != pid) {
		perror("waitpid");
		return 2;
	}
	if (WIFSIGNALED(st))
		printf("child %d killed by signal %d (%s): isolation ok\n", pid, WTERMSIG(st), strsignal(WTERMSIG(st)));
	else
		printf("child %d exited %d: fault did not happen?\n", pid, WEXITSTATUS(st));
	return WIFSIGNALED(st) ? 0 : 1;
}
