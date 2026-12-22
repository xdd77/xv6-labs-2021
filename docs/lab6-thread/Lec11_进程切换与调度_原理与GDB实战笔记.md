# MIT 6.S081 进程切换与调度（Chapter 7 / Lec 11）：底层原理与 GDB 实战全记录

> **对应课程**：MIT 6.S081 Fall 2021 — Lecture 11 (Thread Switching) & xv6 Book Chapter 7 (Scheduling)  
> **涉及源码**：`kernel/proc.h`、`kernel/proc.c`、`kernel/swtch.S`、`kernel/trap.c`、`kernel/riscv.h`

---

## 一、从第一性原理看懂“上下文切换”

### 1.1 为什么要保存上下文（Context）？为什么连调度器也要存？
想象教室里只有 **1 张书桌（= 1 颗物理 CPU 核心）**，桌上只有 **1 台计算器（= CPU 芯片内唯一的一套物理寄存器）**，但有 **3 个角色** 要轮流坐在这张书桌上干活：
* **进程 3（同学 A）**：运行用户程序（如打印 `/`）
* **进程 4（同学 B）**：运行用户程序（如打印 `\`）
* **调度器 `scheduler()`（班长 / 叫号护士）**：拿着全班 64 个进程的花名册 `proc[64]`，决定下一个该谁上桌

如果离开书桌前不把计算器上的数字和做题进度抄下来：
1. **进程下桌不存档**：下一个进程一上桌就把 CPU 寄存器全覆盖了，原进程回来时彻底忘了算到哪一行、栈在哪，程序直接报废。
2. **班长（调度器）下桌不存档**：班长在 `for` 循环里刚扫到 **4 号进程** 并把书桌让给 4 号；如果班长不把自己的进度存进 `cpus[0].context`，等 100ms 后 4 号下桌时，班长坐回书桌就会忘掉自己刚扫到第几号（若每次都从 0 号重扫，排在后面的进程将永远饿死），甚至忘掉自己的栈和返回代码行号！

> **一句话本质**：**`struct context` 就是“游戏存档槽”**（占 112 字节，存 14 个寄存器）。谁暂时离开 CPU，就把当前寄存器存入自己的 `context`；谁重新坐上 CPU，就把自己 `context` 里的旧存档读回 CPU，实现无缝接力。

---

### 1.2 防忘总记忆卡：一次性分清 4 个高频概念

| 核心概念 | 通俗外号 | 物理存放位置 | 出场时机与核心职责 |
| :--- | :--- | :--- | :--- |
| **`trampoline`** | **跨河跳板代码页** | 用户页表与内核页表最高处同一虚拟地址 `0x3ffffff000` | **第 1 道门（用户态 ↔ 内核态）**：切换页表寄存器 `satp` 时充当桥梁，确保换表瞬间 `PC + 4` 不踩空 |
| **`trapframe`** | **用户门口寄存柜** | 每个进程独占 1 块 4KB 物理页（映射在 `0x3fffffe000`） | **第 1 道门（用户态 ↔ 内核态）**：保存/恢复 **全部 31 个用户通用寄存器** + 用户 `epc`，应对毫无预警的硬件中断 |
| **`context`** | **内核线程存档槽** | 直接嵌在 `struct proc` 和 `struct cpu` 结构体内部（112B） | **第 2 道门（内核态内部换线程）**：仅保存/恢复 **14 个内核寄存器（`ra, sp, s0~s11`）** |
| **`swtch`** | **灵魂互换传送门** | `kernel/swtch.S`（29 条汇编指令） | **第 2 道门（内核态内部换线程）**：把当前 CPU 的 14 个寄存器存入参数 1（`$a0`），把参数 2（`$a1`）的 14 个寄存器读入 CPU，执行 `ret` 瞬移！ |

```text
一次完整的“进程 A (用户态) ──► 进程 B (用户态)”经历的四段切换：
进程 A (用户态)
  ──① trampoline.S (存 31 个用户寄存器进 A->trapframe)──► 进程 A (内核态，踩着 A 的内核栈)
  ──② swtch.S      (存 14 个内核寄存器进 A->context)───► CPU 调度器线程 (踩着调度器栈)
  ──③ swtch.S      (读 14 个内核寄存器从 B->context)───► 进程 B (内核态，踩着 B 的内核栈)
  ──④ trampoline.S (读 31 个用户寄存器从 B->trapframe)──► 进程 B (用户态)
