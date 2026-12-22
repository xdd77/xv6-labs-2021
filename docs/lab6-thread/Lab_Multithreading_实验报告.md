# MIT 6.S081 Lab 6: Multithreading（多线程）超详细底层原理与防忘全解

> **对应分支**：`thread`（MIT 6.S081 Fall 2021 — Lab: Multithreading）  
> **前置理论**：Lec 10（多核与拆锁）+ Lec 11（线程切换 `swtch`）+ Lec 13（`sleep` & `wakeup`）  
> **修改文件**：`user/uthread.c`、`user/uthread_switch.S`、`notxv6/ph.c`、`notxv6/barrier.c`、`answers-thread.txt`  
> **验收成绩**：**60 / 60（全项一次满分通关 ✅）**  
> **配套交互动画**：[uthread_and_process_visualizer.html](./uthread_and_process_visualizer.html)

---

## 一、实验全景总览

本实验包含 **3 个递进式任务**，恰好把操作系统并发最核心的三根支柱（**上下文切换、细粒度互斥锁、条件变量同步**）全部落地成了亲手写的代码：

| 任务 | 修改文件 | 运行环境 | 考察核心 | 实测验收 |
| :--- | :--- | :--- | :--- | :--- |
| **任务 1：`Uthread`**<br/>用户态线程切换 | `user/uthread.c`<br/>`user/uthread_switch.S` | xv6 QEMU 内<br/>（`$ uthread`） | 进程内存布局、栈帧原理、14 寄存器 `context` 存档、汇编 `sd`/`ld`/`ret` 魂穿 | `uthread: OK` ✅ |
| **任务 2：`Using threads`**<br/>并发哈希表拆锁 | `notxv6/ph.c`<br/>`answers-thread.txt` | Linux/WSL2 宿主机<br/>（`./ph 1` & `./ph 2`） | 链表头插法竞态分析、细粒度桶锁 `locks[NBUCKET]` 多核提速 | `ph_safe: OK` ✅<br/>`ph_fast: OK` ✅ |
| **任务 3：`Barrier`**<br/>多线程起跑线屏障 | `notxv6/barrier.c` | Linux/WSL2 宿主机<br/>（`./barrier 2`） | Linux `pthread` 条件变量（用户态版 `sleep`/`wakeup`）、防虚假唤醒 | `barrier: OK` ✅ |

---

## 二、任务 1：`Uthread`（用户态线程切换）—— 从零讲透所有底层原理

> 这一节是整个实验最容易将来回看发懵的地方，所以下面把**内存布局、寄存器物理位置、栈帧抽屉、`ra`/`sp` 变化慢镜头、真实反汇编铁证**全部展开写死，保证半年后回看照样一秒秒懂！

### 2.1 先立住最基础的物理常识：全电脑有【3 个完全不同的地方】

千万不要把“代码”、“栈”、“寄存器”混成一团！运行 `./uthread` 时，物理上分得清清楚楚：

1. **CPU 芯片里的硬件寄存器（全 CPU 只有唯一 1 套，不在内存栈里！）**：
   * **`$pc`**：眼睛正盯着**代码区（书本）**的哪一行指令；
   * **`$ra`（Return Address）**：纸条寄存器，写着“执行 `ret` 时下一拍该跳去**代码区**的哪一页”；
   * **`$sp`（Stack Pointer）**：手指头寄存器，写着“我现在正按在**内存栈（草稿纸）**的哪一行”；
   * **`$s0 ~ $s11`**：12 个长命临时格（注：在 RISC-V 里 **`$s0` 和帧指针 `fp` 是同一个寄存器的两个外号**！）；
   * **`$a0`、`$a1`**：传参专用盘——C 语言调函数时，**第 1 个参数自动装进 `$a0`，第 2 个参数自动装进 `$a1`**。
2. **内存里的“代码区（Text 段）” = 挂在墙上唯一 1 份只读公共菜谱**：
   * 编译好的所有机器指令（`main`、`thread_a`、`thread_b`、`thread_yield`、`thread_schedule`、`thread_switch`）按地址排在这里，只读不动；
   * 不管是 `thread_a`、`thread_b` 还是 `thread_c`，调 `thread_schedule()` 时看的都是**墙上这唯一的一份代码**！
