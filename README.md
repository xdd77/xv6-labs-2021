# xv6-labs-2021 学习记录

这是我的 **MIT 6.S081（Operating System Engineering, Fall 2021）** 学习仓库。

我按照课程官方安排逐步学习 xv6-riscv，通过动手完成各个内核实验，从第一性原理深入理解操作系统的进程管理、系统调用、虚拟内存、陷阱与中断、写时复制、线程切换与同步原语、网卡设备驱动（MMIO 与 DMA）、并发锁以及文件系统，并在实验笔记中记录底层内存布局、实现思路与踩坑调试过程。

- [MIT 6.S081 2021 课程主页](https://pdos.csail.mit.edu/6.S081/2021/)
- [课程安排（Schedule）](https://pdos.csail.mit.edu/6.S081/2021/schedule.html)
- [RISC-V 与 xv6 参考手册（Reference）](https://pdos.csail.mit.edu/6.S081/2021/reference.html)

---

## 学习进度

- [x] **Lab 1：Unix utilities**
- [x] **Lab 2：System calls** — [Lab 2 笔记 1（trace）](https://github.com/user-attachments/files/30769431/xv6_lab2_trace_notes_cn.docx) | [Lab 2 笔记 2（sysinfo）](https://github.com/user-attachments/files/30769430/xv6_Lab2_sysinfo_.docx)
- [x] **Lab 3：Page tables** — [Lab 3 笔记](https://github.com/user-attachments/files/30776201/xv6_Lab3_Page_tables_.docx)
- [x] **Lab 4：Traps** — [Lab 4 笔记](https://github.com/user-attachments/files/31552432/Traps.docx)
- [x] **Lab 5：Copy-on-write fork** — [Lab_COW_实验报告.md](https://github.com/user-attachments/files/36132260/Lab_COW_.md) | [Lec09_中断与设备驱动总结.md](https://github.com/user-attachments/files/36750077/Lec09_._.md)
- [x] **Lab 6：Multithreading** — [实验报告](./docs/lab6-thread/Lab_Multithreading_实验报告.md) | [Lec 11 进程切换与 GDB 实战](./docs/lab6-thread/Lec11_进程切换与调度_原理与GDB实战笔记.md) | [Lec 13 睡眠唤醒与进程生死](./docs/lab6-thread/Lec13_睡眠与唤醒_原理与进程生死全记录.md) | [交互动画（下载后浏览器打开）](./docs/lab6-thread/uthread_and_process_visualizer.html)
- [x] **Lab 7：Networking** — [实验报告](./docs/lab7-net/Lab_Networking_实验报告.md) | [Lec 09 中断与设备驱动原理](./docs/lab7-net/Lec09_中断与设备驱动_底层原理全记录.md) | [E1000 全景与 DMA 交互动画（下载后浏览器打开）](./docs/lab7-net/e1000_global_visualizer.html)
- [ ] **Lab 8：Locks**
- [ ] **Lab 9：File system**
- [ ] **Lab 10：mmap**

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

### Lab 6：Multithreading
结合 **Lec 11（线程切换与 GDB 单核实战）** 与 **Lec 13（`sleep`/`wakeup` 双锁接力与 `kill`→`exit(ZOMBIE)`→`wait(UNUSED)` 进程生死闭环）**，完成用户态协作式线程切换与 Linux POSIX 多线程并发三大实战（满分 60/60）：
- **Uthread（`user/uthread.c` & `uthread_switch.S`）**：深入区分只读代码区与各自私有栈帧布局，定义 14 个 callee-saved 寄存器 `struct context`（`ra, sp, s0~s11`）并实现汇编版 `thread_switch`；在 `thread_create()` 中初始化 `ra = func` 与向下生长的高地址栈顶 `sp = stack + STACK_SIZE`，并通过反汇编验证函数结尾 `8(sp)` 恢复 `$ra`、实现共用公共调度代码却沿各自 `$sp` 栈帧各回各家的底层机制。
- **Using threads（`notxv6/ph.c`）**：分析并发链表头插法导致节点覆盖脱链（`keys missing`）的竞态时序；以每个哈希桶一把互斥锁（`pthread_mutex_t locks[NBUCKET]`）替代全局大锁，实测双线程实现 `0 keys missing` 且写入吞吐提升 **1.55x**（无锁只读 `get` 提升 **2.01x**）。
- **Barrier（`notxv6/barrier.c`）**：基于 `pthread_mutex_t`、`pthread_cond_wait` 与 `pthread_cond_broadcast` 实现多轮齐步屏障，由末位到达线程在锁内完成 `bstate.round++`、`bstate.nthread = 0` 并广播唤醒，同时以局部变量 `cur_round` 配合 `while (cur_round == bstate.round)` 循环彻底防御 POSIX 虚假唤醒（Spurious Wakeup）。

### Lab 7：Networking
结合 **Lec 09（PLIC 外设中断、MMIO 寄存器与 DMA 原理）**，从第一性原理打通 CPU、物理内存 RAM 与 Intel E1000（82540EM）网卡芯片三大物理地盘的协作链路，在 `kernel/e1000.c` 中实现完整的网卡收发驱动并实测打通外网 DNS 解析：
- **底层硬件架构与数据结构**：理清 **MMIO（`0x40000000` 网卡控制寄存器 `regs[]`）** 与 **DMA（网卡绕过 CPU 直接读写 RAM）** 的分工边界；厘清共享描述符环 `tx_ring[16]` / `rx_ring[16]`（16B 硬件工单）、CPU 私藏底联 `tx_mbufs[16]` / `rx_mbufs[16]`（8B 指针）与散落堆页的 `struct mbuf` 实体之间的精确指向关系，以及发包 `TDH=TDT=0` vs 收包 `RDH=0, RDT=15` 的硬件防撞哨兵原理。
- **异步零拷贝发包（`e1000_transmit`）**：读取 `regs[E1000_TDT]` 并校验 `DD` 完工章，采用 **Lazy Freeing** 在绕圈复用时安全回收上一轮旧 `mbuf`；填入 `m->head`、`m->len`、`EOP|RS` 并清零 `status`，以 `__sync_synchronize()` 内存屏障防止乱序后再推进 `regs[E1000_TDT]` 敲门铃唤醒 DMA。
- **中断驱动多包收包（`e1000_recv`）**：在 `while (1)` 循环中沿 `(regs[E1000_RDT] + 1) % 16` 批量处理突发入包（`rxburst`），用 `mbufput` 补齐 DMA 写入长度、及时 `mbufalloc(0)` 补回新空碗并推进 `regs[E1000_RDT]`；严格遵循**先释放 `e1000_lock` 再调用 `net_rx(m)`** 避免 ARP 同步回复重入 `e1000_transmit()` 引发自死锁。

---

## 仓库说明

- 各实验的完整实现代码保存在对应的 Git 分支中（如 `util`、`syscall`、`pgtbl`、`traps`、`cow`、`thread`、`net` 等）。
- 默认分支的 `README.md` 与 `docs/` 目录用于汇总整个课程的学习进度、底层原理笔记与实验报告。
