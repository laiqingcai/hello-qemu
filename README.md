# hello.ko：字符驱动 + QEMU 运行/调试示例

一个最小的字符设备驱动，编译成 `hello.ko`，放进 initramfs 里，由 QEMU
启动本机已编译好的 arm64 内核来运行和调试。

## 文件

| 文件 | 说明 |
| --- | --- |
| `hello.c` | 字符驱动（open/read/write/release/ioctl + `/dev/hello_event` 事件通道） |
| `hello_ioctl.h` | 内核/用户态共享的 ioctl 命令和 `struct hello_event` 定义 |
| `hello_lib.c` | 用户态库 `libHello.a`：`PrintHello()` / `UserRunHw()` / `UserCheckHw()` / `HelloEventLoop()` |
| `hello_app.c` | 用户态测试程序，只调用 `PrintHello()` |
| `hellod.c` | 独立守护进程：运行 `HelloEventLoop()`，处理内核事件 |
| `Makefile` | 外部模块 Kbuild |
| `build.sh` | 编译 `hello.ko`、`libHello.a`、`hello_app`、`hellod`，并打包 initramfs |
| `init` | initramfs 的 PID 1：insmod、测试读/写、rmmod、关机 |
| `run-qemu.sh` | 启动 QEMU virt 机器 |
| `hello-gdb.py` | gdb 命令 `hello-symbols`，按模块各 section 真实地址加载符号 |
| `debug.gdb` | gdb 调试脚本（断点 + 符号加载） |

## 环境依赖

- 内核源码/构建目录：`/home/lqc/share/linux-6.12.118`
  （已编译出 `arch/arm64/boot/Image`，配置含 `CONFIG_MODULES`、
  `CONFIG_DEVTMPFS`、`CONFIG_BLK_DEV_INITRD`、`CONFIG_SERIAL_AMBA_PL011`）
- `gcc`（与内核编译时一致）、`busybox`（静态版）、`cpio`、`gdb`
- QEMU 8.2.2，本地安装在 `~/.local/opt/qemu-8.2`，包装脚本
  `~/.local/bin/qemu-system-aarch64`

> 本机没有 `/dev/kvm`，QEMU 走 TCG 软件模拟；这个内核 + initramfs 启动
> 到用户态大约 2 秒（日志里的时间戳是 guest 时间）。

## 调用链

`hello.ko` 创建两个字符设备：

- `/dev/hello`：数据 + ioctl（原有功能）
- `/dev/hello_event`：内核 → 用户态事件通道（poll/read + waitqueue + kfifo）

```
【用户主动路径 + 事件武装】
hello_app (用户态)
  -> PrintHello()                  [libHello.a, 静态链接]
       open("/dev/hello")
       ioctl(fd, HELLO_IOC_PRINT_HELLO)
  -> hello_ioctl()                 [hello.ko]
  -> print_hello()
       pr_info("hello user lib to kernel")     <- 先打印
       for (i = 0; i < trigger_count; i++)
           hello_arm_default_events(HELLO_EVENT_USER_RUN_HW, run_data)
       hello_arm_default_events(HELLO_EVENT_USER_CHECK_HW, check_data)
       hello_arm_default_events(HELLO_EVENT_STOP, 0)
            └─ 每次调用只入队一个事件（type + data）

【内核 -> 用户态事件路径（方案 B）】
hello_ev_work_fn()                 [每个事件间隔 trigger_delay_ms]
  -> hello_queue_event(type, data)
       kfifo_in(&hello_ev_fifo, &ev)
       wake_up_interruptible(&hello_ev_wq)
              │
              ▼  /dev/hello_event 可读
hellod 守护进程（调用 libHello.a）
  HelloEventLoop()
       poll(/dev/hello_event) -> read(struct hello_event)
       type == HELLO_EVENT_USER_RUN_HW:
  -> UserRunHw(ev.data)
       open("/dev/hello")
       ioctl(fd, HELLO_IOC_USER_RUN_HW, ev.data)
  -> hello_ioctl()                 [hello.ko]
  -> user_run_hw(data)
       pr_info("user lib run hw to trigger decode")
       pr_info("hello: user_run_hw data=0x...")

       type == HELLO_EVENT_USER_CHECK_HW:
  -> UserCheckHw(ev.data)
       open("/dev/hello")
       ioctl(fd, HELLO_IOC_USER_CHECK_HW, ev.data)
  -> hello_ioctl()                 [hello.ko]
  -> user_check_hw(data)
       pr_info("user lib check hw")
       pr_info("hello: user_check_hw data=0x...")
```

