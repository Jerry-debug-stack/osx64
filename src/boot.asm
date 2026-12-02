FLAGS    equ  0x7 ; Multiboot标志字段
MAGIC    equ  0x1BADB002        ; Multiboot魔数
CHECKSUM equ -(MAGIC + FLAGS)   ; 校验和

PAGE_ITEM_SMALL equ PAGE_PRESENT|PAGE_WRITABLE|PAGE_WRITE_THROUGH|PAGE_LEVEL_CACHE_ENABLE;
PAGE_ITEM       equ PAGE_ITEM_SMALL|PAGE_BIG_ENTRY

%include "pm.inc"
%include "abi.inc"

global _start
global ptable4:data
global load_protect
global Debug,Nmi,Int3,Overflow,Bounds,UndefinedOpcode,DevNotAvailable,DoubleFault,CoprocessorSegmentOverRun
global DoubleFault,CoprocessorSegmentOverRun,InvalidTSS,SegmentNotPresent,GeneralProtection,PageFault,x87FPUError
global AlignmentCheck,MachineCheck,SIMDException,VirtualizationException,StackSegmentFault,Divide_Error
global intr0,intr1,intr2,intr3,intr4,intr5,intr6,intr7,intr8,intr9,intr10,intr11,intr12,intr13,intr14,intr15,intr16,intr17,intr18,intr19,intr20,intr21,intr22,intr23
global msi_intr_stubs:data
global intr_resched,intr_apic_spurious
global syscall_enter
global task_switch_unlock,task_switch_double_unlock,asm_task_start,asm_task_start_go_out,asm_execv_out,asm_fork_child_back

extern cstart,exception_handler
extern intr_handler
extern ap_ready_num
extern ap_boot_stack_tops
extern ap_start
extern task_ready
extern syscall_table
extern fork_enter
extern task_switch_complete_exit
extern task_check_termination
extern signal_dispatch_on_return
extern syscall_account_enter
extern syscall_account_exit
extern sys_signal_return
extern irq_exit_resched
extern apic_resched_ipi

section .multiboot
    align 4
    dd MAGIC
    dd FLAGS
    dd CHECKSUM
    header_addr: dd 0
    load_addr: dd 0
    load_end_addr: dd 0
    bss_end_addr: dd 0
    entry_addr:dd 0
    mode_type:dd 0
    ;width:dd 1280
    ;height: dd 720
    width:dd 800
    height:dd 600
    depth:dd 32
    align 8
mb2_header:
    dd 0xe85250d6             ; Multiboot2 header magic
    dd 0                      ; i386 protected-mode entry
    dd mb2_header_end - mb2_header
    dd -(0xe85250d6 + (mb2_header_end - mb2_header))
    dw 5, 0                   ; request an 800x600x32 framebuffer
    dd 20
    dd 800, 600, 32
    dd 0                      ; tag padding to 8 bytes
    dw 0, 0                   ; end tag
    dd 8
mb2_header_end:
section .text32
    bits 32
    _start:
        cmp eax,0x2badb002
        je .magic_ok
        cmp eax,0x36d76289
        jne .error
    .magic_ok:
        mov esp,stack_top
        mov dword[multiboot_magic],eax
        mov dword[multiboot_info],ebx
        call test_long_mode
        test eax,eax
        jz .error
    .set_page_table:
        mov ecx,PAGE_ITEM_SMALL
        mov eax,ecx
        or eax,ptable3_0
        mov dword[ptable4],eax
        mov eax,ecx
        or eax,ptable3_1
        mov dword[ptable4 + 2048],eax
        mov eax,ecx
        or eax,ptable2_0
        mov dword[ptable3_0],eax
        mov eax,ecx
        or eax,ptable2_1
        mov dword[ptable3_1],eax
    .enter64bit:
        db 0x66
        lgdt[GDTR64]
        mov eax,cr4
        bts eax,5
        mov cr4,eax
        mov eax,ptable4
        mov cr3,eax
        mov ecx,0xc0000080
        rdmsr
        bts eax,8
        wrmsr
        mov eax,cr0
        bts eax,0
        bts eax,31
        mov cr0,eax
        jmp SELECTOR_KERNEL_CS:long_mode_low
    .error:
        jmp $
    ap_32:
        mov eax,2<<3
        mov ds,eax
        mov es,eax
        jmp _start.enter64bit
    test_long_mode:
        mov eax,0x80000000
        cpuid
        cmp eax,0x80000001
        setnb al
        jb .1
        mov eax,0x80000001
        cpuid
        bt edx,29
        setc al
    .1:
        movzx eax,al
        ret
