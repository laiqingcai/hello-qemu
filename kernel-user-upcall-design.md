# 内核触发用户态函数（UserRunHw）的设计方案对比分析

> 场景：`hello.ko` 需要在某个内核时序点（定时器、中断、其他驱动回调等）
> 触发用户态库 `libHello.a` 中的 `UserRunHw()`，由后者通过
> `ioctl(HELLO_IOC_USER_RUN_HW)` 再进入内核的 `user_run_hw()`。
>
> 内核版本：Linux 6.12（`CONFIG_EVENTFD=y`，`CONFIG_UIO` 未启用）。
>
> **最终落地方案见第 14 节（已在本工程实现并通过 QEMU/gdb 验证）。**

---

## 1. 核心约束：内核不能直接调用用户态函数

Linux 内核和用户进程处于不同的地址空间，没有链接关系，也没有可用的调用栈。
因此"由 hello.ko 调用 UserRunHw"在实现上只能变成**内核发通知，用户态收到通知后
自己调用 UserRunHw，再通过 ioctl 回到内核**：

```
内核事件源（timer / workqueue / 中断 / 其他驱动）
   └─ 通知用户态（eventfd / poll+read / netlink / 信号）
          └─ 用户态事件循环被唤醒
                 └─ UserRunHw()
                        └─ ioctl(HELLO_IOC_USER_RUN_HW)
                               └─ hello_ioctl() -> user_run_hw()
```

如果"触发 decode"完全可以由内核完成，那么更简单的设计是让内核触发路径直接
调用 `user_run_hw()`，不需要 `UserRunHw` 这一圈回环。只有当用户态必须参与
（私有解码库、许可证限制、用户态 mmap 硬件、策略/日志等）时，才需要下面的
"内核通知 + 用户态回调"架构。

---

## 2. 设计前需要明确的四个问题

| 问题 | 影响 |
| --- | --- |
| **触发上下文**：定时器、workqueue、软中断还是硬中断？ | 硬中断里只能做 `eventfd_signal()`、`wake_up()` 等原子操作，不能 `mutex_lock`、`kmalloc(GFP_KERNEL)`、发 netlink |
| **消费者模型**：单个固定 daemon，还是多进程/多实例？ | 单客户端可用全局 ctx；多客户端需要 per-file/链表或 netlink |
| **事件语义**：允许合并，还是每个事件都必须处理？ | eventfd 是计数器，会合并；要保序/不丢需要 kfifo 队列或 seq |
| **是否要结果**：发完即止，还是等 `UserRunHw()` 完成后拿结果？ | 需要同步结果时要设计 completion + 超时，或用户态完成后再 ioctl 回传 |

---

## 3. 方案总览与对比

| 方案 | 通知机制 | 硬中断可用 | 多客户端 | 带负载/保序 | 复杂度 | 典型场景 |
| --- | --- | --- | --- | --- | --- | --- |
| **A. eventfd + poll**（推荐） | 用户注册 eventfd，内核 `eventfd_signal()` | 是 | 可做（每客户端一个） | 计数器合并 | 低 | 单/少量客户端的异步事件 |
| **B. poll/read + waitqueue + kfifo** | 字符设备可读事件 | 是（入队+唤醒） | 可做 | 是（队列保序、可带 payload） | 中 | 事件不能丢、要带参数 |
| **C. generic netlink** | genl multicast | 需转 workqueue | 是 | 是（结构化属性） | 高 | 多客户端、复杂协议、跨进程 |
| **D. fasync / SIGIO** | 信号 | 是 | 是 | 否 | 低 | 老式异步通知，不适合复杂逻辑 |
| **E. call_usermodehelper** | 内核启动新用户进程 | 否（需可睡眠上下文） | 否 | 否 | 低 | 固件加载类一次性动作 |
| **F. UIO / VFIO** | 用户态 poll 中断 | 内核 ISR 侧 | 每设备单客户端 | 硬件寄存器/内存 | 中 | 硬件中断驱动用户态解码 |

