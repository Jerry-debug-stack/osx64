#include "task.h"
#include "user_boot.h"
#include "fs/fs.h"
#include "view/view.h"
#include "const.h"

int sys_sleep_ms(uint32_t milliseconds);

static void service_child(UNUSED void *arg)
{
    const char *root = boot_user_root();
    char path[80], os_root_env[96], os_release_env[40];
    sprintf(path, "%s/bin/serviced", sizeof(path), root);
    sprintf(os_root_env, "OS_ROOT=%s", sizeof(os_root_env), root);
    sprintf(os_release_env, "OS_RELEASE=%s", sizeof(os_release_env), boot_user_release());
    int fd = sys_open("/dev/null", O_RDWR, 0);
    if (fd < 0)
        sys_exit(1);
    for (int i = 0; i < 3; i++)
        if (sys_dup2(fd, i) < 0)
            sys_exit(1);
    if (fd > 2)
        sys_close(fd);
    char *argv[] = {path, NULL};
    char *envp[] = {os_root_env, os_release_env, NULL};
    int ret = sys_execve(path, argv, envp);
    wb_printf("[SERVICE] could not start %s (%d)\n", path, ret);
    sys_exit(1);
}

static int stopped_marker(void)
{
    int fd = sys_open("/run/serviced/stopped", O_RDONLY, 0);
    if (fd < 0)
        return 0;
    sys_close(fd);
    return 1;
}

void service_runner(UNUSED void *arg)
{
    char path[80];
    sprintf(path, "%s/bin/serviced", sizeof(path), boot_user_root());
    int fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) {
        wb_printf("[SERVICE] no manager in selected user version\n");
        sys_exit(0);
    }
    sys_close(fd);

    for (unsigned attempt = 0; attempt < 5; attempt++) {
        int child = kernel_thread_default("serviced", service_child, NULL);
        if (child <= 0)
            sys_exit(1);
        (void)sys_waitpid(child, NULL);

        /* The manager and its children use the manager PID as their group.
         * Never start a replacement while an old service can still run. */
        (void)sys_kill(-child, SIGTERM);
        (void)sys_sleep_ms(1000);
        for (unsigned i = 0; i < 50; i++) {
            if (sys_kill(-child, SIGKILL) < 0)
                break;
            (void)sys_sleep_ms(100);
        }
        if (sys_kill(-child, SIGKILL) == 0) {
            wb_printf("[SERVICE] old process group still alive; restart stopped\n");
            sys_exit(1);
        }
        if (stopped_marker())
            sys_exit(0);
        wb_printf("[SERVICE] manager exited; restart attempt %u\n", attempt + 1);
        (void)sys_sleep_ms((1U << attempt) * 1000U);
    }
    wb_printf("[SERVICE] restart limit reached\n");
    sys_exit(1);
}
