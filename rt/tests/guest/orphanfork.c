/* SPDX-License-Identifier: GPL-2.0-or-later
 * A process ends (or execs) while its forked child lives on in the same
 * memory and forks again, like "( cmd & )" or a killed shell with a
 * background job. The host checks that all memory is free afterwards. */
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int mark = 1;

static int orphan(int rd)
{
	char c;
	while (read(rd, &c, 1) > 0)   /* until the first process is gone */
		;
	mark = 2;
	for (int i = 0; i < 3; i++) {
		pid_t b = fork();
		if (!b) {
			mark = 10 + i;
			_exit(mark);
		}
		int st;
		if (b < 0 || waitpid(b, &st, 0) != b || st != (10 + i) << 8 || mark != 2)
			return 21;
	}
	pid_t b = fork();   /* the last one outlives this process too */
	if (!b) {
		usleep(30000);
		pid_t c2 = fork();
		if (!c2)
			_exit(0);
		int st;
		_exit(c2 < 0 || waitpid(c2, &st, 0) != c2 || st || mark != 2);
	}
	return b < 0 ? 22 : 0;
}

int main(int argc, char **argv)
{
	const char *how = argc > 1 ? argv[1] : "";
	if (!strcmp(how, "plain"))
		return 42;
	int p[2];
	if (pipe(p))
		return 1;
	pid_t a = fork();
	if (a < 0)
		return 2;
	if (!a) {
		close(p[1]);
		_exit(orphan(p[0]));
	}
	close(p[0]);
	if (mark != 1)
		return 3;
	if (!strcmp(how, "kill"))
		kill(getpid(), SIGKILL);
	if (!strcmp(how, "exec")) {
		close(p[1]);
		execl(argv[0], argv[0], "plain", NULL);
		return 4;
	}
	return 42;
}