---

## 4. 方案 A：eventfd 通知 + 用户态事件循环（推荐）

### 4.1 时序

```
hello.ko 内核触发点（timer / workqueue / IRQ）
  hello_trigger_user_run()
      eventfd_signal(ctx)
              │
              ▼  eventfd 变为可读
用户态 libHello.a 事件线程
  poll(eventfd) 返回
  read(eventfd) 清计数
  on_event()  ──> UserRunHw()
                     ioctl(HELLO_IOC_USER_RUN_HW)
                         └─> hello_ioctl() -> user_run_hw()
```

### 4.2 内核侧实现

```c
#include <linux/eventfd.h>
#include <linux/spinlock.h>

static DEFINE_SPINLOCK(hello_efd_lock);
static struct eventfd_ctx *hello_efd;   /* 单客户端简化版 */

static long hello_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    unsigned long flags;

    switch (cmd) {
    case HELLO_IOC_REGISTER_EVENTFD: {
        struct eventfd_ctx *ctx = eventfd_ctx_fdget((int)arg);

        if (IS_ERR(ctx))
            return PTR_ERR(ctx);

        spin_lock_irqsave(&hello_efd_lock, flags);
        swap(hello_efd, ctx);          /* 旧 ctx 在锁外 put */
        spin_unlock_irqrestore(&hello_efd_lock, flags);

        if (ctx)
            eventfd_ctx_put(ctx);
        return 0;
    }
    case HELLO_IOC_USER_RUN_HW:
        user_run_hw();
        return 0;
    default:
        return -ENOTTY;
    }
}

/* 可在 timer / workqueue / 中断上下文中调用 */
static void hello_trigger_user_run(void)
{
    unsigned long flags;

    spin_lock_irqsave(&hello_efd_lock, flags);
    if (hello_efd)
        eventfd_signal(hello_efd);
    spin_unlock_irqrestore(&hello_efd_lock, flags);
}
```

清理（模块退出或文件关闭时）：

```c
spin_lock_irqsave(&hello_efd_lock, flags);
ctx = hello_efd;
hello_efd = NULL;
spin_unlock_irqrestore(&hello_efd_lock, flags);
if (ctx)
    eventfd_ctx_put(ctx);
```

> 注意：本内核 6.12 中 `eventfd_signal()` 只有一个参数 `ctx`
> （内部调用 `eventfd_signal_mask()`）。不同内核版本签名可能不同。
>
> 多客户端时不要把 ctx 放全局单例，而应放进 `file->private_data`
> 并用链表保存各客户端 ctx，触发时逐个 signal。

### 4.3 用户库实现

```c
#include <sys/eventfd.h>
#include <poll.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>

int HelloStartEventLoop(void (*on_event)(void))
{
    int devfd, efd, ret;
    struct pollfd pfd;
    uint64_t cnt;

    efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    devfd = open("/dev/hello", O_RDWR);
    if (efd < 0 || devfd < 0)
        return -1;

    ret = ioctl(devfd, HELLO_IOC_REGISTER_EVENTFD, efd);
    if (ret < 0)
        return -1;

    pfd.fd = efd;
    pfd.events = POLLIN;

    for (;;) {
        ret = poll(&pfd, 1, -1);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (read(efd, &cnt, sizeof(cnt)) < 0 && errno != EAGAIN)
            return -1;

        /* eventfd 是计数器，cnt 表示合并了多少次触发 */
        on_event();                 /* 这里调用 UserRunHw() */
    }
}
```

应用只需注册回调：

```c
static void on_kernel_event(void)
{
    UserRunHw();
}

int main(void)
{
    return HelloStartEventLoop(on_kernel_event);
}
```

### 4.4 触发点放在哪

新增内核内部函数 `hello_trigger_user_run()`，由真正的时序源调用：

