; newlib startup for osx64.
;
; The kernel enters a user image with:
;   rdi = argv (argv[0] is the executable name)
;   rsi = envp
;   rsp = argument-page top (argc must be counted from argv)
;
; newlib's libc is static and single-threaded here.  We only need to
; publish environ, pass argc/argv/envp to main, and call exit().
global _user_start
extern main
extern exit
extern environ

section .text
bits 64
_user_start:
    and rsp, -16
    mov r12, rdi                    ; argv
    mov r13, rsi                    ; envp

    lea rax, [rel environ]
    mov [rax], r13

    xor eax, eax
.count_args:
    cmp qword [r12 + rax * 8], 0
    je .call_main
    inc eax
    jmp .count_args

.call_main:
    mov rdi, rax                    ; argc
    mov rsi, r12                    ; argv
    mov rdx, r13                    ; envp
    call main
    mov edi, eax
    call exit
    ud2
