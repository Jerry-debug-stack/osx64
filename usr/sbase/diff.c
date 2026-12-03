/*
 * Small diff for the osx64 userland.  The edit script uses Myers' algorithm;
 * unchanged files are compared before allocating line and trace tables.
 */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { CONTEXT = 3, TRACE_LIMIT = 64 * 1024 * 1024 };

struct line {
    char *text;
    size_t len;
};

struct lines {
    struct line *v;
    size_t n, cap;
    int binary;
};

struct options {
    int unified, quiet, report_same, recursive;
    unsigned context;
};

static void die(const char *path)
{
    fprintf(stderr, "diff: %s: %s\n", path, strerror(errno));
    exit(2);
}

static void *alloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p)
        die("malloc");
    return p;
}

static void *grow(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q)
        die("realloc");
    return q;
}

static void free_lines(struct lines *ls)
{
    for (size_t i = 0; i < ls->n; i++)
        free(ls->v[i].text);
    free(ls->v);
}

static struct lines read_lines(const char *path)
{
    struct lines ls = {0};
    FILE *fp = strcmp(path, "-") ? fopen(path, "rb") : stdin;
    char *buf = NULL;
    size_t cap = 0;
    ssize_t len;

    if (!fp)
        die(path);
    while ((len = getline(&buf, &cap, fp)) >= 0) {
        if (ls.n == ls.cap) {
            ls.cap = ls.cap ? ls.cap * 2 : 128;
            if (ls.cap > SIZE_MAX / sizeof(*ls.v))
                die("file too large");
            ls.v = grow(ls.v, ls.cap * sizeof(*ls.v));
        }
        ls.v[ls.n].text = alloc((size_t)len + 1);
        memcpy(ls.v[ls.n].text, buf, (size_t)len);
        ls.v[ls.n].text[len] = 0;
        ls.v[ls.n++].len = (size_t)len;
        if (memchr(buf, 0, (size_t)len))
            ls.binary = 1;
    }
    free(buf);
    if (ferror(fp))
        die(path);
    if (fp != stdin && fclose(fp))
        die(path);
    return ls;
}

static int same_line(const struct line *a, const struct line *b)
{
    return a->len == b->len && !memcmp(a->text, b->text, a->len);
}

static int same_file(const char *a, const char *b)
{
    struct stat sa, sb;
    unsigned char x[8192], y[8192];
    FILE *fa, *fb;
    size_t nx, ny;
    int equal = 1;

    if (!strcmp(a, "-") || !strcmp(b, "-"))
        return 0;
    if (stat(a, &sa))
        die(a);
    if (stat(b, &sb))
        die(b);
    if (!S_ISREG(sa.st_mode) || !S_ISREG(sb.st_mode) || sa.st_size != sb.st_size)
        return 0;
    fa = fopen(a, "rb");
    if (!fa)
        die(a);
    fb = fopen(b, "rb");
    if (!fb)
        die(b);
    do {
        nx = fread(x, 1, sizeof(x), fa);
        ny = fread(y, 1, sizeof(y), fb);
        if (nx != ny || memcmp(x, y, nx)) {
            equal = 0;
            break;
        }
    } while (nx == sizeof(x));
    if (ferror(fa) || ferror(fb))
        die("read");
    if (fclose(fa) || fclose(fb))
        die("close");
    return equal;
}

struct trace {
    int *x;
};

static int trace_get(const struct trace *row, int d, int k)
{
    return row->x[k + d];
}

/* Return an operation per line: space, deletion, or insertion. */
static char *edit_script(const struct lines *a, const struct lines *b, size_t *op_count)
{
    size_t n = a->n, m = b->n, max = n + m, bytes = 0;
    int *v;
    struct trace *trace;
    char *ops;
    size_t d, count = 0;
    int x, y;

    if (max > INT_MAX / 2)
        die("file too large");
    v = alloc((2 * max + 3) * sizeof(*v));
    memset(v, 0, (2 * max + 3) * sizeof(*v));
    trace = alloc((max + 1) * sizeof(*trace));
    memset(trace, 0, (max + 1) * sizeof(*trace));
    ops = alloc(max + 1);
    int *mid = v + max + 1;
    mid[1] = 0;
    for (d = 0; d <= max; d++) {
        size_t rowbytes = (2 * d + 1) * sizeof(int);
        if (rowbytes > TRACE_LIMIT - bytes)
            break;
        trace[d].x = alloc(rowbytes);
        bytes += rowbytes;
        for (int k = -(int)d; k <= (int)d; k += 2) {
            if (k == -(int)d || (k != (int)d && mid[k - 1] < mid[k + 1]))
                x = mid[k + 1];
            else
                x = mid[k - 1] + 1;
            y = x - k;
            while (x < (int)n && y < (int)m && same_line(&a->v[x], &b->v[y])) {
                x++;
                y++;
            }
            mid[k] = x;
            trace[d].x[k + d] = x;
            if (x == (int)n && y == (int)m)
                goto backtrack;
        }
    }
    /* A valid, though larger, edit when the trace budget is exhausted. */
    for (size_t i = 0; i < n; i++)
        ops[count++] = '-';
    for (size_t i = 0; i < m; i++)
        ops[count++] = '+';
    goto done;

backtrack:
    x = (int)n;
    y = (int)m;
    while (d > 0) {
        int k = x - y, prev_k;
        if (k == -(int)d || (k != (int)d && trace_get(&trace[d - 1], (int)d - 1, k - 1) <
                                                trace_get(&trace[d - 1], (int)d - 1, k + 1)))
            prev_k = k + 1;
        else
            prev_k = k - 1;
        int prev_x = trace_get(&trace[d - 1], (int)d - 1, prev_k);
        int prev_y = prev_x - prev_k;
        while (x > prev_x && y > prev_y) {
            ops[count++] = ' ';
            x--;
            y--;
        }
        if (x == prev_x) {
            ops[count++] = '+';
            y--;
        } else {
            ops[count++] = '-';
            x--;
        }
        d--;
    }
    while (x && y) {
        ops[count++] = ' ';
        x--;
        y--;
    }
    while (x--)
        ops[count++] = '-';
    while (y--)
        ops[count++] = '+';
    for (size_t i = 0; i < count / 2; i++) {
        char tmp = ops[i];
        ops[i] = ops[count - 1 - i];
        ops[count - 1 - i] = tmp;
    }
done:
    for (size_t i = 0; i <= max; i++)
        free(trace[i].x);
    free(trace);
    free(v);
    *op_count = count;
    return ops;
}