- **定时器**：`timer_setup()` + `mod_timer()` 到期后 signal；
- **其他驱动/子系统回调**：状态变化时 signal；
- **硬件中断**：ISR 里 `eventfd_signal()`，或经 `irq_work`/workqueue；
- **调试阶段**：debugfs 写属性触发，方便先验证通路。

### 4.5 优缺点

- 优点：内核侧代码最少；`eventfd_signal()` 可在 IRQ 上下文使用；每个客户端
  独立的 fd，生命周期清晰。
- 缺点：eventfd 本质是计数器，连续触发会被合并；不携带 payload；
  跨进程共享需要额外设计。

---

## 5. 方案 B：字符设备 poll/read + waitqueue + kfifo

适用于"事件不能丢、要带序号/参数、需要严格保序"的场景。

```c
struct hello_event {
    u32 seq;
    u32 type;
    u64 data;
};

static DEFINE_SPINLOCK(ev_lock);
static struct kfifo ev_fifo;
static wait_queue_head_t ev_wq;

/* 触发点只做入队 + 唤醒；需要 payload 时可先在 workqueue 中准备 */
static void hello_trigger_user_run(struct hello_event *ev)
{
    unsigned long flags;

    spin_lock_irqsave(&ev_lock, flags);
    kfifo_in(&ev_fifo, ev, 1);
    spin_unlock_irqrestore(&ev_lock, flags);
    wake_up_interruptible(&ev_wq);
}

static __poll_t hello_poll(struct file *file, poll_table *wait)
{
    __poll_t mask = 0;

    poll_wait(file, &ev_wq, wait);
    if (!kfifo_is_empty(&ev_fifo))
        mask |= EPOLLIN | EPOLLRDNORM;
    return mask;
}

static ssize_t hello_read(struct file *file, char __user *ubuf,
                          size_t count, loff_t *ppos)
{
    struct hello_event ev;
    unsigned long flags;
    int ret;

    if (wait_event_interruptible(ev_wq, !kfifo_is_empty(&ev_fifo)))
        return -ERESTARTSYS;

    spin_lock_irqsave(&ev_lock, flags);
    ret = kfifo_out(&ev_fifo, &ev, 1);
    spin_unlock_irqrestore(&ev_lock, flags);

    if (ret != 1)
        return -EAGAIN;
    if (copy_to_user(ubuf, &ev, sizeof(ev)))
        return -EFAULT;
    return sizeof(ev);
}
```

用户态：

```
poll(devfd) -> read(devfd, &ev) -> 按 ev.type 调 UserRunHw(ev.seq)
```

如果需要结果，用户态处理完成后可用
`ioctl(fd, HELLO_IOC_COMPLETE_EVENT, seq)` 把状态回传内核，内核按 seq 配对。
注意：不要在 IRQ 上下文中做可能睡眠的 kfifo 操作（本例用 spinlock 保护的
`kfifo_in` 不会睡眠，但带 `GFP_KERNEL` 的扩展分配不行）。

优点：保序、不丢事件、可带 payload、可做背压；缺点：代码量比 eventfd 多，
需要管理队列深度和内存上限。

---

## 6. 方案 C：generic netlink

适用于多客户端、结构化消息、需要请求/响应协议的场景。

- 内核注册 genl family + multicast group；
- 事件到来时 `genlmsg_multicast()` 广播；
- 用户态 socket 订阅 group，`recvmsg()` 后调用 `UserRunHw()`；
- **不能在硬中断中直接发送 netlink**，需要转 workqueue；
- 需要考虑 net namespace、权限、消息丢失/缓冲上限。

优点：标准、可多监听者、可携带属性、双向通信；缺点：代码复杂、调试成本高。

---

## 7. 方案 D：fasync / SIGIO

```c
kill_fasync(&hello_async_queue, SIGIO, POLL_IN);
```

用户态通过 `fcntl(fd, F_SETOWN, getpid())` + `FASYNC` 注册信号。
信号处理函数里不能安全地 `open()`/`ioctl()`，只能置标志位，再由主循环处理。
适合兼容老式异步 I/O 接口，不推荐作为复杂事件架构。

