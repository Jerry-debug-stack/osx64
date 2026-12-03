/* Validate the syscall ABI and generate NASM definitions from its C headers. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ITEMS 256
#define MAX_LINE 1024
#define MAX_OUTPUT 32768

struct abi_item {
    /* Parsed ABI name/value and which source lists contained it. */
    char name[64];
    long value;
    unsigned table_seen;
    unsigned stub_seen;
};

static struct abi_item calls[MAX_ITEMS], errors[MAX_ITEMS];
static size_t call_count, error_count;
static char output[MAX_OUTPUT];
static size_t output_len;

static void fail(const char *message)
{
    fprintf(stderr, "gen_abi_asm: %s\n", message);
    exit(1);
}

static FILE *open_source(const char *root, const char *relative)
{
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/%s", root, relative);
    if (n < 0 || (size_t)n >= sizeof(path))
        fail("source path is too long");
    FILE *file = fopen(path, "r");
    if (!file) {
        perror(path);
        exit(1);
    }
    return file;
}

static void add_item(struct abi_item *items, size_t *count, const char *name, long value)
{
    if (*count == MAX_ITEMS)
        fail("too many ABI definitions");
    for (size_t i = 0; i < *count; i++) {
        if (strcmp(items[i].name, name) == 0)
            fail("duplicate ABI name");
        if (items == errors && items[i].value == value)
            fail("duplicate error value");
    }
    strcpy(items[*count].name, name);
    items[*count].value = value;
    (*count)++;
}

static struct abi_item *call_named(const char *name)
{
    for (size_t i = 0; i < call_count; i++)
        if (strcmp(calls[i].name, name) == 0)
            return &calls[i];
    return NULL;
}

static void read_definitions(const char *root)
{
    char line[MAX_LINE], name[64];
    long value;
    FILE *file = open_source(root, "usr/include/usyscall_nr.h");
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, " #define %63[A-Z0-9_] %ld", name, &value) == 2 &&
            strncmp(name, "OS_SYS_", 7) == 0)
            add_item(calls, &call_count, name, value);
    }
    fclose(file);

    struct abi_item *limit = call_named("OS_SYS_LIMIT");
    if (!limit || limit->value != 136 || call_count < 2)
        fail("syscall table limit changed");
    for (size_t i = 0; i < call_count; i++) {
        if (&calls[i] == limit)
            continue;
        if (calls[i].value < 0 || calls[i].value >= limit->value)
            fail("syscall number is outside the table");
        for (size_t j = 0; j < i; j++)
            if (calls[j].value == calls[i].value)
                fail("duplicate syscall number");
    }
    for (long number = 0; number < (long)call_count - 1; number++) {
        int found = 0;
        for (size_t i = 0; i < call_count; i++)
            if (&calls[i] != limit && calls[i].value == number)
                found = 1;
        if (!found)
            fail("syscall numbers must be contiguous from zero");
    }
    struct abi_item *fork_call = call_named("OS_SYS_FORK");
    struct abi_item *execv_call = call_named("OS_SYS_EXECV");
    struct abi_item *sigreturn_call = call_named("OS_SYS_SIGRETURN");
    if (!fork_call || !execv_call || !sigreturn_call || fork_call->value != 24 ||
        execv_call->value != 25 || sigreturn_call->value != 63)
        fail("special syscall number changed");

    file = open_source(root, "usr/include/uerror.h");
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, " %63[A-Z0-9_] = %ld ,", name, &value) == 2 &&
            strncmp(name, "OS_ERR_", 7) == 0 && value < 0)
            add_item(errors, &error_count, name, value);
    }
    fclose(file);
    if (!error_count)
        fail("no OS error values found");
}

