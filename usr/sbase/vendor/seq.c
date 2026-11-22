/* See LICENSE file for copyright and license details. */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util.h"

static void
usage(void)
{
	eprintf("usage: %s [-s sep] [-w] [start [step]] end\n", argv0);
}

static long
number(const char *s)
{
	char *end;
	errno = 0;
	long v = strtol(s, &end, 10);
	if (errno || !*s || *end)
		eprintf("seq: invalid number: %s\n", s);
	return v;
}

int
main(int argc, char *argv[])
{
	const char *sep = "\n";
	int wflag = 0;
	int i = 1;

	argv0 = argv[0];
	while (i < argc && argv[i][0] == '-' && argv[i][1]) {
		if (!strcmp(argv[i], "--")) {
			i++;
			break;
		} else if (!strcmp(argv[i], "-s")) {
			if (++i >= argc)
				usage();
			sep = argv[i++];
		} else if (!strcmp(argv[i], "-w")) {
			wflag = 1;
			i++;
		} else {
			usage();
		}
	}

	int narg = argc - i;
	if (narg < 1 || narg > 3)
		usage();
	long start = 1, step = 1, end;
	if (narg == 1) {
		end = number(argv[i]);
	} else if (narg == 2) {
		start = number(argv[i]);
		end = number(argv[i + 1]);
	} else {
		start = number(argv[i]);
		step = number(argv[i + 1]);
		end = number(argv[i + 2]);
	}
	if (step == 0)
		eprintf("seq: zero step\n");

	int width = 0;
	if (wflag) {
		char buf[64];
		int a = snprintf(buf, sizeof(buf), "%ld", start);
		int b = snprintf(buf, sizeof(buf), "%ld", end);
		width = a > b ? a : b;
	}

	int first = 1;
	for (long v = start; step > 0 ? v <= end : v >= end; v += step) {
		if (!first)
			fputs(sep, stdout);
		if (wflag)
			printf("%0*ld", width, v);
		else
			printf("%ld", v);
		first = 0;
	}
	if (!first)
		putchar('\n');
	return 0;
}
