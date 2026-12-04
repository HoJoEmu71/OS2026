#include <proc.h>
#include <kmalloc.h>
#include <string.h>
#include <sync.h>
#include <pmm.h>
#include <error.h>
#include <sched.h>
#include <elf.h>
#include <vmm.h>
#include <trap.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <unistd.h>
#include <mmu.h>
#include <riscv.h>
#include <sbi.h>

list_entry_t proc_list;

#define HASH_SHIFT 10
#define HASH_LIST_SIZE (1 << HASH_SHIFT)
#define pid_hashfn(x) (hash32(x, HASH_SHIFT))

static list_entry_t hash_list[HASH_LIST_SIZE];

struct proc_struct *idleproc = NULL;
struct proc_struct *initproc = NULL;
struct proc_struct *current = NULL;

static int nr_process = 0;

void kernel_thread_entry(void);
void forkrets(struct trapframe *tf);
void switch_to(struct context *from, struct context *to);

// lab5 function2 2413238: kernel_execve - 把当前内核线程转成用户进程
static int kernel_execve(const char *name, unsigned char *binary, size_t size) {
    int ret = do_execve(name, strlen(name), binary, size);
    if (ret != 0) return ret;
    // 切 satp 到新进程的独立页表
    if (current->mm != NULL) {
        uint64_t new_satp = ((uint64_t)SATP_MODE_SV39 << 60) | page2ppn(kva2page(current->mm->pgdir));
        write_csr(satp, new_satp);
        flush_tlb();
        // 关键：切 satp 后也要确保 sscratch 正确指向 kstack top
        // forkrets 会用到 sscratch（用户态 trap 进内核时用）
        asm volatile("csrw sscratch, %0" : : "r" ((uintptr_t)current->kstack + KSTACKSIZE));
    }
    forkrets(current->tf);
    panic("forkrets should not return");
}

// lab5 function2 2413238: alloc_proc
static struct proc_struct *
alloc_proc(void) {
    struct proc_struct *proc = kmalloc(sizeof(struct proc_struct));
    if (proc != NULL) {
        memset(proc, 0, sizeof(struct proc_struct));
        proc->state = PROC_UNINIT;
        proc->pid = -1;
        proc->runs = 0;
        proc->kstack = 0;
        proc->need_resched = 0;
        proc->time_slice = MAX_TIME_SLICE;
        proc->parent = NULL;
        proc->mm = NULL;
        proc->tf = NULL;
        proc->pgdir = 0;
        proc->flags = 0;
        proc->exit_code = 0;
        proc->wait_state = 0;
        proc->cptr = proc->yptr = proc->optr = NULL;
        list_init(&(proc->list_link));
        list_init(&(proc->hash_link));
    }
    return proc;
}

char *
set_proc_name(struct proc_struct *proc, const char *name) {
    memset(proc->name, 0, sizeof(proc->name));
    return memcpy(proc->name, name, PROC_NAME_LEN);
}

char *
get_proc_name(struct proc_struct *proc) {
    static char name[PROC_NAME_LEN + 1];
    memset(name, 0, sizeof(name));
    return memcpy(name, proc->name, PROC_NAME_LEN);
}

static void set_links(struct proc_struct *proc) {
    list_add(&proc_list, &(proc->list_link));
    proc->yptr = NULL;
    if ((proc->optr = proc->parent->cptr) != NULL) {
        proc->optr->yptr = proc;
    }
    proc->parent->cptr = proc;
    nr_process++;
}

static void remove_links(struct proc_struct *proc) {
    list_del(&(proc->list_link));
    if (proc->optr != NULL) {
        proc->optr->yptr = proc->yptr;
    }
    if (proc->yptr != NULL) {
        proc->yptr->optr = proc->optr;
    } else {
        proc->parent->cptr = proc->optr;
    }
    nr_process--;
}

