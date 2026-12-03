#include "service.h"
#include "sysapi.h"
#include "uconst.h"
#include "uenv.h"
#include "uprintf.h"
#include "ustring.h"
#include "dirent_iter.h"
#include "usignal.h"
#include "mem.h"

#define SVC_CONFIG_BYTES 2049
#define SVC_MAX_ARGS 16
#define SVC_MAX_DEPS 8

enum unit_state { UNIT_STOPPED, UNIT_STARTING, UNIT_ACTIVE, UNIT_STOPPING, UNIT_FAILED };
enum restart_policy { RESTART_NEVER, RESTART_FAILURE, RESTART_ALWAYS };

typedef struct unit {
    /* Unit identity, parsed configuration and dependency graph. */
    char id[40];
    char path[256];
    char exec[256];
    char last_event[64];
    char config[SVC_CONFIG_BYTES];
    char *args[SVC_MAX_ARGS + 1];
    char *after[SVC_MAX_DEPS];
    char *
        requires[
            SVC_MAX_DEPS];
    unsigned args_count, after_count, requires_count;
    /* Restart policy, deadlines and observed process state. */
    unsigned start_timeout_ms, stop_timeout_ms;
    unsigned starts_in_window, restart_attempts;
    uint64_t window_start_ms, start_ms, stop_deadline_ms, restart_due_ms;
    enum restart_policy restart;
    enum unit_state state;
    int pid, last_status;
    /* Dependency traversal and manager lifecycle flags. */
    unsigned selected : 1;
    unsigned loaded : 1;
    unsigned notify : 1;
    unsigned stop_requested : 1;
    unsigned visiting : 1;
    unsigned checked : 1;
} unit_t;

static unit_t *units[SVC_MAX_UNITS];
static unsigned unit_count;
static unsigned max_units = SVC_DEFAULT_UNITS;
static char os_root[80];
static char session[40];
static char shutdown_reply[120];
static int shutting_down;
static uint64_t shutdown_started_ms;
static int shutdown_forced;
static int log_failed;
static unsigned load_errors;

static uint64_t now_ms(void)
{
    utimespec_t now;
    if (clock_getmonotonic(&now) != 0)
        return 0;
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int copy_string(char *out, size_t size, const char *in)
{
    size_t length = strlen(in);
    if (length >= size)
        return -1;
    memcpy(out, in, length + 1);
    return 0;
}

static int decimal(const char *text, unsigned *value)
{
    if (!text || !*text)
        return -1;
    unsigned n = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || n > (SVC_START_TIMEOUT_MAX_MS - (*text - '0')) / 10)
            return -1;
        n = n * 10 + *text - '0';
    }
    *value = n;
    return 0;
}

static int valid_entry(const dirent_t *entry, size_t capacity)
{
    size_t base = offsetof(dirent_t, d_name);
    if (entry->d_reclen <= base || entry->d_reclen > capacity)
        return 0;
    for (size_t i = 0; i < entry->d_reclen - base; i++) {
        if (!entry->d_name[i])
            return i > 0;
        if (entry->d_name[i] == '/')
            return 0;
    }
    return 0;
}

static void log_event(const char *id, const char *event)
{
    for (unsigned i = 0; i < unit_count; i++)
        if (!strcmp(units[i]->id, id)) {
            (void)copy_string(units[i]->last_event, sizeof(units[i]->last_event), event);
            break;
        }
    char path[128], line[320];
    u_format(path, sizeof(path), "%s/manager.log", SVC_LOG_DIR);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        log_failed = 1;
        return;
    }
    stat_t st;
    if (fstat(fd, &st) == 0 && st.file_size >= 256 * 1024) {
        close(fd);
        char previous[140];
        u_format(previous, sizeof(previous), "%s/manager.log.1", SVC_LOG_DIR);
        unlink(previous);
        if (rename(path, previous) != 0) {
            log_failed = 1;
            return;
        }
        fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd < 0) {
            log_failed = 1;
            return;
        }
    }
    int n = u_format(line, sizeof(line), "%lu %s %s\n", time(), id, event);
    if (n <= 0 || n >= (int)sizeof(line) || svc_write_all(fd, line, n))
        log_failed = 1;
    if (close(fd))
        log_failed = 1;
}

static int ensure_directories(void)
{
    if (svc_mkdir(SVC_RUN) || svc_mkdir(SVC_REQUESTS) || svc_mkdir(SVC_RESPONSES) ||
        svc_mkdir(SVC_READY))
        return -1;
    if (svc_mkdir("/etc") == 0 && svc_mkdir(SVC_LOCAL) == 0)
        (void)svc_mkdir(SVC_LOCAL "/user");
    (void)svc_mkdir("/var");
    (void)svc_mkdir("/var/log");
    (void)svc_mkdir(SVC_LOG_DIR);
    (void)svc_mkdir(SVC_UNIT_LOG_DIR);
    return 0;
}

