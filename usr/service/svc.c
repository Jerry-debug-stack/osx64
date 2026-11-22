#include "service.h"
#include "uprintf.h"
#include "ustring.h"

static int command_valid(const char *verb, const char *arg)
{
    if (!strcmp(verb, "list")) return !arg || !*arg;
    if (!strcmp(verb, "reload") || !strcmp(verb, "shutdown"))
        return !arg || !*arg;
    if (!strcmp(verb, "status")) return !arg || !*arg || svc_id_valid(arg);
    if (!strcmp(verb, "start") || !strcmp(verb, "stop") ||
        !strcmp(verb, "restart")) return arg && svc_id_valid(arg);
    if (!strcmp(verb, "enable") || !strcmp(verb, "disable"))
        return arg && strncmp(arg, "user:", 5) == 0 && svc_id_valid(arg);
    return 0;
}

int main(char *argv[])
{
    const char *verb = argv && argv[0] ? argv[0] : "";
    const char *arg = argv && argv[1] ? argv[1] : "";
    if ((argv && argv[1] && argv[2]) || !command_valid(verb, arg)) {
        printf("usage: svc list|status [ID]|start|stop|restart ID|reload|enable|disable user:ID|shutdown\n");
        return 2;
    }
    char reply[8193];
    if (!strcmp(verb, "list")) {
        char cursor[24] = "";
        for (;;) {
            int result = svc_request("list", cursor, reply, sizeof(reply));
            if (result) {
                printf("svc: %s", result < 0 ? "manager is not running\n" : reply);
                return 1;
            }
            char *newline = strchr(reply, '\n');
            if (!newline) return 1;
            *newline++ = 0;
            printf("%s", newline);
            if (!strcmp(reply, "END")) return 0;
            if (strncmp(reply, "NEXT=", 5)) return 1;
            if (!u_copy_string(cursor, sizeof(cursor), reply + 5)) return 1;
        }
    }
    int result = svc_request(verb, arg, reply, sizeof(reply));
    if (result < 0) printf("svc: manager is not running\n");
    else printf(result ? "svc: %s" : "%s", reply);
    return result ? 1 : 0;
}