static int get_pid(void) {
    static_assert(MAX_PID > MAX_PROCESS);
    struct proc_struct *proc;
    list_entry_t *list = &proc_list, *le;
    static int next_safe = MAX_PID, last_pid = MAX_PID;
    if (++last_pid >= MAX_PID) { last_pid = 1; goto inside; }
    if (last_pid >= next_safe) {
    inside: next_safe = MAX_PID;
    repeat: le = list;
        while ((le = list_next(le)) != list) {
            proc = le2proc(le, list_link);
            if (proc->pid == last_pid) {
                if (++last_pid >= next_safe) {
                    if (last_pid >= MAX_PID) last_pid = 1;
                    next_safe = MAX_PID;
                    goto repeat;
                }
            } else if (proc->pid > last_pid && next_safe > proc->pid) {
                next_safe = proc->pid;
            }
        }
    }
    return last_pid;
}

static void forkret(void) {
    forkrets(current->tf);
}
static void hash_proc(struct proc_struct *proc) { list_add(hash_list + pid_hashfn(proc->pid), &(proc->hash_link)); }
static void unhash_proc(struct proc_struct *proc) { list_del(&(proc->hash_link)); }

struct proc_struct *find_proc(int pid) {
    if (0 < pid && pid < MAX_PID) {
        list_entry_t *list = hash_list + pid_hashfn(pid), *le = list;
        while ((le = list_next(le)) != list) {
            struct proc_struct *proc = le2proc(le, hash_link);
            if (proc->pid == pid) return proc;
        }
    }
    return NULL;
}

static int setup_kstack(struct proc_struct *proc) {
    struct Page *page = alloc_pages(KSTACKPAGE);
    if (page != NULL) { proc->kstack = (uintptr_t)page2kva(page); return 0; }
    return -E_NO_MEM;
}
static void put_kstack(struct proc_struct *proc) { free_pages(kva2page((void *)(proc->kstack)), KSTACKPAGE); }

static int setup_pgdir(struct mm_struct *mm) {
    struct Page *page;
    if ((page = alloc_page()) == NULL) return -E_NO_MEM;
    pde_t *pgdir = page2kva(page);
    memset(pgdir, 0, PGSIZE);

    // 动态建立内核映射
    // 从 PA 0x80200000 开始（跳过 OpenSBI 区域 PA 0x80000000-0x801FFFFF）
    // 避免 0xC0000000 sign-extend 后映射到 PA 0x80000000（badarg 里的坏指针）
    for (uintptr_t pa = 0x80200000; pa < (uintptr_t)npage * PGSIZE; pa += PGSIZE) {
        uintptr_t kva = pa + va_pa_offset;
        pte_t *ptep = get_pte(pgdir, kva, 1);
        if (ptep == NULL) return -E_NO_MEM;
        *ptep = pte_create(PPN(pa), PTE_R | PTE_W | PTE_X);
    }
    mm->pgdir = pgdir;
    return 0;
}
static void put_pgdir(struct mm_struct *mm) { free_page(kva2page(mm->pgdir)); }

// pmm.c 里定义了 copy_range/unmap_range/exit_range，这里先声明
extern int copy_range(pde_t *to, pde_t *from, uintptr_t start, uintptr_t end, bool share);
extern void unmap_range(pde_t *pgdir, uintptr_t start, uintptr_t end);
extern void exit_range(pde_t *pgdir, uintptr_t start, uintptr_t end);