---

## 8. 方案 E：call_usermodehelper

```c
call_usermodehelper("/usr/bin/hello_agent", argv, envp, UMH_WAIT_PROC);
```

内核直接启动一个新进程。问题：

- 新进程不是原来的 app，拿不到原进程的上下文/状态；
- 默认以 root 运行，权限模型差；
- 频繁事件开销大；
- 需要可睡眠上下文，不能在中断里调用。

只适合固件加载这类一次性动作，不适合本场景的持续事件通知。

---

## 9. 方案 F：UIO / VFIO（硬件中断驱动用户态解码）

如果 `user_run_hw` 的本质是"硬件完成一次 decode，用户态去读结果/继续处理"，
那么更规范的设计是 UIO/VFIO：

- 内核 ISR 只做中断确认、禁能；
- 用户态 `poll()/read()` `/dev/uioN` 等待中断；
- 用户态完成解码后写 `1` 重新使能中断。

这是"硬件中断 -> 用户态驱动/解码"的标准做法，避免自定义 ioctl 回环和
额外的内核/用户态通知协议。注意：本内核当前 `.config` 未启用 `CONFIG_UIO`，
需要按需开启。

---

## 10. 选型建议（决策树）

```
内核需要触发用户态动作？
├─ 不需要，内核自己就能完成 decode → 直接调 user_run_hw()，取消 UserRunHw
└─ 需要
   ├─ 本质是硬件中断后用户态解码 → UIO / VFIO
   ├─ 单客户端、异步、事件可合并 → eventfd + poll（方案 A）
   ├─ 事件不能丢 / 要带 payload / 要保序 → poll/read + kfifo（方案 B）
   ├─ 多客户端 / 结构化协议 / 双向 → generic netlink（方案 C）
   └─ 一次性外部程序 → call_usermodehelper（方案 E，谨慎）
```

---

## 11. 关键设计点与常见坑

1. **触发上下文**
   - 硬中断：只能 `eventfd_signal()`、`wake_up()`、spinlock 等原子操作；
   - netlink 发送、`kmalloc(GFP_KERNEL)`、mutex 必须放到 workqueue/线程上下文。
2. **生命周期**
   - 用户进程退出、close fd、rmmod 都要清理 ctx / 队列 / waitqueue；
   - 替换注册的 eventfd 时先换指针，再在锁外 `eventfd_ctx_put()`。
3. **权限**
   - 只允许打开 `/dev/hello` 的进程注册通知 fd；
   - 不要接受任意 fd/指针，避免变成内核通用通知通道。
4. **事件合并与风暴**
   - eventfd 是计数器，会合并；高频触发要限流/合并；
   - 需要每个事件都处理时使用 kfifo + seq。
5. **注册前的事件**
   - 明确策略：丢弃、置 pending 标志、还是等注册时补发。
6. **防死锁**
   - 不要在持内核锁时调用用户态回调或睡眠；
   - 内核不要无条件同步等待用户态结果，必要时加超时。
7. **用户态循环**
   - 正确处理 `poll()` 的 `EINTR`、`read()` 的 `EAGAIN`；
   - 使用 `O_NONBLOCK`，退出时关闭 fd；
   - 建议库用独立线程跑事件循环，回调里再调用 `UserRunHw()`。

---

## 12. 在当前 hello-qemu 工程中的落地步骤（以方案 A 为例）

1. 在 `hello_ioctl.h` 增加：

   ```c
   #define HELLO_IOC_REGISTER_EVENTFD  _IOW(HELLO_IOC_MAGIC, 3, int)
   ```

2. `hello.ko`：
   - 增加 `hello_efd` / `hello_efd_lock`；
   - 实现 `HELLO_IOC_REGISTER_EVENTFD`；
   - 增加 `hello_trigger_user_run()`，先用内核定时器或 debugfs 触发模拟时序；
   - 模块退出和 `release()` 时 `eventfd_ctx_put()`。

