// SPDX-License-Identifier: GPL-2.0
/*
 * 一个最小的字符设备驱动示例。
 *
 *   insmod hello.ko        -> /dev/hello 和 /dev/hello_event
 *   cat /dev/hello         -> 读出驱动缓冲区内容
 *   echo foo > /dev/hello  -> 写入驱动缓冲区（最多 255 字节）
 *   poll/read /dev/hello_event -> 接收内核发来的 struct hello_event
 *   rmmod hello            -> 两个设备节点自动消失
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/minmax.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/kfifo.h>
#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linux/miscdevice.h>

#include "hello_ioctl.h"

#define DEVICE_NAME		"hello"
#define EVENT_DEVICE_NAME	"hello_event"
#define BUF_SIZE		256
#define EVENT_QUEUE_SIZE	32

static dev_t hello_dev;
static struct cdev hello_cdev;
static struct class *hello_class;

char hello_buf[BUF_SIZE];
size_t hello_len;
static DEFINE_MUTEX(hello_lock);

/* 内核 -> 用户态事件通道：kfifo + waitqueue */
static DEFINE_SPINLOCK(hello_ev_lock);
static DECLARE_WAIT_QUEUE_HEAD(hello_ev_wq);
static DEFINE_KFIFO(hello_ev_fifo, struct hello_event, EVENT_QUEUE_SIZE);
static struct delayed_work hello_ev_work;
static u32 hello_ev_seq;

/*
 * hello_arm_default_events() 每调用一次只往这个 FIFO 里放一个事件；
 * hello_ev_work_fn() 每次取出一个发往 /dev/hello_event，
 * 相邻事件间隔 trigger_delay_ms。
 */
struct hello_arm_entry {
	u32 type;
	u64 data;
};

static DEFINE_SPINLOCK(hello_arm_lock);
static DEFINE_KFIFO(hello_arm_fifo, struct hello_arm_entry, EVENT_QUEUE_SIZE);

static unsigned int trigger_delay_ms = 1000;
module_param(trigger_delay_ms, uint, 0644);
MODULE_PARM_DESC(trigger_delay_ms,
		 "Delay (ms) between two consecutive user events");

static unsigned int trigger_count = 2;
module_param(trigger_count, uint, 0644);
MODULE_PARM_DESC(trigger_count,
		 "Number of USER_RUN_HW events triggered by print_hello");

static unsigned long run_data = 0x11223344;
module_param(run_data, ulong, 0644);
MODULE_PARM_DESC(run_data, "data payload carried by USER_RUN_HW events");

static unsigned long check_data = 0x55667788;
module_param(check_data, ulong, 0644);
MODULE_PARM_DESC(check_data, "data payload carried by USER_CHECK_HW events");

static int hello_open(struct inode *inode, struct file *file)
{
	pr_info("hello: open() pid=%d\n", current->pid);
	return 0;
}

static int hello_release(struct inode *inode, struct file *file)
{
	pr_info("hello: release()\n");
	return 0;
}

static ssize_t hello_read(struct file *file, char __user *ubuf,
			  size_t count, loff_t *ppos)
{
	ssize_t ret;

	mutex_lock(&hello_lock);
	if (*ppos >= hello_len) {
		ret = 0;	/* EOF */
	} else {
		if (count > hello_len - *ppos)
			count = hello_len - *ppos;
		if (copy_to_user(ubuf, hello_buf + *ppos, count)) {
			ret = -EFAULT;
		} else {
			*ppos += count;
			ret = count;
		}
	}
	mutex_unlock(&hello_lock);

	pr_info("hello: read %zd bytes, pos=%lld\n", ret, *ppos);
	return ret;
}

static ssize_t hello_write(struct file *file, const char __user *ubuf,
			   size_t count, loff_t *ppos)
{
	size_t n = min(count, (size_t)BUF_SIZE - 1);

	mutex_lock(&hello_lock);
	if (copy_from_user(hello_buf, ubuf, n)) {
		mutex_unlock(&hello_lock);
		return -EFAULT;
	}
	hello_len = n;
	hello_buf[hello_len] = '\0';
	mutex_unlock(&hello_lock);

	pr_info("hello: write %zu bytes: \"%s\"\n", hello_len, hello_buf);
	return n;
}

