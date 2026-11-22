global time
global open
global read
global write
global close
global lseek
global mkdir
global rmdir
global unlink
global chdir
global ftruncate
global truncate
global rename
global dup
global dup2
global getcwd
global mount
global umount
global reload_partition
global getdent
global exit
global yield
global waitpid
global waitpid_nonblock
global terminate_child
global sync
global fork
global execve
global reboot
global clock_gettime
global clock_getmonotonic
global clock_settime
global getrandom
global pipe
global fstat
global uuid_config
global usb_scan
global usb_unplug
global tty_getattr
global tty_setattr
global tty_getsize
global pty_getindex
global net_ping
global udp_open
global udp_open_ex
global udp_sendto
global udp_path_mtu
global udp_recvfrom
global net_get_info
global net_set_config
global net_probe_address
global sleep_ms
global tcp_connect
global tcp_send
global tcp_recv
global tcp_close
global tcp_set_failure_timeout
global tcp_get_status
global tcp_shutdown_write
global tcp_set_nodelay
global tcp_send_urgent
global tcp_listen
global tcp_accept
global net_get_error
global signal
global kill
global getpid
global getppid
global getpgrp
global setpgid
global tcgetpgrp
global tcsetpgrp

section .text
    bits 64
    signal:
        lea rdx,[rel .signal_trampoline]
        mov eax,61
        int 0x80
        ret
    .signal_trampoline:
        mov eax,63
        int 0x80
        ud2

    kill:
        mov eax,62
        int 0x80
        ret

    getpid:
        mov eax,64
        int 0x80
        ret

    getppid:
        mov eax,73
        int 0x80
        ret

    getpgrp:
        mov eax,65
        int 0x80
        ret

    setpgid:
        mov eax,66
        int 0x80
        ret

    tcgetpgrp:
        mov eax,67
        int 0x80
        ret

    tcsetpgrp:
        mov eax,68
        int 0x80
        ret

    time:
        mov rax,0
        int 0x80
        ret

    open:
        mov rax,1
        int 0x80
        ret

    read:
        mov rax,2
        int 0x80
        ret

    write:
        mov rax,3
        int 0x80
        ret

    close:
        mov rax,4
        int 0x80
        ret

    lseek:
        mov rax,5
        int 0x80
        ret

    mkdir:
        mov rax,6
        int 0x80
        ret

    rmdir:
        mov rax,7
        int 0x80
        ret

    unlink:
        mov rax,8
        int 0x80
        ret

    chdir:
        mov rax,9
        int 0x80
        ret

    ftruncate:
        mov rax,10
        int 0x80
        ret

    truncate:
        mov rax,11
        int 0x80
        ret

    rename:
        mov rax,12
        int 0x80
        ret

    dup:
        mov rax,13
        int 0x80
        ret

    dup2:
        mov rax,14
        int 0x80
        ret

    getcwd:
        mov rax,15
        int 0x80
        ret

    mount:
        mov rax,16
        int 0x80
        ret

    umount:
        mov rax,17
        int 0x80
        ret

    reload_partition:
        mov rax,18
        int 0x80
        ret

    getdent:
        mov rax,19
        int 0x80
        ret

    exit:
        mov rax,20
        int 0x80
        ret
    
    yield:
        mov rax,21
        int 0x80
        ret
    
    waitpid:
        mov rax,22
        int 0x80
        ret

    waitpid_nonblock:
        mov rax,49
        int 0x80
        ret

    terminate_child:
        mov rax,50
        int 0x80
        ret

    tcp_listen:
        mov rax,51
        int 0x80
        ret

    tcp_accept:
        mov rax,52
        int 0x80
        ret

    sync:
        mov rax,23
        int 0x80
        ret
    
    fork:
        mov rax,24
        int 0x80
        ret
    
    execve:
        mov rax,36
        int 0x80
        ret

    reboot:
        mov rax,26
        int 0x80
        ret

    clock_gettime:
        mov rax,27
        int 0x80
        ret

    clock_getmonotonic:
        mov rax,69
        int 0x80
        ret

    clock_settime:
        mov rax,70
        int 0x80
        ret

    getrandom:
        mov rax,71
        int 0x80
        ret
    
    pipe:
        mov rax,28
        int 0x80
        ret
    
    fstat:
        mov rax,29
        int 0x80
        ret

    uuid_config:
        mov rax,30
        int 0x80
        ret

    usb_scan:
        mov rax,31
        int 0x80
        ret

    usb_unplug:
        mov rax,32
        int 0x80
        ret

    tty_getattr:
        mov rax,33
        int 0x80
        ret

    tty_setattr:
        mov rax,34
        int 0x80
        ret

    tty_getsize:
        mov rax,35
        int 0x80
        ret

    pty_getindex:
        mov rax,72
        int 0x80
        ret

    net_ping:
        mov rax,37
        int 0x80
        ret

    udp_open:
        mov rax,38
        int 0x80
        ret

    udp_open_ex:
        mov rax,59
        int 0x80
        ret

    udp_sendto:
        mov rax,39
        int 0x80
        ret

    udp_path_mtu:
        mov rax,60
        int 0x80
        ret

    udp_recvfrom:
        mov rax,40
        int 0x80
        ret

    net_get_info:
        mov rax,41
        int 0x80
        ret

    net_set_config:
        mov rax,42
        int 0x80
        ret

    net_probe_address:
        mov rax,43
        int 0x80
        ret

    sleep_ms:
        mov rax,44
        int 0x80
        ret

    tcp_connect:
        mov rax,45
        int 0x80
        ret

    tcp_send:
        mov rax,46
        int 0x80
        ret

    tcp_recv:
        mov rax,47
        int 0x80
        ret

    tcp_close:
        mov rax,48
        int 0x80
        ret

    net_get_error:
        mov rax,53
        int 0x80
        ret

    tcp_set_failure_timeout:
        mov rax,54
        int 0x80
        ret

    tcp_get_status:
        mov rax,55
        int 0x80
        ret

    tcp_shutdown_write:
        mov rax,56
        int 0x80
        ret

    tcp_set_nodelay:
        mov rax,57
        int 0x80
        ret

    tcp_send_urgent:
        mov rax,58
        int 0x80
        ret
