#include <riscv.h>

# LAB4 function3 2413238
# switch_to(from, to)：保存 from 的现场，恢复 to 的现场。
# 答辩要点：
#   1) 只保存 ra/sp/s0~s11，这些是 RISC-V 调用约定规定由被调用者保存的寄存器；
#      t0~t6 等临时寄存器调用者已经自己保存，不需要在这里存；
#   2) from 在 a0，to 在 a1，所以 STORE 用 a0 寻址、LOAD 用 a1 寻址；
#   3) 恢复 sp 和 ra 后执行 ret，就跳到 to 上次保存的 ra：
#      老线程回到 switch_to 的调用点，新线程跳到 forkret 完成第一次运行。
.text
.globl switch_to
switch_to:
    STORE ra, 0*REGBYTES(a0)
    STORE sp, 1*REGBYTES(a0)
    STORE s0, 2*REGBYTES(a0)
    STORE s1, 3*REGBYTES(a0)
    STORE s2, 4*REGBYTES(a0)
    STORE s3, 5*REGBYTES(a0)
    STORE s4, 6*REGBYTES(a0)
    STORE s5, 7*REGBYTES(a0)
    STORE s6, 8*REGBYTES(a0)
    STORE s7, 9*REGBYTES(a0)
    STORE s8, 10*REGBYTES(a0)
    STORE s9, 11*REGBYTES(a0)
    STORE s10, 12*REGBYTES(a0)
    STORE s11, 13*REGBYTES(a0)

    LOAD ra, 0*REGBYTES(a1)
    LOAD sp, 1*REGBYTES(a1)
    LOAD s0, 2*REGBYTES(a1)
    LOAD s1, 3*REGBYTES(a1)
    LOAD s2, 4*REGBYTES(a1)
    LOAD s3, 5*REGBYTES(a1)
    LOAD s4, 6*REGBYTES(a1)
    LOAD s5, 7*REGBYTES(a1)
    LOAD s6, 8*REGBYTES(a1)
    LOAD s7, 9*REGBYTES(a1)
    LOAD s8, 10*REGBYTES(a1)
    LOAD s9, 11*REGBYTES(a1)
    LOAD s10, 12*REGBYTES(a1)
    LOAD s11, 13*REGBYTES(a1)

    ret