# 操作系统实验报告：Lab 5

## 实验基本信息

| 项目 | 内容 |
|------|------|
| 实验名称 | Lab 5：用户程序 |
| 小组成员 | 2413238-罗清、2412951-申一博、2413191-马云飞 |
| 完成日期 | 2026-12-03 |
| 实验环境 | Windows 11、WSL2 Ubuntu 22.04、riscv64-unknown-elf-gcc 10.2.0、QEMU 6.2.0、OpenSBI 0.9 |

---

## 一、本章节整体逻辑线

本实验把系统从"只有内核线程在运行"推进到"用户程序真正运行在用户态，并能被创建、复制和回收"的完整阶段。整体围绕四条主线、按依赖顺序逐步实现：

1. **用户态系统调用**——先解决"用户态如何安全获得内核服务"。用户程序通过 `ecall` 进入内核，内核由 `exception_handler` 接入、`syscall` 分发、`sys_*` 落地，最后经异常返回路径把结果写回用户寄存器。
2. **创建首个用户进程**——再解决"内核态如何第一次切到用户态"。`load_icode` 解析 ELF、建立地址空间、构造 trapframe，`kernel_execve` 切页表并借用 `forkrets → __trapret → sret` 完成特权级切换。
3. **复制用户进程**——用 `do_fork` 把父进程的 PCB、内核栈、trapframe 和地址空间复制成独立子进程。
4. **进程控制**——用 `do_exit`/`do_yield`/`do_kill` 配合 `do_wait`，让用户进程能退出、让出 CPU、被终止，并形成完整的生命周期闭环。

完整执行链如下：

```text
kern_init
  → pmm_init / vmm_init / idt_init   内存管理与中断入口
  → proc_init                        idleproc 与 initproc
  → cpu_idle → schedule → proc_run
  → init_main
      → test_lab5_syscall / test_lab5_process_control
      → KERNEL_EXECVE2 → kernel_fork(execve_runner)
      → kernel_execve → do_execve → load_icode
      → 切 satp + 设 sscratch → forkrets → __trapret → sret
      → 用户态入口开始执行

用户态运行中：
  ecall → __alltraps → SAVE_ALL → trap → exception_handler
       → syscall → sys_* → do_* → 结果写回 trapframe → RESTORE_ALL → sret
```

此外，按指导书要求补回了 lab2 的 `page_init`、lab3 的 `interrupt_handler`/`RESTORE_ALL`、lab4 的 `proc_init`/`proc_run`/`cpu_idle`/`switch_to`/`schedule`。同时按指导书提示把 lab3 的 `RESTORE_ALL` 扩充为支持用户态/内核态双向异常返回。未实现 Challenge（COW）。

---

## 二、功能模块一：用户态系统调用功能

### 2.1 Spec 怎么写

本模块的对外接口是一组语义清晰的用户库函数（`exit`/`fork`/`wait`/`exec`/`yield`/`kill`/`getpid`/`putc`/`pgdir`），内核侧则提供统一的入口。规格重点约束：

- 系统调用号由 `a0` 传入，参数由 `a1`~`a6` 传入，返回值写回 `a0`；
- `exception_handler` 识别 `CAUSE_USER_ECALL` 后必须把 `epc` 加 4，避免返回后重复执行同一条 `ecall`；
- `syscall` 的分发表必须边界正确，非法编号不能当作有效请求；
- 涉及用户指针的参数必须经 `user_mem_check` 校验，不能直接信任。

### 2.2 核心函数理解

#### `exception_handler`（kern/trap/trap.c）

只对用户态 ecall 做特殊处理：`CAUSE_USER_ECALL` / `CAUSE_SUPERVISOR_ECALL` 时将 `epc += 4` 后调用 `syscall()`；其余异常若来自用户态则置 `PF_EXITING` 交给 `do_exit` 终止进程，来自内核态则 `panic`（属于真 bug）。

#### `syscall`（kern/syscall/syscall.c）

从 `current->tf` 读出 `a0` 作为系统调用号，`a1`~`a6` 作为参数，查 `syscalls[]` 分发表调用对应 `sys_*`，并把返回值写回 `tf->gpr.a0`。

#### 九个 `sys_*`

`sys_exit`/`sys_fork`/`sys_wait`/`sys_exec`/`sys_yield`/`sys_kill`/`sys_getpid`/`sys_putc`/`sys_pgdir` 把统一编号的系统调用转换成具体内核语义，分别落到 `do_exit`/`do_fork`/`do_wait`/`do_execve`/`do_yield`/`do_kill` 等进程管理层入口。

### 2.3 Prompt 怎么写

提示词先给出"系统调用号与参数位置必须和用户态封装一致"这条硬约束，再列出可用的 `current`/`current->tf`、`do_*`、`cputchar`、`user_mem_check` 等接口，并明确要求边界检查和用户指针校验。实际记录见 `prompt.md` 功能模块一部分。