/*
 * 内核 -> 用户态事件通道
 *
 * hello_queue_event() 可以在 workqueue/定时器上下文调用，也可以在
 * 中断上下文调用（只有 spinlock、kfifo 入队和 wake_up，均不会睡眠）。
 * 用户态在 /dev/hello_event 上 poll()/read() 取出事件。
 */
static void hello_queue_event(u32 type, u64 data)
{
	struct hello_event ev = {
		.seq = ++hello_ev_seq,
		.type = type,
		.data = data,
	};
	unsigned long flags;

	spin_lock_irqsave(&hello_ev_lock, flags);
	if (kfifo_in(&hello_ev_fifo, &ev, 1) != 1)
		pr_warn("hello: event queue full, drop type=%u\n", type);
	spin_unlock_irqrestore(&hello_ev_lock, flags);

	wake_up_interruptible(&hello_ev_wq);
}

/*
 * 每次取一个待发事件放进 kfifo。如果队列里还有事件，就再调度一次，
 * 相邻事件间隔 trigger_delay_ms。
 *
 * 真实驱动里可以把触发点换成硬件中断处理或某个内核子系统的通知。
 */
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

	hello_queue_event(e.type, e.data);

	spin_lock_irqsave(&hello_arm_lock, flags);
	more = !kfifo_is_empty(&hello_arm_fifo);
	spin_unlock_irqrestore(&hello_arm_lock, flags);

	if (more)
		schedule_delayed_work(&hello_ev_work,
				      msecs_to_jiffies(trigger_delay_ms));
}

/*
 * 触发一个内核 -> 用户态事件。
 *
 * 每次调用只入队一个事件（type + data），不再自动追加 CHECK/STOP；
 * 需要 CHECK 或 STOP 时由调用者再调用一次。
 *
 * 例如 print_hello() 负责编排默认顺序：
 *   RUN × trigger_count -> CHECK -> STOP
 *
 * 函数内部用 spinlock + kfifo，且 schedule_delayed_work() 可在原子上下文
 * 调用，因此也可以从定时器/中断上下文触发。
 */
