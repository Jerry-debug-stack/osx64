global _user_start
extern posix_env_init
extern main
extern _exit

section .text
bits 64
_user_start:
    and rsp, -16
    push r12
    sub rsp, 8
    mov r12, rdi
    mov rdi, rsi
    call posix_env_init
    xor edi, edi
.count_args:
    cmp qword [r12 + rdi * 8], 0
    je .call_main
    inc edi
    jmp .count_args
.call_main:
    mov rsi, r12
    call main
    mov edi, eax
    call _exit
    ud2