即：`USER_RUN_HW` / `USER_CHECK_HW` / `STOP` 都由 `print_hello()` 在打印
完成之后通过多次调用 `hello_arm_default_events(type, data)` 逐次触发；
**每次调用只入队一个事件**。打开 `/dev/hello_event` 本身不会产生事件。

### 单事件接口

```c
void hello_arm_default_events(u32 type, u64 data);
```

每次调用只入队一个事件，并携带 64 位参数 `data`；发送由
`hello_ev_work_fn()` 完成，相邻事件间隔 `trigger_delay_ms`。

`print_hello()` 负责编排默认顺序：

```c
for (i = 0; i < trigger_count; i++)
	hello_arm_default_events(HELLO_EVENT_USER_RUN_HW, run_data);

hello_arm_default_events(HELLO_EVENT_USER_CHECK_HW, check_data);
hello_arm_default_events(HELLO_EVENT_STOP, 0);
```

`CHECK` / `STOP` 不再由底层自动追加，由调用者按需触发。新增事件类型时，
调用 `hello_arm_default_events(HELLO_EVENT_XXX, data)` 即可，并在用户态
`HelloEventLoop()` 里增加对应的 type 分支。
`UserRunHw()` / `UserCheckHw()` 不在 `hello_app` 里执行，而是由独立的
`hellod` 守护进程通过 `HelloEventLoop()` 接收内核事件后调用；
`hello_app` 只负责用户主动的 `PrintHello()`。
`HELLO_EVENT_STOP` 用于让一轮事件循环退出；hellod 会按 `-r` 指定间隔
重新打开设备等待下一轮，而下一轮仍然由下一次 `print_hello()` 触发。

`HELLO_IOC_*`、`struct hello_event`、`HELLO_EVENT_*` 都定义在
`hello_ioctl.h`，内核和用户态共用。

## 编译与运行

```bash
cd /home/lqc/share/hello-qemu
./build.sh          # 生成 hello.ko + libHello.a + hello_app + initramfs.cpio.gz
./run-qemu.sh       # 启动 QEMU，进入交互 shell（不自动运行 hello_app）
```

进入 shell 后，`USER_RUN_HW` 事件由 `print_hello()` 打印之后才触发，
hellod 可以在它之前或之后启动：

```
~ # ./hellod
hellod: started pid=69 mode=persistent rearm=3000ms
（此时还没有事件，hellod 在 poll 等待）

~ # /hello_app
hello_app: calling PrintHello() from libHello.a
hello user lib to kernel                       <- 先打印
PrintHello: ioctl(HELLO_IOC_PRINT_HELLO) -> print_hello() ok
hello_app: done (event loop is handled by hellod)
（trigger_delay_ms 之后，内核才把 USER_RUN_HW 放进 kfifo）
HelloEventLoop: kernel event seq=1 type=1 data=0x11223344
user lib run hw to trigger decode              <- 打印之后才出现
hello: user_run_hw data=0x11223344
UserRunHw: ioctl(HELLO_IOC_USER_RUN_HW, 0x11223344) -> user_run_hw() ok
...
HelloEventLoop: kernel event seq=3 type=3 data=0x55667788
user lib check hw
hello: user_check_hw data=0x55667788
UserCheckHw: ioctl(HELLO_IOC_USER_CHECK_HW, 0x55667788) -> user_check_hw() ok
HelloEventLoop: kernel event seq=4 type=2 data=0x0
HelloEventLoop: STOP received, exiting
```

也可以先跑 `/hello_app`，事件会先排队，再用一次性模式处理：

```
~ # /hello_app
~ # ./hellod -f -o
```

停止守护进程（`rmmod hello` 之前必须先停，否则设备被占用）：

```
~ # kill $(pidof hellod)
hellod: exiting
~ # rmmod hello
```

hellod 参数：

