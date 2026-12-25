# MIT 6.S081 Lab 7: Networking（E1000 网卡驱动）超详细底层原理与防忘全解

> **对应分支**：`net`（MIT 6.S081 Fall 2021 — Lab: Networking）  
> **前置理论**：[Lec09_中断与设备驱动_底层原理全记录.md](./Lec09_中断与设备驱动_底层原理全记录.md)（PLIC 外设中断、MMIO 寄存器、Top Half / Bottom Half、DMA 思想）  
> **修改文件**：`kernel/e1000.c`（实现 `e1000_transmit()` 与 `e1000_recv()`）  
> **验收结果**：本地发包、收包、突发多包、ARP 协议响应、真实外网 DNS 解析（国内实测阿里云 `223.5.5.5`）全部通过 ✅  
> **配套交互动画**：[e1000_global_visualizer.html](./e1000_global_visualizer.html)（下载后用浏览器直接打开，可点击透视三大地盘 + 逐帧演练发包/收包 DMA 动画）

---

## 一、实验全景总览：我们到底在写哪一层？

xv6 已经替我们写好了完整的上层网络协议栈（`kernel/net.c`、`kernel/sysnet.c`）和 PCIe 扫描代码（`kernel/pci.c`），唯独把最底层“跟网卡硬件打交道”的 **发包函数 `e1000_transmit()`** 和 **收包函数 `e1000_recv()`** 挖空留给我们实现。

```text
用户态测试程序 (user/nettests.c)
   │  connect() / write() / read()
   ▼
系统调用与 Socket 层 (kernel/sysnet.c)
   │  sockwrite() / sockrecvudp()
   ▼
内核协议栈层 (kernel/net.c) ── 封装/解包 Ethernet、IP、UDP、ARP
   │  发包调 e1000_transmit(m)        ▲ 收包调 net_rx(m)
   ▼                                  │
★ E1000 网卡驱动层 (kernel/e1000.c) ── 本实验核心战场！
   │  读写 RAM 环形描述符 + MMIO 敲网卡门铃 + 处理 PLIC IRQ 33 中断
   ▼
QEMU 虚拟 Intel E1000 (82540EM) 网卡芯片 ── DMA 引擎直连内存条
   │
   ▼
宿主机 UDP 服务器 (make server) / 真实互联网（DNS 服务器）
```

---

## 二、第一性原理：全电脑的 3 块物理地盘（永远不再记混位置！）

学习网卡驱动最容易晕的地方，是代码里把“**内存条里的数组**”和“**网卡芯片里的硬件寄存器**”都写成了方括号下标形式（`tx_ring[idx]` vs `regs[E1000_TDT]`）。只要牢记下面这句 **3 秒万能口诀**，一辈子都不会混：

> **万能口诀：在 `kernel/e1000.c` 里，只有 `regs[...]` 长在【网卡芯片】里；**
> **其余所有东西（`tx_ring`、`rx_ring`、`tx_mbufs`、`rx_mbufs`、一个个 `struct mbuf`、`e1000_lock`），100% 全都住在【内存条 RAM】里！**

### 三大地盘物理连接全景图

```text
┌──────────────────────┐        ┌───────────────────────────────────────────┐        ┌────────────────────────────────┐
│   地盘 1：CPU         │        │        地盘 2：物理内存条 RAM              │        │   地盘 3：E1000 网卡芯片        │
│   (跑 C 代码的指挥官) │        │        (地址 0x80000000 附近)             │        │   (MMIO 地址 0x40000000)       │
├──────────────────────┤        ├───────────────────────────────────────────┤        ├────────────────────────────────┤
│                      │        │ 【静态区 0x8000xxxx — 连续数组】           │        │ regs[] 焊在网卡芯片肚子里！     │
│  上层协议栈 net.c     │        │  1. tx_ring[16]  (256B, CPU/网卡共享工单)  │◄─DMA──►│  regs[TDBAL] = &tx_ring[0]     │
│         ↕            │        │  2. tx_mbufs[16] (128B, 仅CPU私藏底联)     │        │  regs[TDLEN] = 256 (16×16B)    │
│  驱动 e1000.c        │──RAM──►│  3. rx_ring[16]  (256B, CPU/网卡共享工单)  │◄─DMA──►│  regs[TDH]   = 0 (仅网卡推)    │
│  · e1000_transmit()  │        │  4. rx_mbufs[16] (128B, 仅CPU私藏底联)     │        │  regs[TDT]   = 0 (CPU敲门铃)   │
│  · e1000_recv()      │        │  5. e1000_lock   (自旋锁)                  │        │  ──────────────────────────    │
│                      │        │                                           │        │  regs[RDBAL] = &rx_ring[0]     │
│                      │        │ 【堆内存 0x87xxxxxx — 散落不连续 4KB 页】  │        │  regs[RDLEN] = 256 (16×16B)    │
│                      │        │  6. 一个个 struct mbuf 快递盒本体          │◄─DMA──►│  regs[RDH]   = 0 (仅网卡推)    │
│                      │        │     { next, head, len, buf[2048] }        │        │  regs[RDT]   = 15 (CPU归还位)  │
└──────────┬───────────┘        └───────────────────────────────────────────┘        └──────────────┬─────────────────┘
           │                                                                                        │
           └─────────────────── 走 PCIe 总线读写 regs[] (MMIO) / 收 PLIC IRQ 33 中断 ────────────────┘
```