3. **内存里的“数据区 & 栈” = 每个线程各自端在手里的私人案板（草稿纸）**：
   * **物理上栈里没有寄存器！** 栈只是一块普通的 8192 字节 `char` 数组内存；
   * 函数跑起来时，会把**局部变量**（如 `int i`）和**当时 CPU 寄存器里数字的“复印件”**（如 `$ra`、`$s0` 的值）暂时抄写到这块内存里保存。

```text
低地址 0x0000
┌────────────────────────────────────────────────────────────────┐
│ ① 代码区（Text 段）── 只读！全程序只有【唯一 1 份公共菜谱】！      │
│      0x0800: main()                                            │
│      0x1000: thread_a()       0x1200: thread_b()               │
│      0x2000: thread_yield()   0x2020: thread_schedule()        │
│      0x2060: thread_switch()                                   │
├────────────────────────────────────────────────────────────────┤
│ ② 全局数据区（Data / BSS 段）── 存放 all_thread[0..3] 数组       │
│      all_thread[0]：给 main 主线程占的“一次性接盘侠”             │
│      all_thread[1]：thread_a（含私有 stack[8192] + context）    │
│      all_thread[2]：thread_b（含私有 stack[8192] + context）    │
│      all_thread[3]：thread_c（含私有 stack[8192] + context）    │
├────────────────────────────────────────────────────────────────┤
│ ③ 堆（Heap） & ④ 主线程默认栈（main 启动时使用的栈）             │
└────────────────────────────────────────────────────────────────┘
高地址
```

---

### 2.2 同进程多线程 vs 多独立进程：内存空间和栈帧怎么安排？

| 对比维度 | 同进程内多线程（如今天的 `uthread`） | 多个独立进程（如 xv6 里的 `shell` vs `cat`） |
| :--- | :--- | :--- |
| **页表与隔离** | **合租 1 间大房子**：共用 1 张页表、共用代码和全局变量；切换线程时 **`satp` 纹丝不动**，极快！ | **每人住 1 栋独栋别墅**：各自独立 `p->pagetable`；跨进程回用户态必须改 **`satp` 换页表**！ |
| **用户栈怎么隔离** | 在同一张页表里，靠全局数组 `all_thread[4]` 硬切出 **4 块虚拟地址互不重叠**的 8KB 区域（如 `a` 在 `0x4000~0x5FFF`，`b` 在 `0x6000~0x7FFF`） | 进程 3 和进程 4 的用户栈虚拟地址**可以都叫 `0x3000`**，但经各自页表翻译后落在**物理内存条（RAM）上完全不同的物理页**！ |
| **有没有内核栈** | 跑在用户态，只用自己的 8KB 用户栈 | 每个进程除用户栈外，还独占一块 **4KB 内核栈 `p->kstack`**，一进系统调用/中断 `$sp` 就切过去 |
| **需要加锁吗** | 单核协作式主动 `thread_yield()`，**无并发冲突、不用锁** | 多核并发 + 时钟抢占，必须靠 `p->lock` 跨线程接力保护 |

---

### 2.3 C 语言结构详解：`all_thread`、`t`、`struct context context`、`memset` 避坑

```c
// ① 小盒子图纸（14 个 uint64 = 112 字节）
struct context {
  uint64 ra;   // 偏移 +0
  uint64 sp;   // 偏移 +8
  uint64 s0;   // 偏移 +16 (s0 就是帧指针 fp 的别名！)
  uint64 s1;   // 偏移 +24
  ...
  uint64 s11;  // 偏移 +104
};

// ② 大盒子图纸（共 8312 字节）
struct thread {
  char           stack[STACK_SIZE]; // [0 ... 8191]    成员 1：8192 字节私有栈数组
  int            state;             // [8192 ... 8199] 成员 2：状态 (FREE/RUNNING/RUNNABLE) + 4B 对齐填充
  struct context context;           // [8200 ... 8311] 成员 3：嵌套在里面的 112B 小结构体！
  // ▲ 类型名      ▲ 变量名（习惯跟类型同名，其实叫 ctx/regs 也行）
};

struct thread all_thread[MAX_THREAD]; // 全局数组：宿舍楼的 4 个房间（0号main，1号a，2号b，3号c）
```