static void clear_dir(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0)
        return;
    dirent_iter_t iterator;
    dirent_iter_init(&iterator, fd);
    dirent_t *entry;
    while ((entry = dirent_iter_next(&iterator)) != NULL) {
        if (!valid_entry(entry, entry->d_reclen) || !strcmp(entry->d_name, ".") ||
            !strcmp(entry->d_name, ".."))
            continue;
        char full[256];
        u_format(full, sizeof(full), "%s/%s", path, entry->d_name);
        unlink(full);
    }
    if (iterator.error < 0)
        log_event("manager", "request cleanup read failed");
    close(fd);
}

static unit_t *find_unit(const char *id)
{
    for (unsigned i = 0; i < unit_count; i++)
        if (!strcmp(units[i]->id, id))
            return units[i];
    return NULL;
}

static int safe_relative(const char *path)
{
    if (!path[0] || path[0] == '/' || strlen(path) > 200)
        return 0;
    for (const char *p = path; *p;) {
        const char *start = p;
        while (*p && *p != '/')
            p++;
        if (p == start || (p - start == 2 && start[0] == '.' && start[1] == '.'))
            return 0;
        if (*p == '/')
            p++;
    }
    return 1;
}

static int parse_unit(unit_t *unit)
{
    int fd = open(unit->path, O_RDONLY, 0);
    stat_t st;
    if (fd < 0)
        return -1;
    int regular = fstat(fd, &st) == 0 && S_ISREG(st.mode);
    close(fd);
    if (!regular)
        return -1;
    int n = svc_read_file(unit->path, unit->config, sizeof(unit->config));
    if (n <= 0)
        return -1;
    int saw_exec = 0, saw_type = 0, saw_restart = 0;
    int saw_start_timeout = 0, saw_stop_timeout = 0;
    unit->start_timeout_ms = SVC_START_TIMEOUT_DEFAULT_MS;
    unit->stop_timeout_ms = SVC_STOP_TIMEOUT_DEFAULT_MS;
    for (char *line = unit->config; *line;) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        else
            next = line + strlen(line);
        size_t length = strlen(line);
        if (length && line[length - 1] == '\r')
            line[length - 1] = 0;
        if (*line && *line != '#') {
            char *equal = strchr(line, '=');
            if (!equal)
                return -1;
            *equal++ = 0;
            if (!strcmp(line, "Exec")) {
                if (saw_exec++ || !*equal)
                    return -1;
                if (equal[0] == '/') {
                    if (copy_string(unit->exec, sizeof(unit->exec), equal))
                        return -1;
                } else {
                    const char *base = !strncmp(unit->id, "user:", 5) ? "/root" : os_root;
                    if (!safe_relative(equal) ||
                        u_format(unit->exec, sizeof(unit->exec),
                                 !strncmp(unit->id, "system:", 7) && !strchr(equal, '/')
                                     ? "%s/bin/%s"
                                     : "%s/%s",
                                 base, equal) >= sizeof(unit->exec))
                        return -1;
                }
            } else if (!strcmp(line, "Arg")) {
                if (unit->args_count == SVC_MAX_ARGS || strlen(equal) > 255)
                    return -1;
                unit->args[unit->args_count++] = equal;
            } else if (!strcmp(line, "After") || !strcmp(line, "Requires")) {
                int required = !strcmp(line, "Requires");
                unsigned *count = required ? &unit->requires_count : &unit->after_count;
                if (*count == SVC_MAX_DEPS || !svc_id_valid(equal))
                    return -1;
                (required ? unit->requires : unit->after)[(*count)++] = equal;
            } else if (!strcmp(line, "Type")) {
                if (saw_type++ || (strcmp(equal, "simple") && strcmp(equal, "notify")))
                    return -1;
                unit->notify = !strcmp(equal, "notify");
            } else if (!strcmp(line, "Restart")) {
                if (saw_restart++)
                    return -1;
                if (!strcmp(equal, "no"))
                    unit->restart = RESTART_NEVER;
                else if (!strcmp(equal, "on-failure"))
                    unit->restart = RESTART_FAILURE;
                else if (!strcmp(equal, "always"))
                    unit->restart = RESTART_ALWAYS;
                else
                    return -1;
            } else if (!strcmp(line, "StartTimeoutMs")) {
                if (saw_start_timeout++ || decimal(equal, &unit->start_timeout_ms) ||
                    !unit->start_timeout_ms)
                    return -1;
            } else if (!strcmp(line, "StopTimeoutMs")) {
                if (saw_stop_timeout++ || decimal(equal, &unit->stop_timeout_ms) ||
                    !unit->stop_timeout_ms || unit->stop_timeout_ms > SVC_STOP_TIMEOUT_MAX_MS)
                    return -1;
            } else
                return -1;
        }
        line = next;
    }
    unit->args[unit->args_count] = NULL;
    return saw_exec ? 0 : -1;
}