### 物理地盘速查表

| 物理地盘 | 物理地址区间 | 存放内容 | 访问权限 |
| :--- | :--- | :--- | :--- |
| **地盘 1：CPU** | — | 运行 `net.c` + `e1000.c` | 通过内存总线连 RAM，通过 PCIe/MMIO 连网卡 |
| **地盘 2A：RAM 静态区** | `0x8000xxxx` | `tx_ring[16]`、`rx_ring[16]`、`tx_mbufs[16]`、`rx_mbufs[16]`、`e1000_lock` | `ring` 数组 CPU/网卡 DMA 共享；`mbufs` 指针数组**仅 CPU 可见** |
| **地盘 2B：RAM 堆页** | `0x87xxxxxx` | `mbufalloc()` → `kalloc()` 动态申请的一个个独立 `struct mbuf`（互不连续） | CPU 读写 + 网卡 DMA 顺着 `desc.addr` 直接搬运 `buf[]` |
| **地盘 3：E1000 网卡芯片** | `0x4000xxxx` | 所有 `regs[E1000_XXX]` 硬件寄存器、DMA 引擎、PLIC 中断线 | CPU 走 MMIO 读写 `regs[]`；硬件管 `H`，软件管 `T` |

---

## 三、MMIO vs DMA：为什么改 `regs[E1000_TDT]` 能改网卡寄存器并启动 DMA？

### 3.1 `regs[E1000_TDT] = 1` 明明是 C 数组赋值，怎么就改到网卡芯片里去了？（MMIO 原理）

1. **开机划门牌号（`kernel/pci.c`）**：
   开机时 `pci_init()` 扫描 PCIe 配置空间（`0x30000000`），认出 QEMU 虚拟的 Intel E1000 网卡（Vendor/Device ID `0x100e8086`），往它的 **BAR0（Base Address Register 0）** 写入物理基址 **`0x40000000`**，并把 `(uint32 *)0x40000000` 传给 `e1000_init()` 存入 `static volatile uint32 *regs`。
2. **为什么寄存器宏定义都要 `/ 4`？**
   Intel 手册给的是**字节偏移**（例如 `TDT` 在 `+0x03818` 字节处）。但 C 代码里 `regs` 是 `volatile uint32 *`（每格占 **4 字节**），因此 `kernel/e1000_dev.h` 定义为 `#define E1000_TDT (0x03818 / 4)`，这样 `regs[E1000_TDT]` 的实际地址刚好就是 `0x40000000 + 0x03818 = 0x40003818`！
3. **主板总线地址译码器截胡改道**：
   编译器根本不知道什么是网卡，它老老实实把 `regs[E1000_TDT] = 1` 翻译成一条普通存数指令 `sw`（往物理地址 `0x40003818` 写 `1`）。主板上的硬件地址译码器看一眼高位：
   * `0x8000xxxx` → 放行去**内存条 RAM**；
   * `0x10000000` → 拐弯去 **UART 串口芯片**；
   * `0x4000xxxx` → 拐弯走 PCIe 总线送进 **E1000 网卡芯片**，芯片内部电路直接把 `TDT` 硬件触发器改成 `1`！
4. **为什么 `regs` 必须加 `volatile`？**
   警告 GCC 编译器：“这指针背后焊着真硬件！禁止优化掉重复读写，禁止缓存进 CPU 寄存器，每次读写都必须真实发出 `lw`/`sw` 走总线！”

### 3.2 先分家：`regs[]` 是 MMIO，不是 DMA！那改了 `regs` 为什么会触发 DMA？

