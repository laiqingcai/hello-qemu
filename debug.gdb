# hello.ko 调试示例
#
# 终端 1:
#   cd /home/lqc/share/hello-qemu
#   DEBUG=1 ./run-qemu.sh
#   （参数里带 -s -S? 不，DEBUG=1 只加 -s；等 init 打印
#     ">>> debug mode: sleeping 60s, attach gdb now <<<"
#     表示模块已 insmod，且给了 60 秒调试窗口）
#
# 终端 2:
#   cd /home/lqc/share/hello-qemu
#   gdb -x debug.gdb
#
# gdb 里会自动加载内核和 hello.ko 符号、在 hello_read/hello_write 下断点，
# 然后 continue。60 秒结束后 init 执行 cat/echo，就会断在驱动里。
#
# 常用命令：
#   bt / info args / p count / p *ppos / p hello_buf
#   continue
#   lx-dmesg          # 查看 guest 内核日志
#   lx-lsmod          # 已加载模块

set pagination off
set confirm off
# 我们手动 source vmlinux-gdb.py，关掉自动加载省掉安全提示
set auto-load python-scripts off

file /home/lqc/share/linux-6.12.118/vmlinux
target remote :1234

# 内核自带 gdb 脚本（lx-dmesg/lx-lsmod 等命令）
source /home/lqc/share/linux-6.12.118/vmlinux-gdb.py
source /home/lqc/share/hello-qemu/hello-gdb.py

# 按 guest 中模块各 section 的真实地址加载 hello.ko 符号
hello-symbols /home/lqc/share/hello-qemu/hello.ko

break hello_read
break hello_write
break print_hello
break user_run_hw
break user_check_hw

continue
