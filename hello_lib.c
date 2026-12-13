// SPDX-License-Identifier: GPL-2.0
/*
 * libHello.a 的实现：
 *   PrintHello()  -> ioctl(HELLO_IOC_PRINT_HELLO)  -> hello.ko: print_hello()
 *   UserRunHw()   -> ioctl(HELLO_IOC_USER_RUN_HW)  -> hello.ko: user_run_hw()
 */

#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>

#include "hello_ioctl.h"

/* 供守护进程通过信号请求事件循环退出 */
static volatile sig_atomic_t hello_stop;

void HelloEventLoopStop(void)
{
	hello_stop = 1;
}

static int hello_ioctl_call(const char *who, unsigned int cmd,
			    const char *ioctl_name, const char *kernel_func,
			    unsigned long arg)
{
	int fd;
	int ret;

	fd = open("/dev/hello", O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "%s: open /dev/hello: %s\n",
			who, strerror(errno));
		return -1;
	}

	ret = ioctl(fd, cmd, arg);
	if (ret < 0) {
		fprintf(stderr, "%s: ioctl(%s): %s\n",
			who, ioctl_name, strerror(errno));
		close(fd);
		return -1;
	}

	close(fd);
	printf("%s: ioctl(%s, 0x%lx) -> %s() ok\n",
	       who, ioctl_name, arg, kernel_func);
	return 0;
}

int PrintHello(void)
{
	return hello_ioctl_call("PrintHello", HELLO_IOC_PRINT_HELLO,
				"HELLO_IOC_PRINT_HELLO", "print_hello", 0);
}

int UserRunHw(__u64 data)
{
	return hello_ioctl_call("UserRunHw", HELLO_IOC_USER_RUN_HW,
				"HELLO_IOC_USER_RUN_HW", "user_run_hw",
				(unsigned long)data);
}

int UserCheckHw(__u64 data)
{
	return hello_ioctl_call("UserCheckHw", HELLO_IOC_USER_CHECK_HW,
				"HELLO_IOC_USER_CHECK_HW", "user_check_hw",
				(unsigned long)data);
}

/*
 * 内核事件循环：这里是"由 hello.ko 触发 UserRunHw()"的落点。
 *
 *   /dev/hello_event 上 poll() 等待内核事件
 *   -> read() 取出 struct hello_event
 *   -> HELLO_EVENT_USER_RUN_HW: 调用 UserRunHw()（ioctl 回内核）
 *   -> HELLO_EVENT_STOP:        退出循环
 */
int HelloEventLoop(void)
{
	struct hello_event ev;
	struct pollfd pfd;
	int fd, ret;

	hello_stop = 0;

	fd = open("/dev/hello_event", O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		fprintf(stderr, "HelloEventLoop: open /dev/hello_event: %s\n",
			strerror(errno));
		return -1;
	}

	pfd.fd = fd;
	pfd.events = POLLIN;

	for (;;) {
		if (hello_stop)
			break;

		ret = poll(&pfd, 1, -1);
		if (ret < 0) {
			if (errno == EINTR) {
				if (hello_stop)
					break;
				continue;
			}
			fprintf(stderr, "HelloEventLoop: poll: %s\n",
				strerror(errno));
			close(fd);
			return -1;
		}

		if (hello_stop)
			break;

		if (!(pfd.revents & POLLIN))
			continue;

		ret = read(fd, &ev, sizeof(ev));
		if (ret < 0) {
			if (errno == EAGAIN)
				continue;
			fprintf(stderr, "HelloEventLoop: read: %s\n",
				strerror(errno));
			close(fd);
			return -1;
		}
		if ((size_t)ret != sizeof(ev)) {
			fprintf(stderr, "HelloEventLoop: short read %d\n", ret);
			continue;
		}

		printf("HelloEventLoop: kernel event seq=%u type=%u data=0x%llx\n",
		       ev.seq, ev.type, (unsigned long long)ev.data);

		if (ev.type == HELLO_EVENT_USER_RUN_HW) {
			if (hello_stop)
				break;
			if (UserRunHw(ev.data) < 0) {
				close(fd);
				return -1;
			}
		} else if (ev.type == HELLO_EVENT_USER_CHECK_HW) {
			if (hello_stop)
				break;
			if (UserCheckHw(ev.data) < 0) {
				close(fd);
				return -1;
			}
		} else if (ev.type == HELLO_EVENT_STOP) {
			printf("HelloEventLoop: STOP received, exiting\n");
			break;
		} else {
			printf("HelloEventLoop: unknown event type %u\n",
			       ev.type);
		}
	}

	close(fd);
	return 0;
}