| 机制 | 谁发起？ | 物理路径 | 单次数据量 | 形象比喻 |
| :--- | :--- | :--- | :--- | :--- |
| **MMIO**（读写 `regs[]`） | **CPU 发起** | CPU → PCIe → 网卡寄存器 | 4 字节（控制指令） | 老板（CPU）按门铃 / 告诉货车司机仓库地址 |
| **DMA**（直接内存访问） | **网卡自己发起** | 网卡 → 总线 → **内存条 RAM** | 几十 ~ 上千字节 | 货车司机（网卡）**自己开车进内存仓库装卸货，全程绕过 CPU！** |

**CPU 写一下 `regs[E1000_TDT]` 点火启动 DMA 的 4 步纯硬件连锁反应**：
1. **主板直通公路**：内存控制器同时连着 CPU 和 PCIe 总线上的网卡（PCIe Bus Mastering），网卡天生有权直接读写 RAM。
2. **开机已报坐标**：`e1000_init()` 早就通过 MMIO 把 `tx_ring` 首地址和长度 `256` 写死在网卡肚子里的 `TDBAL`/`TDLEN` 里了。
3. **芯片内部硬件比较器盯梢 `TDH != TDT`**：平时 `TDH == TDT` 网卡休眠；一旦 CPU 通过 MMIO 改大 `TDT`，硬件比较器瞬间拉高电平检测到 `TDH != TDT`！
4. **DMA 引擎自主跑腿**：网卡自己算 `TDBAL + TDH × 16` → DMA 读 RAM 里的 `tx_ring[TDH]` 拿到 `addr`/`length` → DMA 顺着 `addr` 拉走 RAM 里 `mbuf->buf` 发上网线 → DMA 往 RAM 里回写 `tx_ring[TDH].status |= DD` 并把自己的 `TDH` 加 1！

### 3.3 E1000 核心寄存器地址全景表（`kernel/e1000_dev.h`）

| 组别 | 宏名 | 字节偏移 | 实际物理地址 | 作用 | 本实验是否手动操作 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **总控/中断** | `E1000_CTL` | `+0x00000` | `0x40000000` | 设备总控（开机软重启 `RST`） | `e1000_init` 已配好 |
| | `E1000_ICR` | `+0x000C0` | `0x400000C0` | 中断确认（`e1000_intr` 写 `0xffffffff` 清中断） | `e1000_intr` 已配好 |
| | `E1000_IMS` | `+0x000D0` | `0x400000D0` | 中断使能开关（开收包中断 `RXDW`） | `e1000_init` 已配好 |
| **发包 (TX)** | `E1000_TCTL` / `TIPG` | `+0x00400` / `10` | `0x40000400` | 开启发包、短包自动补零、帧间隔 | `e1000_init` 已配好 |
| | `E1000_TDBAL` | `+0x03800` | `0x40003800` | 发包环物理基址 `= (uint64)tx_ring` | `e1000_init` 写 1 次 |
| | `E1000_TDLEN` | `+0x03808` | `0x40003808` | 发包环总字节数 `= 256`（16×16B） | `e1000_init` 写 1 次 |
| | `E1000_TDH` | `+0x03810` | `0x40003810` | 发包硬件头指针（初值 0，**仅网卡推进**） | 无需碰 |
| | ⭐ **`E1000_TDT`** | `+0x03818` | `0x40003818` | **发包软件尾指针（按门铃！）** | ⭐ **`e1000_transmit` 读写** |
| **收包 (RX)** | `E1000_RCTL` | `+0x00100` | `0x40000100` | 开启收包、收广播、2048B 缓冲、剥离 CRC | `e1000_init` 已配好 |
| | `E1000_RDBAL` | `+0x02800` | `0x40002800` | 收包环物理基址 `= (uint64)rx_ring` | `e1000_init` 写 1 次 |
| | `E1000_RDLEN` | `+0x02808` | `0x40002808` | 收包环总字节数 `= 256`（16×16B） | `e1000_init` 写 1 次 |
| | `E1000_RDH` | `+0x02810` | `0x40002810` | 收包硬件头指针（初值 0，**仅网卡推进**） | 无需碰 |
| | ⭐ **`E1000_RDT`** | `+0x02818` | `0x40002818` | **收包软件尾指针（归还空碗！）** | ⭐ **`e1000_recv` 读写** |
| | `E1000_RDTR` / `RADV` | `+0x02820` / `2C` | `0x40002820` | 中断延迟计时器（设 0，来包立刻中断） | `e1000_init` 已配好 |
| **MAC 过滤** | `E1000_MTA` / `RA` | `+0x05200` / `5400` | `0x40005400` | 多播表清零 + 写入本机 MAC `52:54:00:12:34:56` | `e1000_init` 已配好 |