static noinline void hello_arm_default_events(u32 type, u64 data)
{
	struct hello_arm_entry e = {
		.type = type,
		.data = data,
	};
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

static int hello_ev_open(struct inode *inode, struct file *file)
{
	pr_info("hello: event open() pid=%d\n", current->pid);
	return 0;
}

static int hello_ev_release(struct inode *inode, struct file *file)
{
	pr_info("hello: event release()\n");
	return 0;
}

static ssize_t hello_ev_read(struct file *file, char __user *ubuf,
			     size_t count, loff_t *ppos)
{
	struct hello_event ev;
	unsigned long flags;
	unsigned int n;
	int ret;

	if (count < sizeof(ev))
		return -EINVAL;

	for (;;) {
		if (kfifo_is_empty(&hello_ev_fifo)) {
			if (file->f_flags & O_NONBLOCK)
				return -EAGAIN;
			ret = wait_event_interruptible(
				hello_ev_wq, !kfifo_is_empty(&hello_ev_fifo));
			if (ret)
				return ret;
		}

		spin_lock_irqsave(&hello_ev_lock, flags);
		n = kfifo_out(&hello_ev_fifo, &ev, 1);
		spin_unlock_irqrestore(&hello_ev_lock, flags);
		if (n == 1)
			break;
		/* 和另一个读者竞争失败，重新等待 */
	}

	if (copy_to_user(ubuf, &ev, sizeof(ev)))
		return -EFAULT;

	pr_info("hello: event read seq=%u type=%u\n", ev.seq, ev.type);
	return sizeof(ev);
}

static __poll_t hello_ev_poll(struct file *file, poll_table *wait)
{
	__poll_t mask = 0;

	poll_wait(file, &hello_ev_wq, wait);
	if (!kfifo_is_empty(&hello_ev_fifo))
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static const struct file_operations hello_ev_fops = {
	.owner		= THIS_MODULE,
	.open		= hello_ev_open,
	.release	= hello_ev_release,
	.read		= hello_ev_read,
	.poll		= hello_ev_poll,
	.llseek		= noop_llseek,
};

static struct miscdevice hello_ev_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= EVENT_DEVICE_NAME,
	.fops	= &hello_ev_fops,
	.mode	= 0600,
};

/*
 * 用户态 libHello.a 的 PrintHello() 通过 ioctl 调用到这里。
 * 加 noinline 保证 gdb 里能看到独立的 print_hello 符号。
 */
static noinline void print_hello(void)
{
	unsigned int i;

	pr_info("hello user lib to kernel\n");

	/*
	 * 先打印，再逐次触发事件；hello_arm_default_events() 每次只入队一个：
	 *   USER_RUN_HW × trigger_count（data=run_data）
	 *   USER_CHECK_HW × 1          （data=check_data）
	 *   HELLO_EVENT_STOP × 1       （让 hellod 的一轮结束）
	 */
	for (i = 0; i < trigger_count; i++)
		hello_arm_default_events(HELLO_EVENT_USER_RUN_HW, run_data);
	hello_arm_default_events(HELLO_EVENT_USER_CHECK_HW, check_data);
	hello_arm_default_events(HELLO_EVENT_STOP, 0);
}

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

static long hello_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case HELLO_IOC_PRINT_HELLO:
		print_hello();
		return 0;
	case HELLO_IOC_USER_RUN_HW:
		user_run_hw(arg);
		return 0;
	case HELLO_IOC_USER_CHECK_HW:
		user_check_hw(arg);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations hello_fops = {
	.owner		= THIS_MODULE,
	.open		= hello_open,
	.release	= hello_release,
	.read		= hello_read,
	.write		= hello_write,
	.unlocked_ioctl	= hello_ioctl,
	.compat_ioctl	= hello_ioctl,
	.llseek		= default_llseek,
};

/*
 * 这里故意不给 init/exit 加 __init/__exit：模块 ELF 里各 section 的
 * VMA 都是 0，gdb 会给 .init.text/.exit.text 套用 .text 的地址，造成
 * 调试时函数区间重叠。全部放到 .text 里可以让断点/参数显示准确。
 */
static int hello_init(void)
{
	int ret;

	ret = alloc_chrdev_region(&hello_dev, 0, 1, DEVICE_NAME);
	if (ret) {
		pr_err("hello: alloc_chrdev_region failed: %d\n", ret);
		return ret;
	}

	cdev_init(&hello_cdev, &hello_fops);
	hello_cdev.owner = THIS_MODULE;
	ret = cdev_add(&hello_cdev, hello_dev, 1);
	if (ret) {
		pr_err("hello: cdev_add failed: %d\n", ret);
		goto err_unregister;
	}

	hello_class = class_create(DEVICE_NAME);
	if (IS_ERR(hello_class)) {
		ret = PTR_ERR(hello_class);
		pr_err("hello: class_create failed: %d\n", ret);
		goto err_cdev;
	}

	if (IS_ERR(device_create(hello_class, NULL, hello_dev, NULL,
				 DEVICE_NAME))) {
		ret = -ENODEV;
		pr_err("hello: device_create failed\n");
		goto err_class;
	}

	ret = misc_register(&hello_ev_misc);
	if (ret) {
		pr_err("hello: misc_register failed: %d\n", ret);
		goto err_device;
	}

	hello_len = scnprintf(hello_buf, BUF_SIZE,
			      "Hello from kernel char driver!\n");

	hello_ev_seq = 0;
	kfifo_reset(&hello_arm_fifo);
	INIT_DELAYED_WORK(&hello_ev_work, hello_ev_work_fn);

	pr_info("hello: loaded (major=%d minor=%d), use /dev/%s and /dev/%s\n",
		MAJOR(hello_dev), MINOR(hello_dev), DEVICE_NAME,
		EVENT_DEVICE_NAME);
	return 0;

err_device:
	device_destroy(hello_class, hello_dev);
err_class:
	class_destroy(hello_class);
err_cdev:
	cdev_del(&hello_cdev);
err_unregister:
	unregister_chrdev_region(hello_dev, 1);
	return ret;
}

static void hello_exit(void)
{
	cancel_delayed_work_sync(&hello_ev_work);
	misc_deregister(&hello_ev_misc);
	device_destroy(hello_class, hello_dev);
	class_destroy(hello_class);
	cdev_del(&hello_cdev);
	unregister_chrdev_region(hello_dev, 1);
	pr_info("hello: unloaded\n");
}

module_init(hello_init);
module_exit(hello_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("lqc");
MODULE_DESCRIPTION("Minimal char driver for QEMU demo");
MODULE_VERSION("1.0");
