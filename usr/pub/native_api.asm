; Native userspace ABI: preserve the historical names and raw negative errors.
bits 64
section .text
global time
extern __os_sys_time
time:
    jmp __os_sys_time

global open
extern __os_sys_open
open:
    jmp __os_sys_open

global read
extern __os_sys_read
read:
    jmp __os_sys_read

global write
extern __os_sys_write
write:
    jmp __os_sys_write

global close
extern __os_sys_close
close:
    jmp __os_sys_close

global lseek
extern __os_sys_lseek
lseek:
    jmp __os_sys_lseek

global os_poll
extern __os_sys_poll
os_poll:
    jmp __os_sys_poll

global os_fcntl
extern __os_sys_fcntl
os_fcntl:
    jmp __os_sys_fcntl

global mkdir
extern __os_sys_mkdir
mkdir:
    jmp __os_sys_mkdir

global rmdir
extern __os_sys_rmdir
rmdir:
    jmp __os_sys_rmdir

global unlink
extern __os_sys_unlink
unlink:
    jmp __os_sys_unlink

global chdir
extern __os_sys_chdir
chdir:
    jmp __os_sys_chdir

global ftruncate
extern __os_sys_ftruncate
ftruncate:
    jmp __os_sys_ftruncate

global truncate
extern __os_sys_truncate
truncate:
    jmp __os_sys_truncate

global rename
extern __os_sys_rename
rename:
    jmp __os_sys_rename

global dup
extern __os_sys_dup
dup:
    jmp __os_sys_dup

global dup2
extern __os_sys_dup2
dup2:
    jmp __os_sys_dup2

global getcwd
extern __os_sys_getcwd
getcwd:
    jmp __os_sys_getcwd

global mount
extern __os_sys_mount
mount:
    jmp __os_sys_mount

global umount
extern __os_sys_umount
umount:
    jmp __os_sys_umount

global reload_partition
extern __os_sys_reload_partition
reload_partition:
    jmp __os_sys_reload_partition

global getdents
extern __os_sys_getdents
getdents:
    jmp __os_sys_getdents

global exit
extern __os_sys_exit
exit:
    jmp __os_sys_exit

global yield
extern __os_sys_yield
yield:
    jmp __os_sys_yield

global waitpid
extern __os_sys_waitpid
waitpid:
    jmp __os_sys_waitpid

global waitpid_nonblock
extern __os_sys_waitpid_nonblock
waitpid_nonblock:
    jmp __os_sys_waitpid_nonblock

global terminate_child
extern __os_sys_terminate_child
terminate_child:
    jmp __os_sys_terminate_child

global sync
extern __os_sys_sync
sync:
    jmp __os_sys_sync

global fork
extern __os_sys_fork
fork:
    jmp __os_sys_fork

global execve
extern __os_sys_execve
execve:
    jmp __os_sys_execve

global reboot
extern __os_sys_reboot
reboot:
    jmp __os_sys_reboot

global clock_gettime
extern __os_sys_clock_gettime
clock_gettime:
    jmp __os_sys_clock_gettime

global clock_getmonotonic
extern __os_sys_clock_getmonotonic
clock_getmonotonic:
    jmp __os_sys_clock_getmonotonic

global clock_settime
extern __os_sys_clock_settime
clock_settime:
    jmp __os_sys_clock_settime

global getrandom
extern __os_sys_getrandom
getrandom:
    jmp __os_sys_getrandom

global flock
extern __os_sys_flock
flock:
    jmp __os_sys_flock

global pipe
extern __os_sys_pipe
pipe:
    jmp __os_sys_pipe

global fstat
extern __os_sys_fstat
fstat:
    jmp __os_sys_fstat

global brk
extern __os_sys_brk
brk:
    jmp __os_sys_brk

global uuid_config
extern __os_sys_uuid_config
uuid_config:
    jmp __os_sys_uuid_config

global usb_scan
extern __os_sys_usb_scan
usb_scan:
    jmp __os_sys_usb_scan

global usb_unplug
extern __os_sys_usb_unplug
usb_unplug:
    jmp __os_sys_usb_unplug

global tty_getattr
extern __os_sys_tty_getattr
tty_getattr:
    jmp __os_sys_tty_getattr

global tty_setattr
extern __os_sys_tty_setattr
tty_setattr:
    jmp __os_sys_tty_setattr

global tty_getsize
extern __os_sys_tty_getsize
tty_getsize:
    jmp __os_sys_tty_getsize

global tty_setsize
extern __os_sys_tty_setsize
tty_setsize:
    jmp __os_sys_tty_setsize

global pty_getindex
extern __os_sys_pty_getindex
pty_getindex:
    jmp __os_sys_pty_getindex

global net_ping
extern __os_sys_net_ping
net_ping:
    jmp __os_sys_net_ping