| 参数 | 说明 |
| --- | --- |
| `./hellod` | 默认后台守护，处理内核事件 |
| `./hellod -f` | 前台运行 |
| `./hellod -f -o` | 前台只处理一轮事件后退出（调试/自动测试用） |
| `./hellod -r MS` | 两轮事件之间的等待时间（默认 3000 ms） |

如果需要非交互地跑完整自动测试（app + cat/echo + rmmod + 关机）：

```bash
EXTRA_APPEND="hello_auto=1" ./run-qemu.sh
```

自动模式输出（节选）：

```
--- auto test: hello_app (print_hello arms USER_RUN_HW/USER_CHECK_HW) ---
hello_app: calling PrintHello() from libHello.a
hello user lib to kernel
PrintHello: ioctl(HELLO_IOC_PRINT_HELLO) -> print_hello() ok
hello_app: done (event loop is handled by hellod)
hello_app exit status: 0
--- auto test: hellod handles queued events (one-shot) ---
hellod: started pid=65 mode=one-shot rearm=3000ms
HelloEventLoop: kernel event seq=1 type=1 data=0x11223344
user lib run hw to trigger decode              <- print_hello 之后才出现
hello: user_run_hw data=0x11223344
UserRunHw: ioctl(HELLO_IOC_USER_RUN_HW, 0x11223344) -> user_run_hw() ok
HelloEventLoop: kernel event seq=2 type=1 data=0x11223344
user lib run hw to trigger decode
hello: user_run_hw data=0x11223344
UserRunHw: ioctl(HELLO_IOC_USER_RUN_HW, 0x11223344) -> user_run_hw() ok
HelloEventLoop: kernel event seq=3 type=3 data=0x55667788
user lib check hw
hello: user_check_hw data=0x55667788
UserCheckHw: ioctl(HELLO_IOC_USER_CHECK_HW, 0x55667788) -> user_check_hw() ok
HelloEventLoop: kernel event seq=4 type=2 data=0x0
HelloEventLoop: STOP received, exiting
hellod: exiting
hellod exit status: 0
--- read (cat /dev/hello) ---
Hello from kernel char driver!
--- rmmod hello ---
hello: unloaded
=== auto test done, powering off ===
```

## 内核触发参数（方案 B）

`/dev/hello_event` 通过 misc 设备注册（mode 0600），`read()` 返回
`struct hello_event`。`hello.ko` 的模块参数：

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `trigger_delay_ms` | 1000 | 相邻两个事件（包括 STOP）之间的间隔（ms）；第一个事件在 `print_hello()` 后延迟这么久 |
| `trigger_count` | 2 | `print_hello()` 触发的 `USER_RUN_HW` 数量 |
| `run_data` | 0x11223344 | `USER_RUN_HW` 事件携带的 64 位参数 |
| `check_data` | 0x55667788 | `USER_CHECK_HW` 事件携带的 64 位参数 |

示例（在 guest shell 中）：

```bash
insmod /hello.ko trigger_count=5 trigger_delay_ms=200 \
	run_data=0xdeadbeef check_data=0x1234abcd
```

`init` 脚本里用的是默认值；改行为可以直接改 init 中的 `insmod` 参数。

## QEMU 中调试

终端 1：

```bash
cd /home/lqc/share/hello-qemu
DEBUG=1 DBG_WAIT=300 ./run-qemu.sh
```

`DEBUG=1` 会：

- 给 QEMU 加 `-s`（gdbstub 监听 `:1234`）
- 命令行加 `nokaslr`（否则 gdb 断点地址对不上）
- 加 `hello_dbg=1`，init 在 insmod 成功后打印

  ```
  >>> debug mode: sleeping 300s, attach gdb now <<<
  ```

终端 2（在 init 的等待窗口内）：

```bash
cd /home/lqc/share/hello-qemu
gdb -x debug.gdb
```

`debug.gdb` 会自动：

1. `file vmlinux`，连接 `:1234`
2. source 内核 gdb 脚本和 `hello-gdb.py`
3. `hello-symbols hello.ko` 加载模块符号
4. 在 `hello_read`、`hello_write`、`print_hello`、`user_run_hw`、
   `user_check_hw` 下断点并 `continue`

等待窗口结束后 QEMU 终端进入 shell，然后在终端 1 里手工执行：