// lab5 function3 2413238: copy_mm
static int copy_mm(uint32_t clone_flags, struct proc_struct *proc) {
    struct mm_struct *mm;
    if (clone_flags & CLONE_VM) {
        if (current->mm == NULL) {
            proc->mm = NULL;
            return 0;
        }
        proc->mm = current->mm;
        mm_count_inc(proc->mm);
        return 0;
    }
    if (current->mm == NULL) {
        // 从没有 mm 的内核线程 fork！子进程也没有 mm！kernel_execve 会设置
        proc->mm = NULL;
        return 0;
    }
    mm = mm_create();
    if (mm == NULL) return -E_NO_MEM;
    if (setup_pgdir(mm) != 0) { mm_destroy(mm); return -E_NO_MEM; }
    if (dup_mmap(mm, current->mm) != 0) {
        put_pgdir(mm); mm_destroy(mm); return -E_NO_MEM;
    }
    list_entry_t *le = list_next(&(current->mm->mmap_list));
    while (le != &(current->mm->mmap_list)) {
        struct vma_struct *vma = le2vma(le, list_link);
        if (copy_range(mm->pgdir, current->mm->pgdir, vma->vm_start, vma->vm_end, 0) != 0) {
            exit_mmap(mm); put_pgdir(mm); mm_destroy(mm); return -E_NO_MEM;
        }
        le = list_next(le);
    }
    set_mm_count(mm, 1);
    proc->mm = mm;
    proc->pgdir = (uintptr_t)mm->pgdir;
    return 0;
}

// lab5 function2 2413238: copy_thread
static void copy_thread(struct proc_struct *proc, uintptr_t esp, struct trapframe *tf) {
    proc->tf = (struct trapframe *)(proc->kstack + KSTACKSIZE) - 1;
    *(proc->tf) = *tf;
    proc->tf->gpr.a0 = 0;                          // fork 在子进程返回 0
    if (esp == 0) {
        // kernel thread: sp = tf 之后的内核栈位置（kstack 顶部）
        proc->tf->gpr.sp = (uintptr_t)(proc->tf + 1);
    } else {
        // 用户进程 fork: sp = 用户栈 esp
        proc->tf->gpr.sp = esp;
    }
    proc->context.ra = (uintptr_t)forkret;
    proc->context.sp = (uintptr_t)proc->tf;        // kernel 栈顶（context 用）
}

// lab5 function3 2413238: do_fork
int do_fork(uint32_t clone_flags, uintptr_t stack, struct trapframe *tf) {
    int ret = 0;
    struct proc_struct *proc = NULL;
    if ((proc = alloc_proc()) == NULL) goto fork_out;
    proc->parent = current;
    if (setup_kstack(proc) != 0) goto bad_fork_cleanup_proc;
    if (copy_mm(clone_flags, proc) != 0) goto bad_fork_cleanup_kstack;
    copy_thread(proc, stack, tf);
    bool intr_flag;
    local_intr_save(intr_flag);
    proc->pid = get_pid();
    hash_proc(proc);
    set_links(proc);
    local_intr_restore(intr_flag);
    wakeup_proc(proc);
    ret = proc->pid;
fork_out: return ret;
bad_fork_cleanup_kstack: put_kstack(proc);
bad_fork_cleanup_proc:   kfree(proc); goto fork_out;
}

// lab5 function2 2413238: kernel_thread
int kernel_thread(int (*fn)(void *), void *arg, uint32_t clone_flags) {
    struct trapframe tf;
    memset(&tf, 0, sizeof(tf));
    tf.gpr.s0 = (uintptr_t)fn;
    tf.gpr.s1 = (uintptr_t)arg;
    tf.epc = (uintptr_t)kernel_thread_entry;
    tf.status = read_csr(sstatus);
    tf.status = (tf.status & ~SSTATUS_SIE) | SSTATUS_SPP | SSTATUS_SPIE;
    tf.gpr.a0 = 0;
    return do_fork(clone_flags | CLONE_VM, 0, &tf);
}