3. `libHello.a`：
   - 增加 `HelloStartEventLoop(cb)`：创建 eventfd、注册 ioctl、poll 循环；
   - 回调里调用 `UserRunHw()`。

4. `hello_app`：
   - 改为常驻调用 `HelloStartEventLoop(on_kernel_event)`；
   - initramfs 的 init 脚本启动它后，由内核触发点驱动。

5. 验证：
   - 内核触发后 dmesg 出现 `user lib run hw to trigger decode`；
   - gdb 断点 `user_run_hw` 的调用栈为
     `user_run_hw <- hello_ioctl <- ... <- hello_app`，
     触发源头在定时器/workqueue。

---

## 13. 附：接口定义建议

```c
/* hello_ioctl.h（内核/用户态共享） */
#define HELLO_IOC_MAGIC             'h'
#define HELLO_IOC_PRINT_HELLO       _IO(HELLO_IOC_MAGIC, 1)
#define HELLO_IOC_USER_RUN_HW       _IO(HELLO_IOC_MAGIC, 2)
#define HELLO_IOC_REGISTER_EVENTFD  _IOW(HELLO_IOC_MAGIC, 3, int)
/* 可选：带结果回传的完成接口 */
#define HELLO_IOC_COMPLETE_EVENT    _IOW(HELLO_IOC_MAGIC, 4, struct hello_done)

struct hello_done {
    __u32 seq;
    __s32 status;
};
```

> 具体采用 eventfd、kfifo 还是 netlink，取决于触发上下文、客户端数量和
> 事件语义。若需要，可在本工程中按上述步骤实现并跑 QEMU 验证。

---

## 14. 最终落地方案（已实现并验证）

本节记录 `/home/lqc/share/hello-qemu` 工程最终采用的实现。它对应第 5 节的
**方案 B：字符设备 poll/read + waitqueue + kfifo**，并根据实际需求做了两点
演化：

1. 事件循环从 `hello_app` 移到独立守护进程 `hellod`；
2. 事件武装接口改为"每次调用只触发一个事件，类型和 64 位参数由调用者传入"。

### 14.1 选型结论

| 决策点 | 最终选择 | 原因 |
| --- | --- | --- |
| 通知机制 | 字符设备 poll/read + waitqueue + kfifo | 需要严格保序、需要携带 type + 64 位 data；eventfd 会合并且无 payload |
| 事件循环位置 | 独立 `hellod` 守护进程 | 与 `hello_app` 解耦，app 是否运行不影响事件处理 |
| 触发点 | `print_hello()` 打印完成之后 | 满足"先打印，再触发"的时序要求 |
| 单次触发语义 | 每次调用只入队一个事件 | 便于调用者自由编排 RUN/CHECK/STOP 及以后新增类型 |
| 发送节奏 | 每个事件间隔 `trigger_delay_ms` | 保留内核侧可观测的时序 |
| 批结束 | 调用者显式触发 `HELLO_EVENT_STOP` | 不再由底层隐式追加，语义更清晰 |

### 14.2 设备与接口

`hello.ko` 创建两个字符设备：

| 设备 | 类型 | 用途 |
| --- | --- | --- |
| `/dev/hello` | 普通字符设备（动态主设备号） | 数据读写 + ioctl |
| `/dev/hello_event` | misc 字符设备（mode 0600） | 内核 -> 用户态事件通道，支持 poll/read |

最终 ioctl / 事件定义（`hello_ioctl.h`）：

```c
#define HELLO_IOC_PRINT_HELLO      _IO('h', 1)   /* 26625 */
#define HELLO_IOC_USER_RUN_HW      _IO('h', 2)   /* 26626 */
#define HELLO_IOC_USER_CHECK_HW    _IO('h', 3)   /* 26627 */

struct hello_event {
	__u32 seq;
	__u32 type;
	__u64 data;        /* 随事件携带的 64 位参数 */
};

#define HELLO_EVENT_USER_RUN_HW     1
#define HELLO_EVENT_STOP            2
#define HELLO_EVENT_USER_CHECK_HW   3
```