> **减负记住**：全表十几个寄存器里，你写代码真正要碰的**只有 `regs[E1000_TDT]` 和 `regs[E1000_RDT]` 这 2 个**！

---

## 四、5 种核心 C 数据类型与精确到字节的内存布局

> **重要纠偏 1**：`struct mbuf` **不在 `tx_ring` / `rx_ring` 里面**！`ring` 每格只有 16 字节，装不下 2000 多字节的大盒子；一个个 `mbuf` 散落在 `kalloc()` 分配的不连续 4KB 物理页里，全靠 `ring[i].addr` 和 `mbufs[i]` 指针把它们牵成“目录”。

### 4.1 全部 5 种数据类型定义

1. **`struct tx_desc`（16 字节，硬件死规定，`tx_ring[16]` 元素，总 256B）**：
   ```c
   struct tx_desc {
     uint64 addr;    // ⭐ 8B：填 (uint64)m->head（数据字节流起点，不是 m！）
     uint16 length;  // ⭐ 2B：填 m->len
     uint8  cso;     //    1B：硬件校验和偏移（本实验为 0）
     uint8  cmd;     // ⭐ 1B：填 E1000_TXD_CMD_EOP | E1000_TXD_CMD_RS
     uint8  status;  // ⭐ 1B：发包前清 0；网卡发完把第 0 位写成 DD = 1
     uint8  css;     //    1B：校验和起点（0）
     uint16 special; //    2B：VLAN 等（0）
   };
   ```
   * **`EOP`（End Of Packet）**：告诉网卡这是完整一包的结尾，别等下一格拼接；
   * **`RS`（Report Status）**：命令网卡发完后**必须往 `status` 盖回 `DD = 1`**（漏了 `RS`，网卡发完不盖章，下一圈就会以为环永满！）。

2. **`struct rx_desc`（16 字节，硬件死规定，`rx_ring[16]` 元素，总 256B）**：
   ```c
   struct rx_desc {
     uint64 addr;    // ⭐ 8B：填新空盒的 (uint64)rx_mbufs[idx]->head
     uint16 length;  // ⭐ 2B：只读！网卡 DMA 写进来的实收字节数
     uint16 csum;    //    2B：校验和（不用）
     uint8  status;  // ⭐ 1B：查 (status & E1000_RXD_STAT_DD)；换完新碗清 0
     uint8  errors;  //    1B：错误标志（不用）
     uint16 special; //    2B：特殊字段（不用）
   };
   ```

3. **`struct mbuf`（约 2068 字节，`kernel/net.h`，`mbufalloc` 调 `kalloc` 分配一整页 4096B）**：
   ```c
   struct mbuf {
     struct mbuf  *next;          // +0x00 (8B)：上层 socket 排队用链表指针
     char         *head;          // +0x08 (8B)：指向 buf[] 中有效数据的起点
     unsigned int len;            // +0x10 (4B)：从 head 起有效数据的字节数
     char         buf[MBUF_SIZE]; // +0x14 (2048B)：真正存放以太网帧字节流的仓库
   };
   ```
   * **为什么要有 `head` + 前置留白 `headroom`？** 发包时协议栈从后往前依次拼 UDP 头 → IP 头 → 以太网头，直接用 `mbufpush()` 把 `head` 指针往前挪即可，**零字节搬移**；收包时 `mbufalloc(0)` 让 `head = &buf[0]`，`net_rx()` 用 `mbufpull()` 往后剥头。

4. **`struct mbuf *`（8 字节指针，`tx_mbufs[16]` / `rx_mbufs[16]` 元素，各 128B）**：
   纯 CPU 私有“底联数组”，**网卡根本不知道它们的存在**！

5. **`volatile uint32 *regs`（指向网卡 MMIO 的 32 位数组指针，每格 4 字节）**。

### 4.2 精确到字节偏移的指针指向图（以 TX 第 0 格为例）

