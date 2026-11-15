#include "const.h"
#include "lib/io.h"
#include "uconst.h"

int sys_sync(void);

_Noreturn void acpi_shutdown()
{
    asm volatile("cli");
    
    io_outword(0xb004, 0x2000);
    io_outword(0x604, 0x2000);
    io_outword(0x4004, 0x3400);
    while (1)
        asm volatile("hlt");
}

_Noreturn void system_reboot()
{
    asm volatile("cli");
    char status;
    do {
        status = io_inbyte(0x64);
        if (!(status & 0x02))
            break;
    } while (1);
    io_outbyte(0x64, 0xFE);
    while (1)
        asm volatile("hlt");
}

int sys_reboot(int cmd)
{
    if (cmd == REBOOT_CMD_POWER_OFF){
        if (sys_sync() < 0)
            return -1;
        acpi_shutdown();
    }
    else if (cmd == REBOOT_CMD_RESTART){
        if (sys_sync() < 0)
            return -1;
        system_reboot();
    }
    else if (cmd == REBOOT_CMD_FORCE_RESTART){
        /* Explicit recovery path when a device cannot complete sync. */
        system_reboot();
    }
    else if (cmd == REBOOT_CMD_FORCE_POWER_OFF){
        acpi_shutdown();
    }
    return -1;
}