事件通过 `/dev/hello_event` 的 `read()` 返回，`type` 决定用户态调用哪个
函数，`data` 是参数，`seq` 是单调递增序号。

### 14.3 内核侧实现

**单事件武装 FIFO**：

```c
struct hello_arm_entry {
	u32 type;
	u64 data;
};

static DEFINE_SPINLOCK(hello_arm_lock);
static DEFINE_KFIFO(hello_arm_fifo, struct hello_arm_entry, 32);
```

**每次调用只入队一个事件**：

```c
static noinline void hello_arm_default_events(u32 type, u64 data)
{
	struct hello_arm_entry e = { .type = type, .data = data };
	unsigned long flags;
	bool was_empty;

	spin_lock_irqsave(&hello_arm_lock, flags);
	was_empty = kfifo_is_empty(&hello_arm_fifo);
	if (kfifo_in(&hello_arm_fifo, &e, 1) != 1)
		pr_warn("hello: arm queue full, drop type=%u\n", type);
	spin_unlock_irqrestore(&hello_arm_lock, flags);

	if (was_empty)
		schedule_delayed_work(&hello_ev_work,
				      msecs_to_jiffies(trigger_delay_ms));
}
```

该函数只用到 spinlock、kfifo 入队和 `schedule_delayed_work()`，因此可以从
进程上下文、workqueue、定时器甚至中断上下文调用。

**发送端每次取一个事件，间隔 `trigger_delay_ms`**：

```c
static void hello_ev_work_fn(struct work_struct *work)
{
	struct hello_arm_entry e;
	unsigned long flags;
	unsigned int n;
	bool more;

	spin_lock_irqsave(&hello_arm_lock, flags);
	n = kfifo_out(&hello_arm_fifo, &e, 1);
	spin_unlock_irqrestore(&hello_arm_lock, flags);
	if (n != 1)
		return;

	hello_queue_event(e.type, e.data);      /* 进入 /dev/hello_event 的 kfifo */

	spin_lock_irqsave(&hello_arm_lock, flags);
	more = !kfifo_is_empty(&hello_arm_fifo);
	spin_unlock_irqrestore(&hello_arm_lock, flags);

	if (more)
		schedule_delayed_work(&hello_ev_work,
				      msecs_to_jiffies(trigger_delay_ms));
}
```

**默认编排放在 `print_hello()` 里**：

```c
static noinline void print_hello(void)
{
	unsigned int i;

	pr_info("hello user lib to kernel\n");     /* 先打印 */

	for (i = 0; i < trigger_count; i++)
		hello_arm_default_events(HELLO_EVENT_USER_RUN_HW, run_data);

	hello_arm_default_events(HELLO_EVENT_USER_CHECK_HW, check_data);
	hello_arm_default_events(HELLO_EVENT_STOP, 0);   /* 显式结束本轮 */
}
```

**ioctl 处理与内核函数**：

```c
case HELLO_IOC_USER_RUN_HW:
	user_run_hw(arg);
	return 0;
case HELLO_IOC_USER_CHECK_HW:
	user_check_hw(arg);
	return 0;

static noinline void user_run_hw(unsigned long data)
{
	pr_info("user lib run hw to trigger decode\n");
	pr_info("hello: user_run_hw data=0x%lx\n", data);
}

static noinline void user_check_hw(unsigned long data)
{
	pr_info("user lib check hw\n");
	pr_info("hello: user_check_hw data=0x%lx\n", data);
}
```

**模块参数**：

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `trigger_delay_ms` | 1000 | 相邻两个事件（含 STOP）间隔 |
| `trigger_count` | 2 | `print_hello()` 触发的 RUN 事件数量 |
| `run_data` | 0x11223344 | RUN 事件携带的参数 |
| `check_data` | 0x55667788 | CHECK 事件携带的参数 |

### 14.4 用户态实现

`libHello.a` 导出：