```text
  [RAM 静态区 256B]                     [RAM 静态区 128B]
  tx_ring[0] (struct tx_desc, 16B)     tx_mbufs[0] (struct mbuf *, 8B)
  ┌─────────────────────────┐          ┌─────────────────────────┐
  │ addr   = 0x87F20094 ────┼───┐      │ 0x87F20000 ─────────────┼───┐
  │ length = 64             │   │      └─────────────────────────┘   │
  │ cmd    = EOP | RS       │   │         (CPU 私藏！指着结构体头)     │
  │ status = DD (0 或 1)    │   │                                    │
  └─────────────────────────┘   │                                    ▼
     (网卡 DMA 读这张工单！)      │      [RAM 堆区: kalloc 出的独立 4KB 物理页]
                                │      struct mbuf 本体 (首地址 0x87F20000)
                                │      ┌────────────────────────────────────────┐
                                │      │ +0x00  next (8B) : NULL                │
                                │      │ +0x08  head (8B) : 0x87F20094 ──┐      │
                                │      │ +0x10  len  (4B) : 64           │      │
                                │      ├─────────────────────────────────┼──────┤
                                │      │ +0x14  buf[0..127]  (headroom)  │      │
                                └─────►│ +0x94  buf[128..191](64B真数据) ◄┘      │
                                       │        buf[192..2047] (空闲)            │
                                       └────────────────────────────────────────┘
```

### 4.3 两个必须吃透的指针灵魂拷问

1. **问：`tx_ring[i].addr` 已经存了地址，为什么还要专门建 `tx_mbufs[16]`？**
   因为 `tx_ring[i].addr` 存的是 **`0x87F20094`（`m->head`，落在 `buf[]` 中间）**，根本不是 `struct mbuf` 首地址 `0x87F20000`！调用 `mbuffree(m)` → `kfree(m)` 必须传入页对齐的结构体首地址 `0x87F20000`，传 `m->head` 会当场 `panic`，而且由于 headroom 长度可变也倒推不回去！
2. **问（⚠️ 常见误区）：`tx_mbufs[idx] = m;` 是把 `m` 的数据备份了一份吗？写完能直接 `mbuffree(m)` 吗？**
   **绝对不是备份！绝对不能现在 `mbuffree(m)`！**
   `tx_mbufs[idx]` 存的是 **指针（8 字节门牌号）**，整个内存条里从头到尾只有**唯一那 1 个 `0x87F20000` 快递盒**（零拷贝 Zero-Copy）！此时网卡 DMA 还没去读它，立刻 `mbuffree(m)` 会导致：
   * 刚把唯一房间退租，网卡 DMA 读出一坨被别人覆盖的乱码；
   * 下一圈再 `mbuffree(tx_mbufs[idx])` 造成 Double Free 直接内核崩溃！

| 发包内存管理方案 | 做法 | 评价 |
| :--- | :--- | :--- |
| 方案 1：深拷贝备份 | 复制 2KB 再立刻 `mbuffree(m)` | ❌ 白白浪费 CPU 拷贝，吞吐暴跌 |
| 方案 2：死等发完再 free | 写 `TDT` 后死循环等 `DD==1` 再 free | ❌ 网卡发包慢如蜗牛，CPU 干等，16 格流水线白建 |
| ✅ **方案 3：零拷贝 + 懒惰释放（xv6 做法）** | 仅抄下门牌号 `tx_mbufs[idx] = m` 立刻返回；等下一圈绕回确认 `DD==1` 再顺手 `mbuffree` 旧包！ | ✅ **0 拷贝 + 0 死等**，最多暂存 16 个旧包（有死上限，无内存泄漏） |

---

## 五、双环四指针机制：`TDH/TDT`、`RDH/RDT` 与 `DD` 完工章

### 5.1 千万别混：发包和收包各有一对 `H/T`（共 4 个寄存器，不共用！）

| 方向 | 硬件头指针 **`H`**（只归网卡改） | 软件尾指针 **`T`**（只归 CPU 改） | 开机初值 | `H` 到 `T` 之间夹着什么？ |
| :--- | :--- | :--- | :--- | :--- |
| **发包环 (TX)** | `regs[E1000_TDH]` | `regs[E1000_TDT]` | `TDH = 0, TDT = 0` | CPU 刚塞进去、等网卡发走的包（开机无货，`H == T` 让网卡休眠） |
| **收包环 (RX)** | `regs[E1000_RDH]` | `regs[E1000_RDT]` | `RDH = 0, RDT = 15` | CPU 提前摆好、归网卡接包的 15 个空碗（15 号当哨兵防止 `H == T`） |

* **硬件铁律**：无论是 TX 还是 RX，**硬件 `H` 永远追着软件 `T` 跑，一旦 `H == T` 硬件立刻停工！**
* **为什么收包软件每次从 `(regs[E1000_RDT] + 1) % 16` 开始检查？**
  因为 `RDT` 指向软件“最后归还的那个哨兵位”（开机是 `15`），紧挨着它的下一格 `(15 + 1) % 16 = 0` 正好就是网卡收到第 1 个包放进去的位置！以后每收完一格把 `RDT` 推进到 `idx`，下一待收位永远是 `(RDT + 1) % 16`！

