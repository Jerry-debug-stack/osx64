#include "task.h"
#include "view/view.h"
#include "fs/fs.h"
#include "fs/pty.h"
#include "const.h"
#include "machine/keyboard.h"
#include "mm/mm.h"
#include "machine/uart.h"
#include "user_boot.h"
#include "lib/timer.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "lib/wait_queue.h"
#include "console/display.h"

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


#include "console/keymap.h"

static void sh_runner(void *arg);
static wait_queue_t display_wq;
static bool display_event;

void display_notify(void)
{
    spin_lock(&display_wq.lock);
    display_event = true;
    spin_unlock(&display_wq.lock);
    wake_up_all(&display_wq);
}

/* Wait for input/output or the serial/fallback deadline.  The cursor blink
 * still runs from this loop; no delayed timer can target a stale TTY. */
static void display_wait(void)
{
    uint64_t deadline = hpet_time_ns() +
                        (uart_rx_irq_enabled() ? 20000000ULL : 1000000ULL);
    for (;;) {
        spin_lock(&display_wq.lock);
        if (display_event) {
            display_event = false;
            spin_unlock(&display_wq.lock);
            return;
        }
        if (hpet_time_ns() >= deadline) {
            spin_unlock(&display_wq.lock);
            return;
        }
        (void)wait_on_timeout_locked(&display_wq, deadline, false);
    }
}

void display_server(UNUSED void *arg)
{
    init_wait_queue(&display_wq);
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
        panic("display input buffers unavailable");
    }
    (void)uart_start_rx_irq(display_notify);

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
                uint8_t key = code & 0xff;
                uint16_t mod = code & 0xff00;

                /* Alt+F1..F8 is a local terminal switch, never input. */
                if ((mod & MOD_ALT) && key >= KEY_F1 && key <= KEY_F8) {
                    int new_tty = key - KEY_F1;
                    if (new_tty >= 0 && new_tty < MAX_TTYS &&
                        master_fds[new_tty] >= 0 &&
                        new_tty != __atomic_load_n(&current_tty,
                                                   __ATOMIC_ACQUIRE))
                        screen_switch(new_tty);
                    continue;
                }

                char seq[8];
                size_t seq_len = keymap_encode(code, seq, sizeof(seq));
                if (!seq_len)
                    continue;
                if (j + (int)seq_len > KEYBOARD_BUFFER_SIZE - 1)
                    break;
                memcpy(io_buf + j, seq, seq_len);
                j += (int)seq_len;
            }
            if (j > 0) {
                int active_tty = __atomic_load_n(&current_tty, __ATOMIC_ACQUIRE);
                kernel_write(master_fds[active_tty], io_buf, j);
            }
        }

        // COM1 has its own line discipline and shell on PTY 8.
        if (master_fds[SERIAL_PTY_INDEX] >= 0) {
            bool serial_overrun = false;
            size_t serial_len = uart_read(io_buf, KEYBOARD_BUFFER_SIZE - 1,
                                          &serial_overrun);
            if (serial_overrun) {
                /* A partial command must never be run after losing bytes. */
                kernel_write(master_fds[SERIAL_PTY_INDEX], "\003", 1);
                klogf(KLOG_WARN, "uart", "input overrun; command discarded");
                static const char warning[] =
                    "\n[ UART ] input overrun; command discarded\n";
                uart_write(warning, sizeof(warning) - 1);
            } else if (serial_len > 0)
                kernel_write(master_fds[SERIAL_PTY_INDEX], io_buf, serial_len);
        }

        // 图形终端只写帧缓冲，串口终端只写 COM1。
        for (int i = 0; i < LOCAL_PTY_COUNT; i++) {
            if (master_fds[i] < 0) continue;

            int out_len = kernel_read(master_fds[i], io_buf, KEYBOARD_BUFFER_SIZE - 1);

            if (out_len > 0){
                if (i == SERIAL_PTY_INDEX) {
                    uart_write_raw(io_buf, out_len);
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
        /* Blink from the display loop, not from a queued timer: a TTY
         * switch can never deliver a late cursor update to the new screen. */
        screen_cursor_tick();
        display_wait();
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
    const char *root = boot_user_root();
    char path[64];
    char os_root_env[64];
    char os_release_env[40];
    char *envp[] = {os_root_env, os_release_env, NULL};
    sprintf(path, "%s/bin/osh", sizeof(path), root);
    char *argv[] = {path, NULL};
    sprintf(os_root_env, "OS_ROOT=%s", sizeof(os_root_env), root);
    sprintf(os_release_env, "OS_RELEASE=%s", sizeof(os_release_env),
            boot_user_release());
    int ret = sys_execve(path, argv, envp);
    wb_printf("sys_execve %s failed: %d\n", path, ret);
    // Let sh_runner reap this child and retry after a transient load failure.
    sys_exit(ret);
}