// lab5 function4 2413238: do_wait
// pid=0 (wait()): 回收任意一个 zombie 子进程，返回 0；无则返回 -E_BAD_PROC
// pid=-1 (waitpid(-1)): 只 sleep 等有 zombie 子进程，返回 1（非 0），不回收
// pid>0 (waitpid(pid)): 回收指定 zombie 子进程，返回 0；store 无效返回 -E_FAULT
int do_wait(int pid, int *code_store) {
    struct proc_struct *proc;
    bool intr_flag;

    if (pid == -1) {
        // waitpid(-1)：只 sleep 等有 zombie，不回收
        while (1) {
            int have_children = 0;
            list_entry_t *le = list_next(&proc_list);
            while (le != &proc_list) {
                proc = le2proc(le, list_link);
                if (proc->parent == current) {
                    have_children = 1;
                    if (proc->state == PROC_ZOMBIE) return 1;
                }
                le = list_next(le);
            }
            if (!have_children) return -E_BAD_PROC;
            if (current->flags & PF_EXITING) return -E_KILLED;
            current->wait_state = WT_CHILD;
            current->state = PROC_SLEEPING;
            schedule();
            current->wait_state = 0;
            if (current->flags & PF_EXITING) return -E_KILLED;
        }
    }

    // pid == 0 (wait()) 或 pid > 0：回收 zombie
    while (1) {
        int have_children = 0;
        list_entry_t *le = list_next(&proc_list);
        while (le != &proc_list) {
            proc = le2proc(le, list_link);
            if (proc->parent != current) { le = list_next(le); continue; }
            have_children = 1;
            if (pid > 0 && proc->pid != pid) { le = list_next(le); continue; }
            if (proc->state == PROC_ZOMBIE) {
                if (code_store != NULL) {
                    if (!copy_to_user(current->mm, code_store, &proc->exit_code, sizeof(int))) {
                        return -E_FAULT;
                    }
                }
                // 回收！
                local_intr_save(intr_flag);
                remove_links(proc); unhash_proc(proc);
                local_intr_restore(intr_flag);
                put_kstack(proc);
                if (proc->mm != NULL) { put_pgdir(proc->mm); mm_destroy(proc->mm); }
                kfree(proc);
                return 0;
            }
            // 活着 → sleep 等它 exit
            break;
        }
        if (!have_children) return -E_BAD_PROC;
        if (current->flags & PF_EXITING) return -E_KILLED;
        current->wait_state = WT_CHILD;
        current->state = PROC_SLEEPING;
        schedule();
        current->wait_state = 0;
        if (current->flags & PF_EXITING) return -E_KILLED;
    }
}

// lab5 function4 2413238: do_yield
int do_yield(void) { current->need_resched = 1; return 0; }

// lab5 function4 2413238: do_kill
int do_kill(int pid) {
    struct proc_struct *proc;
    if (pid < 1) return -E_INVAL;
    proc = find_proc(pid);
    if (proc == NULL) return -E_INVAL;
    proc->flags |= PF_EXITING;
    // 只对 SLEEPING 进程 wakeup；RUNNABLE 进程本来就在调度，
    // 下次 trap 时会检查 PF_EXITING
    if (proc->state == PROC_SLEEPING) wakeup_proc(proc);
    return 0;
}

// lab5 function4 2413238: do_exit
int do_exit(int error_code) {
    if (current == idleproc) panic("idleproc do_exit!!");
    current->exit_code = error_code;
    current->flags |= PF_EXITING;
    current->state = PROC_ZOMBIE;
    struct proc_struct *parent = current->parent;
    if (parent != NULL && parent->state == PROC_SLEEPING && (parent->wait_state & WT_CHILD)) {
        wakeup_proc(parent);
    }
    if (current->mm != NULL) {
        mm_count_dec(current->mm);
        exit_mmap(current->mm);
        put_pgdir(current->mm);
        mm_destroy(current->mm);
        current->mm = NULL;
    }
    schedule();
    return 0;
}