static void print_line(char prefix, const struct line *line)
{
    putchar(prefix);
    if (prefix == '<' || prefix == '>')
        putchar(' ');
    if (fwrite(line->text, 1, line->len, stdout) != line->len)
        die("stdout");
    if (!line->len || line->text[line->len - 1] != '\n')
        fputs("\n\\ No newline at end of file\n", stdout);
}

static void print_range(size_t before, size_t count)
{
    if (!count)
        printf("%zu,0", before);
    else if (count == 1)
        printf("%zu", before + 1);
    else
        printf("%zu,%zu", before + 1, count);
}

static void print_normal_range(size_t before, size_t count)
{
    if (!count)
        printf("%zu", before);
    else if (count == 1)
        printf("%zu", before + 1);
    else
        printf("%zu,%zu", before + 1, before + count);
}

static void unified(const char *name_a, const char *name_b, const struct lines *a,
                    const struct lines *b, const char *ops, size_t count, unsigned context)
{
    size_t *old = alloc((count + 1) * sizeof(*old));
    size_t *new = alloc((count + 1) * sizeof(*new));
    size_t i = 0;
    old[0] = new[0] = 0;
    for (size_t j = 0; j < count; j++) {
        old[j + 1] = old[j] + (ops[j] != '+');
        new[j + 1] = new[j] + (ops[j] != '-');
    }
    printf("--- %s\n+++ %s\n", name_a, name_b);
    while (i < count) {
        while (i < count && ops[i] == ' ')
            i++;
        if (i == count)
            break;
        size_t start = i > context ? i - context : 0;
        size_t last = i, j = i + 1;
        for (; j < count; j++) {
            if (ops[j] != ' ') {
                if (j - last - 1 > 2 * (size_t)context)
                    break;
                last = j;
            }
        }
        size_t end = last + 1 + context;
        if (end > count)
            end = count;
        fputs("@@ -", stdout);
        print_range(old[start], old[end] - old[start]);
        fputs(" +", stdout);
        print_range(new[start], new[end] - new[start]);
        fputs(" @@\n", stdout);
        for (size_t p = start; p < end; p++) {
            const struct line *line = ops[p] == '+' ? &b->v[new[p]] : &a->v[old[p]];
            print_line(ops[p], line);
        }
        i = end;
    }
    free(old);
    free(new);
}

static void normal(const struct lines *a, const struct lines *b, const char *ops, size_t count)
{
    size_t old = 0, new = 0, i = 0;
    while (i < count) {
        if (ops[i] == ' ') {
            old++;
            new ++;
            i++;
            continue;
        }
        size_t old_start = old, new_start = new, start = i;
        while (i < count && ops[i] != ' ') {
            old += ops[i] != '+';
            new += ops[i] != '-';
            i++;
        }
        print_normal_range(old_start, old - old_start);
        putchar(old == old_start ? 'a' : new == new_start ? 'd' : 'c');
        print_normal_range(new_start, new - new_start);
        putchar('\n');
        size_t ai = old_start, bi = new_start;
        for (size_t p = start; p < i; p++) {
            if (ops[p] == '-')
                print_line('<', &a->v[ai++]);
            else
                bi++;
        }
        if (old != old_start && new != new_start)
            fputs("---\n", stdout);
        ai = old_start;
        bi = new_start;
        for (size_t p = start; p < i; p++) {
            if (ops[p] == '+')
                print_line('>', &b->v[bi++]);
            else
                ai++;
        }
    }
}