- `/hello_app`：停在 `PrintHello()` 路径的 `print_hello`；继续后完成打印，
  并由多次 `hello_arm_default_events(type, data)` 逐次触发事件；
- `./hellod -f -o`：读取事件，依次停在 `user_run_hw`（两次）和
  `user_check_hw`；
- `cat /dev/hello` / `echo ... > /dev/hello`：停在 `hello_read` /
  `hello_write`。

也可以先启动后台守护 `./hellod`，再运行 `/hello_app`；事件始终在打印之后才产生。

```gdb
（终端 1 执行 /hello_app）
Thread 1 hit Breakpoint 3, print_hello () at hello.c:304
304     pr_info("hello user lib to kernel\n");
(gdb) continue
（终端 1 执行 ./hellod -f -o）
Thread 2 hit Breakpoint 4, user_run_hw (data=287454020) at hello.c:320
320     pr_info("user lib run hw to trigger decode\n");
(gdb) bt
#0  user_run_hw (data=287454020) at hello.c:320
#1  hello_ioctl () at hello.c:...
...
(gdb) continue
（会再命中一次 user_run_hw，然后）
Thread 2 hit Breakpoint 5, user_check_hw (data=1432778632) at hello.c:326
326     pr_info("user lib check hw\n");
(gdb) bt
#0  user_check_hw (data=1432778632) at hello.c:326
#1  hello_ioctl () at hello.c:...
...
(gdb) continue
（终端 1 执行 cat /dev/hello）
Thread 2 hit Breakpoint 1, hello_read (file=..., count=65536, ppos=...) at hello.c:...
...
(gdb) info args
file = ...
count = 65536
ppos = 0xffff...
(gdb) p hello_buf
$1 = "Hello from kernel char driver!\n", ...
(gdb) continue       # 后面还会断在 hello_write
```

其他可用命令（由内核 gdb 脚本提供）：

```
lx-dmesg     # 看 guest 内核日志
lx-lsmod     # 已加载模块
lx-ps        # 进程列表
```

### 为什么不用内核自带的 lx-symbols？

内核模块 ELF 里 `.text`、`.init.text`、`.exit.text`、`.data`、`.bss`
的 VMA 全是 0，最终地址由模块加载器决定。`lx-symbols` 只给
`.text/.data/.rodata/.bss` 等固定几个 section 传地址，其他 section 会被
gdb 按"text 偏移 + 0"处理，导致 `.init.text/.exit.text` 里的函数区间和
`.text` 重叠（例如 PC 停在 `hello_read`，gdb 却显示成
`hello_init`/`hello_exit`，`info args` 也不可用）。

本例的两个处理：

- `hello_init`/`hello_exit` 故意不加 `__init`/`__exit`，让所有函数都在
  `.text` 里（代价是 init 代码常驻，对示例无影响）；
- `hello-gdb.py` 的 `hello-symbols` 从内核 `struct module->sect_attrs`
  读出**每个** section 的真实地址，一次性传给 `add-symbol-file`。

如果你自己的驱动保留了 `__init`/`__exit`，`.text` 里的断点依然能命中，
但函数名/参数显示可能错乱；调试时可临时去掉这两个标记，或直接看
`hello-gdb.py` 的做法。

## run-qemu.sh 的其他参数

| 环境变量 | 作用 |
| --- | --- |
| `DEBUG=1` | 加 `-s`、`nokaslr`、`hello_dbg=1` |
| `DBG_WAIT=N` | 调试等待窗口秒数（默认 60） |
| `STOP=1` | 配合 `DEBUG=1` 加 `-S`，从第一条指令开始停住（调试早期启动用；调试模块时不要加，否则 guest 不会启动到 init） |
| `EXTRA_APPEND="..."` | 追加任意内核命令行参数 |
| `MEM=2048` | guest 内存大小（MiB） |
| `KDIR=...` | 指定内核构建目录 |

## 在真实机器上使用

```bash
make -C /home/lqc/share/linux-6.12.118 M=$PWD modules
sudo insmod hello.ko
cat /dev/hello
echo hi | sudo tee /dev/hello
cat /dev/hello
sudo rmmod hello
```

`/dev/hello` 由 devtmpfs 自动创建；若系统没有 devtmpfs，可用
`dmesg` 里的主设备号手工 `mknod /dev/hello c 511 0`。
