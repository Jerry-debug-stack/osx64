global _user_start
extern uenv_init
extern main
extern exit

section .text
_user_start:
    and rsp, -16
    push r12
    sub rsp, 8
    mov r12, rdi
    mov rdi, rsi
    call uenv_init
    mov rdi, r12
    call main
    mov edi, eax
    call exit
    ud2
