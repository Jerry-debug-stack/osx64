/*
 * ASCII-only collation for osx64.  The full newlib collation object pulls in
 * locale files and FILE streams that this system does not need yet.
 */
#include <limits.h>
#include "collate.h"

int __collate_load_error = 1;

int
__collate_range_cmp(int c1, int c2)
{
    c1 &= UCHAR_MAX;
    c2 &= UCHAR_MAX;
    return c1 - c2;
}