---

## 三、功能模块二：创建加载第一个用户进程

### 3.1 Spec 怎么写

本模块要完成"从内核线程过渡到第一个用户程序"的启动链。规格分别约束：

- `load_icode` 解析 ELF、建立新 mm 与页表、装入代码/数据段、创建用户栈、并把 trapframe 放到当前进程**内核栈顶**，设置入口、用户栈顶与特权级位；
- `do_execve` 先回收旧 mm 再触发加载；
- `kernel_execve` 不能只调 `do_execve`（那只会准备好映像，不会真正回到用户态），必须切 `satp`、设置 `sscratch` 后走 `forkrets` 进入 trap 返回路径；
- `do_wait` 保证父子关系、僵尸回收和睡眠唤醒一致。

### 3.2 核心函数理解

#### `load_icode`

用 `mm_create` + `setup_pgdir` 建立新地址空间，遍历 ELF 的 `PT_LOAD` 段用 `mm_map` + `pgdir_alloc_page` 逐页装入，再建用户栈。最后把 `current->tf` 指向内核栈顶，写入 `epc = e_entry`、`sp = USTACKTOP`、`status` 清 `SSTATUS_SPP` 置 `SSTATUS_SPIE`，使 `sret` 能进入 U 态。

#### `kernel_execve`

调用 `do_execve` 完成装载后，把 `satp` 切到新进程独立页表，并把 `sscratch` 设为 `kstack + KSTACKSIZE`（用户态进程运行时的内核栈顶约定），再 `forkrets(current->tf)` 走 `__trapret` 的 `sret` 进入用户态。

#### `do_wait`

`pid < 0` 时回收任意僵尸子进程并返回其 pid；`pid > 0` 时回收指定子进程返回 0；`pid == 0` 时回收任意子进程返回 0；没有可回收的僵尸子进程则睡眠等待。回收时经 `copy_to_user` 写退出码并释放内核栈、页表与 PCB。

#### `init_main` / `alloc_proc` / `kernel_thread`

`alloc_proc` 分配清零 PCB 并初始化字段；`kernel_thread` 用临时 trapframe 包装函数指针与参数交给 `do_fork`；`init_main` 调用测试钩子后通过 `KERNEL_EXECVE2` fork 出 `execve_runner` 执行用户程序，最后 `do_wait` 收尾。

### 3.3 Prompt 怎么写

提示词强调这条链路最易出错的是"上下文没接上"：`kernel_execve` 必须真正进入 trap 返回路径、`load_icode` 必须设对入口/栈/特权级、`do_execve` 必须先回收旧地址空间。实际记录见 `prompt.md` 功能模块二部分。

---

## 四、功能模块三：复制用户进程

### 4.1 Spec 怎么写

本模块把父进程复制成一个拥有独立 PCB、内核栈、trapframe 和用户地址空间映像的子进程。规格分别约束：

- `do_fork` 是总入口，负责创建子进程、复制地址空间、接入进程树并准备调度上下文；
- `copy_mm` 决定共享还是复制地址空间，普通 fork 走复制路径；
- `dup_mmap` 按 vma 粒度复制父进程的合法虚拟内存区域；
- `copy_range` 按页粒度复制页面内容并建立新映射。

### 4.2 核心函数理解

#### `do_fork`

依次分配 PCB、记录父进程、分配内核栈、`copy_mm` 复制地址空间、`copy_thread` 复制执行上下文，然后在关中断区域分配 PID、加入哈希表与进程链表、`wakeup_proc` 并返回子进程 PID；任一步失败按相反顺序释放已申请资源。

#### `copy_mm`

用 `mm_create` + `setup_pgdir` 建新地址空间，再 `dup_mmap` 复制 vma 链表；普通 fork 时复制用户地址空间，`CLONE_VM` 时共享。

#### `dup_mmap`（kern/mm/vmm.c）

遍历父进程 vma 链表，为每个 vma 建立新 vma 并调用 `copy_range` 复制页面，保持区间顺序和权限一致。

#### `copy_range`（kern/mm/pmm.c）

对 `[start, end)` 内的每一页，从源页表取出物理页、分配新物理页、`memcpy` 复制内容、用 `page_insert` 建立目标页表映射，并保持权限位语义一致。

### 4.3 Prompt 怎么写

提示词强调"既要复制看得见的地址空间，也要复制运行所需的上下文"，并要求把 `trapframe`、内核栈、进程关系、PID 都正确建立。实际记录见 `prompt.md` 功能模块三部分。

---

## 五、功能模块四：进程控制

### 5.1 Spec 怎么写

本模块落地三类进程控制：退出、让出 CPU、终止指定进程。规格约束：

