// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;
// 现在要将父进程与子进程使用同一块物理地址，不对其开辟新的物理空间
// 所以先开一个array对应每页pa有多少人在用
#define NPAGES ((PHYSTOP - KERNBASE) / PGSIZE)
//设置一个结构体，将数组加上一个锁
struct {
  struct spinlock lock;
  int cnt[NPAGES];
}refcnt;
//找到某一个pa对应分配的那一页数组索引
static int 
pa2idx(uint64 pa)
{
  if(pa < KERNBASE || pa >= PHYSTOP)
    panic("pa2idx");
  return (pa - KERNBASE) / PGSIZE;
}


void
kinit()
{
  initlock(&kmem.lock, "kmem");
  //锁的设置
  initlock(&refcnt.lock,"refcnt");

  freerange(end, (void*)PHYSTOP);
}
//涉及到初始化内存
void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);

  //将这些空间进行free,以后分配的时候可以使用
  //p到pa_end - 一页，避免不够一页但是也分配;(char *) 是为了p+= PGSIZE的时候就是每次一页4096*1的字节
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE){
    //加锁
    acquire(&refcnt.lock);
    // 为什么必须先 release(&refcnt.lock) 再调 kfree(p)
    // freerange() 想把空地挂进 kmem.freelist 空闲链表，它自己懒得再写一遍“涂垃圾值 + 头插链表”的代码，于是直接复用现成的 kfree(p)：
    // 如果 freerange 不先写 = 1：
    // cnt 原本是 0  ──► 进 kfree() ──► 哨兵检查 (0 < 1) ──► 💥 当场误报 panic("kfree ref")，开机失败！

    // freerange 先写 = 1 之后：
    // 先把 cnt 设成 1 ──► 进 kfree() ──► 通过哨兵体检 (>= 1)
    //                               ──► cnt-- (1 变成 0！)
    //                               ──► 不触发 > 0 提前返回
    //                               ──► 顺利涂满垃圾值 1 并挂进空闲链表！(此时真实计数正好是 0)
    refcnt.cnt[pa2idx((uint64)p)] = 1;
    //因为 kfree(p) 函数自己里面第一件事也是 acquire(&refcnt.lock)！ 
    // 如果这里不先松手释放锁就调 kfree(p)，同一个 CPU 核手里攥着锁又在门外苦等同一把锁，当场就会自己把自己死锁（panic("acquire")）
    release(&refcnt.lock);
    kfree(p);
  }
}

// Free the page of physical memory pointed at by v,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;
  //新建一个局部变量
  int idx;
  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // 找到pa对应的数组索引
  idx = pa2idx((uint64)pa);

  acquire(&refcnt.lock);
  // 为了避免重复释放空闲页（Double Free），进来前引用计数至少必须是 1；
  // 刚开机时数组全为 0，所以 freerange() 在调 kfree(p) 前会先把该页设为 1，进来一减正好变 0！
  if(refcnt.cnt[idx] < 1)
    panic("kfree ref");
  refcnt.cnt[idx] --;
  // 减 1 后如果还大于 0，说明还有别的进程在共享这块物理页，只减计数并解锁返回，绝不回收！
  if(refcnt.cnt[idx] > 0)
  {
    //上面已经拿到了锁，所以你要还回去
    release(&refcnt.lock);
    return ;
  }
  //还回去锁
  release(&refcnt.lock);


  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  //从freelist中拿取一页空闲的地址
  if(r)
    kmem.freelist = r->next;
  release(&kmem.lock);

  if(r){
    memset((char*)r, 5, PGSIZE); // fill with junk

    //kalloc后说明肯定有一个地方正在使用这张物理页
    acquire(&refcnt.lock);
    refcnt.cnt[pa2idx((uint64)r)] = 1;
    release(&refcnt.lock);
  }
  return (void*)r;
}

//在我们COW fork后child指向parent的pa,但是这里没有用kalloc(后边用到写操作再kalloc);
void krefinc(uint64 pa)
{
  int idx = pa2idx(pa);              // 1. 算出这块物理页在账本里的编号
  acquire(&refcnt.lock);             // 2. 锁门
  if(refcnt.cnt[idx] < 1){           // 3. 防呆哨兵：只能分享“正在被使用”的页！
    panic("krefinc");                //    如果人数 < 1 说明这是块空闲废页，绝对出 Bug 了，当场报警！
  }
  refcnt.cnt[idx]++;                 // 4. 合租人数 +1
  release(&refcnt.lock);             // 5. 开门还锁
}
// 就在下一步改 uvmcopy()（fork 创建子进程）的时候！
// 子进程不申请新物理页，而是直接连到父进程的物理页 pa 上，所以调一句 krefinc(pa)，把人数从 1 改成 2。
int krefcnt(uint64 pa)
{
  int n;

  acquire(&refcnt.lock);             // 1. 锁门（防止读的时候正好有别的 CPU 核在改）
  n = refcnt.cnt[pa2idx(pa)];        // 2. 把人数抄进局部变量 n
  release(&refcnt.lock);             // 3. 开门还锁

  return n;                          // 4. 返回人数
}

// 后面处理 COW 缺页时做一个超级聪明的优化：
// 假如父进程和子进程原来合租一页（cnt = 2），后来子进程退出把这页 kfree 了，人数降回了 1，但父进程页表里还贴着 PTE_COW 只读标签。
// 等父进程试图往这页写数据时触发缺页，内核调一下 krefcnt(pa) 一看：只剩 1 个人了！
// 那还折腾啥？连 kalloc() 领新页和 memmove() 拷贝 4KB 都直接省掉，把这页的标签撕掉、恢复写权限 PTE_W 就地接着用！（既省内存又快！）