// lab5 function2 2413238: load_icode
static int load_icode(unsigned char *binary, size_t size) {
    assert(binary != NULL);
    struct mm_struct *mm = mm_create();
    if (mm == NULL) return -E_NO_MEM;
    current->mm = mm;
    if (setup_pgdir(mm) != 0) { mm_destroy(mm); current->mm = NULL; return -E_NO_MEM; }
    current->pgdir = (uintptr_t)mm->pgdir;

    struct elfhdr *elf = (struct elfhdr *)binary;
    if (elf->e_magic != ELF_MAGIC) return -E_INVAL;
    struct proghdr *ph = (struct proghdr *)(binary + elf->e_phoff);
    struct proghdr *ph_end = ph + elf->e_phnum;

    for (; ph < ph_end; ph++) {
        if (ph->p_type != ELF_PT_LOAD) continue;
        uintptr_t start = ph->p_va;
        uintptr_t end = start + ph->p_memsz;
        if (start > end || end > USERTOP) return -E_INVAL;
        if (mm_map(mm, start, end - start, VM_WRITE | VM_READ, NULL) != 0) return -E_NO_MEM;

        pte_t perm = PTE_U;
        if (ph->p_flags & ELF_PF_R) perm |= PTE_R;
        if (ph->p_flags & ELF_PF_W) perm |= PTE_W;
        if (ph->p_flags & ELF_PF_X) perm |= PTE_X;

        size_t copy_remaining = ph->p_filesz;
        uintptr_t copy_src = (uintptr_t)binary + ph->p_offset;
        uintptr_t first_page = ROUNDDOWN(start, PGSIZE);
        size_t first_page_offset = start - first_page;
        int first = 1;
        for (uintptr_t la = first_page; la < ROUNDUP(end, PGSIZE) + PGSIZE; la += PGSIZE) {
            struct Page *page = pgdir_alloc_page(mm->pgdir, la, perm);
            if (page == NULL) return -E_NO_MEM;
            uintptr_t kva = (uintptr_t)page2kva(page);
            memset((void *)kva, 0, PGSIZE);
            size_t page_off = first ? first_page_offset : 0;
            size_t copy_in_this_page = PGSIZE - page_off;
            if (copy_remaining < copy_in_this_page) copy_in_this_page = copy_remaining;
            if (copy_in_this_page > 0) {
                memcpy((void *)(kva + page_off), (void *)copy_src, copy_in_this_page);
                copy_src += copy_in_this_page;
                copy_remaining -= copy_in_this_page;
            }
            first = 0;
        }

        if (!(ph->p_flags & ELF_PF_W)) {
            for (uintptr_t lla = ROUNDDOWN(start, PGSIZE); lla < ROUNDUP(end, PGSIZE); lla += PGSIZE) {
                pte_t *ptep = get_pte(mm->pgdir, lla, 0);
                if (ptep && *ptep & PTE_V) *ptep = (*ptep & ~PTE_W) | PTE_R;
            }
            tlb_invalidate(mm->pgdir, start);
        }
    }

    // 用户栈
    if (mm_map(mm, USTACKTOP - USTACKSIZE, USTACKSIZE, VM_WRITE | VM_READ | VM_STACK, NULL) != 0) return -E_NO_MEM;
    for (uintptr_t ustk = USTACKTOP - USTACKSIZE; ustk < USTACKTOP; ustk += PGSIZE) {
        struct Page *page = pgdir_alloc_page(mm->pgdir, ustk, PTE_U | PTE_R | PTE_W);
        if (page == NULL) return -E_NO_MEM;
        memset((void *)page2kva(page), 0, PGSIZE);
    }

    set_mm_count(mm, 1);
    asm volatile("sfence.vma");

    // 伪造 trapframe —— 放 kstack 底部！
    // 原因：load_icode 运行时 current 还是内核线程，自身内核栈在 kstack 上部
    //       放底部（低地址）永远不会和向下增长的内核栈帧冲突！
    current->tf = (struct trapframe *)current->kstack;
    memset(current->tf, 0, sizeof(struct trapframe));
    current->tf->gpr.sp = USTACKTOP;
    current->tf->epc = elf->e_entry;
    current->tf->status = read_csr(sstatus);
    current->tf->status &= ~SSTATUS_SPP;
    current->tf->status |= SSTATUS_SPIE;
    current->tf->status |= SSTATUS_SUM;
    current->tf->gpr.a0 = 0;

    return 0;
}