- `do_exit` 不允许 `idleproc` 和 `initproc` 退出，回收用户地址空间后标记 `PROC_ZOMBIE` 并唤醒父进程，最后 `schedule` 让出 CPU；
- `do_yield` 置 `need_resched` 让调度器重新选择；
- `do_kill` 给目标进程置 `PF_EXITING`，必要时唤醒睡眠中的目标。

### 5.2 核心函数理解

#### `do_exit`

记录退出码、置 `PF_EXITING` 与 `PROC_ZOMBIE`，若父进程正在 `WT_CHILD` 等待则唤醒它；若当前进程有 mm 则 `exit_mmap` + `put_pgdir` + `mm_destroy` 回收地址空间，最后 `schedule`。

#### `do_yield`

一行 `current->need_resched = 1`，本质是影响调度器决策，让当前进程尽快让出 CPU。

#### `do_kill`

`find_proc` 找到目标后置 `PF_EXITING`；目标若在 `PROC_SLEEPING` 则 `wakeup_proc`，目标下次 trap 返回时检查 `PF_EXITING` 进入退出流程。

### 5.3 Prompt 怎么写

提示词强调退出、唤醒、等待和重新调度要在同一套状态机上协同，避免僵尸进程无人回收或父进程永远睡眠。实际记录见 `prompt.md` 功能模块四部分。

---

## 六、生成与调试过程中出现的 Bug

### 6.1 trapentry.S 的 RESTORE_ALL 为空导致首个用户进程无法启动

**现象：** 只跑 `make qemu` 到 `++ setup timer interrupts` 后不再输出，用户进程起不来。

**原因：** 骨架 `trapentry.S` 里 `RESTORE_ALL` 宏为占位注释，`__alltraps` 也没有 `mv a0, sp; jal trap`，异常返回路径没有恢复上下文，`sret` 无法正确回到用户态。

**修复：** 按指导书补全 `RESTORE_ALL`（恢复四个 CSR + 通用寄存器）与 `__alltraps`，并扩充 `__trapret`/`forkrets`，按 `SSTATUS_SPP` 位判断返回目标：回用户态把 `sscratch` 指向内核栈顶，回内核态清零。

### 6.2 trapframe 位置约定错误导致内核栈越界

**现象：** 补全返回路径后，`badarg pass.` 之后发生内核态 store page fault（`scause=15`）。

**原因：** 最初 `load_icode` 把 trapframe 放到内核栈**底部**，与 `copy_thread` 放在**栈顶**的约定不一致；返回时按 `sp + 36*REGBYTES` 计算 `sscratch` 会得到错误值，用户进程首次 trap 时内核栈指针越界。

**修复：** 按指导书把 trapframe 放到内核栈**顶**，使 `RESTORE_ALL` 里 `sp + 36*REGBYTES` 恰好算出内核栈顶。

### 6.3 spin 测试死锁：死循环子进程饿死父进程

**现象：** `spin` 测试卡在 `I am the child. spinning ...`，父进程无法执行 `kill`。

**原因：** 协作式调度下时钟中断只唤醒 idleproc，不抢占 RUNNABLE 用户进程，`while(1)` 的子进程一直占用 CPU，父进程得不到执行机会。

**修复：** 引入时间片轮转：idleproc 每次 tick 唤醒，用户进程递减 `time_slice`，耗尽才置 `need_resched` 触发抢占。

### 6.4 每 tick 抢占导致输出交叉

**现象：** 初版"每个时钟中断都抢占"导致 fork 返回后父子进程的 `cprintf` 字符级交叉，grade 脚本字符串匹配失败。

**原因：** 用户态 `cprintf` 每输出一个字符就触发一次 `putc` 系统调用，每 tick 抢占会在这些 ecall 之间切换进程；而 fork 期间的内核态时钟中断也会置 `need_resched`，导致 fork 返回时立即切到子进程。

**修复：** 改为时间片轮转（`MAX_TIME_SLICE` 个 tick 才抢占一次），`cprintf`（约百微秒）远小于时间片（约百毫秒），不会在输出中途被打断。

### 6.5 QEMU 6.2 下 `-device loader` 无法启动

**现象：** 骨架的 `-device loader,file=...,addr=0x80200000` 启动后 OpenSBI 的 Next Address 为 0，内核不运行。

**修复：** 与前几个实验一致，把 Makefile 和 `tools/grade.sh` 的加载方式改为 `-kernel bin/ucore.img`，不改变内核代码。

### 6.6 `make grade` 报 duplicate injection

**现象：** 直接 `make grade` 报 `[Lab5 inject] ERROR: The skeleton already contains test hooks; duplicate injection is not allowed`。

**原因：** 之前调试时把测试钩子（`#include <test_lab5.h>`、`test_lab5_*()` 调用、Makefile 的 `kern/test`）直接注入了 `code` 目录，而 `make grade` 会先拷贝代码再注入，检测到残留即中止。

