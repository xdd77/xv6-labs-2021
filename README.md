# xv6-labs-2021 学习记录

这是我的 **MIT 6.S081（Operating System Engineering, Fall 2021）** 学习仓库。

我按照课程官方安排逐步学习 xv6-riscv，通过动手完成各个内核实验，从第一性原理深入理解操作系统的进程管理、系统调用、虚拟内存、陷阱与中断、写时复制、并发锁以及文件系统，并在实验笔记中记录底层内存布局、实现思路与踩坑调试过程。

- [MIT 6.S081 2021 课程主页](https://pdos.csail.mit.edu/6.S081/2021/)
- [课程安排（Schedule）](https://pdos.csail.mit.edu/6.S081/2021/schedule.html)
- [RISC-V 与 xv6 参考手册（Reference）](https://pdos.csail.mit.edu/6.S081/2021/reference.html)

---

## 学习进度

- [x] **Lab 1：Unix utilities**
- [x] **Lab 2：System calls** — [Lab 2 笔记 1（trace）](https://github.com/user-attachments/files/30769431/xv6_lab2_trace_notes_cn.docx) | [Lab 2 笔记 2（sysinfo）](https://github.com/user-attachments/files/30769430/xv6_Lab2_sysinfo_.docx)
- [x] **Lab 3：Page tables** — [Lab 3 笔记](https://github.com/user-attachments/files/30776201/xv6_Lab3_Page_tables_.docx)
- [x] **Lab 4：Traps** — [Lab 4 笔记](https://github.com/user-attachments/files/31552432/Traps.docx)
- [x] **Lab 5：Copy-on-write fork** — [Lab_COW_实验报告.md](https://github.com/user-attachments/files/36132260/Lab_COW_.md)
- [ ] **Lab 6：Multithreading** -[uthread_and_process_visualizer.html](https://github.com/user-attachments/files/36717629/uthread_and_process_visualizer.html)
[Lec13_睡眠与唤醒_原理与进程生死全记录.md](https://github.com/user-attachments/files/36717626/Lec13_._.md)
[Lec11_进程切换与调度_原理与GDB实战笔记.md](https://github.com/user-attachments/files/36717623/Lec11_._.GDB.md)
[Lab_Multithreading_实验报告.md](https://github.com/user-attachments/files/36717620/Lab_Multithreading_.md)

- [ ] **Lab 7：Locks**
- [ ] **Lab 8：File system**
- [ ] **Lab 9：mmap**

---

## 各实验核心总结

### Lab 1：Unix utilities
`fork`、`exec`、`wait`、`pipe`、进程流水线（`primes`）、目录递归遍历（`find`）、命令行参数拼接（`xargs`）与标准输入/输出重定向。

### Lab 2：System calls
用户态到内核态的系统调用完整路径、`usys.S` 入口与系统调用号分发、参数获取、`copyout` 跨地址空间数据拷贝、进程表遍历与空闲物理内存统计（`trace`、`sysinfo`）。

### Lab 3：Page tables
RISC-V Sv39 三级页表结构、VA → PTE → PA 映射过程、`walk`、`mappages`、`vmprint`、`TRAMPOLINE` 与 `TRAPFRAME` 页表隔离设计、`USYSCALL`、`PTE_A` 访问位检测与 `pgaccess`。

### Lab 4：Traps
RISC-V 函数调用约定与栈帧布局（`ra`、`s0/fp`、`sp`）、内核栈回溯（`backtrace`），以及系统调用/硬件中断陷入内核的完整机制。重点掌握 `sepc`、`scause`、`stval` 等特权寄存器的作用与 `struct trapframe` 的内存布局——每个进程拥有独立的 `trapframe` 物理页用于在陷入内核时保存/恢复全部 31 个用户寄存器；在 `sigalarm` / `sigreturn` 中通过在 `struct proc` 扩展状态并额外备份一份 `trapframe` 现场，实现用户态定时回调后无损返回主程序继续执行。

### Lab 5：Copy-on-write fork
写时复制（COW）延迟拷贝优化，避免 `fork()` 时全盘拷贝物理内存。核心实现包括：在 `kalloc.c` 中基于物理地址下标建立带独立自旋锁的物理页引用计数账本（`refcnt`，严格区分 `freerange` 初始化、共享计数 `+1` 与归零回收，避免死锁与 Double Free）；利用 RISC-V PTE 软件保留位定义 `PTE_COW` 区分合租可写页与只读代码段；改造 `uvmcopy()` 实现零拷贝映射；在 `usertrap()` 中捕获 `scause == 15`（Store Page Fault）并保留 `sepc` 原样返回重跑指令，调用 `cowalloc()` 按需拷贝分家（含 `krefcnt == 1` 免拷贝优化）；同步改造 `copyout()` 堵住内核写入用户 COW 页的后门。

---

## 仓库说明

- 各实验的完整实现代码保存在对应的 Git 分支中（如 `util`、`syscall`、`pgtbl`、`traps`、`cow` 等）。
- 默认分支的 `README.md` 与 `docs/` 目录用于汇总整个课程的学习进度、原理梳理与实验报告。