global udp_open
extern __os_sys_udp_open
udp_open:
    jmp __os_sys_udp_open

global udp_open_ex
extern __os_sys_udp_open_ex
udp_open_ex:
    jmp __os_sys_udp_open_ex

global udp_sendto
extern __os_sys_udp_sendto
udp_sendto:
    jmp __os_sys_udp_sendto

global udp_path_mtu
extern __os_sys_udp_path_mtu
udp_path_mtu:
    jmp __os_sys_udp_path_mtu

global udp_recvfrom
extern __os_sys_udp_recvfrom
udp_recvfrom:
    jmp __os_sys_udp_recvfrom

global net_get_info
extern __os_sys_net_get_info
net_get_info:
    jmp __os_sys_net_get_info

global net_set_config
extern __os_sys_net_set_config
net_set_config:
    jmp __os_sys_net_set_config

global net_if_get
extern __os_sys_net_if_get
net_if_get:
    jmp __os_sys_net_if_get

global net_if_replace
extern __os_sys_net_if_replace
net_if_replace:
    jmp __os_sys_net_if_replace

global net_route_query
extern __os_sys_net_route_query
net_route_query:
    jmp __os_sys_net_route_query

global udp_open_bound
extern __os_sys_udp_open_bound
udp_open_bound:
    jmp __os_sys_udp_open_bound

global tcp_connect_bound
extern __os_sys_tcp_connect_bound
tcp_connect_bound:
    jmp __os_sys_tcp_connect_bound

global tcp_listen_bound
extern __os_sys_tcp_listen_bound
tcp_listen_bound:
    jmp __os_sys_tcp_listen_bound

global net_probe_address_if
extern __os_sys_net_probe_address_if
net_probe_address_if:
    jmp __os_sys_net_probe_address_if

global net_probe_address
extern __os_sys_net_probe_address
net_probe_address:
    jmp __os_sys_net_probe_address

global sleep_ms
extern __os_sys_sleep_ms
sleep_ms:
    jmp __os_sys_sleep_ms

global tcp_connect
extern __os_sys_tcp_connect
tcp_connect:
    jmp __os_sys_tcp_connect

global tcp_send
extern __os_sys_tcp_send
tcp_send:
    jmp __os_sys_tcp_send

global tcp_recv
extern __os_sys_tcp_recv
tcp_recv:
    jmp __os_sys_tcp_recv

global tcp_close
extern __os_sys_tcp_close
tcp_close:
    jmp __os_sys_tcp_close

global tcp_set_failure_timeout
extern __os_sys_tcp_set_failure_timeout
tcp_set_failure_timeout:
    jmp __os_sys_tcp_set_failure_timeout

global tcp_get_status
extern __os_sys_tcp_get_status
tcp_get_status:
    jmp __os_sys_tcp_get_status

global tcp_shutdown_write
extern __os_sys_tcp_shutdown_write
tcp_shutdown_write:
    jmp __os_sys_tcp_shutdown_write

global tcp_set_nodelay
extern __os_sys_tcp_set_nodelay
tcp_set_nodelay:
    jmp __os_sys_tcp_set_nodelay

global tcp_send_urgent
extern __os_sys_tcp_send_urgent
tcp_send_urgent:
    jmp __os_sys_tcp_send_urgent

global tcp_listen
extern __os_sys_tcp_listen
tcp_listen:
    jmp __os_sys_tcp_listen

global tcp_accept
extern __os_sys_tcp_accept
tcp_accept:
    jmp __os_sys_tcp_accept

global net_get_error
extern __os_sys_net_get_error
net_get_error:
    jmp __os_sys_net_get_error

global signal
extern __os_sys_signal
signal:
    jmp __os_sys_signal

global kill
extern __os_sys_kill
kill:
    jmp __os_sys_kill

global getpid
extern __os_sys_getpid
getpid:
    jmp __os_sys_getpid

global getppid
extern __os_sys_getppid
getppid:
    jmp __os_sys_getppid

global getpgrp
extern __os_sys_getpgrp
getpgrp:
    jmp __os_sys_getpgrp

global setpgid
extern __os_sys_setpgid
setpgid:
    jmp __os_sys_setpgid

global readlink
extern __os_sys_readlink
readlink:
    jmp __os_sys_readlink

global symlink
extern __os_sys_symlink
symlink:
    jmp __os_sys_symlink

global lstat
extern __os_sys_lstat
lstat:
    jmp __os_sys_lstat

global tcgetpgrp
extern __os_sys_tcgetpgrp
tcgetpgrp:
    jmp __os_sys_tcgetpgrp

global tcsetpgrp
extern __os_sys_tcsetpgrp
tcsetpgrp:
    jmp __os_sys_tcsetpgrp
