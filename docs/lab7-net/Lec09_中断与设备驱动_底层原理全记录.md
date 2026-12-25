# MIT 6.S081 中断与设备驱动（Lec 09 / Chapter 5）：底层原理与问答全记录

> **对应课程**：MIT 6.S081 — Lecture 09: *Interrupts and Device Drivers (Frans)* & xv6 Book Chapter 5  
> **涉及源码**：`kernel/uart.c`、`kernel/console.c`、`kernel/plic.c`、`kernel/trap.c`  
> **关联后续实验**：**Lab: Networking（`net` 分支，Intel E1000 网卡驱动）** 的全部前置理论基石！

---

## 一、第一性原理：为什么需要中断？硬件怎么叫醒 CPU？

### 1.1 速度差一百万倍：轮询（Polling） vs 中断（Interrupt）
* CPU 执行一条指令只需要 **几纳秒**；
* 人类敲一下键盘、或者 UART 串口往屏幕吐 1 个字符，需要 **几毫秒（几百万纳秒）**！
* **轮询（Polling）**：写个 `while(没来字符) ;` 死循环干瞪眼问硬件，CPU 99.99% 的算力全白白烧掉；
* **中断（Interrupt = 硬件门铃）**：CPU 安心去跑别的进程；等外设真的收到了按键或发完了字节，硬件芯片**拉高中断电线按响门铃**，打断 CPU 花几微秒处理完，立刻无缝回去接着跑！

> **区分：异常/系统调用（同步） vs 硬件中断（异步）**
> * **异常 / `ecall` 系统调用（同步）**：由当前正在跑的进程自己撞出来，跟你当前跑哪个进程强相关（如 `ecall` 返回前要 `sepc += 4`）。
> * **硬件中断（异步）**：外设随机随时按门铃，**跟你当前 CPU 上正跑着哪个无辜进程毫无关系**！硬件把当前 PC 存进 `sepc` 后**绝不加 4**，处理完中断原样恢复继续跑！

---

### 1.2 硬件三件套连线全景图与 PLIC 认领/销单流程

```text
[键盘/屏幕] <==> [UART 串口芯片] ──(10号中断线)──► [PLIC 外设门铃总机] ──► [多核 CPU]
                MMIO: 0x10000000                  MMIO: 0x0c000000
```

当 UART 拉高 10 号中断线时，完整硬件 + 内核链路如下：
1. **PLIC 总机路由**：PLIC 收到 10 号线信号，挑一个开着中断的 CPU 核心按响门铃；
2. **CPU 硬件自动动作**：
   * 关掉本核总中断（`sstatus.SIE = 0`），防止中断套中断；
   * 保存当前 PC 到 `sepc`；
   * 设置 `scause = 0x8000000000000009`（**最高位第 63 位为 `1` 表示异步中断，低 8 位为 `9` 表示外部设备中断**）；
   * 跳进 `usertrap()`（用户态被打断）或 `kerneltrap()`（内核态被打断），两者统一调用 **`devintr()`**（`kernel/trap.c`）。
3. **`devintr()` 认领、分发、销单**：
   ```c
   if((scause & 0x8000000000000000L) && (scause & 0xff) == 9){
     int irq = plic_claim();      // ① 向 PLIC 认领单子，拿到设备编号（UART=10，磁盘=1，E1000网卡=33）
     if(irq == UART0_IRQ)
       uartintr();                // ② 分发给对应设备的中断处理程序（Bottom Half）
     else if(irq == VIRTIO0_IRQ)
       virtio_disk_intr();
     if(irq)
       plic_complete(irq);        // ③ 向 PLIC 销单！告诉总机“这单处理完了，以后新门铃可以继续送进来”
     return 1;
   }
   ```
   *(注：`plic_claim()` 的核心作用是**防多核重复接单**——一旦 CPU 0 认领了 10 号单子，PLIC 立刻把它标记为已分配，绝不会再发给 CPU 1！)*

---

## 二、MMIO 设备寄存器揭秘（`0x10000000`）：不是 CPU 寄存器！

### 2.1 物理地址空间直连硬件芯片
在 RISC-V 主板上，物理地址按门牌号焊在不同的硬件上：
* `0x80000000 ~ 0x88000000` $\rightarrow$ 焊在 **内存条（RAM）** 上；
* `0x10000000 ~ 0x10000007` $\rightarrow$ 直接焊在 **UART 串口芯片内部的 8 个 1 字节控制/数据寄存器**上（叫 **MMIO 内存映射 I/O**，与 CPU 里的 `a0`、`s0` 毫无关系！）。