```

---

### 1.3 为什么 `context` 只存 14 个寄存器，不存 `a0~a7` 和 `t0~t6`？
* **原因在于 RISC-V 函数调用约定（Calling Convention）**：
  * `swtch(old, new)` 在 C 语言眼里只是一次**主动、有计划的普通函数调用**。
  * **`a0 ~ a7`（参数/返回值）** 和 **`t0 ~ t6`（临时草稿纸）** 属于 Caller-saved（调用者不指望它们在调用子函数后还保留原值，且调用子函数时本身就要覆盖 `a0`、`a1` 来传参）。
  * **`s0 ~ s11`（12 个长命局部变量，如 `scheduler` 里的循环指针 `p`、`c`）** + **`ra`（返回地址）** + **`sp`（栈顶指针）** 共 **14 个寄存器** 属于 Callee-saved（被调用者承诺原样归还）。
* 因此 `swtch.S` 只需保存并恢复这 14 个寄存器，线程醒来就能 100% 正常继续运行，切换开销直接减半！

---

### 1.4 为什么汇编里能直接写 `0(a0)`、`8(a0)`、`0(a1)`？
由两条基础规则共同决定：
1. **传参规则**：C 语言调用 `swtch(&old_ctx, &new_ctx)` 时，第 1 个参数（旧存档槽首地址）自动放入 **`a0`**，第 2 个参数（新存档槽首地址）自动放入 **`a1`**。
2. **结构体连续内存布局**：`struct context`（定义在 `kernel/proc.h` 开头）每个字段都是 `uint64`（8 字节），在内存中紧挨着排列：

```c
struct context {
  uint64 ra;   // 首地址 + 0   字节  ==> 汇编写作 0(a0)  或 0(a1)
  uint64 sp;   // 首地址 + 8   字节  ==> 汇编写作 8(a0)  或 8(a1)
  uint64 s0;   // 首地址 + 16  字节  ==> 汇编写作 16(a0) 或 16(a1)
  uint64 s1;   // 首地址 + 24  字节  ==> 汇编写作 24(a0) 或 24(a1)
  ...
  uint64 s11;  // 首地址 + 104 字节  ==> 汇编写作 104(a0) 或 104(a1)
};
```
汇编不认识 `->ra`、`->sp` 这种字段名，只认识“首地址 + 字节偏移”，所以 `sd ra, 0(a0)` 就是 C 语言的 `old->ra = ra`，`ld sp, 8(a1)` 就是 `sp = new->sp`！

---

## 二、调度系统全貌与核心源码剖析

### 2.1 全局函数配合闭环图

```mermaid
flowchart LR
    subgraph "送进程离开 CPU 的 3 个入口"
        Y["yield()<br/>时间片到 -> 设 RUNNABLE"]
        SL["sleep()<br/>等I/O事件 -> 设 SLEEPING"]
        EX["exit()<br/>进程结束 -> 设 ZOMBIE"]
    end

    Y --> SC["sched()<br/>4道安全安检 + 暂存 intena"]
    SL --> SC
    EX --> SC

    SC -- "swtch(&p->context, &c->context)" --> SCH["scheduler()<br/>叫号护士死循环：扫 proc[64]<br/>挑出 RUNNABLE -> 设 RUNNING"]

    SCH -- "swtch(&c->context, &p->context)<br/>情况 A：老进程" --> OLD["回到该进程上次停下的<br/>sched() 下一行继续原路返回"]
    SCH -- "swtch(&c->context, &p->context)<br/>情况 B：刚 fork 的新生儿" --> NEW["跳入预设的 forkret()<br/>释放 p->lock -> usertrapret()"]