* **`t` 是啥？**：没有任何神秘含义，就是临时指针变量（`thread` 首字母，像 `for` 里的 `i` 一样当手指头指着 4 个房间里的某一个）。
* **为什么 `thread_init()` 要让 `main` 占掉 `all_thread[0]`？**
  `main()` 第一次调 `thread_schedule()` -> `thread_switch` 时，前 14 条 `sd` 指令必须把 `main` 的寄存器倒进一块合法内存（如果是空指针 `0` 当场崩溃）。`all_thread[0]` 就是给 `main` 准备的“一次性寄存器垃圾桶”，且它的 `state` 永远停在 `RUNNING`（不改 `RUNNABLE`），从此再也不会切回 `main`。
* **⚠️ 实战排坑：`memset` 必须写 `&t->context`，绝不能写 `t->stack`！**
  * `stack` 是数组，写 `t->stack` 指向偏移 `0`（栈最底下 112 字节），写错就没清到位于偏移 `8200` 的 `context`；
  * `context` 是结构体成员，必须加取地址符 **`&`** 写成 **`memset(&t->context, 0, sizeof(t->context));`**，才能精准把 112 字节的 `context` 盒刷成全 0！

---

### 2.4 栈帧（Stack Frame）逐字节解剖：为什么减 16？为什么第 8 字节取返回地址？为什么不爆栈？

#### 问题 A：为什么 `thread_create` 里 `sp` 必须写 `(uint64)(t->stack + STACK_SIZE)`？
因为 **C 数组名 `t->stack` 是 1 楼地板（最低地址 `0x4000`），而 RISC-V CPU 压栈永远是做减法（从天花板往下挖）！**
```text
高地址 0x6000  ◄── t->stack + STACK_SIZE（天花板！）✅ sp 必须站这里！
       │   ↓   进函数先做减法：addi sp, sp, -16 ──► 变成 0x5FF0，稳稳落在自己 8KB 地盘内！
       │   ↓   【属于该线程的合法空间：0x4000 ~ 0x5FFF】
低地址 0x4000  ◄── t->stack（数组开头 = 1 楼地板！）❌ 站这里一减 16 就砸穿地板踩烂隔壁内存！
```
*(注：RISC-V 是“先减 `$sp`，再写数据”，所以指着 `0x6000` 不会往 `0x6000` 写任何字节，最大写入地址正好是 `0x5FFF = stack[8191]`，严丝合缝！)*

#### 问题 B：为什么进函数先减 16？为什么每个返回地址不会覆盖？为什么去第 8 字节读返回地址？
1. **为什么总是减 16 的倍数？**：RISC-V ABI 强制规定 `$sp` 必须 **16 字节对齐**；而且 1 个 64 位地址占 **8 字节**，16 字节正好切成**上下两个 8 字节抽屉**！
2. **每嵌套一层函数，往下新盖一层 16 字节新楼层，绝不互相覆盖！**
   看 `thread_a` $\rightarrow$ `thread_yield` $\rightarrow$ `thread_schedule` 在 `a` 的栈上垒出的 **48 字节（3 层栈帧）逐字节地图**：

