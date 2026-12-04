#include <list.h>
#include <sync.h>
#include <proc.h>
#include <sched.h>
#include <assert.h>

void
wakeup_proc(struct proc_struct *proc) {
    assert(proc->state != PROC_ZOMBIE && proc->state != PROC_RUNNABLE);
    proc->state = PROC_RUNNABLE;
}

//LAB4 function3 2413238
// schedule：从就绪链表中选一个 PROC_RUNNABLE 的线程运行。
// 答辩要点：
//   1) 整个选择过程关中断，避免 current/need_resched 被时钟中断改到一半；
//   2) 从当前线程的下一个节点开始扫描，并且要绕回起点扫完一整圈；
//   3) proc_list 是带头节点的循环链表，le != &proc_list 用来跳过这个头节点；
//   4) 一个就绪线程都找不到时退回 idleproc，保证 CPU 永远有执行流；
//   5) 只有选中的不是自己才调用 proc_run，避免无意义的上下文切换。
void
schedule(void) {
    bool intr_flag;
    list_entry_t *le;
    struct proc_struct *next = NULL;

    local_intr_save(intr_flag);
    {
        current->need_resched = 0;
        list_entry_t *start = (current == idleproc) ? &proc_list : &(current->list_link);
        le = start;
        while ((le = list_next(le)) != start) {
            if (le != &proc_list) {
                struct proc_struct *proc = le2proc(le, list_link);
                if (proc->state == PROC_RUNNABLE) {
                    next = proc;
                    break;
                }
            }
        }
        if (next == NULL) {
            next = idleproc;
        }
        if (next != current) {
            proc_run(next);
        }
    }
    local_intr_restore(intr_flag);
}


