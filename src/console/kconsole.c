#include "task.h"
#include "view/view.h"
#include "fs/fs.h"
#include "fs/pty.h"
#include "const.h"
#include "machine/keyboard.h"
#include "mm/mm.h"
#include "machine/uart.h"
#include "user_boot.h"

extern bool tty_ready;
extern bool boot_log_copy;
extern screen_t tty_screens[MAX_TTYS];
extern int current_tty;

#define SERIAL_PTY_INDEX MAX_TTYS
#define LOCAL_PTY_COUNT (MAX_TTYS + 1)
_Static_assert(PTY_COUNT >= LOCAL_PTY_COUNT,
               "local displays and COM1 need dedicated PTYs");
_Static_assert(PTY_LOCAL_COUNT == LOCAL_PTY_COUNT,
               "dynamic PTYs must start after every local terminal");

static void sh_runner(void *arg);

void display_server(UNUSED void *arg)
{
    int master_fds[LOCAL_PTY_COUNT];
    char name[32];

    // 打开所有 pty master 设备
    for (int i = 0; i < LOCAL_PTY_COUNT; i++) {
        sprintf(name,  "/dev/pty_m%d", sizeof(name), i);
        master_fds[i] = sys_open(name, O_RDWR, 0);
        if (master_fds[i] < 0) {
            wb_printf("display_server: failed to open %s\n", name);
        }
    }

    keycode_t *kbd_buf = kmalloc(KEYBOARD_BUFFER_SIZE * sizeof(keycode_t));
    char *io_buf = kmalloc(KEYBOARD_BUFFER_SIZE);
    if (!kbd_buf || !io_buf) {
        static const char message[] = "[ PANIC ] display input buffers unavailable\n";
        uart_write(message, sizeof(message) - 1);
        halt();
    }

    screen_switch(__atomic_load_n(&current_tty, __ATOMIC_ACQUIRE));
    __atomic_store_n(&tty_ready, true, __ATOMIC_RELEASE);
    __atomic_store_n(&boot_log_copy, false, __ATOMIC_RELEASE);

    for (int i = 0; i < LOCAL_PTY_COUNT; i++)
    {
        if (master_fds[i] >= 0) {
            kernel_thread_link_init("sh_runner",sh_runner,(void*)(long)i);
        }
    }

    while (1) {
        int kbd_len = keyboard_read(kbd_buf, KEYBOARD_BUFFER_SIZE - 1);
        if (kbd_len > 0) {
            int j = 0;
            for (int i = 0; i < kbd_len; i++) {
                keycode_t code = kbd_buf[i];
                uint8_t key = code & 0xFF;
                uint16_t mod = code & 0xFF00;

                // 检测 Alt+Fn 切换终端
                if (mod & MOD_ALT) {
                    int new_tty = -1;
                    if (key >= KEY_F1 && key <= KEY_F8) {
                        new_tty = key - KEY_F1;
                    }
                    if (new_tty >= 0 && new_tty < MAX_TTYS && master_fds[new_tty] >= 0) {
                        if (new_tty != __atomic_load_n(&current_tty, __ATOMIC_ACQUIRE)) {
                            screen_switch(new_tty);  // 切换屏幕显示
                        }
                        break;
                    }
                    continue;  // 切换键不写入 pty
                }

                // 普通 ASCII 字符（无修饰标志）
                if ((mod & MOD_CTRL) && !(mod & MOD_ALT) &&
                    (key == 'c' || key == 'C' ||
                     key == 'd' || key == 'D')) {
                    io_buf[j++] = (key == 'c' || key == 'C') ? 3 : 4;
                } else if (key < 0x80 && !(code >> 8)) {
                    io_buf[j++] = (char)key;
                } else if (!(mod & (MOD_CTRL | MOD_ALT | MOD_SHIFT)) &&
                           (key == KEY_UP || key == KEY_DOWN ||
                            key == KEY_LEFT || key == KEY_RIGHT) &&
                           j + 3 < KEYBOARD_BUFFER_SIZE) {
                    io_buf[j++] = 0x1b;
                    io_buf[j++] = '[';
                    io_buf[j++] = key == KEY_UP ? 'A' :
                                  key == KEY_DOWN ? 'B' :
                                  key == KEY_RIGHT ? 'C' : 'D';
                }
                // 其他特殊键暂不处理
            }
            if (j > 0) {
                int active_tty = __atomic_load_n(&current_tty, __ATOMIC_ACQUIRE);
                kernel_write(master_fds[active_tty], io_buf, j);
            }
        }

        // COM1 has its own line discipline and shell on PTY 8.
        if (master_fds[SERIAL_PTY_INDEX] >= 0) {
            size_t serial_len = uart_read(io_buf, KEYBOARD_BUFFER_SIZE - 1);
            if (serial_len > 0)
                kernel_write(master_fds[SERIAL_PTY_INDEX], io_buf, serial_len);
        }

        // 图形终端只写帧缓冲，串口终端只写 COM1。
        for (int i = 0; i < LOCAL_PTY_COUNT; i++) {
            if (master_fds[i] < 0) continue;

            int out_len = kernel_read(master_fds[i], io_buf, KEYBOARD_BUFFER_SIZE - 1);

            if (out_len > 0){
                if (i == SERIAL_PTY_INDEX) {
                    uart_write(io_buf, out_len);
                    continue;
                }
                screen_t *scr = &tty_screens[i];
                io_buf[out_len] = '\0';
                char *last = io_buf;
                for (int j = 0; j < out_len + 1; j++)
                {
                    if (io_buf[j] == '\0'){
                        screen_print(scr,last,VIEW_COLOR_BLACK,VIEW_COLOR_WHITE);
                        last = io_buf + j + 1;
                    }
                }
            }
        }
        sys_yield();
    }
}

static void sh_start(char *std_name);

static void sh_runner(void *arg)
{
    int idx = (int)(uintptr_t)arg;
    char slave_name[32];
    sprintf(slave_name, "/dev/pty_s%d", sizeof(slave_name), idx);

    while (1) {
        int child_pid = kernel_thread_default("sh",sh_start,slave_name);
        sys_waitpid(child_pid,NULL);
    }
}

static void sh_start(char *std_name){
    int fd = sys_open(std_name, O_RDWR, 0);
    if (fd < 0) {
        // 打开失败，退出子进程
        sys_exit(1);
    }
    sys_dup2(fd, 0);
    sys_dup2(fd, 1);
    sys_dup2(fd, 2);
    if (fd > 2){
        sys_close(fd);
    }
    char *argv[] = {NULL};
    const char *root = boot_user_root();
    char path[64];
    char os_root_env[64];
    char *envp[] = {os_root_env, NULL};
    sprintf(path, "%s/bin/bash", sizeof(path), root);
    int shell_fd = sys_open(path, O_RDONLY, 0);
    if (shell_fd < 0)
        sprintf(path, "%s/bash", sizeof(path), root);
    else
        sys_close(shell_fd);
    sprintf(os_root_env, "OS_ROOT=%s", sizeof(os_root_env), root);
    int ret = sys_execve(path, argv, envp);
    wb_printf("sys_execve %s failed: %d\n", path, ret);
    // Let sh_runner reap this child and retry after a transient load failure.
    sys_exit(ret);
}