static void check_table(const char *root)
{
    char line[MAX_LINE], name[64], handler[64];
    int inside = 0, ended = 0;
    FILE *file = open_source(root, "src/syscall.c");
    while (fgets(line, sizeof(line), file)) {
        if (!inside) {
            if (strstr(line, "void *syscall_table["))
                inside = 1;
            continue;
        }
        if (strstr(line, "};")) {
            ended = 1;
            break;
        }
        if (sscanf(line, " [ %63[A-Z0-9_] ] = %63[A-Za-z0-9_] ,", name, handler) != 2)
            continue;
        struct abi_item *item = call_named(name);
        if (!item || strcmp(name, "OS_SYS_LIMIT") == 0 || ++item->table_seen != 1)
            fail("unknown or duplicate syscall table entry");
        int special = strcmp(name, "OS_SYS_FORK") == 0 || strcmp(name, "OS_SYS_SIGRETURN") == 0;
        if ((strcmp(handler, "NULL") == 0) != special)
            fail("unexpected empty syscall table entry");
    }
    fclose(file);
    if (!inside || !ended)
        fail("syscall table not found");
    for (size_t i = 0; i < call_count; i++)
        if (strcmp(calls[i].name, "OS_SYS_LIMIT") != 0 && calls[i].table_seen != 1)
            fail("syscall table does not cover every number");
}

static void check_stubs(const char *root)
{
    char line[MAX_LINE], name[64], reg[8], pending[64] = "";
    FILE *file = open_source(root, "usr/pub/sysapi.asm");
    while (fgets(line, sizeof(line), file)) {
        char *p = line;
        while (isspace((unsigned char)*p))
            p++;
        if (pending[0] && strncmp(p, "int 0x80", 8) == 0) {
            struct abi_item *item = call_named(pending);
            if (!item)
                fail("unknown user syscall stub");
            item->stub_seen++;
        }
        pending[0] = '\0';
        if (sscanf(p, "mov %7[a-z], %63[A-Z0-9_]", reg, name) == 2 &&
            (strcmp(reg, "eax") == 0 || strcmp(reg, "rax") == 0) &&
            strncmp(name, "OS_SYS_", 7) == 0)
            strcpy(pending, name);
    }
    fclose(file);
    for (size_t i = 0; i < call_count; i++) {
        const char *name = calls[i].name;
        unsigned wanted = strcmp(name, "OS_SYS_LIMIT") == 0 || strcmp(name, "OS_SYS_EXECV") == 0 ? 0
                          : strcmp(name, "OS_SYS_SIGNAL_ACTION") == 0 ? 2
                                                                      : 1;
        if (calls[i].stub_seen != wanted)
            fail("user syscall stubs do not match the kernel table");
    }
}

static void check_dispatcher(const char *root)
{
    const char *tokens[] = {"OS_SYS_LIMIT", "OS_SYS_FORK", "OS_SYS_SIGRETURN",
                            "OS_ERR_UNCLASSIFIED"};
    unsigned seen = 0;
    char line[MAX_LINE];
    FILE *file = open_source(root, "src/boot.asm");
    while (fgets(line, sizeof(line), file))
        for (unsigned i = 0; i < 4; i++)
            if (strstr(line, tokens[i]))
                seen |= 1U << i;
    fclose(file);
    if (seen != 15)
        fail("kernel dispatcher lacks an ABI constant");
}

static void append(const char *name, long value)
{
    int n = snprintf(output + output_len, sizeof(output) - output_len, "%%define %s %ld\n", name,
                     value);
    if (n < 0 || (size_t)n >= sizeof(output) - output_len)
        fail("generated ABI file is too large");
    output_len += (size_t)n;
}

static void write_output(const char *path)
{
    static const char header[] = "; Generated from usyscall_nr.h and uerror.h. Do not edit.\n";
    memcpy(output, header, sizeof(header) - 1);
    output_len = sizeof(header) - 1;
    for (size_t i = 0; i < call_count; i++)
        append(calls[i].name, calls[i].value);
    for (size_t i = 0; i < error_count; i++)
        append(errors[i].name, errors[i].value);

    char temporary[512];
    int n = snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    if (n < 0 || (size_t)n >= sizeof(temporary))
        fail("output path is too long");
    FILE *file = fopen(temporary, "wb");
    if (!file) {
        perror(temporary);
        exit(1);
    }
    size_t written = fwrite(output, 1, output_len, file);
    int close_result = fclose(file);
    if (written != output_len || close_result != 0)
        fail("could not write generated ABI file");
    if (rename(temporary, path) != 0) {
        perror(path);
        exit(1);
    }
}

int main(int argc, char **argv)
{
    if (argc != 3)
        fail("usage: gen_abi_asm ROOT OUTPUT");
    read_definitions(argv[1]);
    check_table(argv[1]);
    check_stubs(argv[1]);
    check_dispatcher(argv[1]);
    write_output(argv[2]);
    return 0;
}