```text
高地址 0x6000 ──────────────────────────────────────────── (天花板)
       0x5FF8 ~ 0x5FFF (8B) │ [保存值]                     │
       0x5FF0 ~ 0x5FF7 (8B) │ [thread_a 的局部变量 i = 0]  │ ── 栈帧 1 (0x5FF0 ~ 0x5FFF)：归 thread_a 专用
       ─────────────────────┼──────────────────────────────┤
       0x5FE8 ~ 0x5FEF (8B) │ [返回页码：0x1044 (回a循环)]  │ ◄── 8(sp) = fp - 8！（呼应 Lab 4 backtrace!）
       0x5FE0 ~ 0x5FE7 (8B) │ [旧 $s0 / fp]                │ ◄── 0(sp) = fp - 16！── 栈帧 2：归 yield 专用
       ─────────────────────┼──────────────────────────────┤
       0x5FD8 ~ 0x5FDF (8B) │ [返回页码：0x2018 (回yield})] │ ◄── 8(sp) = 0x5FD0 + 8 = 0x5FD8！
低地址 0x5FD0 ~ 0x5FD7 (8B) │ [旧 $s0 / fp]                │ ◄── 此时 $sp = 0x5FD0 ── 栈帧 3：归 schedule 专用
```

3. **为什么进 `thread_switch.S` 时 `$sp` 停在 `0x5FD0` 不再往下减 16？**
   因为手写的 `thread_switch.S` 是纯汇编叶子函数（无局部变量、不再调别的函数），不需要划新栈帧！
4. **为什么返回 `thread_a` 后 `$sp` 停在 `0x5FF0` 不退回 `0x6000`，且循环 100 次每次切走 `sp` 都还是 `0x5FD0`？**
   * 因为 **`thread_a()` 自己还没跑完**，它的栈帧 1（`0x5FF0 ~ 0x5FFF`，桌上正放着 `i`）绝对不能拆！
   * 每一轮循环调 `yield -> schedule` 时向下借用 `0x5FE0`、`0x5FD0`，切回来函数返回时立刻**拆栈帧退房**回 `0x5FF0`；下一轮（`i = 1, 2, ... 99`）**反复复用同一段 `0x5FF0 ↔ 0x5FD0` 内存**，所以 8KB 栈跑一万轮也不会溢出！

---

### 2.5 `thread_switch` 参数加法题 + “为什么 `a`、`b` 的 `ra` 都是同一个地址却各回各家？”

#### 1. `thread_switch(参数1, 参数2)` 怎么用小学加法对应上结构体？
```c
thread_switch((uint64)&旧线程->context, (uint64)&新线程->context);
//             ▲ 装进 $a0（负责 sd 存入旧现场）  ▲ 装进 $a1（负责 ld 读出新现场）
```
假设 `&a->context = 0x8000`（装进 `$a0`）：
* **`sd ra, 0(a0)`** = 把 CPU 芯片里 `$ra` 存入 `0x8000 + 0 = 0x8000`（正好是 **`a->context.ra`**）！
* **`sd sp, 8(a0)`** = 把 CPU 芯片里 `$sp` 存入 `0x8000 + 8 = 0x8008`（正好是 **`a->context.sp`**）！
* **⚠️ 重要认知**：平时线程正常跑代码时，改变的是 CPU 芯片里的真寄存器和栈帧；内存里的 **`a->context` 和 `b->context` 平时完全不变**，**只在执行 `thread_switch` 的 `sd` 那一瞬间才会被覆写更新**！

#### 2. 带具体地址的 3 幕慢镜头（看透 `0x1000` $\rightarrow$ `0x2050` 与“大括号 `}` 的真相”！）
* **🎬 第 1 幕（首次切进 `thread_a`）**：
  开局 `thread_create(thread_a)` 伪造了 `a->context = {ra: 0x1000, sp: 0x6000}`。`main` 调 `thread_switch`：`ld` 把 `0x1000` 和 `0x6000` 装进 CPU，`ret` 跳到 `0x1000`（`thread_a` 第 1 行），开跑并打印 `i = 0`。
