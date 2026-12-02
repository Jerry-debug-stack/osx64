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
global _start
extern main
extern exit
extern environ
extern __libc_init_array
extern __libc_fini_array
extern __os_locale_init
extern _init:weak
extern _fini:weak

section .text
bits 64
_start:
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
    mov r14, rax                    ; preserve argc across init
    call __os_locale_init
    lea rax, [rel _init]
    test rax, rax
    jz .no_init
    call rax
.no_init:
    and rsp, -16
    call __libc_init_array
    mov rdi, r14                    ; argc
    mov rsi, r12                    ; argv
    mov rdx, r13                    ; envp
    call main
    mov r14d, eax                   ; preserve exit status across fini
    call __libc_fini_array
    lea rax, [rel _fini]
    test rax, rax
    jz .no_fini
    call rax
.no_fini:
    mov edi, r14d
    call exit
    ud2