```c
int PrintHello(void);                 /* ioctl -> print_hello */
int UserRunHw(__u64 data);            /* ioctl -> user_run_hw */
int UserCheckHw(__u64 data);          /* ioctl -> user_check_hw */
int HelloEventLoop(void);             /* poll/read /dev/hello_event，按 type 分发 */
void HelloEventLoopStop(void);        /* 供守护进程信号处理使用 */
```

`HelloEventLoop()` 的关键逻辑：

```c
fd = open("/dev/hello_event", O_RDONLY | O_NONBLOCK);
poll(fd, POLLIN);
read(fd, &ev, sizeof(ev));

switch (ev.type) {
case HELLO_EVENT_USER_RUN_HW:
	UserRunHw(ev.data);
	break;
case HELLO_EVENT_USER_CHECK_HW:
	UserCheckHw(ev.data);
	break;
case HELLO_EVENT_STOP:
	break;          /* 退出本轮 */
}
```

**`hellod` 守护进程**：

- 内部循环调用 `HelloEventLoop()`，默认 double-fork + setsid 后台运行；
- `-f` 前台运行，`-o` 只处理一轮后退出，`-r MS` 两轮之间的等待时间；
- `SIGTERM` / `SIGINT` 触发 `HelloEventLoopStop()`，事件循环在 `poll()`
  被 `EINTR` 打断后退出；
- stdout/stderr 重定向到 `/dev/console`，QEMU 控制台可见日志。

**`hello_app`** 只调用 `PrintHello()`，不再包含事件循环，与 `hellod`
完全解耦。

### 14.5 最终时序

```
hello_app
  -> PrintHello()
       ioctl(HELLO_IOC_PRINT_HELLO)
  -> print_hello()
       pr_info("hello user lib to kernel")          <- 先打印
       hello_arm_default_events(RUN,   run_data)    × trigger_count
       hello_arm_default_events(CHECK, check_data)  × 1
       hello_arm_default_events(STOP,  0)           × 1
            │
            ▼  arm FIFO（每个事件一项）
hello_ev_work_fn()（每 trigger_delay_ms 取一个）
  -> hello_queue_event(type, data)
       kfifo_in(&hello_ev_fifo, &ev)
       wake_up_interruptible(&hello_ev_wq)
            │
            ▼  /dev/hello_event 可读
hellod: HelloEventLoop()
  poll + read(struct hello_event)
  type == RUN   -> UserRunHw(ev.data)   -> ioctl -> user_run_hw(data)
  type == CHECK -> UserCheckHw(ev.data) -> ioctl -> user_check_hw(data)
  type == STOP  -> 退出本轮
```

输出顺序固定为：`hello user lib to kernel` -> `user lib run hw ...`
（× trigger_count） -> `user lib check hw`；`STOP` 在最后显式触发。

### 14.6 验证结果

默认参数下的实测输出（QEMU TCG）：

```
hello user lib to kernel
HelloEventLoop: kernel event seq=1 type=1 data=0x11223344
user lib run hw to trigger decode
hello: user_run_hw data=0x11223344
UserRunHw: ioctl(HELLO_IOC_USER_RUN_HW, 0x11223344) -> user_run_hw() ok
HelloEventLoop: kernel event seq=2 type=1 data=0x11223344
...
HelloEventLoop: kernel event seq=3 type=3 data=0x55667788
user lib check hw
hello: user_check_hw data=0x55667788
UserCheckHw: ioctl(HELLO_IOC_USER_CHECK_HW, 0x55667788) -> user_check_hw() ok
HelloEventLoop: kernel event seq=4 type=2 data=0x0
HelloEventLoop: STOP received, exiting
```

自定义参数也已验证：

```bash
insmod /hello.ko run_data=0xdeadbeef check_data=0x1234abcd
```

事件、`ioctl` 参数和内核打印中的 `data` 一致。

gdb 断点验证：