* **🎬 第 2 幕（首次切走 `thread_a` 给 `thread_b`）**：
  `thread_a` $\rightarrow$ `thread_yield`（往 `a` 栈压纸条 `0x1044`） $\rightarrow$ `thread_schedule`（往 `a` 栈压纸条 `0x2018`） $\rightarrow$ 执行 **`call thread_switch(&a->context, &b->context)`**！
  * **🔥 硬件自动动作**：执行 `call thread_switch` 时，CPU 硬件自动把下一行地址 **`0x2050`**（`thread_schedule` 结尾 `}` 的收尾汇编）写进 `$ra`！
  * `sd ra, 0(a0)` 把 **`0x2050`** 覆写进 `a->context.ra`（覆盖了开局的 `0x1000`！），`sd sp, 8(a0)` 把 **`0x5FD0`** 存入 `a->context.sp`！
  * 紧接着 `ld` 读入 `b->context`，切去跑 `thread_b`。稍后 `b` 也跑完 `i = 0` 走同一份公共代码 `thread_schedule` 暂停，所以 **`b->context.ra` 也变成了同一个 `0x2050`**，但 **`b->context.sp` 是 `0x7FD0`（指着 `b` 自己的栈，里面压着回 `thread_b` 的 `0x1244`！）**。
* **🎬 第 3 幕（切回 `thread_a`：空大括号 `}` 怎么一路捡纸条回家？）**：
  `ld` 从 `a->context` 恢复 `$ra = 0x2050`、`$sp = 0x5FD0` ──► `ret` 跳到公共代码区 **`0x2050`**！
  **为什么 C 语言里 `thread_switch` 后面明明只剩 `}` 也能退回去？** 看你自己机器编译出的 **`user/_uthread` 真实反汇编铁证**：
  ```asm
  # thread_schedule() 末尾真实的收尾汇编（你的真实编译输出！）：
  aa:  jalr 888(ra)     # call thread_switch（硬件把下一行 0xae 写进 $ra！）
  ae:  ld   ra, 8(sp)   # 👈 C 里的空大括号 } 真身！低头从当前 $sp+8 读出回 thread_yield 的地址！
  b0:  ld   s0, 0(sp)   #    恢复旧 fp ($s0)
  b2:  addi sp, sp, 16  #    拆掉栈帧 3
  b4:  ret              #    退回 thread_yield 结尾 (0x130) -> 再从 8(sp) 读出 0x1be 退回 thread_a 的 i++！
  ```
  **一句话顿悟**：**所有线程共用墙上同一页只读菜谱（`0xae`），但切回 `a` 时 `$sp` 换成了 `a` 的案板（里面抄着 `thread_a`），切回 `b` 时 `$sp` 换成了 `b` 的案板（里面抄着 `thread_b`）——照着同一行代码读各自案板上的返回页码，就自然各回各家！**

---

### 2.6 任务 1 完整验收代码

#### `user/uthread.c`（关键修改 3 处）
```c
struct context {
  uint64 ra;
  uint64 sp;
  uint64 s0, s1, s2, s3, s4, s5, s6, s7, s8, s9, s10, s11;
};

struct thread {
  char           stack[STACK_SIZE]; /* the thread's stack */
  int            state;             /* FREE, RUNNING, RUNNABLE */
  struct context context;           /* 14 个寄存器存档盒 */
};

// thread_schedule() 内（注意：必须先更新 current_thread = next_thread 再切走，否则新线程上台读错自己！）：
thread_switch((uint64)&t->context, (uint64)&next_thread->context);

// thread_create() 内：
memset(&t->context, 0, sizeof(t->context));
t->context.ra = (uint64)func;
t->context.sp = (uint64)(t->stack + STACK_SIZE);
```

#### `user/uthread_switch.S`
```asm
	.text
	.globl thread_switch
thread_switch:
	sd ra, 0(a0)
	sd sp, 8(a0)
	sd s0, 16(a0)
	sd s1, 24(a0)
	sd s2, 32(a0)
	sd s3, 40(a0)
	sd s4, 48(a0)
	sd s5, 56(a0)
	sd s6, 64(a0)
	sd s7, 72(a0)
	sd s8, 80(a0)
	sd s9, 88(a0)
	sd s10, 96(a0)
	sd s11, 104(a0)

	ld ra, 0(a1)
	ld sp, 8(a1)
	ld s0, 16(a1)
	ld s1, 24(a1)
	ld s2, 32(a1)
	ld s3, 40(a1)
	ld s4, 48(a1)
	ld s5, 56(a1)
	ld s6, 64(a1)
	ld s7, 72(a1)
	ld s8, 80(a1)
	ld s9, 88(a1)
	ld s10, 96(a1)
	ld s11, 104(a1)

	ret
```

