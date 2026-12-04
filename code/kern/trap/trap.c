#include <assert.h>
#include <clock.h>
#include <console.h>
#include <defs.h>
#include <kdebug.h>
#include <memlayout.h>
#include <mmu.h>
#include <riscv.h>
#include <sbi.h>
#include <stdio.h>
#include <trap.h>
#include <proc.h>
#include <syscall.h>
#include <sched.h>
#include <sync.h>
#include <vmm.h>
#include <error.h>

#define TICK_NUM 100

static void print_ticks() {
    cprintf("%d ticks\n", TICK_NUM);
#ifdef DEBUG_GRADE
    cprintf("End of Test.\n");
    panic("EOT: kernel seems ok.");
#endif
}

/* idt_init - initialize IDT to each of the entry points in kern/trap/vectors.S
 */
void idt_init(void) {

    extern void __alltraps(void);
    /* Set sup0 scratch register to 0, indicating to exception vector
       that we are presently executing in the kernel */
    write_csr(sscratch, 0);
    /* Set the exception vector address */
    write_csr(stvec, &__alltraps);
    /* Allow kernel to access user memory */
    set_csr(sstatus, SSTATUS_SUM);
}

/* trap_in_kernel - test if trap happened in kernel */
bool trap_in_kernel(struct trapframe *tf) {
    return (tf->status & SSTATUS_SPP) != 0;
}

void print_trapframe(struct trapframe *tf) {
    cprintf("trapframe at %p\n", tf);
    cprintf("  ra       0x%016lx\n", tf->gpr.ra);
    cprintf("  sp       0x%016lx\n", tf->gpr.sp);
    cprintf("  a0       0x%016lx\n", tf->gpr.a0);
    cprintf("  status   0x%016lx\n", tf->status);
    cprintf("  epc      0x%016lx\n", tf->epc);
    cprintf("  tval     0x%016lx\n", tf->tval);
    cprintf("  cause    0x%016lx\n", tf->cause);
}

void print_regs(struct pushregs *gpr) {
    cprintf("  zero     0x%08x\n", gpr->zero);
    cprintf("  ra       0x%08x\n", gpr->ra);
    cprintf("  sp       0x%08x\n", gpr->sp);
    cprintf("  gp       0x%08x\n", gpr->gp);
    cprintf("  tp       0x%08x\n", gpr->tp);
    cprintf("  t0       0x%08x\n", gpr->t0);
    cprintf("  t1       0x%08x\n", gpr->t1);
    cprintf("  t2       0x%08x\n", gpr->t2);
    cprintf("  s0       0x%08x\n", gpr->s0);
    cprintf("  s1       0x%08x\n", gpr->s1);
    cprintf("  a0       0x%08x\n", gpr->a0);
    cprintf("  a1       0x%08x\n", gpr->a1);
    cprintf("  a2       0x%08x\n", gpr->a2);
    cprintf("  a3       0x%08x\n", gpr->a3);
    cprintf("  a4       0x%08x\n", gpr->a4);
    cprintf("  a5       0x%08x\n", gpr->a5);
    cprintf("  a6       0x%08x\n", gpr->a6);
    cprintf("  a7       0x%08x\n", gpr->a7);
    cprintf("  s2       0x%08x\n", gpr->s2);
    cprintf("  s3       0x%08x\n", gpr->s3);
    cprintf("  s4       0x%08x\n", gpr->s4);
    cprintf("  s5       0x%08x\n", gpr->s5);
    cprintf("  s6       0x%08x\n", gpr->s6);
    cprintf("  s7       0x%08x\n", gpr->s7);
    cprintf("  s8       0x%08x\n", gpr->s8);
    cprintf("  s9       0x%08x\n", gpr->s9);
    cprintf("  s10      0x%08x\n", gpr->s10);
    cprintf("  s11      0x%08x\n", gpr->s11);
    cprintf("  t3       0x%08x\n", gpr->t3);
    cprintf("  t4       0x%08x\n", gpr->t4);
    cprintf("  t5       0x%08x\n", gpr->t5);
    cprintf("  t6       0x%08x\n", gpr->t6);
}

static size_t instruction_length(uintptr_t epc) {
    uint16_t insn = *(volatile uint16_t *)epc;
    return (insn & 0x3) == 0x3 ? 4 : 2;
}

void interrupt_handler(struct trapframe *tf) {
    int code = (int)((uintptr_t)tf->cause & 0xFF);

    switch (code) {
    case IRQ_S_TIMER:
        clock_set_next_event();
        ticks++;
        if (ticks % TICK_NUM == 0) {
            print_ticks();
        }
        // lab5: 时间片轮转。idleproc 每次 tick 唤醒去找 RUNNABLE 进程；
        // 用户进程递减时间片，耗尽才设置 need_resched 触发抢占。这样死循环
        // 进程（如 spin 的 child）最终会被切走，而短暂的 syscall（如 cprintf
        // 的逐字符 putc）不会在输出中途被打断，避免交叉。
        if (current != NULL) {
            if (current->pid == 0) {
                current->need_resched = 1;
            } else {
                current->time_slice--;
                if (current->time_slice <= 0) {
                    current->time_slice = MAX_TIME_SLICE;
                    current->need_resched = 1;
                }
            }
        }
        break;
    case IRQ_S_SOFT:
        cprintf("Supervisor software interrupt\n");
        break;
    case IRQ_S_EXT:
        cprintf("Supervisor external interrupt\n");
        break;
    default:
        cprintf("Unknown interrupt: cause %d\n", code);
        print_trapframe(tf);
        break;
    }
}

// lab5 function1 2413238: 处理用户态 ecall，调 syscall()；其余用户态异常 → do_exit
void exception_handler(struct trapframe *tf) {
    switch ((int)tf->cause) {
    case CAUSE_USER_ECALL:
    case CAUSE_SUPERVISOR_ECALL:
        tf->epc += 4;
        syscall();
        break;
    default:
        if (trap_in_kernel(tf)) {
            // 内核态异常：kernel panic（真 bug）
            print_trapframe(tf);
            panic("trap in kernel!!");
        }
        // 用户态异常：终止进程
        print_trapframe(tf);
        cprintf("user trap: cause=%ld tval=%lx\n", tf->cause, tf->tval);
        if (current != NULL) {
            current->flags |= PF_EXITING;
        }
        break;
    }
}


static inline void trap_dispatch(struct trapframe *tf) {
    if ((intptr_t)tf->cause < 0) {
        interrupt_handler(tf);
    } else {
        exception_handler(tf);
    }
}

/* *
 * trap - handles or dispatches an exception/interrupt. if and when trap() returns,
 * the code in kern/trap/trapentry.S restores the old CPU state saved in the
 * trapframe and then uses the iret instruction to return from the exception.
 * */
void trap(struct trapframe *tf) {
    // current == NULL 时说明还没有进程（启动早期），直接分发
    if (current == NULL) {
        trap_dispatch(tf);
    } else {
        struct trapframe *otf = current->tf;
        current->tf = tf;

        bool in_kernel = trap_in_kernel(tf);

        trap_dispatch(tf);

        current->tf = otf;
        // trap 来自用户态时才检查进程状态：
        // 内核态 trap 不应该触发进程退出或调度
        if (!in_kernel) {
            if (current->flags & PF_EXITING) {
                do_exit(-E_KILLED);
            }
            if (current->need_resched) {
                schedule();
            }
        }
    }
}