section .text64low
    bits 64
    long_mode_low:
        mov rax,SELECTOR_KERNEL_DS
        mov ds,rax
        mov es,rax
        mov ss,rax
        mov fs,rax
        mov gs,rax
        mov rax,long_mode_high
        jmp rax

section .data
    align 4096
    ptable4: times 1024 dd 0
    align 4096
    ptable3_0:times 1024 dd 0
    align 4096
    ptable3_1:times 1024 dd 0
    align 4096
    ptable2_0:        
        dd 0x0|PAGE_ITEM
        times 1023 dd 0
    align 4096
    ptable2_1:
        %assign addr 0x0
        %rep 256
            dd addr|PAGE_ITEM, 0
            %assign addr addr + 0x200000
        %endrep
        times 512 dd 0
    multiboot_info: dd 0,0
    multiboot_magic: dd 0
    align 32
    ;64bitGDT等
    GDT64_0:dq 0
    GDT64_KERNEL_CS:dd 0,ACCESS_ACCESSED|ACCESS_CODE_DATA|ACCESS_CODE|ACCESS_CODE_READABLE|ACCESS_PRESENT|FLAGS_LOOG
    GDT64_KERNEL_DS:dd 0,ACCESS_ACCESSED|ACCESS_CODE_DATA|ACCESS_DATA|ACCESS_DATA_WRITABLE|ACCESS_PRESENT|ACCESS_DIRECTION_UP|FLAGS_LOOG
    GDTR64: dw 23
            dq GDT64_0
section .bss
    align 16
    stack_bottom:
        resb 4096 ;栈空间
    stack_top:

