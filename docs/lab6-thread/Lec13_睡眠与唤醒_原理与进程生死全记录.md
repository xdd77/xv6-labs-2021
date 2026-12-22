# MIT 6.S081 睡眠与唤醒（Chapter 7 / Lec 13）：底层锁接力与进程生死全记录

> **对应课程**：MIT 6.S081 — GitBook Lecture 13: *Sleep & Wakeup (Robert)*（对应 Fall 2021 课表 `LEC 12: Scheduling 2` & xv6 Book Chapter 7 后半部分）  
> **涉及源码**：`kernel/proc.h`、`kernel/proc.c`（`sleep`、`wakeup`、`exit`、`wait`、`kill`、`reparent`）、`kernel/pipe.c`（`piperead`、`pipewrite`）

---

## 一、基础铺垫：两把锁的分工与线程切换的两条铁律（13.1 ~ 13.2）

### 1.1 为什么需要 `sleep` 和 `wakeup`？睡眠通道 `chan` 是什么？
* **忙等（Spinning）的浪费**：当进程需要等待某个慢速事件（如串口发完字符、管道写入数据、磁盘读完块、子进程退出）时，若写死循环 `while (tx_done == 0) ;` 原地干等，会白白烧掉成千上万个 CPU 周期。
* **条件协调（Sequence Coordination）**：
  * **`sleep(chan, lk)`**：条件未满足时，把等待暗号记在自己身上（`p->chan = chan`），将状态翻为 `SLEEPING`，主动让出 CPU。
  * **`wakeup(chan)`**：当中断或另一个进程把条件满足后，拿着同一个暗号扫一遍 `proc[64]` 表，把所有 `state == SLEEPING && p->chan == chan` 的进程翻为 `RUNNABLE`。
* **`chan`（`void *chan`）的真实面目**：
  **`chan` 既不是队列，也不存任何数据！** 它纯粹是一个 **64 位的“配对暗号数字”**（习惯上直接借用内核里某个相关变量的地址，如 `&tx_chan`、`&pi->nread`、`&proc[3]`，天然独一无二不会重名）。

---

### 1.2 先分清全场唯二的“两类锁”（拒绝术语打架）

| 锁的称呼 | 代码里长啥样 | 归谁所有 | 唯一职责 |
| :--- | :--- | :--- | :--- |
| **进程锁** | **`p->lock`** | 每个进程 `struct proc` 自带一把（共 64 把） | 保护该进程自身的状态（`state`、`chan`、`killed`）以及**保护该进程撤出内核栈的过程** |
| **条件锁**（Condition Lock） | 具体模块锁（如 `uart_tx_lock`、`pi->lock`、`wait_lock`），传进 `sleep(chan, lk)` 时形参统一叫 **`lk`** | 归具体的共享业务模块所有 | 保护进程正在等待的**外部共享数据条件**（如 `tx_done`、管道计数器 `nread/nwrite`、父子关系 `parent`） |

---

### 1.3 线程切换（`13.1`）的两条死规矩
后面所有的精妙设计，全是被 `swtch()` 切换线程时的**两条硬限制**逼出来的：

1. **规矩一：切换（`sched -> swtch`）全程必须拿着自己的 `p->lock`，且由班长 `scheduler()` 跨线程释放！**
   * 打破了常规“谁加锁谁解锁”的习惯：**进程自己 `acquire(&p->lock)`** $\rightarrow$ 改状态 $\rightarrow$ 调 `swtch` 切栈 $\rightarrow$ **班长 `scheduler()` 替它 `release(&p->lock)`**。
   * **原因**：如果进程在调 `swtch` 彻底撤出自己的内核栈（`$sp`）之前提前松开了 `p->lock`，隔壁 CPU 核的班长就会抢先调度该进程上台，导致**两个 CPU 核的 `$sp` 同时踩在同一个内核栈上**，栈帧互踩当场炸机！
2. **规矩二：切换（`sched -> swtch`）时，除了 `p->lock`，绝对不许再持有任何其它锁（如条件锁 `lk`）！**
   * **原因**：进程一旦切走睡下，就不再占用 CPU，揣在怀里的条件锁 `lk` 没人能替它解开；而外面的中断或进程想修改条件并调用 `wakeup` 救醒它时，第一步就要拿 `lk` —— 救人者拿不到锁进不来，睡眠者没人救醒放不开锁，**当场死锁**！（因此 `sched()` 入口强制检查 `if(mycpu()->noff != 1) panic("sched locks");`）。

---

