/* See LICENSE file for copyright and license details. */
#include <sys/wait.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

extern int __os_get_cpu_time(uint64_t *self_user_ns, uint64_t *self_sys_ns,
                             uint64_t *child_user_ns, uint64_t *child_sys_ns);

static void
usage(void)
{
	eprintf("usage: %s [-p] cmd [arg ...]\n", argv0);
}

static void
print_seconds(const char *label, uint64_t ns)
{
	fprintf(stderr, "%s %lu.%03lu\n", label,
	        (unsigned long)(ns / 1000000000ULL),
	        (unsigned long)((ns % 1000000000ULL) / 1000000ULL));
}

static uint64_t
ns_between(const struct timespec *a, const struct timespec *b)
{
	return (uint64_t)(b->tv_sec - a->tv_sec) * 1000000000ULL +
	       (uint64_t)(b->tv_nsec - a->tv_nsec);
}

int
main(int argc, char *argv[])
{
	struct timespec r0, r1;
	uint64_t self_user0, self_sys0, child_user0, child_sys0;
	uint64_t self_user1, self_sys1, child_user1, child_sys1;
	pid_t pid;
	int status, savederrno, ret = 0;

	ARGBEGIN {
	case 'p':
		break;
	default:
		usage();
	} ARGEND

	if (!argc)
		usage();

	if (clock_gettime(CLOCK_MONOTONIC, &r0) < 0)
		eprintf("clock_gettime:");
	if (__os_get_cpu_time(&self_user0, &self_sys0,
	                      &child_user0, &child_sys0) < 0)
		eprintf("cpu time:");

	switch ((pid = fork())) {
	case -1:
		eprintf("fork:");
	case 0:
		execvp(argv[0], argv);
		savederrno = errno;
		weprintf("execvp %s:", argv[0]);
		_exit(126 + (savederrno == ENOENT));
	default:
		break;
	}
	waitpid(pid, &status, 0);

	if (clock_gettime(CLOCK_MONOTONIC, &r1) < 0)
		eprintf("clock_gettime:");
	if (__os_get_cpu_time(&self_user1, &self_sys1,
	                      &child_user1, &child_sys1) < 0)
		eprintf("cpu time:");

	if (WIFSIGNALED(status)) {
		fprintf(stderr, "Command terminated by signal %d\n",
		        WTERMSIG(status));
		ret = 128 + WTERMSIG(status);
	}

	print_seconds("real", ns_between(&r0, &r1));
	print_seconds("user", child_user1 - child_user0);
	print_seconds("sys", child_sys1 - child_sys0);

	if (WIFEXITED(status))
		ret = WEXITSTATUS(status);

	return ret;
}