section .text64high
    bits 64
    long_mode_high:
        mov rcx,0x1b
        rdmsr
        and rax,0x1<<8
        cmp rax,0
        jz .ap
        mov rsp,kernel_stack_top
        mov rdi,qword[abs multiboot_info]
        mov esi,dword[abs multiboot_magic]
        call cstart
        jmp $
    .ap:
        ; Pick this AP's private bootstrap stack before any C code runs.
        mov eax,1
        cpuid
        shr ebx,24
        and ebx,0xff
        lea rax,[rel ap_boot_stack_tops]
        mov rsp,[rax+rbx*8]
        test rsp,rsp
        jz .ap_halt
        call ap_start
        jmp $
    .ap_halt:
        hlt
        jmp .ap_halt

    %macro irq_err_save 1
        swapgs_if_user %1
        push rax
        push rbx
        push rcx
        push rdx
        push rbp
        push rdi
        push rsi
        push r8
        push r9
        push r10
        push r11
        push r12
        push r13
        push r14
        push r15
        mov rbx,es
        push rbx
        mov rbx,ds
        push rbx
        mov rbx,0x10
        mov es,rbx
        mov ds,rbx
    %endmacro
    %macro go_out 0
        cli
        mov rdi,rsp
        call signal_dispatch_on_return
        swapgs_if_user 144
        pop rbx
        mov ds,rbx
        pop rbx
        mov es,rbx
        pop r15
        pop r14
        pop r13
        pop r12
        pop r11
        pop r10
        pop r9
        pop r8
        pop rsi
        pop rdi
        pop rbp
        pop rdx
        pop rcx
        pop rbx
        pop rax
        iretq
    %endmacro
    %macro intr 1
        irq_err_save 8
        call [rel intr_handler + (%1) * 8]
        call irq_exit_resched
        go_out
    %endmacro
    %macro save 0
        swapgs_if_user 8
        push rax
        push rbx
        push rcx
        push rdx
        push rbp
        push rdi
        push rsi
        push r8
        push r9
        push r10
        push r11
        push r12
        push r13
        push r14
        push r15
        mov rbx,es
        push rbx
        mov rbx,ds
        push rbx
        mov rbx,0x10
        mov es,rbx
        mov ds,rbx
    %endmacro

    ; Swap to the kernel GS base only when the interrupted/entered context
    ; was ring 3.  The argument is the offset of the saved CS in the frame.
    %macro swapgs_if_user 1
        test byte [rsp + %1], 3
        jz %%skip
        swapgs
    %%skip:
    %endmacro

    ; Restore only the syscall ABI inputs from the saved registers_t frame.
    ; User-visible caller-saved registers are restored by iretq from the same
    ; frame; r10/r11 are not C ABI syscall arguments here.
    %macro load_syscall_args 0
        mov rax, [rsp + 128]   ; syscall number / return value slot
        mov rdi, [rsp + 88]    ; arg1
        mov rsi, [rsp + 80]    ; arg2
        mov rdx, [rsp + 104]   ; arg3
        mov rcx, [rsp + 112]   ; arg4
        mov r8,  [rsp + 72]    ; arg5
        mov r9,  [rsp + 64]    ; arg6
    %endmacro

    align 16
    Divide_Error:
        push -1
        push 0
        irq_err_save 24
        jmp handler
    align 16
    Debug:
        push -1
        push 1
        irq_err_save 24
        jmp handler
    align 16
    Nmi:
        push -1
        push 2
        irq_err_save 24
        jmp handler
    align 16
    Int3:
        push -1
        push 3
        irq_err_save 24
        jmp handler
    align 16
    Overflow:
        push -1
        push 4
        irq_err_save 24
        jmp handler
    align 16
    Bounds:
        push -1
        push 5
        irq_err_save 24
        jmp handler
    align 16
    UndefinedOpcode:
        push -1
        push 6
        irq_err_save 24
        jmp handler
    align 16
    DevNotAvailable:
        push -1
        push 7
        irq_err_save 24
        jmp handler
    align 16
    DoubleFault:
        push -1
        push 8
        irq_err_save 24
        jmp handler
    align 16
    CoprocessorSegmentOverRun:
        push -1
        push 9
        irq_err_save 24
        jmp handler
    align 16
    InvalidTSS:
        push 10
        irq_err_save 24
        jmp handler
    align 16
    SegmentNotPresent:
        push 11
        irq_err_save 24
        jmp handler
    align 16
    StackSegmentFault:
        push 12
        irq_err_save 24
        jmp handler
    align 16
    GeneralProtection:
        push 13
        irq_err_save 24
        jmp handler
    align 16
    PageFault:
        push 14
        irq_err_save 24
        jmp handler
    align 16
    x87FPUError:
        push -1
        push 16
        irq_err_save 24
        jmp handler
    align 16
    AlignmentCheck:
        push -1
        push 17
        irq_err_save 24
        jmp handler
    align 16
    MachineCheck:
        push -1
        push 18
        irq_err_save 24
        jmp handler
    align 16
    SIMDException:
        push -1
        push 19
        irq_err_save 24
        jmp handler
    align 16
    VirtualizationException:
        push -1
        push 20
        irq_err_save 24
        jmp handler
    handler:
        mov rdi,rsp
        call exception_handler
        swapgs_if_user 160
        pop rax
        mov ds,rax
        pop rax
        mov es,rax
        pop r15
        pop r14
        pop r13
        pop r12
        pop r11
        pop r10
        pop r9
        pop r8
        pop rsi
        pop rdi
        pop rbp
        pop rdx
        pop rcx
        pop rbx
        pop rax
        add rsp,16
        iretq
    align 16
    intr0 :intr 0
    align 16
    intr1 :intr 1
    align 16
    intr2 :intr 2
    align 16
    intr3 :intr 3
    align 16
    intr4 :intr 4
    align 16
    intr5 :intr 5
    align 16
    intr6 :intr 6
    align 16
    intr7 :intr 7
    align 16
    intr8 :intr 8
    align 16
    intr9 :intr 9
    align 16
    intr10:intr 10
    align 16
    intr11:intr 11
    align 16
    intr12:intr 12
    align 16
    intr13:intr 13
    align 16
    intr14:intr 14
    align 16
    intr15:intr 15
    align 16
    intr16:intr 16
    align 16
    intr17:intr 17
    align 16
    intr18:intr 18
    align 16
    intr19:intr 19
    align 16
    intr20:intr 20
    align 16
    intr21:intr 21
    align 16
    intr22:intr 22
    align 16
    intr23:intr 23
    %assign msi_index 0
    %rep 64
        align 16
        msi_intr_%+msi_index:
            intr (32 + msi_index)
        %assign msi_index msi_index + 1
    %endrep
    align 16
    intr_resched:
        save
        call apic_resched_ipi
        call irq_exit_resched
        go_out
    align 16
    intr_apic_spurious:
        ; The local APIC does not require EOI for a spurious vector.
        iretq