---

## 三、任务 2：`Using threads`（`notxv6/ph.c` 多线程哈希表）

### 3.1 文件在哪？为什么叫 `notxv6/`？
位置在 `~/xv6-labs-2021/notxv6/ph.c`（与 `kernel/`、`user/` 平级）。它**不是跑在 xv6 里，而是直接跑在 Ubuntu/WSL2 宿主机上的标准 Linux 多线程 C 程序**（编译时加 `-pthread` 链接 Linux 线程库）。

### 3.2 为什么 2 线程不加锁会丢 key？（`answers-thread.txt` 核心原理）
`ph.c` 有 `NBUCKET = 5` 个桶（`struct entry *table[5]`），每条链表用头插法 `insert(key, value, &table[i], table[i])` 插入。当 2 个线程同时往**同一个桶 `i`**（原表头为 `X`）插入 `k1` 和 `k2` 时：

```text
线程 1 (CPU 0，插入 k1 -> 节点 e1)            线程 2 (CPU 1，插入 k2 -> 节点 e2)
────────────────────────────────────         ────────────────────────────────────
① 查重没找到，读到旧表头 table[i] == X        ① 同时查重没找到，也读到旧表头 table[i] == X
② insert：e1->next = X; table[i] = e1
   (链表变为：table[i] -> e1 -> X)
                                             ② insert：e2->next = X; table[i] = e2 💥
                                                (链表被覆盖为：table[i] -> e2 -> X！)
```
结果：**节点 `e1`（`k1`）直接脱链失踪**，后续 `get` 报 **`keys missing`**！

### 3.3 四个必须记住的设计原因
1. **为什么建 5 把桶锁 `locks[NBUCKET]`，绝不能只建 1 把全局锁？**
   1 把全局锁会让两个线程哪怕操作不同桶（如 0 号桶 vs 3 号桶）也互相排队干等，双核退化成单核，**`ph_fast`（要求 $\ge 1.25\times$ 提速）必挂**；每个桶 1 把专属锁，不同桶间 100% 真并行！
2. **为什么锁必须包住整个 `put()`（`for` 查找 + `insert`），不能只锁 `insert()`？**
   因为 `table[i]` 参数是在进 `insert()` 之前就已经在 `put()` 里读出来的，且不包住 `for` 循环会导致两个线程把同一个 key 重复插两次或读到半截链表。
3. **为什么 `pthread_mutex_init` 必须写在 `main()` 的 `t0 = now()` 和 `pthread_create` 之前？**
   下面一执行 `pthread_create(..., put_thread, ...)`，子线程瞬间就冲进 `put()` 抢锁了，必须先装好锁才能发车；且放在 `t0 = now()` 前不干扰测速！
4. **为什么 `get()` 可以不加锁？**
   `main()` 先用 `pthread_join` 等所有 `put` 线程**彻底全部结束**后，才启动 `get` 线程纯只读查询——无写者并发，纯只读天生安全且能跑满 2 倍读速度！

### 3.4 完整修改代码与本机实测成绩
```c
// ① 全局区：
pthread_mutex_t locks[NBUCKET];

// ② main() 中在 t0 = now() 和 pthread_create 之前：
for (int i = 0; i < NBUCKET; i++) {
  pthread_mutex_init(&locks[i], NULL);
}

// ③ put() 中算出桶号 i 后加锁，结尾解锁：
static void put(int key, int value) {
  int i = key % NBUCKET;
  pthread_mutex_lock(&locks[i]);
  ... // 原版 for 查重 + if/else 更新或 insert
  pthread_mutex_unlock(&locks[i]);
}
```

| 运行命令 | `puts` 吞吐量 | `puts` 提速比 | `keys missing` | `gets` 吞吐量 | `gets` 提速比 |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `./ph 1`（1 线程） | `24,650 puts/s` | `1.00x` | `0` | `24,676 gets/s` | `1.00x` |
| **`./ph 2`（2 线程）** | **`38,106 puts/s`** | **`1.55x`（$\ge 1.25\times$ ✅）** | **`0` ✅** | **`49,545 gets/s`** | **`2.01x` ✅** |