## 二、一镜到底：3 大缺陷爆雷复盘 vs “双锁无缝接力”正解（13.3 ~ 13.4）

### 2.1 全局沙盘：一条下台流水线 + 门外两个并发对手
拆掉所有函数外壳，当 **CPU 0** 上的进程 A 发现条件不满足、决定入睡下台时，本质上只走**一条连续流水线**：

```text
【CPU 0 上进程 A 的入睡下台流水线】：
① 查共享条件 ──► ② 贴暗号(chan)、改状态(SLEEPING) ──► ③ 进 sched/swtch 存寄存器并撤出内核栈 ──► ④ 切到班长栈，彻底下台
```

与此同时，门外随时站着**两个虎视眈眈的并发对手**：
* **对手 1：唤醒者（如 CPU 1 上的中断 + `wakeup`）** —— 随时改好共享条件，扫表把 `SLEEPING` 拍醒改成 `RUNNABLE`。
* **对手 2：隔壁核班长（如 CPU 2 上的 `scheduler`）** —— 循环扫表，一见 `RUNNABLE` 立刻抢到 CPU 2 上跑（把 CPU 2 的 `$sp` 指过去）。

---

### 2.2 在同一条流水线上看 3 种错误设计如何爆雷

#### 💥 缺陷 1：全程【不拿进程锁 `p->lock`】直接跑 `sleep -> sched -> swtch`
1. **最致命的连环炸（“一栈两核”崩溃）**：
   * 第 1 纳秒（CPU 0）：进程 A 刚在第 ② 步写完 `p->state = SLEEPING`，**还没跑完第 ③ 步 `sched -> swtch`（CPU 0 的 `$sp` 还在 A 的内核栈上！）**；
   * 第 2 纳秒（CPU 1）：因无 `p->lock` 阻拦，**对手 1（`wakeup`）** 秒冲进来看到 `SLEEPING`，一把将 A 改成 **`RUNNABLE`**；
   * 第 3 纳秒（CPU 2）：因无 `p->lock` 阻拦，**对手 2（CPU 2 班长）** 秒看到 `RUNNABLE`，把 **CPU 2 的 `$sp` 也切到了 A 的内核栈上**！
   * **结局**：CPU 0 还没从栈上搬走，CPU 2 已经搬进同一个栈读写，内核瞬间崩溃！
2. **状态撕裂丢唤醒**：A 刚写完 `p->state = SLEEPING` 还没写 `p->chan = 暗号`，`wakeup` 冲进来一看暗号是 `0` 对不上，扭头就走。
3. **开中断切栈毁容**：没拿自旋锁就没调 `push_off()` 关本核中断，一旦在 `swtch` 换了一半寄存器时被本核时钟中断打断，切换现场彻底损毁。

#### 💥 缺陷 2：不拿 `p->lock`，直接攥着【条件锁 `lk`】一路冲进 `sched -> swtch`
* 进程 A 揣着 `lk`（如 `uart_tx_lock`）下台睡死，班长根本不认识也不会替它放 `lk`。门外**对手 1（串口中断）**想改 `tx_done = 1` 去喊醒 A，却永远拿不到 `lk` —— **自己把自己锁死在被窝里（死锁）**。

#### 💥 缺陷 3：先松开 `lk`，再去拿 `p->lock` 进 `sched`（讲义中的 `broken_sleep` 与 Lost Wakeup）
```text
① 拿着 lk 查发现没数据 ──► 松开 lk ──► ⚡【两把锁都没拿的致命真空期！】⚡ ──► 拿 p->lock ──► ② 改 SLEEPING ──► ③ sched/swtch
```
* 在松开 `lk` 到拿到 `p->lock` 改 `SLEEPING` 之间的**真空期**里，进程 A 的状态**依然是 `RUNNING`**！
* 门外**对手 1（中断 + `wakeup`）**此时既不被 `lk` 拦、也不被 `p->lock` 拦，一路绿灯冲进来改好条件并扫完进程表——看了一圈发现 A 是 `RUNNING` 不是 `SLEEPING`，**唤醒信号白喊一嗓子直接作废**！
* 下一纳秒 A 才拿到 `p->lock` 把自己改成 `SLEEPING` 躺下，从此再无人叫它，永久睡死 —— 这就是经典的 **Lost Wakeup（丢失唤醒）**！

---

### 2.3 xv6 终极正解：`sleep(chan, lk)` 的“双锁无缝接力”

破局核心：**因为 `wakeup()` 检查任何进程前都必须先 `acquire(&p->lock)`，只要 `sleep()` 在松开第一道门 `lk` 之前，先把第二道门 `p->lock` 锁死，中间就是零缝隙！**