section .rodata
    align 8
    msi_intr_stubs:
    %assign msi_index 0
    %rep 64
        dq msi_intr_%+msi_index
        %assign msi_index msi_index + 1
    %endrep
section .text64high

    load_protect:
        lgdt [rdi]
        lidt [rsi]
        mov ax,(5<<3)|0
        ltr ax
        ret
    
    asm_task_start:
        mov rsp, rdi
        ; Publish the AP's initialized state after leaving its boot stack.
        lock inc dword[rel ap_ready_num]
        pop rbx
        pop rbp
        pop r12
        pop r13
        pop r14
        pop r15
        ret
    
    asm_task_start_go_out:
        go_out

    task_switch_unlock:
        push r15
        push r14
        push r13
        push r12
        push rbp
        push rbx
        ;保存栈的位置
        mov [rdi],rsp
        sfence
        ;先离开旧栈，再解锁；旧任务可能立即在其他 CPU 上运行。
        mov rsp,[rsi]
        mov dword[rdx],0
        sfence
        test r8b,r8b
        jz .resume
        ;旧任务只有在离开其内核栈之后才能公布为 zombie。
        sub rsp,8
        call task_switch_complete_exit
        add rsp,8
    .resume:
        pop rbx
        pop rbp
        pop r12
        pop r13
        pop r14
        pop r15
        ret
    
    task_switch_double_unlock:
        push r15
        push r14
        push r13
        push r12
        push rbp
        push rbx
        ;保存栈的位置
        mov [rdi],rsp
        sfence
        ;等待队列解锁后旧任务可被唤醒，必须先完成切栈。
        mov rsp,[rsi]
        mov dword[rdx],0
        sfence
        mov dword[r8],0
        sfence
        pop rbx
        pop rbp
        pop r12
        pop r13
        pop r14
        pop r15
        ret

    asm_execv_out:
        mov rsp,rdi
        mov qword [rsp + 0],   ((0x04 << 3) | 0x3)       ; ds
        mov qword [rsp + 8],   ((0x04 << 3) | 0x3)       ; es
        mov qword [rsp + 88],  rcx                       ; rdi (new_argv)
        mov qword [rsp + 80],  r8                        ; rsi (new_envp)
        mov qword [rsp + 136], rdx                       ; rip
        mov qword [rsp + 144], ((0x03 << 3) | 0x3)       ; cs
        mov qword [rsp + 152], 0x202                     ; IF=1, IOPL=0
        mov qword [rsp + 160], rsi                       ; rsp
        mov qword [rsp + 168], ((0x04 << 3) | 0x3)       ; ss
        go_out

    syscall_enter:
        save
        ; C accounting may clobber all caller-saved registers.  The syscall
        ; inputs are already in the registers_t frame, so reload just those.
        call syscall_account_enter
        load_syscall_args
        cmp rax,OS_SYS_LIMIT
        jae .bad
        
        ;处理特殊
        cmp rax,OS_SYS_FORK
        je .fork
        cmp rax,OS_SYS_SIGRETURN
        je .sigreturn

        shl rax, 3
        mov rbx, syscall_table          ; 64位绝对地址加载
        mov rax, [rbx + rax]
        test rax, rax
        jz .bad
        ; The interrupt gate cleared IF. Syscalls can wait for device workers
        ; and BSP timer ticks, so run their C handlers with interrupts enabled.
        sti
        call rax
        mov r12,rax
        call task_check_termination
        mov rax,r12
    .out:
        mov [rsp + 128],rax
    .out_saved:
        call syscall_account_exit
        cli
        mov rdi,rsp
        call signal_dispatch_on_return
        swapgs_if_user 144
        pop rbx
        mov ds,rbx
        pop rbx
        mov es,rbx
        pop r15
        pop r14
        pop r13
        pop r12
        pop r11
        pop r10
        pop r9
        pop r8
        pop rsi
        pop rdi
        pop rbp
        pop rdx
        pop rcx
        pop rbx
        pop rax
        iretq
    .bad:
        mov rax,OS_ERR_UNCLASSIFIED
        jmp .out
    
    .fork:
        mov rdi,rsp
        sti
        call fork_enter
        mov r12,rax
        call task_check_termination
        mov rax,r12
        jmp .out

    .sigreturn:
        mov rdi,rsp
        sti
        call sys_signal_return
        test eax,eax
        jz .sigreturn_ok
        mov qword [rsp + 128],-1
    .sigreturn_ok:
        call task_check_termination
        jmp .out_saved

    asm_fork_child_back:
        sti
        call task_check_termination
        cli
        pop rbx
        mov ds,rbx
        pop rbx
        mov es,rbx
        pop r15
        pop r14
        pop r13
        pop r12
        pop r11
        pop r10
        pop r9
        pop r8
        pop rsi
        pop rdi
        pop rbp
        pop rdx
        pop rcx
        pop rbx
        pop rax
        swapgs
        iretq

