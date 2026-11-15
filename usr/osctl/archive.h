#ifndef OSCTL_ARCHIVE_H
#define OSCTL_ARCHIVE_H

/* Validate an os/ ustar archive, or extract its contents into an existing
 * empty release directory. Both raw tar and gzip-wrapped tar are accepted. */
int archive_process(const char *source, const char *release, int extract);

#endif