---

## 四、任务 3：`Barrier`（`notxv6/barrier.c` 多线程起跑线屏障）

### 4.1 `pthread_*` 函数从哪来的？和 Lec 13 `sleep`/`wakeup` 什么关系？
* **来源**：不是 xv6 写的，而是 Linux 自带的标准 POSIX 多线程库（`#include <pthread.h>` + 编译参数 `-pthread`）；平时靠 MIT 实验说明、原版代码 `barrier_init()` 里的前缀线索，以及 Linux 终端 `man pthread_mutex_lock` / `man pthread_cond_wait` 查阅，不用死背。
* **与 Lec 13 `sleep/wakeup` 1 对 1 对照（底层原理完全相同！）**：

| xv6 内核（Lec 13） | Linux `pthread`（本实验） | 核心职责 |
| :--- | :--- | :--- |
| 条件锁 `lk` | `bstate.barrier_mutex` | 保护共享状态 `bstate.nthread` 和 `bstate.round` |
| 睡眠暗号 `chan` | `bstate.barrier_cond` | 标识睡在同一道栅栏上 |
| **`sleep(chan, lk)`** | **`pthread_cond_wait(&cond, &mutex)`** | **原子 3 步：① 松开 `mutex` + 入睡（零缝隙防丢失唤醒）；② 挂起不占 CPU；③ 醒来自动排队重抢 `mutex` 后再返回！** |
| **`wakeup(chan)`** | **`pthread_cond_broadcast(&cond)`** | 广播全员拍醒（⚠️ 绝不能用只拍醒 1 人的 `pthread_cond_signal`！） |

### 4.2 完整代码 + 3 线程（A、B、C）排队出门慢镜头

```c
static void 
barrier()
{
  pthread_mutex_lock(&bstate.barrier_mutex);    // ① 先拿锁保护共享结构体 bstate

  bstate.nthread++;                             // ② 报数：本关已到达人数 +1
  if (bstate.nthread == nthread) {              // ③ 我是最后一个到的！（人齐了！）
    bstate.round++;                             //    关卡号 +1（必须先改完再放锁！）
    bstate.nthread = 0;                         //    到达人数清零（给下一关腾空，防快线程抢跑撞车！）
    pthread_cond_broadcast(&bstate.barrier_cond); // 大喇叭拍醒所有睡着的队友！
  } else {                                      // ④ 人还没齐：老实睡觉等队友
    int cur_round = bstate.round;               //    拍一张当前关号的“静态照片”（局部栈变量）
    while (cur_round == bstate.round) {         //    防虚假唤醒：醒来撞到 } 必跳回开头复查黑板！
      pthread_cond_wait(&bstate.barrier_cond, &bstate.barrier_mutex);
    }
  }

  pthread_mutex_unlock(&bstate.barrier_mutex);  // ⑤ 无论走 if 还是 else，此时手里都拿着锁，统一放锁出门！
}
```

#### 3 线程（`nthread = 3`，第 0 关）完整慢镜头：
```text
时刻 1：A 先到 ──► 拿锁 ──► nthread=1 (<3) ──► 拍照片 cur_round=0 ──► 进 wait【放锁 + 睡觉】
时刻 2：B 到了 ──► 拿锁 ──► nthread=2 (<3) ──► 拍照片 cur_round=0 ──► 进 wait【放锁 + 睡觉】
时刻 3：C 最后到 ──► 拿锁 ──► nthread=3 (==3 走 if!)：
        ├── 改公共黑板：bstate.round 变 1；清空计数：bstate.nthread 变 0
        ├── broadcast 喊醒 A、B！（此时锁还在 C 手里，A、B 醒了但在 wait 内部排队等锁）
        └── 第 ⑤ 行：C 执行 unlock【放锁】 ──► C 走出栅栏！
时刻 4：C 一放锁，A 在 wait 内部自动抢回锁返回！
        ├── 撞到 while 的 } 跳回开头复查：旧照片 cur_round(0) == 新黑板 bstate.round(1)？假！跳出循环！
        └── 第 ⑤ 行：A 执行 unlock【放锁】 ──► A 走出栅栏！
时刻 5：A 一放锁，B 在 wait 内部自动抢回锁返回 ──► 复查 0 == 1 为假跳出 ──► 第 ⑤ 行 unlock 出门！
```