| 物理地址 | 名字 | 读写 | 作用（1 字节 = 8 位） |
| :--- | :--- | :--- | :--- |
| **`0x10000000`** | **`THR`** | 只写 | **发件口**：往这个地址写 1 字节，芯片立刻往屏幕发出去 |
| **`0x10000000`** | **`RHR`** | 只读 | **收件口**：从这个地址读 1 字节，拿走键盘刚敲进来的字符 |
| **`0x10000001`** | **`IER`** | 读写 | **门铃开关**：开机 `uartinit()` 往里写配置，开启收/发中断 |
| **`0x10000005`** | **`LSR`** | 只读 | **状态灯板**：第 0 位 `LSR_RX_READY`（1=键盘来字了）；第 5 位 `LSR_TX_IDLE`（1=发件口空了） |

> 💡 **经典疑问 1：为什么“发件口 `THR`”和“收件口 `RHR`”共用同一个物理地址 `0x10000000` 却绝不打架？**  
> 因为它俩不是内存条里的同一个格子，而是 UART 芯片内部**两条完全独立的硬件电路**，芯片靠总线的“读/写控制信号”自动分流：
> ```text
>                                        ┌──► CPU 执行【写】指令 (sb)  ──► THR 发件口（去屏幕）
> CPU 访问 0x10000000 ──► UART 芯片电路 ──┤
>                                        └──► CPU 执行【读】指令 (lbu) ◄── RHR 收件口（来自键盘）
> ```
> 这样设计能省下芯片的地址编号和引脚！

### 2.2 为什么读写设备寄存器必须加 `volatile`？
`kernel/uart.c` 的读写宏定义：
```c
#define Reg(reg)         ((volatile unsigned char *)(UART0 + reg))
#define ReadReg(reg)     (*(Reg(reg)))
#define WriteReg(reg, v) (*(Reg(reg)) = (v))
```
* **如果不加 `volatile`**：碰到死等硬件绿灯的循环 `while((ReadReg(LSR) & LSR_TX_IDLE) == 0) ;`，GCC 编译器会以为 `0x10000005` 是普通内存且循环体没人改它，自作聪明优化成**只读 1 次存进 CPU 寄存器**，后面永远不去读硬件，直接死循环！
* **加上 `volatile`**：给编译器下死命令——“背后接的是随时会变的硬件芯片，每次读写都必须老老实实生成真实访存指令（`lbu`/`sb`），禁止缓存或删减！”

---

## 三、为什么要把驱动劈成 Top Half（上半部）与 Bottom Half（下半部）？

用一句生活比喻秒记：**Top Half = 饭店大堂的顾客**，**Bottom Half = 后厨出菜口的厨师**，**环形缓冲区 = 中间解耦的“传菜台”**！

必须拆成两半的 **3 个硬理由**：
1. **速度差一百万倍（I/O 并发）**：Top Half 花几十纳秒把字符扔进缓冲区就下班干别的，Bottom Half 几毫秒后等硬件按门铃再接力塞下一个字，让 CPU 计算与慢速硬件发送彻底并行！
2. **身份天差地别（能否 `sleep()`、能否碰用户内存！）**：
   * **Top Half（`consolewrite`、`consoleread`、`uartputc`）**：是明确的目标用户进程（如 Shell）调 `read`/`write` 走进来的 ──► 拥有该进程页表（**能用 `copyin`/`copyout` 读写用户内存**），缓冲满或空时 **可以安心 `sleep()`**！
   * **Bottom Half（`uartintr`、`consoleintr`）**：是硬件随机按门铃、**借用了某个无辜路人进程（如正在算素数的 `primes`）的 CPU** 进来的 ──► **绝不能 `sleep()`**（会把无辜路人睡死！），也 **绝不能直接 `copyout` 读写当前用户页表**（会把路人的内存写烂！）！
3. **中断内关总闸，必须快进快出**：Bottom Half 只抢收/续发紧急字节，耗时逻辑全留给不关中断的 Top Half。

> 💡 **经典疑问 2：Bottom Half 按下 `wakeup()` 铃之后，把活交给了谁？**  
> **不是在中断里当场切过去！** Bottom Half 的 `wakeup(chan)` 只负责把睡在对应暗号上的目标进程状态从 **`SLEEPING` 改成 `RUNNABLE`**，然后中断立刻撤退让路人继续跑；随后由 **调度器 `scheduler()`** 挑中该目标进程上台，从它当年 Top Half 里的 `sleep()` 下一行醒来继续干活！

---

## 四、两个完全独立的环形缓冲区 + 输出/输入两条全链路慢镜头

