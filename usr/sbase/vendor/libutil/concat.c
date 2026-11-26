/* See LICENSE file for copyright and license details. */
#include <unistd.h>
#include <stdlib.h>

#include "../util.h"

int
concat(int f1, const char *s1, int f2, const char *s2)
{
	/* Keep large copies out of the one-KiB syscall loop.  The buffer lives
	 * on the heap so cat/cp do not need a larger user stack. */
	char fallback[BUFSIZ];
	char *buf = malloc(64 * 1024);
	size_t size = buf ? 64 * 1024 : sizeof(fallback);
	ssize_t n;
	int result = 0;

	if (!buf)
		buf = fallback;

	while ((n = read(f1, buf, size)) > 0) {
		if (writeall(f2, buf, n) < 0) {
			weprintf("write %s:", s2);
			result = -2;
			goto out;
		}
	}
	if (n < 0) {
		weprintf("read %s:", s1);
		result = -1;
	}
out:
	if (buf != fallback)
		free(buf);
	return result;
}