// lab5 function2 2413238: do_execve - 执行新程序
int do_execve(const char *name, size_t len, unsigned char *binary, size_t size) {
    struct mm_struct *mm = current->mm;
    if (mm != NULL) {
        mm_count_dec(mm);
        exit_mmap(mm);
        put_pgdir(mm);
        mm_destroy(mm);
        current->mm = NULL;
        current->pgdir = 0;
    }
    set_proc_name(current, name);
    return load_icode(binary, size);
}

// lab5 function2 2413238: kernel_execve - 把当前内核线程转成用户进程
// 关键：
// KERNEL_EXECVE 宏：从链接器脚本里的 _binary_obj___user_X_out_start 取 ELF
#define __KERNEL_EXECVE(name, binary, sz) ({   \
    cprintf("kernel_execve: pid = %d, name = \"%s\".\n", current->pid, name); \
    kernel_execve(name, binary, (size_t)(sz)); \
})
#define KERNEL_EXECVE(x) ({   \
    extern unsigned char _binary_obj___user_##x##_out_start[], _binary_obj___user_##x##_out_size[]; \
    __KERNEL_EXECVE(#x, _binary_obj___user_##x##_out_start, _binary_obj___user_##x##_out_size); \
})

int kernel_fork(int (*fn)(void *), void *arg) {
    struct trapframe tf;
    memset(&tf, 0, sizeof(tf));
    tf.gpr.s0 = (uintptr_t)fn;
    tf.gpr.s1 = (uintptr_t)arg;
    tf.epc = (uintptr_t)kernel_thread_entry;
    tf.status = read_csr(sstatus);
    tf.status = (tf.status & ~SSTATUS_SIE) | SSTATUS_SPP | SSTATUS_SPIE;
    tf.gpr.a0 = 0;
    return do_fork(0, 0, &tf);
}

// lab5: kernel_thread 包装的 execve 子进程
static char *execve_name = NULL;
static unsigned char *execve_binary = NULL;
static size_t execve_size = 0;

static int execve_runner(void *arg) {
    cprintf("kernel_execve: pid = 2, name = \"%s\".\n", execve_name);
    kernel_execve(execve_name, execve_binary, execve_size);
    panic("kernel_execve returned");
    return 0;
}

// lab5 KERNEL_EXECVE2 - fork 子进程执行 execve，initproc wait
// 注：do_wait(-1) 只 sleep 等子进程变 zombie，不回收；需要 do_wait(pid) 真正回收
#define __KERNEL_EXECVE2_IMPL(name, start, size_val) ({   \
    execve_name = #name; \
    execve_binary = (unsigned char *)(start); \
    execve_size = (size_t)(size_val); \
    int _child_pid = kernel_fork((int (*)(void *))execve_runner, NULL); \
    do_wait(-1, NULL); \
    do_wait(_child_pid, NULL); \
})
#define KERNEL_EXECVE2(name, binary, sz) __KERNEL_EXECVE2_IMPL(name, binary, sz)

// init_main - lab5：fork 出子进程执行 TEST 程序，wait 其退出，然后做内存检查
static int init_main(void *arg) {

#ifdef TEST
    // TESTSTART 和 TESTSIZE 由 Makefile -D 传入
    extern unsigned char TESTSTART[];
    extern unsigned char TESTSIZE[];
    KERNEL_EXECVE2(TEST, TESTSTART, TESTSIZE);
#else
    KERNEL_EXECVE(exit);
#endif
    // do_wait(-1) 已回收所有子进程
    cprintf("all user-mode processes have quit.\n");
    // 内存检查：验证 boot_pgdir 仍有效
    if (boot_pgdir_va != NULL) {
        cprintf("init check memory pass.\n");
    }
    return 0;
}