```

* **`scheduler()` vs `sched()` vs `swtch()` 三者分工**：
  * **`scheduler()`（叫号护士 / 选人大脑）**：C 语言死循环，负责扫描 `proc[64]` **挑出下一个 `RUNNABLE` 进程**（方向：护士 $\rightarrow$ 进程）。
  * **`sched()`（离座安检门）**：进程因 `yield`/`sleep`/`exit` 准备下台前的统一收口，负责做 4 道安全检查并切回护士（方向：进程 $\rightarrow$ 护士）。
  * **`swtch()`（傻瓜传送门）**：不懂锁也不懂进程状态，纯粹靠掉包 `ra` 和 `sp` 再执行 `ret`，完成底层线程“魂穿”。

---

### 2.2 `sched()` 的 4 道安全安检与跨线程接力放锁

```c
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if(!holding(&p->lock))          // 安检 1：必须攥着 p->lock！（holding 返回1取反为0跳过；没拿锁为1触发 panic）
    panic("sched p->lock");
  if(mycpu()->noff != 1)          // 安检 2：手里只能拿 p->lock 这 1 把自旋锁！（拿着别的锁切走会导致全机死锁）
    panic("sched locks");
  if(p->state == RUNNING)         // 安检 3：状态必须已改为 RUNNABLE/SLEEPING/ZOMBIE，否则再也无人调度它
    panic("sched running");
  if(intr_get())                  // 安检 4：双保险确认本核中断处于关闭状态，防切栈中途被中断打爆
    panic("sched interruptible");

  intena = mycpu()->intena;              // 把本进程拿锁前的中断状态暂存到自己的内核栈上
  swtch(&p->context, &mycpu()->context); // 切去调度器！
  mycpu()->intena = intena;              // 将来醒来时（哪怕换了 CPU 核），恢复原本的 intena
}
```

> **核心难点：为什么 `p->lock` 要在 `yield()` 里由进程拿，却在 `scheduler()` 里由调度器放（跨线程交接锁）？**  
> 假如进程 A 在调 `swtch()` **之前**就释放了 `A->lock`：此时 `A->state` 已经是 `RUNNABLE`，但 **CPU 核 0 还没切完栈，脚下还踩着进程 A 的 4KB 内核栈**！另一颗 CPU 核 1 瞬间就能抢走 A 并踩上同一块内核栈，两颗核同时写一块栈直接炸机！  
> 因此核 0 必须死死攥着 `A->lock`，直到 `swtch()` 把栈彻底换成调度器栈之后，才由调度器安全释放 `A->lock`。

---

### 2.3 `myproc()` 防“跨核搬家”与 `sleep()` 防“丢失唤醒”

1. **为什么 `myproc()` 读 `cpuid()` 时必须先 `push_off()` 关中断？（7.4 节）**
   * 若不关中断：进程 A 在 **核 0** 刚读出 `id = 0`，突然时钟中断触发 `yield()` 把进程 A 切走，随后调度器将 A 唤醒在 **核 1** 上（此时核 0 已换上进程 B）。A 接着查 `cpus[0].proc` 就会误把进程 B 当成自己！
   * 关中断读出 `p` 后即可立刻 `pop_off()`，因为即使随后搬家到核 1，进程 A 自己的结构体指针 `p` 永远不变。

2. **为什么 `sleep(chan, lk)` 能根治“丢失的唤醒（Lost Wakeup）”？（7.5 ~ 7.6 节）**
   * `lk` 是**业务数据锁**（如管道“饮水机锁”），`p->lock` 是**进程状态锁**（“卧室门锁”）。
   * 若先在外面放掉 `lk` 再调 `sleep`，在“放锁”与“躺下改 `SLEEPING`”之间的 1 纳秒缝隙里，生产者可能抢先灌水并喊完 `wakeup()` 扑空离开，导致消费者永久睡死。
   * xv6 采用**攀岩换手**：带着 `lk` 进 `sleep` $\rightarrow$ **左手先抓牢 `acquire(&p->lock)` $\rightarrow$ 右手再松开 `release(lk)`**。即使生产者立刻拿到 `lk` 调 `wakeup`，也会被 `p->lock` 挡在卧室门外，直到消费者稳稳设好 `SLEEPING` 切入调度器放开 `p->lock` 后，才能进门精准唤醒！
   * 同时，`sleep()` 外层必须用 **`while (条件)`** 而不能用 `if`，因为 `wakeup()` 会广播叫醒所有等同一暗号的进程，后抢到锁的进程从 `sleep()` 那一行往下走时，必须靠 `while` 回头重检条件。

---

## 三、GDB 单核（`CPUS=1`）进程切换显微镜实战全记录（Lec 11.5）

### 3.1 实验环境准备与 GDB 常用命令速查

**演示程序 `user/spin.c`**（`fork` 出父子两个死循环进程，在单核 CPU 上交替打印 `\` 和 `/`）：
```c
#include "kernel/types.h"
#include "user/user.h"

