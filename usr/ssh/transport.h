#ifndef OS_SSH_TRANSPORT_H
#define OS_SSH_TRANSPORT_H

#include <stdint.h>

void ssh_transport_set(int connection_fd);
void ssh_transport_deadline(uint32_t milliseconds);
void ssh_transport_stop(void);

#endif