### 4.1 输出缓冲 vs 输入缓冲全家福（彻底分家，别混在一起！）

| 对比维度 | 输出缓冲区（电脑 $\rightarrow$ 屏幕） | 输入缓冲区（键盘 $\rightarrow$ 电脑） |
| :--- | :--- | :--- |
| **所在文件** | `kernel/uart.c` | `kernel/console.c` |
| **数组与大小** | `uart_tx_buf[32]`（32 字节环形数组） | `cons.buf[128]`（128 字节环形数组） |
| **专属锁** | `uart_tx_lock` | `cons.lock` |
| **指针数量** | **2 个**：`uart_tx_w`（写）、`uart_tx_r`（读） | **3 个**：`cons.r`（读）、`cons.w`（定稿）、`cons.e`（编辑） |
| **数据流向** | 进程放进去（`uartputc`） $\rightarrow$ 硬件中断发走（`uartstart`） | 硬件中断放进来（`consoleintr`） $\rightarrow$ 进程读走（`consoleread`） |
| **塞满怎么办？** | 往里塞的是**用户进程** $\rightarrow$ **`sleep()` 等空位，1 个字都不丢！** | 往里塞的是**硬件中断**（禁 `sleep`） $\rightarrow$ 强制 `w=e` 催读；再满只能**丢弃且不回显**（终端卡住打不出字的真相！） |

---

### 4.2 路线一：完整输出过程（Shell 先往屏幕打印 `` `$ ` ``，5 步）
*(先输出再输入的原因：Shell 启动后总是先 `write(1, "$ ", 2)` 在屏幕打出提示符，然后才 `read(0)` 睡觉等你敲命令！)*

1. **进 Top Half**：Shell 调 `write(1, "$ ", 2)` $\rightarrow$ `sys_write` $\rightarrow$ `consolewrite()` 逐字节拷进内核，循环调 `uartputc(c)`。
2. **塞第 1 个字 `'$'`（🔥“点火第一枪”原理！）**：
   * `uartputc('$')` 拿 `uart_tx_lock` $\rightarrow$ 把 `'$'` 塞进 `uart_tx_buf[32]`（`w: 0 -> 1`） $\rightarrow$ 调 **`uartstart()`**！
   * 此时硬件闲着（`LSR_TX_IDLE == 1`），`uartstart()` **亲自执行 `WriteReg(THR, '$')`** 把 `'$'` 塞给硬件开始发送（`r: 0 -> 1`）！
   * *(为什么 Top Half 必须亲自摸一次 `THR` 寄存器？因为硬件只有发完 1 个字才会触发中断；如果不先点第一枪，硬件压根不知道来了新字，永远不会来中断！)*
3. **塞第 2 个字 `' '`**：
   * `uartputc(' ')` 把 `' '` 放进 `uart_tx_buf`（`w: 1 -> 2`） $\rightarrow$ 调 `uartstart()` 查 `LSR` 发现硬件正忙着发 `'$'` $\rightarrow$ **直接返回下班！** Shell 立马去调 `read(0)` 等你输入！
4. **几毫秒后 `'$'` 发完 $\rightarrow$ 中断接力（Bottom Half）**：
   * UART 拉响 10 号中断 $\rightarrow$ `devintr()` $\rightarrow$ `plic_claim()` $\rightarrow$ `uartintr()` $\rightarrow$ 拿 `uart_tx_lock` 再调 **`uartstart()`** $\rightarrow$ 此时硬件空闲，把缓冲里剩下的 `' '` 塞进 `THR` 发出去，同时腾出空位 `wakeup(&uart_tx_r)`！

> ⚠️ **3 个配套设计细节**：
> * **`uartputc()` 满 32 字节时 `sleep()`，并不是停发屏幕！**：睡的只是往快递柜塞字的用户进程，UART 硬件和中断一直在后台稳稳往屏幕吐字，每发完 1 字就腾空 1 格并叫醒写进程！
> * **`uartstart()` 内部不自己加锁**：它同时被 Top（`uartputc` 点火）和 Bottom（`uartintr` 接力）调用，统一约定由调用者先拿好 `uart_tx_lock`！
> * **`uartputc()`（异步缓冲） vs `uartputc_sync()`（同步死等）**：内核 `printf()`、`panic()` 以及中断里 `consoleintr()` 的屏幕回显**绝对不能 `sleep()`**，所以必须用关中断死等 `LSR_TX_IDLE` 的同步版 `uartputc_sync()`！

---

### 4.3 路线二：完整输入过程（你敲 `l` → `x` → `[退格]` → `s` → `[回车]`，6 步）