static void read_limit(void)
{
    char text[128];
    int n = svc_read_file(SVC_LOCAL "/manager.conf", text, sizeof(text));
    if (n < 0)
        return;
    if (strncmp(text, "MaxUnits=", 9) != 0) {
        log_event("manager", "invalid manager.conf");
        return;
    }
    char *end = strchr(text + 9, '\n');
    if (end) {
        *end++ = 0;
        if (*end) {
            log_event("manager", "invalid manager.conf");
            return;
        }
    }
    unsigned value;
    if (decimal(text + 9, &value) || value < 1 || value > SVC_MAX_UNITS) {
        log_event("manager", "invalid MaxUnits");
        return;
    }
    max_units = value;
}

static int marker_exists(const char *path)
{
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return 0;
    close(fd);
    return 1;
}

static void scan_directory(const char *directory, const char *prefix)
{
    int fd = open(directory, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0)
        return;
    dirent_iter_t iterator;
    dirent_iter_init(&iterator, fd);
    dirent_t *entry;
    while ((entry = dirent_iter_next(&iterator)) != NULL) {
        if (!valid_entry(entry, entry->d_reclen)) {
            load_errors++;
            log_event("manager", "invalid unit directory entry");
            break;
        }
        size_t length = strlen(entry->d_name);
        if (length < 9 || strcmp(entry->d_name + length - 8, ".service"))
            continue;
        char name[33], id[40];
        if (length - 8 > 32)
            continue;
        memcpy(name, entry->d_name, length - 8);
        name[length - 8] = 0;
        if (!svc_name_valid(name))
            continue;
        u_format(id, sizeof(id), "%s:%s", prefix, name);
        unit_t *old = find_unit(id);
        if (!old && unit_count >= max_units) {
            load_errors++;
            log_event(id, "unit limit reached");
            continue;
        }
        unit_t *fresh = calloc(1, sizeof(*fresh));
        if (!fresh) {
            load_errors++;
            log_event(id, "out of memory");
            continue;
        }
        copy_string(fresh->id, sizeof(fresh->id), id);
        if (u_format(fresh->path, sizeof(fresh->path), "%s/%s", directory, entry->d_name) >=
                sizeof(fresh->path) ||
            parse_unit(fresh) != 0) {
            load_errors++;
            log_event(id, "invalid unit file");
            free(fresh);
            continue;
        }
        fresh->loaded = 1;
        if (old) {
            fresh->state = old->state;
            fresh->pid = old->pid;
            fresh->last_status = old->last_status;
            copy_string(fresh->last_event, sizeof(fresh->last_event), old->last_event);
            fresh->selected = old->selected;
            fresh->stop_requested = old->stop_requested;
            fresh->start_ms = old->start_ms;
            fresh->stop_deadline_ms = old->stop_deadline_ms;
            fresh->restart_due_ms = old->restart_due_ms;
            fresh->window_start_ms = old->window_start_ms;
            fresh->starts_in_window = old->starts_in_window;
            fresh->restart_attempts = old->restart_attempts;
            for (unsigned i = 0; i < unit_count; i++)
                if (units[i] == old) {
                    units[i] = fresh;
                    break;
                }
            free(old);
        } else
            units[unit_count++] = fresh;
    }
    close(fd);
}

static void select_boot_units(void)
{
    char path[160], content[4096];
    u_format(path, sizeof(path), "%s/etc/services/boot.list", os_root);
    int n = svc_read_file(path, content, sizeof(content));
    if (n >= 0) {
        for (char *line = content; *line;) {
            char *next = strchr(line, '\n');
            if (next)
                *next++ = 0;
            else
                next = line + strlen(line);
            if (*line) {
                char id[40];
                u_format(id, sizeof(id), "system:%s", line);
                unit_t *unit = svc_name_valid(line) ? find_unit(id) : NULL;
                if (unit && unit->loaded)
                    unit->selected = 1;
                else {
                    load_errors++;
                    log_event(id, "boot list names missing unit");
                }
            }
            line = next;
        }
    } else {
        load_errors++;
        log_event("manager", "boot.list missing or too large");
    }
    for (unsigned i = 0; i < unit_count; i++) {
        unit_t *unit = units[i];
        if (!unit->loaded || strncmp(unit->id, "user:", 5))
            continue;
        u_format(path, sizeof(path), "%s/user/%s.enabled", SVC_LOCAL, unit->id + 5);
        if (marker_exists(path))
            unit->selected = 1;
    }
}