### 5.2 `DD`（Descriptor Done）完工章的统一含义

**`DD` 位永远在 RAM 里的 `ring[idx].status`（第 0 位），不在网卡 `regs[]` 里！**
它永远表示 **“网卡干完这一格的活，给 CPU 盖的完工章”**（网卡盖 `1`，CPU 处理完擦回 `0`）：
* **发包环 `tx_ring[idx]`**：`DD == 0` → 旧包还没发完（环满！）；**`DD == 1`** → 旧包已发上网线，格子安全空闲，可 `mbuffree` 旧包并装新包！
* **收包环 `rx_ring[idx]`**：`DD == 0` → 还是空碗，没新包；**`DD == 1`** → 网卡已往这格塞满新包且填好了 `length`，CPU 赶紧端走换新碗！

---

## 六、发包全流程（`e1000_transmit()`）：从第 1 包到第 17 包的完整时间轴

### 6.1 `DD` 与 `tx_mbufs[0]` 跨圈变身慢镜头（彻底搞懂“开机 `DD=1` 为什么不会误删”和“怎么知道转了一圈”）

```text
【时刻 0：开机 e1000_init 刚跑完】
   tx_ring[0].status = DD(1)，tx_mbufs[0] = NULL，regs[TDH] = 0，regs[TDT] = 0

【时刻 1：发第 1 个包 m1（idx = regs[TDT] = 0）】
   ① 查 DD == 1 → 放行！（这就是开机必须初始化 DD = 1 的原因，否则第 1 包都进不去）
   ② 查 if (tx_mbufs[0]) → 是 NULL！安全跳过 mbuffree！（第一圈自动不释放）
   ③ 填 tx_ring[0] 并把 status 清 0 💥 你亲手把 DD 擦成了 0！
   ④ 记底联 tx_mbufs[0] = m1（绝不现在 free！）
   ⑤ __sync_synchronize();  regs[TDT] = (0 + 1) % 16 = 1;  放锁 return 0！

【后台异步（几微秒后）】
   网卡硬件看到 TDH(0) != TDT(1) → DMA 读工单和 m1->buf 发上网线 → DMA 往 RAM 盖回 DD = 1，推 TDH = 1！

【时刻 2 ~ 16：连发 m2 ~ m16】
   依次填完 1..15 号格；第 16 个包发完后 regs[TDT] = (15 + 1) % 16 = 0（取模自动转回原点！）

【时刻 17：发第 17 个包 m17（绕回 idx = 0！）】
   ① 查 DD：若还是 0 说明 m1 居然还没发完 → 环满，放锁 return -1；
           若是 1 → 铁证网卡新盖了章，m1 早就发完了！
   ② 查 if (tx_mbufs[0]) → 是 m1（非 NULL！自动识别出转了一圈回来！）→ 立刻 mbuffree(m1) 收尸！
   ③ 填 tx_ring[0]（再次把 DD 擦成 0！）并把 tx_mbufs[0] 覆盖成 m17！
   ④ __sync_synchronize();  regs[TDT] = 1;  放锁 return 0！
```

### 6.2 为什么写 `regs[TDT]` 前必须插一行 `__sync_synchronize();`？

* **拼写注意**：是 `__sync_synchronize();`（有 `n`！GCC 内置内存屏障，无需参数和头文件）。
* **底层原因**：现代编译器和 RISC-V CPU 会乱序执行——如果 CPU 先把写 `regs[TDT]`（`0x40003818`）的门铃发出去了，而前面写 `tx_ring[idx]`（`0x8000xxxx`）的数据还留在 CPU Store Buffer 里没刷进内存条，网卡 DMA 冲进 RAM 就会读到半截垃圾工单！
* `__sync_synchronize();` 一方面禁止编译器重排，另一方面生成 RISC-V 硬件 **`fence`** 指令，强制把所有 RAM 写入彻底落地后，才许去敲 `regs[TDT]` 门铃！

### 6.3 标准实现代码