**修复：** 清除 `proc.c` 的 include 与调用、Makefile 的 `kern/test`、`kern/test/` 目录，让 `make grade` 在临时副本里干净注入。

### 6.7 `make grade` 卡在 badsegment

**现象：** 清除残留后 `make grade` 卡在第一个测试，QEMU 一直输出 `100 ticks` 不退出。

**原因：** `DEBUG_GRADE` 宏影响 `trap.c` 里 `print_ticks` 的 EOT 关机分支，但 `build-%` 只 `touch proc.c`，`trap.c` 不重编，导致 `DEBUG_GRADE` 失效，QEMU 不关机。

**修复：** 把 `kern/trap/trap.c` 加入 `TOUCH_FILES`，使每次 `build-*` 都重编 `trap.c`。

---

## 七、运行结果

### 7.1 `make grade`

```text
badsegment / divzero / softint / faultread / faultreadkernel /
hello / testbss / pgdir / yield / badarg / exit / spin / forktest  全部 OK
Total Score: 130/130
```

### 7.2 `make qemu`（默认 exit 测试）

```text
check_vmm() succeeded.
[Test Process Create] PASS
[Test Syscall] PASS
[Test Process Control] PASS
kernel_execve: pid = 2, name = "exit".
I am the parent. Forking the child...
I am the child.
I am the parent, waiting now..
waitpid 2 ok.
exit pass.
all user-mode processes have quit.
init check memory pass.
End of Test.
kernel panic at kern/trap/trap.c:25:
    EOT: kernel seems ok.
```

`EOT: kernel seems ok.` 是 `DEBUG_GRADE` 下测试正常结束的关机标志。

---

## 八、重要实验知识点与 OS 原理的关系

| 实验知识点 | 对应 OS 原理 | 含义、关系与差异 |
|------------|--------------|------------------|
| 系统调用（ecall/sret） | 用户态/内核态切换与特权级 | 系统调用是用户态安全获得内核服务的唯一入口；本实验通过 trap 框架完成特权级切换与参数/返回值传递。 |
| 系统调用分发表 | 系统调用机制 | 用统一编号把用户请求映射到内核语义；本实验 9 个 `sys_*` 覆盖进程管理与输出。 |
| trapframe 与 trapentry.S | 中断/异常处理机制 | `SAVE_ALL`/`RESTORE_ALL` 保存恢复现场，`sscratch` 区分 U/S 态；是硬件 trap 与内核 C 代码的桥梁。 |
| 用户进程与 mm_struct | 进程与地址空间隔离 | 每个用户进程有独立页表与 vma 集合；本实验通过 `load_icode`/`copy_mm` 建立和复制地址空间。 |
| fork/exec | 进程创建与程序加载 | fork 复制父进程，exec 替换程序映像；本实验 `do_fork` 复制地址空间，`do_execve` 重新加载 ELF。 |
| 时间片轮转 | CPU 调度 | 时钟中断递减时间片、耗尽才抢占；本实验实现最小抢占让死循环进程能被切换，完整 RR/stride 留待 lab6。 |
| 僵尸态与 do_wait | 进程状态模型与回收 | 退出进程先置 ZOMBIE，由父进程 wait 回收资源；体现"退出分两步"的资源管理思想。 |
| 页表逐页复制 | 虚拟内存与分页 | `copy_range` 复制页面内容并建立映射，是 COW（写时复制）的前置简化实现。 |

---

## 九、OS 原理中重要但本实验未对应的知识点

1. **写时复制（COW）：** 本实验 fork 直接复制页面，未实现父子进程共享只读页、写时再拷贝的优化，这是指导书的 Challenge。
2. **完整调度算法：** 只做了最小时间片抢占，没有优先级、stride、多级反馈队列和多核负载均衡。
3. **进程间通信与信号：** 未涉及信号、管道、共享内存等 IPC 机制。
4. **文件系统与设备管理：** 用户程序无法访问文件，I/O 仅限控制台 `putc`。
5. **并发同步原语：** 内核只用关中断保护短临界区，未实现锁、信号量及多核同步。
6. **内存的换入换出与缺页处理：** 未实现 swap、按需调页和完整 page fault 语义。

---

## 十、实验结论

本实验完成了用户态系统调用、首个用户进程创建、用户进程复制、进程控制四条必做主线，最终 `make grade` 得分 130/130。通过修复 `RESTORE_ALL` 双向返回、trapframe 位置约定和时间片轮转三个关键问题，可以看到"上下文能否正确接上"是用户进程能否跑起来的核心——系统调用、异常返回和调度切换都必须严格遵守同一套 trapframe 与 `sscratch` 约定，任何一处不一致都会表现为难以定位的崩溃或死锁。