static void load_units(int initial)
{
    load_errors = 0;
    for (unsigned i = 0; i < unit_count; i++)
        units[i]->loaded = 0;
    char system_dir[160];
    u_format(system_dir, sizeof(system_dir), "%s/etc/services/system", os_root);
    scan_directory(system_dir, "system");
    scan_directory(SVC_LOCAL "/user", "user");
    if (initial)
        select_boot_units();
    for (unsigned i = 0; i < unit_count;) {
        unit_t *unit = units[i];
        if (unit->loaded) {
            i++;
            continue;
        }
        unit->selected = 0;
        if (unit->pid > 0) {
            i++;
            continue;
        }
        free(unit);
        for (unsigned j = i + 1; j < unit_count; j++)
            units[j - 1] = units[j];
        unit_count--;
    }
}

static const char *state_name(enum unit_state state)
{
    switch (state) {
        case UNIT_STOPPED:
            return "stopped";
        case UNIT_STARTING:
            return "starting";
        case UNIT_ACTIVE:
            return "active";
        case UNIT_STOPPING:
            return "stopping";
        case UNIT_FAILED:
            return "failed";
    }
    return "unknown";
}

static void ready_path(char *out, size_t capacity, const unit_t *unit)
{
    u_format(out, capacity, "%s/%s", SVC_READY, unit->id);
}