```c
int
e1000_transmit(struct mbuf *m)
{
  acquire(&e1000_lock);

  // ① 读取软件发包尾指针，确定要填哪一格
  uint32 idx = regs[E1000_TDT];

  // ② 检查 DD 位：为 0 说明上一圈留下的旧包还没发完（发包环满），直接拒收返回 -1
  if ((tx_ring[idx].status & E1000_TXD_STAT_DD) == 0) {
    release(&e1000_lock);
    return -1;
  }

  // ③ 延迟回收（Lazy Freeing）：DD == 1 铁证旧包已发完，若底联非空则安全释放
  if (tx_mbufs[idx])
    mbuffree(tx_mbufs[idx]);

  // ④ 填新工单（务必清零 status 擦掉 DD！）+ 登记底联（零拷贝，不释放新 m）
  memset(&tx_ring[idx], 0, sizeof(tx_ring[idx]));
  tx_ring[idx].addr   = (uint64) m->head;
  tx_ring[idx].length = m->len;
  tx_ring[idx].cmd    = E1000_TXD_CMD_EOP | E1000_TXD_CMD_RS;
  tx_mbufs[idx]       = m;

  // ⑤ 内存屏障落盘 + 推进 TDT 按门铃唤醒网卡 DMA！
  __sync_synchronize();
  regs[E1000_TDT] = (idx + 1) % TX_RING_SIZE;

  release(&e1000_lock);
  return 0;
}
```

---

## 七、收包全流程（`e1000_recv()`）：端菜换空碗 + 两大必考陷阱

### 7.1 硬件后台先干了啥？

1. 外部网线飞来 60B 数据包 → 网卡看 `RDH`（未撞 `RDT`），DMA 读 `rx_ring[RDH].addr` 找到空碗 `rx_mbufs[RDH]->buf`；
2. 网卡 DMA 直接把 60 字节塞进 `buf[]`（⚠️ **网卡不懂结构体，不会修改 `m->len`，此时 `m->len` 仍是 `0`！**）；
3. 网卡 DMA 往 RAM 里的 `rx_ring[RDH]` 写入实收字节数 `length = 60` 并盖上 **`DD = 1`**；
4. 网卡自己推进 `RDH`，并拉响 **PLIC IRQ 33 硬件中断** → CPU 进 `devintr()` → `e1000_intr()`（先写 `regs[E1000_ICR] = 0xffffffff` 清中断）→ 调 `e1000_recv()`！

### 7.2 为什么必须套 `while (1)`？为什么必须先放锁再调 `net_rx(m)`？

1. **必须 `while (1)`（对应 `rxburst` 测试）**：一次中断到达前，网卡可能已经突发连续收了 5 个包（5 个格子的 `DD` 全是 `1`）。必须循环往后一直收到遇见 `DD == 0` 才 `break`！
2. **⭐ 全实验头号死锁坑（ARP 同步回复自死锁）**：
   如果刚收到的包是 **ARP 请求**，`net_rx(m)` 内部会**当场同步调 `e1000_transmit()` 发 ARP 响应**！
   ```text
   e1000_recv() ──► net_rx(m) ──► net_rx_arp() ──► net_tx_arp() ──► e1000_transmit() ──► acquire(&e1000_lock)!!
   ```
   如果没先 `release(&e1000_lock)` 就调用 `net_rx(m)`，同一个 CPU 手握 `e1000_lock` 再次 `acquire(&e1000_lock)`，**当场自死锁 `panic: acquire`！**

### 7.3 两种正确写法对比（官方 Hint 先 `net_rx` vs 先换空碗松锁再 `net_rx`）

| 对比维度 | 写法 A：按官方 Hint（先 `net_rx` 再换空碗） | 写法 B（先用临时变量 `m` 拎出 + 换新碗 + 松锁，再 `net_rx(m)`） |
| :--- | :--- | :--- |
| **锁怎么处理？** | ⚠️ **`e1000_recv()` 绝不能持 `e1000_lock` 调 `net_rx`**（可不加锁依赖 PLIC 单中断串行，或另建独立 `rx_lock`） | ✅ 直接复用原版唯一 `e1000_lock` 保护收包环，在调 `net_rx(m)` 前一次放锁 |
| **归还空碗时机** | `net_rx()` 跑完协议栈才推进 `RDT` | 更早把新空碗还给网卡，抗突发流量更强 |
| **关键注意** | **二选一！绝对不要把两套代码同时留在一起跑两遍！** | 推荐下面这套最干净、线程安全的标准写法 |

### 7.4 推荐标准实现代码（带锁 + 零死锁）