### 4.3 四个最容易忘的灵魂追问（彻底写死！）

1. **为什么 `cur_round` 刚刚才赋值等于 `bstate.round`，醒来就不相等了？**
   `cur_round` 是线程睡前给黑板拍下的**静态照片**（存在自己私有栈上，永远印着 `0`）；而 `bstate.round` 是全员共享的**公共黑板**，在 A 睡着期间被最后到的 C 擦掉改成了 `1`。醒来拿旧照片 `0` 跟新黑板 `1` 一比，自然不相等了！
2. **为什么 `pthread_cond_wait` 醒来后还会回去走 `while` 循环？**
   纯粹是 C 语言 `while` 语法规定：`wait` 就写在 `while { ... }` 里面，从 `wait` 返回下一秒就撞上结尾大括号 **`}`**，必定跳回 `while` 开头再判断一次 `cur_round == bstate.round`（正常情况 `0 == 1` 为假直接跳出，万一虚假唤醒 `0 == 0` 为真就继续回去睡）。
3. **什么是“虚假唤醒（Spurious Wakeup）”？**
   队友根本还没到、也没人喊 `broadcast`，线程却因 Linux 内核信号或底层优化被莫名其妙提前从 `wait` 拍醒了！如果不包 `while`，A 半夜瞎醒就会抢跑进第 1 关，撞上 `assert(1 == 0)` 当场崩溃！
4. **唤醒离开 `barrier()` 之后，线程去干啥了？**
   回到外层 `thread()` 的 20,000 轮循环：
   ```c
   for (i = 0; i < 20000; i++) {
     int t = bstate.round;    // ① 读当前全局关卡号
     assert (i == t);         // ② 验收：全员步调完全一致！
     barrier();               // ③ 唤醒后从这里返回！
     usleep(random() % 100);  // ④ 故意随机睡 0~99us 拉开快慢差距，刁难下一关同步！
   }                          // ⑤ i++ 冲进下一关，闯满 20,000 关打印 OK; passed！
   ```

---

## 五、Git 工程与 WSL2 推送避坑备忘

1. **MIT 2021 `upstream/thread` 乌龙提交说明**：官方 `upstream/thread` 初始提交 `7e0a45c` 的备注被助教误写成了 `pgtbl lab: initial commit`，不必惊慌，只要 `user/uthread.c` 和 `notxv6/` 在位就是正版。
2. **工作区未提交草稿会随 `git checkout` 移动**：删分支/切分支只切已 `commit` 的内容，没提交的草稿（如临时 `user/spin.c` 和 `M Makefile`）会跟着走，用 `rm -f user/spin.c && git checkout -- Makefile` 清理即可。
3. **提交与首次推送到个人 GitHub（`origin`）**：
   ```bash
   git add user/uthread.c user/uthread_switch.S notxv6/ph.c notxv6/barrier.c answers-thread.txt
   git commit -m "Finish lab thread"
   # 首次推必须指定 origin 并用 -u 改绑（因为默认绑定的是只读的 upstream/thread）：
   git push -u origin thread
   ```
4. **若遇 `Failed to connect to 127.0.0.1 port 7890: Connection refused`**：
   * 临时直连跳过代理：`git -c http.proxy= -c https.proxy= push -u origin thread`
   * 或走 Windows 宿主机实际代理端口（如 `7890` / `7897`）：
     ```bash
     HOST_IP=$(ip route show | awk '/default/ {print $3}')
     git -c http.proxy=http://$HOST_IP:7890 -c https.proxy=http://$HOST_IP:7890 push -u origin thread
     ```