static int start_process(unit_t *unit)
{
    int exec_fd = open(unit->exec, O_RDONLY | O_NONBLOCK, 0);
    stat_t exec_stat;
    if (exec_fd < 0 || fstat(exec_fd, &exec_stat) != 0 || !S_ISREG(exec_stat.mode)) {
        if (exec_fd >= 0)
            close(exec_fd);
        unit->state = UNIT_FAILED;
        unit->selected = 0;
        log_event(unit->id, "executable missing or not regular");
        return -1;
    }
    close(exec_fd);
    uint64_t now = now_ms();
    if (!unit->window_start_ms || now - unit->window_start_ms >= 60000) {
        unit->window_start_ms = now;
        unit->starts_in_window = 0;
    }
    if (unit->starts_in_window >= 5) {
        unit->state = UNIT_FAILED;
        unit->selected = 0;
        log_event(unit->id, "restart limit reached");
        return -1;
    }
    unit->starts_in_window++;
    char ready[128];
    ready_path(ready, sizeof(ready), unit);
    unlink(ready);
    char output_path[160];
    u_format(output_path, sizeof(output_path), "%s/%s.log", SVC_UNIT_LOG_DIR, unit->id);
    stat_t output_stat;
    if (lstat(output_path, &output_stat) == 0 && output_stat.file_size >= 256 * 1024) {
        char previous[168];
        u_format(previous, sizeof(previous), "%s.1", output_path);
        (void)unlink(previous);
        (void)rename(output_path, previous);
    }
    int pid = fork();
    if (pid < 0) {
        unit->state = UNIT_FAILED;
        log_event(unit->id, "fork failed");
        return -1;
    }
    if (!pid) {
        int nullfd = open("/dev/null", O_RDWR, 0);
        if (nullfd < 0)
            exit(127);
        int logfd = open(output_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (dup2(nullfd, 0) < 0 || dup2(logfd >= 0 ? logfd : nullfd, 1) < 0 ||
            dup2(logfd >= 0 ? logfd : nullfd, 2) < 0)
            exit(127);
        if (logfd > 2)
            close(logfd);
        if (nullfd > 2)
            close(nullfd);
        char os_env[96], ready_env[160], release_env[40];
        u_format(os_env, sizeof(os_env), "OS_ROOT=%s", os_root);
        u_format(ready_env, sizeof(ready_env), "SERVICE_READY_FILE=%s", ready);
        const char *release = getenv("OS_RELEASE");
        if (!release)
            release = "module";
        u_format(release_env, sizeof(release_env), "OS_RELEASE=%s", release);
        char *envp[] = {os_env, release_env, ready_env, NULL};
        char *argv[SVC_MAX_ARGS + 2];
        argv[0] = unit->exec;
        for (unsigned i = 0; i < unit->args_count; i++)
            argv[i + 1] = unit->args[i];
        argv[unit->args_count + 1] = NULL;
        execve(unit->exec, argv, envp);
        exit(127);
    }
    unit->pid = pid;
    unit->start_ms = now;
    unit->stop_requested = 0;
    unit->state = unit->notify ? UNIT_STARTING : UNIT_ACTIVE;
    log_event(unit->id, unit->notify ? "starting" : "active");
    return 0;
}

/* Check both kinds of ordering edge before starting anything. An After cycle
 * must fail rather than leaving the selected units waiting forever. */
static int has_cycle(unit_t *unit)
{
    if (unit->visiting)
        return 1;
    if (unit->checked)
        return 0;
    unit->visiting = 1;
    for (unsigned i = 0; i < unit->requires_count; i++) {
        unit_t *next = find_unit(unit->requires[i]);
        if (next && next->loaded && has_cycle(next))
            return 1;
    }
    for (unsigned i = 0; i < unit->after_count; i++) {
        unit_t *next = find_unit(unit->after[i]);
        if (next && next->loaded && next->selected && has_cycle(next))
            return 1;
    }
    unit->visiting = 0;
    unit->checked = 1;
    return 0;
}

static int start_graph_has_cycle(unit_t *unit)
{
    for (unsigned i = 0; i < unit_count; i++) {
        units[i]->visiting = 0;
        units[i]->checked = 0;
    }
    return has_cycle(unit);
}

static void select_required(unit_t *unit)
{
    if (unit->checked)
        return;
    unit->checked = 1;
    for (unsigned i = 0; i < unit->requires_count; i++) {
        unit_t *next = find_unit(unit->requires[i]);
        if (next && next->loaded) {
            next->selected = 1;
            select_required(next);
        }
    }
}

static void select_required_closure(void)
{
    for (unsigned i = 0; i < unit_count; i++)
        units[i]->checked = 0;
    for (unsigned i = 0; i < unit_count; i++)
        if (units[i]->loaded && units[i]->selected)
            select_required(units[i]);
}

/* 0 started/active, 1 waiting for a dependency, -1 invalid/cyclic. */
static int plan_start(unit_t *unit)
{
    if (!unit || !unit->loaded || shutting_down)
        return -1;
    if (unit->state == UNIT_ACTIVE)
        return 0;
    if (unit->state == UNIT_STARTING || unit->state == UNIT_STOPPING)
        return 1;
    if (unit->visiting) {
        log_event(unit->id, "dependency cycle");
        return -1;
    }
    unit->visiting = 1;
    for (unsigned i = 0; i < unit->requires_count; i++) {
        unit_t *dependency = find_unit(unit->requires[i]);
        if (!dependency || !dependency->loaded || plan_start(dependency) < 0) {
            unit->visiting = 0;
            return -1;
        }
        dependency->selected = 1;
        if (dependency->state != UNIT_ACTIVE) {
            unit->visiting = 0;
            return 1;
        }
    }
    for (unsigned i = 0; i < unit->after_count; i++) {
        unit_t *dependency = find_unit(unit->after[i]);
        if (dependency && dependency->loaded && dependency->selected) {
            /* After is ordering only: a failed predecessor does not fail us. */
            if (dependency->state != UNIT_FAILED && plan_start(dependency) >= 0 &&
                dependency->state != UNIT_ACTIVE) {
                unit->visiting = 0;
                return 1;
            }
        }
    }
    unit->visiting = 0;
    if (unit->state == UNIT_FAILED)
        return -1;
    if (unit->restart_due_ms > now_ms())
        return 1;
    return start_process(unit);
}

static void stop_unit(unit_t *unit, int restart)
{
    unit->selected = restart ? 1 : 0;
    unit->stop_requested = 1;
    if (unit->pid > 0) {
        (void)kill(unit->pid, SIGTERM);
        unit->state = UNIT_STOPPING;
        unit->stop_deadline_ms = now_ms() + unit->stop_timeout_ms;
        log_event(unit->id, "stopping");
    } else {
        unit->state = UNIT_STOPPED;
        unit->restart_due_ms = 0;
    }
}

static int depends_on(const unit_t *unit, const unit_t *other)
{
    for (unsigned i = 0; i < unit->requires_count; i++)
        if (!strcmp(unit->requires[i], other->id))
            return 1;
    for (unsigned i = 0; i < unit->after_count; i++)
        if (!strcmp(unit->after[i], other->id))
            return 1;
    return 0;
}

/* Stop downstream services first. Do not signal a dependency until all its
 * live dependents have been reaped. A cycle falls back to stopping together. */
static void advance_shutdown(void)
{
    unsigned progress = 0, waiting = 0;
    for (unsigned i = 0; i < unit_count; i++) {
        unit_t *unit = units[i];
        if (unit->pid <= 0 || unit->state == UNIT_STOPPING)
            continue;
        int dependent_live = 0;
        for (unsigned j = 0; j < unit_count; j++)
            if (i != j && units[j]->pid > 0 && depends_on(units[j], unit))
                dependent_live = 1;
        if (dependent_live) {
            waiting++;
            continue;
        }
        stop_unit(unit, 0);
        progress++;
    }
    if (waiting && !progress) {
        /* Only an ordering cycle can remain once all noncyclic leaves stop. */
        int stopping = 0;
        for (unsigned i = 0; i < unit_count; i++)
            stopping += units[i]->state == UNIT_STOPPING && units[i]->pid > 0;
        if (!stopping)
            for (unsigned i = 0; i < unit_count; i++)
                if (units[i]->pid > 0)
                    stop_unit(units[i], 0);
    }
}

static void poll_children(void)
{
    int status;
    int pid;
    while ((pid = waitpid_nonblock(-1, &status)) > 0) {
        unit_t *unit = NULL;
        for (unsigned i = 0; i < unit_count; i++)
            if (units[i]->pid == pid) {
                unit = units[i];
                break;
            }
        if (!unit)
            continue;
        unit->pid = 0;
        unit->last_status = status;
        char ready[128];
        ready_path(ready, sizeof(ready), unit);
        unlink(ready);
        if (unit->state == UNIT_STOPPING && unit->stop_requested) {
            unit->state = UNIT_STOPPED;
            unit->restart_due_ms = 0;
            log_event(unit->id, "stopped");
            continue;
        }
        int again =
            unit->selected && !shutting_down && unit->loaded &&
            (unit->restart == RESTART_ALWAYS || (unit->restart == RESTART_FAILURE && status != 0));
        if (again) {
            unsigned seconds = 1U << (unit->restart_attempts < 4 ? unit->restart_attempts : 4);
            unit->restart_attempts++;
            unit->restart_due_ms = now_ms() + seconds * 1000U;
            unit->state = UNIT_STOPPED;
            log_event(unit->id, "scheduled restart");
        } else {
            unit->selected = 0;
            unit->state = status ? UNIT_FAILED : UNIT_STOPPED;
            log_event(unit->id, status ? "failed" : "exited");
        }
    }
}

static void poll_timeouts(void)
{
    uint64_t now = now_ms();
    for (unsigned i = 0; i < unit_count; i++) {
        unit_t *unit = units[i];
        if (unit->state == UNIT_STARTING) {
            char ready[128];
            ready_path(ready, sizeof(ready), unit);
            if (marker_exists(ready) && unit->pid) {
                unit->state = UNIT_ACTIVE;
                unit->restart_attempts = 0;
                log_event(unit->id, "ready");
            } else if (now - unit->start_ms >= unit->start_timeout_ms) {
                (void)kill(unit->pid, SIGTERM);
                unit->state = UNIT_STOPPING;
                unit->stop_requested = 0;
                unit->stop_deadline_ms = now + unit->stop_timeout_ms;
                log_event(unit->id, "readiness timeout");
            }
        } else if (unit->state == UNIT_STOPPING && unit->pid > 0 && unit->stop_deadline_ms &&
                   now >= unit->stop_deadline_ms) {
            (void)kill(unit->pid, SIGKILL);
            unit->stop_deadline_ms = 0;
            log_event(unit->id, "sent SIGKILL");
        }
    }
}

static void start_selected(void)
{
    select_required_closure();
    /* Evaluate every selected root against the same startup graph. Clearing
     * one side of an After cycle must not make the other side start. */
    unsigned char cyclic[SVC_MAX_UNITS] = {0};
    for (unsigned i = 0; i < unit_count; i++)
        if (units[i]->selected && units[i]->loaded && units[i]->state == UNIT_STOPPED)
            cyclic[i] = start_graph_has_cycle(units[i]);
    for (unsigned i = 0; i < unit_count; i++) {
        unit_t *unit = units[i];
        if (unit->selected && unit->loaded && unit->state == UNIT_STOPPED &&
            (cyclic[i] || plan_start(unit) < 0)) {
            if (unit->state != UNIT_FAILED) {
                unit->state = UNIT_FAILED;
                unit->selected = 0;
                log_event(unit->id, cyclic[i] ? "dependency cycle" : "start blocked");
            }
        }
    }
}

static int publish_reply(const char *name, const char *body)
{
    char temporary[160], final[160];
    if (u_format(temporary, sizeof(temporary), "%s/.%s", SVC_RESPONSES, name) >=
            sizeof(temporary) ||
        u_format(final, sizeof(final), "%s/%s", SVC_RESPONSES, name) >= sizeof(final))
        return -1;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return -1;
    int result = svc_write_all(fd, body, strlen(body));
    if (close(fd))
        result = -1;
    if (!result && rename(temporary, final))
        result = -1;
    if (result)
        unlink(temporary);
    return result;
}

static int append(char *out, size_t capacity, size_t *used, const char *text)
{
    size_t n = strlen(text);
    if (n >= capacity - *used)
        return -1;
    memcpy(out + *used, text, n + 1);
    *used += n;
    return 0;
}

static void handle_request(const char *name, const char *body, char *reply)
{
    char command[256];
    if (copy_string(command, sizeof(command), body) != 0) {
        strcpy(reply, "ERR\nrequest too large\n");
        return;
    }
    size_t length = strlen(command);
    if (!length || command[length - 1] != '\n') {
        strcpy(reply, "ERR\nmalformed request\n");
        return;
    }
    command[length - 1] = 0;
    char *space = strchr(command, ' ');
    if (!space) {
        strcpy(reply, "ERR\nmalformed request\n");
        return;
    }
    *space++ = 0;
    const char *verb = command, *arg = space;
    if (shutting_down && strcmp(verb, "status") && strcmp(verb, "list")) {
        strcpy(reply, "ERR\nmanager is shutting down\n");
        return;
    }
    if (!strcmp(verb, "list")) {
        unsigned cursor = 0;
        if (*arg && decimal(arg, &cursor)) {
            strcpy(reply, "ERR\ninvalid list cursor\n");
            return;
        }
        if (cursor > unit_count) {
            strcpy(reply, "ERR\ninvalid list cursor\n");
            return;
        }
        size_t used = 0;
        append(reply, 8192, &used, "OK\n");
        unsigned end = cursor + 32 < unit_count ? cursor + 32 : unit_count;
        char row[160];
        if (end < unit_count)
            u_format(row, sizeof(row), "NEXT=%u\n", end);
        else
            strcpy(row, "END\n");
        append(reply, 8192, &used, row);
        for (unsigned i = cursor; i < end; i++) {
            unit_t *unit = units[i];
            u_format(row, sizeof(row), "%s %s pid=%d%s\n", unit->id, state_name(unit->state),
                     unit->pid, unit->loaded ? "" : " retired");
            if (append(reply, 8192, &used, row))
                break;
        }
        return;
    }
    if (!strcmp(verb, "status")) {
        if (!*arg) {
            u_format(reply, 8192, "OK\nmanager running; units=%u load_errors=%u log=%s\n",
                     unit_count, load_errors, log_failed ? "failed" : "ok");
            return;
        }
        unit_t *unit = svc_id_valid(arg) ? find_unit(arg) : NULL;
        if (!unit) {
            strcpy(reply, "ERR\nunknown unit\n");
            return;
        }
        u_format(reply, 8192,
                 "OK\n%s %s pid=%d selected=%u loaded=%u last=%d\nexec=%s\nevent=%s log=%s\n",
                 unit->id, state_name(unit->state), unit->pid, unit->selected, unit->loaded,
                 unit->last_status, unit->exec, unit->last_event, log_failed ? "failed" : "ok");
        return;
    }
    if (!strcmp(verb, "reload")) {
        if (*arg) {
            strcpy(reply, "ERR\nunexpected argument\n");
            return;
        }
        load_units(0);
        log_event("manager", "reloaded units");
        u_format(reply, 8192, "OK\nunits reloaded; load_errors=%u\n", load_errors);
        return;
    }
    if (!strcmp(verb, "shutdown")) {
        if (*arg) {
            strcpy(reply, "ERR\nunexpected argument\n");
            return;
        }
        shutting_down = 1;
        shutdown_started_ms = now_ms();
        copy_string(shutdown_reply, sizeof(shutdown_reply), name);
        for (unsigned i = 0; i < unit_count; i++)
            units[i]->selected = 0;
        advance_shutdown();
        log_event("manager", "shutdown requested");
        reply[0] = 0; /* Answer only after all children have been reaped. */
        return;
    }
    if (!svc_id_valid(arg)) {
        strcpy(reply, "ERR\ninvalid unit ID\n");
        return;
    }
    unit_t *unit = find_unit(arg);
    if (!unit || !unit->loaded) {
        strcpy(reply, "ERR\nunknown unit\n");
        return;
    }
    if (!strcmp(verb, "start")) {
        if (unit->state == UNIT_FAILED) {
            unit->state = UNIT_STOPPED;
            unit->starts_in_window = 0;
            unit->restart_attempts = 0;
        }
        unit->selected = 1;
        select_required_closure();
        int result = start_graph_has_cycle(unit) ? -1 : plan_start(unit);
        if (result < 0) {
            unit->selected = 0;
            strcpy(reply, "ERR\nstart blocked\n");
        } else
            strcpy(reply, "OK\nstart accepted\n");
        return;
    }
    if (!strcmp(verb, "stop")) {
        stop_unit(unit, 0);
        strcpy(reply, "OK\nstop requested\n");
        return;
    }
    if (!strcmp(verb, "restart")) {
        if (unit->state == UNIT_FAILED)
            unit->state = UNIT_STOPPED;
        unit->starts_in_window = 0;
        unit->restart_attempts = 0;
        stop_unit(unit, 1);
        strcpy(reply, "OK\nrestart requested\n");
        return;
    }
    if (!strcmp(verb, "enable") || !strcmp(verb, "disable")) {
        if (strncmp(arg, "user:", 5)) {
            strcpy(reply, "ERR\nonly user units can be enabled here\n");
            return;
        }
        char marker[160];
        u_format(marker, sizeof(marker), "%s/user/%s.enabled", SVC_LOCAL, arg + 5);
        if (!strcmp(verb, "enable")) {
            int fd = open(marker, O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (fd >= 0)
                close(fd);
            else if (!marker_exists(marker)) {
                strcpy(reply, "ERR\ncould not enable unit\n");
                return;
            }
        } else if (unlink(marker) != 0 && marker_exists(marker)) {
            strcpy(reply, "ERR\ncould not disable unit\n");
            return;
        }
        if (sync() != 0) {
            strcpy(reply, "ERR\nenabled state sync failed\n");
            return;
        }
        log_event(arg, !strcmp(verb, "enable") ? "enabled" : "disabled");
        strcpy(reply, "OK\nenabled state saved for next boot\n");
        return;
    }
    strcpy(reply, "ERR\nunknown command\n");
}

static void poll_requests(void)
{
    int fd = open(SVC_REQUESTS, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0)
        return;
    dirent_iter_t iterator;
    dirent_iter_init(&iterator, fd);
    dirent_t *entry;
    while ((entry = dirent_iter_next(&iterator)) != NULL) {
        if (!valid_entry(entry, entry->d_reclen) || entry->d_name[0] == '.')
            continue;
        char request[160], body[257], reply[8192];
        if (u_format(request, sizeof(request), "%s/%s", SVC_REQUESTS, entry->d_name) >=
            sizeof(request))
            continue;
        int n = svc_read_file(request, body, sizeof(body));
        unlink(request);
        if (strncmp(entry->d_name, session, strlen(session)) ||
            entry->d_name[strlen(session)] != '-')
            continue;
        if (n < 0)
            strcpy(reply, "ERR\ninvalid request\n");
        else
            handle_request(entry->d_name, body, reply);
        if (*reply)
            (void)publish_reply(entry->d_name, reply);
    }
    close(fd);
}

int main(char *argv[])
{
    if (argv && argv[0])
        return 2;
    const char *root = getenv("OS_ROOT");
    if (!root || copy_string(os_root, sizeof(os_root), root) || os_root[0] != '/' ||
        setpgid(0, 0) != 0 || ensure_directories() != 0)
        return 1;
    clear_dir(SVC_REQUESTS);
    clear_dir(SVC_RESPONSES);
    clear_dir(SVC_READY);
    unlink(SVC_STOPPED);
    u_format(session, sizeof(session), "%x%x", (uint32_t)time(), (unsigned)getpid());
    char session_text[48];
    int n = u_format(session_text, sizeof(session_text), "%s\n", session);
    int fd = open(SVC_SESSION, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || svc_write_all(fd, session_text, n) != 0 || close(fd) != 0)
        return 1;
    read_limit();
    load_units(1);
    log_event("manager", "started");
    for (;;) {
        poll_children();
        poll_timeouts();
        poll_requests();
        if (shutting_down) {
            advance_shutdown();
            if (!shutdown_forced && now_ms() - shutdown_started_ms >= 60000) {
                shutdown_forced = 1;
                log_event("manager", "shutdown deadline; killing remaining services");
                for (unsigned i = 0; i < unit_count; i++)
                    if (units[i]->pid > 0)
                        (void)kill(units[i]->pid, SIGKILL);
            }
            int live = 0;
            for (unsigned i = 0; i < unit_count; i++)
                live += units[i]->pid > 0;
            if (!live) {
                if (*shutdown_reply)
                    (void)publish_reply(shutdown_reply, "OK\nservices stopped\n");
                int stopped_fd = open(SVC_STOPPED, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (stopped_fd >= 0)
                    close(stopped_fd);
                unlink(SVC_SESSION);
                log_event("manager", "stopped");
                return 0;
            }
        } else
            start_selected();
        (void)sleep_ms(50);
    }
}
