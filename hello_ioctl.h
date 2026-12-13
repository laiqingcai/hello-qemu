/* SPDX-License-Identifier: GPL-2.0 */
/* 内核模块和用户态共享的 ioctl 定义 */
#ifndef HELLO_IOCTL_H
#define HELLO_IOCTL_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <sys/ioctl.h>
#include <linux/types.h>
#endif

#define HELLO_IOC_MAGIC		'h'
#define HELLO_IOC_PRINT_HELLO	_IO(HELLO_IOC_MAGIC, 1)
#define HELLO_IOC_USER_RUN_HW	_IO(HELLO_IOC_MAGIC, 2)
#define HELLO_IOC_USER_CHECK_HW	_IO(HELLO_IOC_MAGIC, 3)

/* 内核 -> 用户态的事件（/dev/hello_event 的 read() 返回这个结构） */
struct hello_event {
	__u32 seq;
	__u32 type;
	__u64 data;
};

#define HELLO_EVENT_USER_RUN_HW		1	/* 请用户态调用 UserRunHw() */
#define HELLO_EVENT_STOP		2	/* 让用户态事件循环退出 */
#define HELLO_EVENT_USER_CHECK_HW	3	/* 请用户态调用 UserCheckHw() */

#endif /* HELLO_IOCTL_H */
