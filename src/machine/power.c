#include "const.h"
#include "lib/io.h"
#include "uconst.h"
#include "machine/acpi.h"
#include "view/view.h"

int sys_sync(void);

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
        wb_printf("[ POWER ] syncing before power-off\n");
        if (sys_sync() < 0)
            return OS_ERR_IO;
        wb_printf("[ POWER ] sync complete\n");
        return acpi_shutdown();
    }
    else if (cmd == REBOOT_CMD_RESTART){
        if (sys_sync() < 0)
            return OS_ERR_IO;
        system_reboot();
    }
    else if (cmd == REBOOT_CMD_FORCE_RESTART){
        /* Explicit recovery path when a device cannot complete sync. */
        system_reboot();
    }
    else if (cmd == REBOOT_CMD_FORCE_POWER_OFF){
        return acpi_shutdown();
    }
    return OS_ERR_INVALID;
}
