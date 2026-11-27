; syscall64.asm - x86_64 syscall/sysret 入口（Linux ABI 的第一步）

bits 64

section .bss
align 8
; 用户态现场。N1.2 起任务切换时由 task.c 保存/恢复到 TCB。
global syscall_user_rsp
syscall_user_rsp:    resq 1
global syscall_user_rip
syscall_user_rip:    resq 1
global syscall_user_rflags
syscall_user_rflags: resq 1
; 当前任务的内核栈顶。上下文切换时由 syscall64_set_kstack() 更新。
global syscall64_kstack
syscall64_kstack:      resq 1

section .text
extern syscall64_dispatch
extern task_check_signals
global syscall64_entry:function

; 进入条件：CPL=3 执行 syscall。
; CPU 已把返回 RIP 放进 rcx、RFLAGS 放进 r11，并把 CS/SS 换成内核选择子；
; 但 RSP 仍是用户栈，必须自己切到当前任务的内核栈。
syscall64_entry:
    cld
    mov [rel syscall_user_rsp], rsp
    mov [rel syscall_user_rip], rcx
    mov [rel syscall_user_rflags], r11

    mov rsp, [rel syscall64_kstack]

    ; 手工构造 iretq 帧：SS, RSP, RFLAGS, CS, RIP
    push qword 0x23                 ; 用户数据段 RPL3
    push qword [rel syscall_user_rsp]
    push qword [rel syscall_user_rflags]
    push qword 0x1B                 ; 用户代码段 RPL3
    push qword [rel syscall_user_rip]

    ; 与 interrupt.asm 的 isr_common 保持同一帧形状
    push qword 0                    ; error_code 占位
    push qword 0x80                 ; vector = 0x80
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rbx, rsp
    mov rdi, rsp
    and rsp, 0xFFFFFFFFFFFFFFF0
    call syscall64_dispatch
    mov rsp, rbx
    ; execve 会改写 syscall_user_rsp；强制把新栈顶写回 iret 帧。
    mov rax, [rel syscall_user_rsp]
    mov [rbx + 160], rax

    ; [N5.4d] syscall 返回点也要查信号：glibc 的 raise() 走 tgkill，
    ; 不在 int 0x80 / IRQ 路径上，漏了这里 handler 永远进不去。
    mov rdi, rbx
    and rsp, 0xFFFFFFFFFFFFFFF0
    call task_check_signals
    mov rsp, rbx

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    add rsp, 16                     ; 丢掉 vector + error_code
    iretq