```text
时间线： ① 查条件(没数据) ──► 【先拿 p->lock】 ──► 【再松开 lk】 ──► ② 改 SLEEPING ──► ③ sched/swtch 换栈 ──► ④ 班长松开 p->lock
─────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────
锁 lk    : [█████████████████████████████████]
锁 p->lock:                   [████████████████████████████████████████████████████████████████████████████]
                              ▲              ▲
                              └─ 双锁重叠交接 ─┘ （全程无一纳秒裸奔！到 sched 时手里又只剩 p->lock 一把锁！）
```

```c
// kernel/proc.c —— 正版 sleep 源码
void
sleep(void *chan, struct spinlock *lk)
{
  struct proc *p = myproc();

  // 双锁接力：手里还攥着条件锁 lk 呢，先把 p->lock 锁死，再松开 lk！
  acquire(&p->lock);  // ① 焊死第二道门（挡住 wakeup 和其他核班长）
  release(lk);        // ② 松开第一道门（放允许外面的中断/生产者去改条件）

  // 安心躺下（即便此时 wakeup 已被触发，也会被卡在 acquire(&p->lock) 门外干等）
  p->chan = chan;
  p->state = SLEEPING;

  sched();            // ③ 只带着 p->lock 进 swtch 切给班长 -> 班长接手后 release(&p->lock)

  // ====== ⏰ 若干时间后被 wakeup 改成 RUNNABLE，又被班长挑中切回此处 ======
  // 注意：班长切回来前已重新 acquire(&p->lock)，故醒来此刻手里正拿着 p->lock！
  p->chan = 0;

  // ⚠️ 顺序绝对不能反！必须先放 p->lock 再拿 lk（遵守全局“先 lk 后 p->lock”顺序，防 AB-BA 死锁）
  release(&p->lock);
  acquire(lk);        // 重新拿回条件锁 lk，无缝交还给外面的 while 循环复查条件！
}
```

---

### 2.4 内存慢镜头：一觉睡醒，`p->state` 到底被谁改了 3 次？

CPU 硬件根本不知道什么叫“睡眠”。`p->state` 只是内存 `struct proc` 里的一个普通枚举整数（`UNUSED=0, USED=1, SLEEPING=2, RUNNABLE=3, RUNNING=4, ZOMBIE=5`）：

```text
  p->state = RUNNING (4)  ──►  SLEEPING (2)          ──►   RUNNABLE (3)          ──►   RUNNING (4)
                          ▲                          ▲                           ▲
                     第1次：进程自己在 sleep 改    第2次：别人在 wakeup 里改     第3次：班长在 scheduler 改
```

* **两个极易踩坑的时间差细节**：
  1. 执行完 `p->state = SLEEPING;` 那一行时，**进程并没有立刻停下**，它还要顶着 `SLEEPING` 的牌子继续跑完 `sched() -> swtch()` 才真正冻结！
  2. `wakeup()` 把它改成 `RUNNABLE` 那一瞬间，**进程也没有立刻开跑**，只是在挂号大厅重新挂上了号，必须等某个核的班长扫表挑中它、改成 `RUNNING` 并 `swtch` 切过去才真正醒来！

---

## 三、管道实战：Pipe 中的生产者-消费者同步（13.5）

管道本质是一个 **512 字节环形数组 `pi->data[512]`** + 一把**条件锁 `pi->lock`** + 两个累加计数器 `nwrite`（总写入字节）与 `nread`（总读出字节）：
* **管道为空**：`pi->nread == pi->nwrite`（读进程需睡在暗号 `&pi->nread` 上）
* **管道已满**：`pi->nwrite == pi->nread + 512`（写进程需睡在暗号 `&pi->nwrite` 上）

```c
// piperead（消费者核心逻辑）
acquire(&pi->lock);                                  // 1. 先拿条件锁 pi->lock
while(pi->nread == pi->nwrite && pi->writeopen){     // 2. ⚠️ 必须用 while 循环复查条件！
  if(myproc()->killed){                              //    若睡梦中被 kill 贴了催命符，放锁安全退出
    release(&pi->lock);
    return -1;
  }
  sleep(&pi->nread, &pi->lock);                      // 3. 双锁接力去睡觉
}
// 4. 读走字节 pi->nread++ ...
wakeup(&pi->nwrite);                                 // 5. 腾出了空位，拍醒等空位的写进程
release(&pi->lock);
```