section .kernel.bss nobits alloc
    align 16
    kernel_stack_bottom:
        resb 4096 ;栈空间
    kernel_stack_top:

;会被加载到0x10000
section .apboot16
    bits 16
    ap_enter:
        mov ax,0x0
        mov ds,ax
        mov es,ax
        mov fs,ax
        mov gs,ax
        mov ss,ax
        mov sp,0x9000
        lgdt [cs:gdtr_size - ap_enter]
        mov	eax,cr0
	    or eax,1
	    mov	cr0,eax
        jmp dword 1<<3:ap_32
section .apdata
    bits 32
    align 32
    gdt0:dd 0,0
    gdt_cs:dd 0xffff,FLAGS_32BIT|FLAGS_4KB|ACCESS_ACCESSED|ACCESS_CODE|ACCESS_CODE_DATA|ACCESS_CODE_READABLE|ACCESS_PRESENT|ACCESS_EXACT|(0xF<<16)
    gdt_ds:dd 0xffff,FLAGS_32BIT|FLAGS_4KB|ACCESS_ACCESSED|ACCESS_DATA|ACCESS_CODE_DATA|ACCESS_DATA_WRITABLE|ACCESS_DIRECTION_UP|ACCESS_PRESENT|(0XF<<16)
    gdtr_size:dw 23
    gdtr_addr:dd gdt0