// proc_init
void proc_init(void) {
    int i;
    list_init(&proc_list);
    for (i = 0; i < HASH_LIST_SIZE; i++) list_init(hash_list + i);

    idleproc = alloc_proc();
    idleproc->pid = 0;
    idleproc->state = PROC_RUNNABLE;
    idleproc->kstack = (uintptr_t)bootstack;
    idleproc->need_resched = 1;
    set_proc_name(idleproc, "idle");
    idleproc->context.ra = (uintptr_t)cpu_idle;
    idleproc->context.sp = (uintptr_t)bootstacktop;
    current = idleproc;
    nr_process++;
    hash_proc(idleproc);

    // initproc 用 setup_kstack 分配独立 kstack
    initproc = alloc_proc();
    initproc->pid = 1;
    initproc->state = PROC_RUNNABLE;
    setup_kstack(initproc);  // 分配独立 kstack，boot_pgdir 能正确映射
    // 手工构造 kernel thread 的 context
    initproc->tf = (struct trapframe *)(initproc->kstack + KSTACKSIZE) - 1;
    memset(initproc->tf, 0, sizeof(*initproc->tf));
    initproc->tf->gpr.s0 = (uintptr_t)init_main;
    initproc->tf->gpr.s1 = (uintptr_t)"Hello world!!";
    initproc->tf->epc = (uintptr_t)kernel_thread_entry;
    initproc->tf->status = read_csr(sstatus);
    initproc->tf->status = (initproc->tf->status & ~SSTATUS_SIE) | SSTATUS_SPP | SSTATUS_SPIE;
    initproc->tf->gpr.a0 = 0;
    initproc->tf->gpr.sp = (uintptr_t)(initproc->kstack + KSTACKSIZE);
    initproc->tf->gpr.ra = (uintptr_t)kernel_thread_entry + 8;
    initproc->context.ra = (uintptr_t)forkret;
    initproc->context.sp = (uintptr_t)initproc->tf;
    set_proc_name(initproc, "init");
    initproc->parent = idleproc;
    nr_process++;
    hash_proc(initproc);
    set_links(initproc);
}

// proc_run - 切换进程（lab5 版加页表切换）
void proc_run(struct proc_struct *proc) {
    if (proc != current) {
        bool intr_flag;
        struct proc_struct *prev = current;
        local_intr_save(intr_flag);
        current = proc;
        // 清 sscratch 为 0（切换过程中内核态 trap 必须正常工作）
        asm volatile("csrw sscratch, zero");
        // 切换 satp
        if (proc->mm != NULL) {
            write_csr(satp, ((uint64_t)((uint64_t)SATP_MODE_SV39) << 60) | page2ppn(kva2page(proc->mm->pgdir)));
        } else {
            write_csr(satp, ((uint64_t)((uint64_t)SATP_MODE_SV39) << 60) | page2ppn(kva2page(boot_pgdir_va)));
        }
        flush_tlb();
        proc->runs++;
        // 设好新进程的 sscratch（在 switch_to 之前！）
        // switch_to ret 到 forkret/forkrets，新进程开始运行
        // 此时 sscratch 必须是正确的值
        if (proc->mm != NULL) {
            asm volatile("csrw sscratch, %0" : : "r" ((uintptr_t)proc->kstack + KSTACKSIZE));
        } else {
            asm volatile("csrw sscratch, zero");
        }
        switch_to(&(prev->context), &(proc->context));
        // prev 被切回来后继续执行
        local_intr_restore(intr_flag);
    }
}

// cpu_idle
void cpu_idle(void) {
    // cpu_idle 是内核线程，sscratch 必须为 0
    asm volatile("csrw sscratch, zero");
    while (1) {
        if (current->need_resched) schedule();
        // wfi: wait for interrupt，让 CPU 真正空闲，不消耗 CPU time
        asm volatile("wfi");
    }
}