static int compare_files(const char *a, const char *b, const struct options *opt)
{
    struct lines la, lb;
    char *ops;
    size_t count;
    int different;

    if (same_file(a, b)) {
        if (opt->report_same)
            printf("Files %s and %s are identical\n", a, b);
        return 0;
    }
    la = read_lines(a);
    lb = read_lines(b);
    different = la.n != lb.n;
    if (!different)
        for (size_t i = 0; i < la.n; i++)
            if (!same_line(&la.v[i], &lb.v[i])) {
                different = 1;
                break;
            }
    if (!different)
        goto done;
    if (opt->quiet || la.binary || lb.binary) {
        printf("%s %s and %s differ\n", (la.binary || lb.binary) ? "Binary files" : "Files", a, b);
        goto done;
    }
    ops = edit_script(&la, &lb, &count);
    if (opt->unified)
        unified(a, b, &la, &lb, ops, count, opt->context);
    else
        normal(&la, &lb, ops, count);
    free(ops);
done:
    free_lines(&la);
    free_lines(&lb);
    if (ferror(stdout))
        die("stdout");
    return different;
}

static char *join(const char *dir, const char *name)
{
    size_t n = strlen(dir), m = strlen(name);
    char *path = alloc(n + m + 2);
    memcpy(path, dir, n);
    path[n] = '/';
    memcpy(path + n + 1, name, m + 1);
    return path;
}

static int name_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static char **names(const char *path, size_t *count)
{
    DIR *dir = opendir(path);
    struct dirent *de;
    char **list = NULL;
    size_t cap = 0;
    *count = 0;
    if (!dir)
        die(path);
    errno = 0;
    while ((de = readdir(dir))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (*count == cap) {
            cap = cap ? cap * 2 : 64;
            list = grow(list, cap * sizeof(*list));
        }
        list[*count] = strdup(de->d_name);
        if (!list[(*count)++])
            die("strdup");
        errno = 0;
    }
    if (errno)
        die(path);
    if (closedir(dir))
        die(path);
    qsort(list, *count, sizeof(*list), name_cmp);
    return list;
}

static int compare(const char *a, const char *b, const struct options *opt);

static int compare_dirs(const char *a, const char *b, const struct options *opt)
{
    size_t na, nb, i = 0, j = 0;
    char **va = names(a, &na), **vb = names(b, &nb);
    int status = 0;
    while (i < na || j < nb) {
        int cmp = i == na ? 1 : j == nb ? -1 : strcmp(va[i], vb[j]);
        if (cmp < 0) {
            printf("Only in %s: %s\n", a, va[i++]);
            status = 1;
        } else if (cmp > 0) {
            printf("Only in %s: %s\n", b, vb[j++]);
            status = 1;
        } else {
            char *pa = join(a, va[i++]), *pb = join(b, vb[j++]);
            int result = compare(pa, pb, opt);
            if (result > status)
                status = result;
            free(pa);
            free(pb);
        }
    }
    for (i = 0; i < na; i++)
        free(va[i]);
    for (j = 0; j < nb; j++)
        free(vb[j]);
    free(va);
    free(vb);
    return status;
}

static int compare(const char *a, const char *b, const struct options *opt)
{
    struct stat sa, sb;
    if (strcmp(a, "-")) {
        if (stat(a, &sa))
            die(a);
    } else
        memset(&sa, 0, sizeof(sa));
    if (strcmp(b, "-")) {
        if (stat(b, &sb))
            die(b);
    } else
        memset(&sb, 0, sizeof(sb));
    if (S_ISDIR(sa.st_mode) && S_ISDIR(sb.st_mode)) {
        if (opt->recursive)
            return compare_dirs(a, b, opt);
        fprintf(stderr, "diff: %s and %s are directories; use -r\n", a, b);
        return 2;
    }
    if ((strcmp(a, "-") && !S_ISREG(sa.st_mode)) || (strcmp(b, "-") && !S_ISREG(sb.st_mode))) {
        fprintf(stderr, "diff: unsupported file type: %s or %s\n", a, b);
        return 2;
    }
    return compare_files(a, b, opt);
}

static void usage(void)
{
    fputs("usage: diff [-qrsu] [-U lines] file1 file2\n", stderr);
    exit(2);
}

int main(int argc, char **argv)
{
    struct options opt = {.context = CONTEXT};
    int ch, status;
    while ((ch = getopt(argc, argv, "qrsuU:")) != -1) {
        switch (ch) {
            case 'q':
                opt.quiet = 1;
                break;
            case 'r':
                opt.recursive = 1;
                break;
            case 's':
                opt.report_same = 1;
                break;
            case 'u':
                opt.unified = 1;
                break;
            case 'U': {
                char *end;
                unsigned long value = strtoul(optarg, &end, 10);
                if (!*optarg || *end || value > 1000000)
                    usage();
                opt.context = (unsigned)value;
                opt.unified = 1;
                break;
            }
            default:
                usage();
        }
    }
    if (argc - optind != 2)
        usage();
    status = compare(argv[optind], argv[optind + 1], &opt);
    if (fflush(stdout))
        die("stdout");
    return status;
}
