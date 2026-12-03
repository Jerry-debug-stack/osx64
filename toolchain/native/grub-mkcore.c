#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>

#define GRUB "/opt/osx64-grub/2.16/bin/grub-mkimage"
#define MODS "/opt/osx64-grub/2.16/i386-pc"
#define CFG "/tmp/osx64-grub-load.cfg"

int main(int argc, char **argv)
{
    if (argc < 2 || !argv[1][0]) {
        write(2, "usage: mkcore BOOT_UUID [OUTPUT]\n", 34);
        return 2;
    }
    const char *out = argc > 2 ? argv[2] : "core.img";
    char cfg[512];
    int n = snprintf(cfg, sizeof cfg,
                     "search --fs-uuid --set=root %s\n"
                     "set prefix=($root)/grub\n"
                     "normal\n",
                     argv[1]);
    if (n <= 0 || (size_t)n >= sizeof cfg)
        return 1;
    int fd = open(CFG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return 1;
    if (write(fd, cfg, (size_t)n) != n) {
        close(fd);
        return 1;
    }
    close(fd);

    const char *args[] = {GRUB,         "-O",         "i386-pc", "-d",
                          MODS,         "-p",         "/grub",   "-c",
                          CFG,          "-o",         out,       "biosdisk",
                          "part_msdos", "ext2",       "search",  "search_fs_uuid",
                          "normal",     "configfile", "test",    "multiboot",
                          "all_video",  NULL};
    pid_t pid = fork();
    if (pid < 0)
        return 1;
    if (pid == 0) {
        execv(GRUB, (char *const *)args);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0)
        return 1;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return 1;
    write(1, "CORE_OUT=", 9);
    write(1, out, strlen(out));
    write(1, "\n", 1);
    return 0;
}