- `/hello_app` 停在 `print_hello`；
- `./hellod -f -o` 依次停在 `user_run_hw`（两次）和 `user_check_hw`；
- 调用栈为 `user_run_hw/user_check_hw <- hello_ioctl <- ... <- hellod`，
  证明事件由内核触发、循环在守护进程中执行。

### 14.7 工程文件与运行方式

工程目录：`/home/lqc/share/hello-qemu`

| 文件 | 作用 |
| --- | --- |
| `hello.c` | 驱动：`/dev/hello`、`/dev/hello_event`、arm FIFO、workqueue 发送 |
| `hello_ioctl.h` | 共享的 ioctl / `struct hello_event` / 事件类型 |
| `hello_lib.c` | `libHello.a`：`PrintHello` / `UserRunHw` / `UserCheckHw` / `HelloEventLoop` |
| `hello_app.c` | 用户程序，只做 `PrintHello()` |
| `hellod.c` | 独立守护进程，运行事件循环 |
| `build.sh` | 编译模块、库、app、daemon，打包 initramfs |
| `init` | 启动 shell；`hello_auto=1` 时跑自动测试 |
| `run-qemu.sh` / `debug.gdb` / `hello-gdb.py` | QEMU 启动与 gdb 调试 |

运行：

```bash
cd /home/lqc/share/hello-qemu
./build.sh
./run-qemu.sh                 # 进入交互 shell

# shell 内
./hellod                      # 启动守护进程（后台）
/hello_app                    # 触发 print_hello 及其后续事件
kill $(pidof hellod)          # rmmod 前先停守护进程
rmmod hello
exit
```

自动测试：

```bash
EXTRA_APPEND="hello_auto=1" ./run-qemu.sh
```

调试：

```bash
DEBUG=1 DBG_WAIT=300 ./run-qemu.sh    # 终端 1
gdb -x debug.gdb                      # 终端 2
# 在终端 1 执行 /hello_app，再执行 ./hellod -f -o
```

### 14.8 设计要点与注意事项

1. **打开设备不再产生事件**：`hello_ev_open()` 只注册读者；事件完全由
   `hello_arm_default_events()` 的调用者触发。
2. **CHECK / STOP 由调用者负责**：底层不会自动追加；`print_hello()` 负责
   编排默认顺序。
3. **参数贯通**：`data` 从内核事件 -> `read()` -> lib 函数 -> ioctl arg ->
   内核函数，全程不丢失；当前在 arm64 上 `unsigned long` 为 64 位。
4. **上下文安全**：arm 函数可在原子上下文调用；实际的 kfifo 事件入队和
   `wake_up` 在 workqueue 中执行。
5. **队列上限**：arm FIFO 和事件 kfifo 都是固定大小（32），满时丢事件并
   打印 `pr_warn`；需要无损时可改为更大队列或返回 `-ENOSPC`。
6. **生命周期**：`kill $(pidof hellod)` 之后才能 `rmmod hello`，否则
   `/dev/hello_event` 的打开引用会阻止卸载；模块退出时
   `cancel_delayed_work_sync()` 取消未发送事件。
7. **多客户端**：当前 arm FIFO 和事件 kfifo 是全局单实例；多读者会分摊
   事件。若需要每客户端独立通道，可把 ctx/队列放入 `file->private_data`
   或改用 generic netlink。

### 14.9 后续扩展清单

新增一种事件类型（例如 `USER_RESET_HW`）：

1. `hello_ioctl.h`：增加 `HELLO_EVENT_USER_RESET_HW` 和对应
   `HELLO_IOC_USER_RESET_HW`；
2. `hello.c`：实现 `user_reset_hw(data)` 并加入 `hello_ioctl()` 的 case；
3. 触发点调用
   `hello_arm_default_events(HELLO_EVENT_USER_RESET_HW, data);`
4. `hello_lib.c`：增加 `UserResetHw(data)`，并在 `HelloEventLoop()` 中
   增加一个 `ev.type` 分支。

底层的 arm FIFO、delayed work、poll/read 通道和 `hellod` 都不需要修改。