1. **Shell 正在睡觉**：Shell 打印完 `` `$ ` `` 后调 `read(0)` $\rightarrow$ `consoleread()` 发现 `cons.r == cons.w`（没定稿数据），调用 `sleep(&cons.r, &cons.lock)` 安心睡下。
2. **你按了 `'l'` 键 $\rightarrow$ 硬件按门铃**：字符进 `RHR` $\rightarrow$ UART 拉高 10 号中断 $\rightarrow$ `devintr()` $\rightarrow$ `plic_claim()` $\rightarrow$ `uartintr()`。
3. **底层收字交给控制台**：`uartintr()` 用 **`while(1)` 循环**调用 `uartgetc()`（把硬件小 FIFO 里可能攒下的多个按键一口气掏空！），逐个传给 **`consoleintr(c)`**。
4. **屏幕实时回显 + 扣在“草稿区”留后悔药（`r <= w <= e` 三指针慢动作）**：
   ```text
   ① 初始态：         [               ]   r=0, w=0, e=0   (r == w，Shell 安心睡觉)
   ② 敲 l、x：        [ l | x |       ]   r=0, w=0, e=2   (consputc 实时回显 lx；但 w 没动，Shell 还在睡！)
   ③ 敲 退格键：       [ l |   |       ]   r=0, w=0, e=1   (e 回退 1 格抹掉 x，屏幕发 退格+空格+退格 擦掉 x！)
   ④ 敲 s、回车(\n)：  [ l | s | \n |  ]   r=0, w=3, e=3   (★ 遇 \n / Ctrl+D / 满128B：w = e 定稿 + wakeup(&cons.r)！★)
   ⑤ Shell 醒来读走：                      r=3, w=3, e=3   (consoleread 逐字 copyout 给用户态，拿到 "ls\n" 去 exec！)
   ```
5. **为什么 `uartintr()` 不区分是收字中断还是发完中断，而是两头全查一遍？**
   因为收字和发完共用同一根 10 号线且可能同时发生；查一下 `LSR` 第 0 位（收）和第 5 位（发）成本几乎为零，逻辑极简绝不漏单！

---

## 五、中断并发隐患（9.7）与高速设备演进（9.8 —— 直通 `Lab: Networking`！）

### 5.1 9.7 节：中断引发的并发死锁与 `push_off()`
* **最致命的同核自死锁**：CPU 0 的 `uartputc()` 刚刚执行 `acquire(&uart_tx_lock)` 拿走了锁 ──► 如果不关中断，此时 UART 发完上一字节在 **CPU 0 本核** 触发中断跳进 `uartintr()` ──► `uartintr()` 也执行 `acquire(&uart_tx_lock)` ──► 钥匙在被暂停的 `uartputc()` 自己手里，永远解不开，**当场自己死锁自己**！
* **xv6 铁律**：`acquire()` 拿任何自旋锁的第一瞬间必须先调用 **`push_off()` 关掉本核中断**，直到手上所有自旋锁全 `release()` 归零（`noff == 0`）才 `pop_off()` 恢复中断！

### 5.2 9.8 节：为什么“中断”在现代高速网卡上会崩溃？轮询如何王者归来？
* **震撼算账**：CPU 进出一次中断（存/恢复 31 寄存器、切栈、查 PLIC）固定开销约 **1 微秒**；
  * 串口每秒几十字节 $\rightarrow$ 中断完胜轮询；
  * **千兆网卡**满载每秒 **150 万个包** $\rightarrow$ **每 0.67 微秒来 1 个包**！每来 1 个包按 1 次门铃，CPU 100% 算力全耗在进出中断上，用户程序寸步难行，有效吞吐量直接归零 ──► **接收活锁（Receive Livelock）**！
* **现代硬件与 OS 的 3 大演进武器（无缝对接你的 `net` 实验！）**：
  1. **DMA（Direct Memory Access，直接内存访问）**：不再让 CPU 一个字节一个字节 `ReadReg`/`WriteReg` 搬砖，而是提前在内存建好**环形描述符队列（如 E1000 的 `tx_ring[16]` / `rx_ring[16]`）**，让网卡硬件自己直接读写内存数据包！
  2. **中断合并（Interrupt Coalescing）**：硬件攒够一批包（或隔一段时间）再按一次门铃，把 1 微秒中断开销平摊到几十个包上；
  3. **自适应切换（如 Linux NAPI）**：流量低时开中断省电；流量爆棚时第 1 个中断进来后**主动关掉网卡中断**，切进 `while` 循环批量轮询掏空 DMA 队列，等流量降下来再重新开中断！