int main(int argc, char *argv[]) {
  int pid = fork();
  char c = (pid == 0) ? '/' : '\\';
  for(int i = 0; ; i++){
    if((i % 1000000) == 0)
      write(2, &c, 1);
  }
  exit(0);
}
```
* **终端 1 启动单核调试**：`make CPUS=1 qemu-gdb`
* **终端 2 连接 GDB**：`gdb-multiarch kernel/kernel`

| GDB 命令 | 英文全称 | 作用说明 |
| :--- | :--- | :--- |
| `b 函数名` | **b**reakpoint | 在指定函数入口打刹车断点（如 `b yield`、`b swtch`） |
| `c` | **c**ontinue | 松开刹车继续运行，直到撞上下一个断点 |
| `n` | **n**ext | 单步执行 1 行 C 代码 |
| `si N` | **s**tep **i**nstruction | 单步执行 `N` 条底层汇编指令（跟踪 `swtch.S` 神器） |
| `p 表达式` / `p/x $寄存器` | **p**rint | 打印 C 变量值，`/x` 按十六进制打印寄存器（如 `p/x $ra`） |
| `x/30i $pc` | e**x**amine | 从当前 `$pc` 开始反汇编查看接下来 30 条机器指令 |
| `bt` | **b**ack**t**race | 查看当前函数调用栈链条 |

---

### 3.2 真实 GDB 调试终端完整实录

```text
(gdb) c
Continuing.
^C
Program received signal SIGINT, Interrupt.
0x0000000080005e90 in uartstart () at kernel/uart.c:141
141         if(uart_tx_w == uart_tx_r){
(gdb) b yield
Breakpoint 1 at 0x800014c8: file kernel/proc.c, line 497.
(gdb) c
Continuing.

Breakpoint 1, yield () at kernel/proc.c:497
497     {
(gdb) n
498       struct proc *p = myproc();
(gdb) bt
#0  yield () at kernel/proc.c:498
#1  0x0000000080001d20 in usertrap () at kernel/trap.c:81
#2  0x0000000000000044 in ?? ()
(gdb) p cpus[0].proc->pid
$1 = 4
(gdb) p cpus[0].proc->name
$2 = "spin", '\000' <repeats 11 times>
(gdb) b swtch
Breakpoint 2 at 0x80001a02
(gdb) c
Continuing.

Breakpoint 2, 0x0000000080001a02 in swtch ()
=> 0x0000000080001a02 <swtch+0>:        23 30 15 00     sd    ra,0(a0)
(gdb) p/x $a0
$3 = 0x80009918
(gdb) p/x $a1
$4 = 0x80009088
(gdb) p/x $ra
$5 = 0x8000146e
(gdb) p/x $sp
$6 = 0x3fffff7f90
(gdb) x/30i $pc
=> 0x80001a02 <swtch>:          sd      ra,0(a0)
   0x80001a06 <swtch+4>:        sd      sp,8(a0)
   0x80001a0a <swtch+8>:        sd      s0,16(a0)
   ...
   0x80001a32 <swtch+48>:       sd      s11,104(a0)
   0x80001a36 <swtch+52>:       ld      ra,0(a1)
   0x80001a3a <swtch+56>:       ld      sp,8(a1)
   0x80001a3e <swtch+60>:       ld      s0,16(a1)
   ...
   0x80001a66 <swtch+100>:      ld      s11,104(a1)
(gdb) p/x cpus[0].context
$7 = {ra = 0x800013ca, sp = 0x8001f0e0, s0 = 0x8001f120,
  s1 = 0x800098b8, s2 = 0x8000ee80, s3 = 0x3,
  s4 = 0x80009050, s5 = 0x80009088, s6 = 0x4, s7 = 0x0,
  s8 = 0x0, s9 = 0x0, s10 = 0x0, s11 = 0x0}
(gdb) si 16
0x0000000080001a3e in swtch ()
=> 0x0000000080001a3e <swtch+60>:       80 69   ld      s0,16(a1)
(gdb) p/x $ra
$8 = 0x800013ca
(gdb) p/x $sp
$9 = 0x8001f0e0
(gdb) si 13
scheduler () at kernel/proc.c:460
460             c->proc = 0;
(gdb) c
Continuing.

Breakpoint 2, 0x0000000080001a02 in swtch ()
=> 0x0000000080001a02 <swtch+0>:        23 30 15 00     sd    ra,0(a0)
(gdb) p cpus[0].proc->pid
$10 = 3
(gdb) p/x $a0
$11 = 0x80009088
(gdb) p/x $a1
$12 = 0x800097b0
(gdb) si 29
r_tp () at kernel/riscv.h:308
308       asm volatile("mv %0, tp" : "=r" (x) );
```

---

### 3.3 五幕逐行源码对照精讲（把 `$1 ~ $12` 全部串成闭环）

#### 第 1 幕：启动与 `Ctrl + C` 抓包
* QEMU 启动运行 `spin` 后，`fork()` 产生 **父进程（`pid = 3`）** 与 **子进程（`pid = 4`）**。
* 手动按下 `Ctrl + C` 暂停时，恰好停在 `kernel/uart.c:141` 的 `uartstart()` 中，说明被打断那一微秒某个 `spin` 进程正通过 `write()` 调用串口驱动往屏幕发字符。

#### 第 2 幕：时钟中断触发 —— 4 号进程进入 `yield()`（对应 `$1`、`$2`）
* 100ms 定时器中断到来，跳入 `kernel/trap.c:81` 的 `usertrap()`：
  ```c
  if(which_dev == 2)
    yield();          // bt 中的 #1 帧
  ```
* 通过 `cpus[0].proc->pid`（`$1 = 4`）和 `name`（`$2 = "spin"`）确认：**当前正准备让出 CPU 的是 4 号进程**。

#### 第 3 幕：第 1 次 `swtch` —— 4 号下桌存档，班长 `scheduler` 上桌读档（对应 `$3 ~ $9`）
4 号进程在 `yield()` 中将状态改为 `RUNNABLE`，进入 `sched()` 调用 `swtch(&p->context, &mycpu()->context)`：
1. **进门前证件照**：
   * **`$a0 = 0x80009918`**（`$3`）：下桌人 **4 号进程的存档槽**（位于内核全局数组 `proc[4].context`）；
   * **`$a1 = 0x80009088`**（`$4`）：上桌人 **班长调度器的存档槽**（位于内核全局数组 `cpus[0].context`）；
   * **`$ra = 0x8000146e`**（`$5`）：4 号进程在 `sched()` 中 `swtch` 下一行的返回地址；
   * **`$sp = 0x3fffff7f90`**（`$6`）：4 号进程位于内核页表最高处那块 4KB 专属内核栈的栈顶。
2. **开盒查看班长袋子（`$7`）**：
   * `cpus[0].context` 里早已躺着 `ra = 0x800013ca`、`sp = 0x8001f0e0` —— 这是 **100ms 前**班长在 `scheduler()` 第 458 行调用 `swtch(&c->context, &p->context)` 把 4 号送上桌时，班长自己存进去的！
3. **执行 `si 16` + `si 13`（共 29 条汇编指令）**：
   * `si 16` 跑完 **14 条 `sd`**（把 4 号进程存入 `0x80009918`）+ **`ld ra, 0(a1)` 和 `ld sp, 8(a1)`**：此时再查 `$ra`（`$8 = 0x800013ca`）和 `$sp`（`$9 = 0x8001f0e0`），已经被掉包成班长的代码地址和班长栈！
   * `si 13` 跑完 **12 条 `ld s0~s11` + 最后 1 条 `ret`**：CPU 跳转到 `$ra (0x800013ca)`，**精准落入 `scheduler()` 第 460 行 `c->proc = 0;`！**

#### 第 4 幕：班长 `scheduler()` 摘牌、放锁、挑中 3 号进程
在 `scheduler()` 第 460 行按 `c` 后，班长执行：
```c
    for(p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if(p->state == RUNNABLE) {
        p->state = RUNNING;                  // ④ 将 3 号进程设为 RUNNING
        c->proc = p;                         // ⑤ 书桌姓名牌挂上 3 号进程！
        swtch(&c->context, &p->context);     // ⑥ 再次触发 swtch 断点！

        c->proc = 0;       // ① 刚才从这里起步：擦除 4 号进程的姓名牌
      }
      release(&p->lock);   // ② 替刚下台的 4 号进程释放 p->lock
    }                      // ③ 循环继续往后找，挑中处于 RUNNABLE 的 3 号进程！
```

#### 第 5 幕：第 2 次 `swtch` —— 班长下桌存档，3 号进程读档复活（对应 `$10 ~ $12`）
第二次停在 `swtch` 入口时：
* `cpus[0].proc->pid` 为 **`$10 = 3`**：证明班长已将当前运行进程切换为 **3 号进程**！
* **参数位置发生精妙互换**：
  * **`$a0 = 0x80009088`**（`$11`）：**班长袋子地址不变**（单核只有 1 个班长 `cpus[0]`），但因为这次**班长是下桌的人**，所以从上次的 `$a1` 换到了 **`$a0`**！
  * **`$a1 = 0x800097b0`**（`$12`）：**上桌人变成了 3 号进程的袋子**（注意它与 4 号袋子 `0x80009918` 相差 `0x168 = 360` 字节，正好是 `proc[]` 数组里紧挨着的前一格 `proc[3]`！而 `swtch` 代码地址 `0x80001a02` 不变，是因为所有进程在内核态共用同一张内核页表）。
* 执行 **`si 29`** 跑完整个 `swtch` 后，`ret` 跳回 **3 号进程上次停在 `sched()` 里 `swtch` 的下一行**：
  ```c
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;   // mycpu() 内联展开的第一条指令正是 r_tp() (kernel/riscv.h:308)！
  ```
  至此，CPU 从 **4 号进程 $\rightarrow$ 调度器班长 $\rightarrow$ 3 号进程** 完成了一次毫厘不差的完整上下文切换闭环！