> [!IMPORTANT]
> **为什么调用 `sleep` 外面永远要套 `while` 循环，绝对不能写 `if`？**  
> 因为 `wakeup(&pi->nread)` 是**大喇叭广播**！假设读进程 R1 和 R2 都睡在空管道上，写进程只写入 **1 个字节**就喊了一嗓子 `wakeup`，R1 和 R2 都会被改成 `RUNNABLE`。R1 先抢到 `pi->lock` 把那唯一的 1 字节读走（管道又空了！）；随后 R2 拿到 `pi->lock` 从 `sleep` 返回——若写的是 `if`，R2 不复查直接读就会读出垃圾数据；用 `while` 则会复查发现管道又空了，乖乖继续睡回去。

---

## 四、进程生死大闭环：`kill` $\rightarrow$ `exit` (`ZOMBIE`) $\rightarrow$ `wait` (`UNUSED`)（13.6 ~ 13.8）

```mermaid
flowchart TD
    K["别人调用 kill(pid)<br/>温柔贴符 p->killed = 1<br/>若在 SLEEPING 则拍醒成 RUNNABLE"] --> SAFE["目标进程自己跑到安全无锁边界<br/>(如 usertrap 进出门 / piperead 醒来)"]
    SAFE --> EX["目标进程自愿调用 exit()"]
    EX --> E1["1. 关闭打开的文件与工作目录"]
    E1 --> E2["2. 拿 wait_lock：reparent() 把孤儿全过继给 1 号 init"]
    E2 --> E3["3. wakeup(p->parent)：用亲爹地址当暗号拍醒亲爹"]
    E3 --> E4["4. 拿自己 p->lock -> 设 state = ZOMBIE -> 放 wait_lock"]
    E4 --> E5["5. 攥着 p->lock 进 sched/swtch 彻底撤出内核栈<br/>最后由班长 release(&p->lock)"]
    E5 --> W["亲老爸在 wait() 醒来<br/>左手拿 wait_lock，验明 parent == 自己<br/>右手等抢到 儿子->lock (确认儿子已撤出栈)"]
    W --> FP["调用 freeproc() 拆页表、清槽位<br/>彻底重置为 UNUSED！"]
```

### 4.1 第一幕（`13.6 exit`）：为什么进程自杀时，“死人没法自己埋自己”？
进程调 `exit()` 时可以自己关文件，但有**两样命根子绝对不能自己拆**：
1. **脚下正踩着的内核栈与页表**：跑 `exit()` 直到最后一步 `sched() -> swtch()` 全程都在用自己的内核栈——不能站在 10 楼阳台上拿大锤砸碎自己脚下的地板！
2. **自己在 `proc[64]` 里的槽位（不能自己改成 `UNUSED`）**：若在进 `swtch` 前自己改成 `UNUSED`，隔壁核调 `fork()` 会立刻把该槽位分给新进程，而当前核还没跑完 `swtch` 撤出来，又会撞成一栈两核爆炸！

所以退出进程只能：**把自己的儿子过继给 1 号 `init` 进程（`reparent`，`init` 死循环调 `wait` 替孤儿收尸） $\rightarrow$ 喊醒亲老爸 $\rightarrow$ 把自己挂上 `ZOMBIE`（僵尸）牌子 $\rightarrow$ 切给班长永不返回**，留着躯壳等老爸来收尸。

---

### 4.2 第二幕（`13.7 wait`）：亲老爸（`proc[3]`）与儿子（`proc[4]`）的完整双人收尸时序

*(注：2021 版 xv6 专门引入了全局锁 `wait_lock` 作为父子协调的条件锁，2020 视频讲义中借用的是父进程锁，防丢失唤醒的原理完全一致。)*

