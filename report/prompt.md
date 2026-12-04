# Lab 5 实际提示词与反馈记录

## 记录说明

本文件记录本次实际使用的用户指令、实现前读取的指导书规格，以及测试后真实发生的反馈。

据此确定的执行约束是：只做指导书练习列的 4 个功能模块（分支任务），不实现 COW 等 Challenge；依赖实验 2/3/4 的代码从之前已完成的文件夹取回；按指导书提示把 lab3 的 `RESTORE_ALL` 扩充为支持用户态/内核态双向返回。

## 1. 功能模块一：用户态系统调用功能

### 实现前读取的任务规格

来源：指导书"练习"中的功能模块一。

```text
需要更新和完善的函数：
  void exception_handler(struct trapframe *tf)          (kern/trap/trap.c)
  void syscall(void)                                     (kern/syscall/syscall.c)
  static int sys_exit / sys_fork / sys_wait / sys_exec /
             sys_yield / sys_kill / sys_getpid /
             sys_putc / sys_pgdir(uint64_t arg[])        (kern/syscall/syscall.c)

exception_handler 只需关注 CAUSE_USER_ECALL：把系统调用异常转交给 syscall。
syscall 从当前进程 trapframe 取出系统调用号和参数并完成分发，
各 sys_* 把统一编号的请求转换成具体内核语义（进程退出/复制/等待/程序替换/
让出/终止/获取 pid/输出字符/查看页表）。

注意事项：系统调用号和参数位置必须与用户态封装一致（a0 保存系统调用号，
a1~a5 保存参数）；exception_handler 识别用户态系统调用后必须把 epc 前移；
syscall 分发表边界必须正确；涉及用户指针的参数必须用 user_mem_check 校验。
```

### 实际验证

`[Test Syscall] PASS` 通过，`hello`/`pgdir`/`badarg` 等测试分别验证了 `sys_putc`/`sys_getpid`/`sys_pgdir` 以及参数越界返回 `-E_FAULT` 的行为。

## 2. 功能模块二：创建加载第一个用户进程

### 实现前读取的任务规格

来源：指导书"练习"功能模块二，以及"第一次进入用户态"一节。

```text
需要更新和完善的函数：
  static int init_main(void *arg)                        (kern/process/proc.c)
  static struct proc_struct *alloc_proc(void)            (kern/process/proc.c)
  int kernel_thread(int (*fn)(void *), void *arg, uint32_t clone_flags)
  int do_wait(int pid, int *code_store)                  (kern/process/proc.c)
  static int kernel_execve(const char *name, unsigned char *binary, size_t size)
  int do_execve(const char *name, size_t len, unsigned char *binary, size_t size)
  static int load_icode(unsigned char *binary, size_t size)

关键点：kernel_execve 不能只调 do_execve，必须切 satp、设置 sscratch 后走
forkrets 进入 trap 返回路径；load_icode 必须把用户态入口、用户栈指针和
sstatus 特权级位设置正确；do_execve 必须先回收旧 mm 再装载新程序；
do_wait 要保证父子关系、僵尸态回收和睡眠唤醒逻辑一致。
```

### 实际验证与修正反馈

`[Test Process Create] PASS`、`exit` 测试通过。最初 `load_icode` 把 trapframe 放到内核栈**底部**，导致返回时 `sscratch` 计算错误、用户进程首次 trap 越界崩溃；按指导书"把 trapframe 放到内核栈顶"修正后通过。

## 3. 功能模块三：复制用户进程

### 实现前读取的任务规格

来源：指导书"练习"功能模块三。

```text
需要更新和完善的函数：
  int do_fork(uint32_t clone_flags, uintptr_t stack, struct trapframe *tf)
  static int copy_mm(uint32_t clone_flags, struct proc_struct *proc)
  int dup_mmap(struct mm_struct *to, struct mm_struct *from)     (kern/mm/vmm.c)
  int copy_range(pde_t *to, pde_t *from, uintptr_t start, uintptr_t end, bool share)

do_fork 是总入口；copy_mm 决定共享还是复制地址空间；dup_mmap 按 vma 粒度
复制虚拟内存区间；copy_range 按页粒度复制页面内容并建立新映射。
```

### 实际验证

`forktest` 测试通过（fork 出 32 个子进程并正确回收），`badarg` 的 fork 路径也通过。

## 4. 功能模块四：进程控制

### 实现前读取的任务规格

来源：指导书"练习"功能模块四。

```text
要求实现的函数：
  int do_exit(int error_code)                             (kern/process/proc.c)
  int do_yield(void)                                      (kern/process/proc.c)
  int do_kill(int pid)                                    (kern/process/proc.c)

do_exit 回收资源、标记僵尸态、通知父进程；do_yield 让出 CPU；do_kill 终止
指定进程。三者与 do_wait 共同构成进程生命周期的闭环。
```

### 真实测试反馈与修正指令

第一次 `make grade` 的真实结果：

```text
spin:     WRONG  (missing 'I am the parent.  Killing the child...')
Total Score: 123/130
```

根据该结果形成的修正要求是：

```text
spin 测试卡在 child 的 while(1) 死循环：协作式调度下时钟中断只唤醒 idleproc，
不抢占用户进程，父进程永远得不到 CPU 执行 kill。改为时间片轮转——idleproc
每次 tick 唤醒，用户进程递减 time_slice，耗尽才置 need_resched 抢占。
```

修正后 spin 通过，`make grade` 得到 130/130。

## 5. 环境适配指令

沿用前几个实验已确认的环境约束，并结合 lab5 评分流程补充：

```text
1. 当前使用 QEMU 6.2.0 + OpenSBI 0.9，将 Makefile 和 tools/grade.sh 中旧的
   -device loader,file=...,addr=0x80200000 改为 -kernel bin/ucore.img。
2. DEBUG_GRADE 宏影响 trap.c 的 print_ticks，但 build-% 只 touch proc.c，
   需要把 kern/trap/trap.c 也加入 TOUCH_FILES，否则 make grade 会因 QEMU
   不关机而卡住。
```

## 6. 未执行的任务

以下内容没有进入实现提示词，也没有实现：

- Challenge：Copy on Write（COW）机制及其 dirtycow 讨论；
- 完整调度算法（优先级、stride、多级反馈队列）；
- 用户程序被预先加载到内存的时机与常规 OS 加载方式的对比说明。