```c
static void
e1000_recv(void)
{
  while (1) {
    acquire(&e1000_lock);

    // ① 下一个待验收格子永远是 (RDT + 1) % 16（开机 RDT=15 → 第一个查 0 号格）
    uint32 idx = (regs[E1000_RDT] + 1) % RX_RING_SIZE;

    // ② 查 DD 位：为 0 说明这格还是空碗（后面没新包了）→ 放锁 break 退出！
    if ((rx_ring[idx].status & E1000_RXD_STAT_DD) == 0) {
      release(&e1000_lock);
      break;
    }

    // ③ 左手拎出满盘 m，用工单里的实收字节数把 m->len 从 0 撑大成真实长度！
    struct mbuf *m = rx_mbufs[idx];
    mbufput(m, rx_ring[idx].length);

    // ④ 右手立刻补进全新空碗 + 改工单 addr + 擦回 DD = 0！
    rx_mbufs[idx] = mbufalloc(0);
    if (!rx_mbufs[idx])
      panic("e1000");
    rx_ring[idx].addr   = (uint64) rx_mbufs[idx]->head;
    rx_ring[idx].status = 0;

    // ⑤ 内存屏障落盘 + 推 RDT 归还空碗给网卡
    __sync_synchronize();
    regs[E1000_RDT] = idx;

    // ⑥ 必须先松锁，再把左手拎着的 m 交给上层协议栈 net_rx(m)！（由上层最终 mbuffree）
    release(&e1000_lock);
    net_rx(m);
  }
}
```

### 7.5 发包 vs 收包终极镜像对照表

| 对比维度 | 发包 `e1000_transmit(m)` | 收包 `e1000_recv()` |
| :--- | :--- | :--- |
| **开机 `DD` 初值** | `1`（空位可写） | `0`（空碗待装） |
| **本次操作下标** | `idx = regs[E1000_TDT]` | `idx = (regs[E1000_RDT] + 1) % 16` |
| **遇 `DD == 0`** | 环满（旧包未发完）→ 放锁返回 `-1` | 没新包了（空碗）→ 放锁 `break` |
| **旧 `mbuf` 处理** | `mbuffree(tx_mbufs[idx])` 释放上一圈旧盒 | 拎出 `m` 调 `mbufput` 后交 `net_rx(m)`（上层释放） |
| **新 `mbuf` 来源** | 上层参数传进来的 `m` | 驱动自己 `mbufalloc(0)` 造的新空碗 |
| **填完状态处理** | `status = 0`（擦 `DD`）+ `__sync_synchronize()` | `status = 0`（擦 `DD`）+ `__sync_synchronize()` |
| **推进软件寄存器** | `regs[E1000_TDT] = (idx + 1) % 16` | `regs[E1000_RDT] = idx` |

---

## 八、测试验收与实战踩坑复盘

### 8.1 踩坑 1：国内环境 `dns` 测试超时（`8.8.8.8` → 阿里云 `223.5.5.5`）

* **现象**：本地环回与协议栈测试（`txone`、`rxone`、`rx`、`rx2`、`rxburst`、`arp`）全部通过，但最后一项 `dns` 超时或无响应。
* **根因**：`user/nettests.c` 的 `dns()` 测试会通过 QEMU user-mode networking（SLIRP）向 Google 公共 DNS **`8.8.8.8:53`** 发送真实外网 UDP 查询包请求 `pdos.csail.mit.edu`；国内网络或未开 UDP 转发的代理常直接丢弃发往 `8.8.8.8:53` 的 UDP 包。
* **解决**：将 `user/nettests.c` 中 `dns()` 的目标 IP 临时改为国内直连的阿里云公共 DNS **`223.5.5.5`**（`(223 << 24) | (5 << 16) | (5 << 8) | 5`），立刻收到真实外网 DNS 响应包并成功解析出 IP！

### 8.2 踩坑 2：Code Review 自查（`e1000_recv()` 切忌保留两套重复代码！）

* 如果调试时在 `e1000_recv()` 里写完“带临时变量 `m` + 松锁”版本后，又在下面顺手写了“按 Hint 不用中间变量 `m`”版本且**忘了注释掉第二段**，就会在同一个包上连续执行两次换碗和两次 `net_rx()`（第二次把刚分配的空脏包送进协议栈、且无锁修改 `rx_ring`/`rx_mbufs`）！
* **自查规范**：`e1000_recv()` 的 `else` 分支里**只能保留一套干净的实现**（推荐使用 7.4 节带锁先换碗再松锁 `net_rx(m)` 的版本）。

### 8.3 踩坑 3：Git 提交流程小坑（`packets.pcap` 与 `-u` 参数）

* 跑完网络测试后目录会生成抓包文件 `packets.pcap`，执行 `git add .` 前务必先 `git status` 检查并用 `rm -f packets.pcap` 清理临时文件，保持提交干净。
* `git push -u origin net` 中的 `-u`（`--set-upstream`）只把当前 `net` 分支的默认同步目标改绑为个人仓库 `origin/net`，**完全不影响** `upstream`（MIT 官方仓库），后续随时可继续 `git fetch upstream` 拉取 `lock`、`fs`、`mmap` 等新实验分支。