* **第 0 步（出生认爹）**：3 号老爸 `fork()` 生出 4 号儿子时，写死户口本 `proc[4].parent = &proc[3]`。
* **第 1 步（老爸先等去睡）**：老爸进 `wait()` 先拿 `wait_lock` $\rightarrow$ 扫表见 4 号儿子还没死 $\rightarrow$ 调 `sleep(&proc[3], &wait_lock)`（拿老爸自己的地址当暗号，松开 `wait_lock` 睡下）。
* **第 2 步（儿子断气拍醒亲爹）**：4 号儿子在 CPU 0 调 `exit()` $\rightarrow$ 拿 `wait_lock` $\rightarrow$ `wakeup(&proc[3])` 精准拍醒 3 号亲爹 $\rightarrow$ **反锁自己的房门 `acquire(&proc[4].lock)`** $\rightarrow$ 贴上 `ZOMBIE` $\rightarrow$ 松开 `wait_lock` $\rightarrow$ 拿着 `proc[4].lock` 进 `swtch` 撤离内核栈。
* **第 3 步（老爸醒来连过两把锁收尸）**：
  1. 老爸在 CPU 1 从 `sleep` 末尾重夺第 1 把锁 **`wait_lock`**；
  2. 回到 `wait()` 循环扫表核对户口本 `if (proc[4].parent == &proc[3])`；
  3. 伸手抢第 2 把锁 **`acquire(&proc[4].lock)`** —— 此时若 CPU 0 上儿子还在 `swtch` 半路没撤完，老爸就在门外自旋等待；直到 CPU 0 班长执行 `release(&proc[4].lock)`（确认儿子彻底离开内核栈），老爸抢到锁推门而入，调 `freeproc()` 拆房清场改回 `UNUSED`！

---

### 4.3 第三幕（`13.8 kill`）：为什么 `kill` 不能一枪爆头，只能“贴张催命符”？
* **直接强杀的灾难**：目标进程此刻可能正在另一个核上跑内核文件系统代码、手里正攥着好几把自旋锁。若强行销毁它，它手里的锁永远无人释放、改了一半的内核数据结构当场损坏，整机直接瘫痪！
* **xv6 的温和做法**：`kill(pid)` 只做两件事：
  1. 置标志位 **`p->killed = 1`**（贴催命符）；
  2. 若目标正处于 `SLEEPING`，将其改为 **`RUNNABLE`**（拍醒它去领死）。
* **安全自杀时机**：等目标进程自己运行到**手里无锁的安全边界**（如系统调用/时钟中断进出 `usertrap()` 时，或在 `piperead`/`consoleread` 睡眠循环醒来检查到 `p->killed` 主动放锁退回出口时），由目标进程**自己调用 `exit(-1)` 安全自杀**！

---

## 五、深度灵魂追问 Q&A 锦集（彻底扫清并发死角）

### Q1：`exit` 里儿子拿的 `p->lock`、班长放的 `p->lock`、老爸 `wait` 抢的 `np->lock`，有什么区别？
**没有任何区别，它们就是物理内存中完完全全的同一把锁（如 `proc[4].lock`）！**
只是三个函数里的 C 指针变量名不同（老爸函数里 `p` 被老爸自己占了，所以扫出来的儿子叫 `np`）。恰恰因为抢的是**同一把锁**，儿子进 `swtch` 前锁门、班长在 `swtch` 后开门，才能逼着老爸在门外干等，**100% 确保老爸动手拆栈收尸时，儿子已经彻底撤出了自己的内核栈**（对应源码注释：`// make sure the child isn't still in exit() or swtch().`）。

### Q2：班长松开 `proc[4].lock` 的瞬间，万一别的核比老爸手快先抢到了这把锁怎么办？
**大白话：别人确实能先抢到锁，但除了亲老爸，谁抢到了也不敢动它，只能乖乖把锁放回去！**
* 其他核的班长 `scheduler()` 抢到锁：只认 `RUNNABLE`，见是 `ZOMBIE` 立刻 `release` 走人；
* `wakeup()` 抢到锁：只认 `SLEEPING`，见是 `ZOMBIE` 立刻 `release` 走人；
* `fork -> allocproc()` 抢到锁：只认 `UNUSED`，见是 `ZOMBIE` 立刻 `release` 走人；
* **`proc[4].lock` 负责“卡时间”（等儿子撤出栈），而 `ZOMBIE` 状态牌负责“防路人截胡”**——路人看一眼就松手，门口排队的老爸几纳秒内必拿到锁！

### Q3：如果系统里同时有别的父进程（如 5 号老爸等 6 号儿子）也在调 `wait()`，怎么保证父子一一对应不抢错锁？
靠**两道铁闸**保证绝对一一对应：
1. **代码顺序“先验户口，后摸门锁”**：`wait()` 里是 **`if (np->parent == p)` 在前，`acquire(&np->lock)` 在后**！5 号老爸扫到 4 号儿子时，一看 `proc[4].parent` 是 `&proc[3]` 不是自己，`if` 直接不进，**连抢 `proc[4].lock` 那行代码都走不到**，只会去抢他亲儿子 6 号的 `proc[6].lock`！
2. **`wait_lock` 排队进场**：所有调 `wait()` 的老爸进门先抢全局唯一的 `wait_lock`，一个一个排队进大厅认领自家的僵尸儿子，井水不犯河水。
