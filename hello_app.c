// SPDX-License-Identifier: GPL-2.0
/*
 * 用户态测试程序：只做用户主动发起的 PrintHello()。
 *
 * 内核事件循环（HelloEventLoop）已经移到独立的 hellod 守护进程里，
 * hello_app 不再负责接收内核事件，也不依赖 hellod 是否运行。
 */

#include <stdio.h>

int PrintHello(void);

int main(void)
{
	printf("hello_app: calling PrintHello() from libHello.a\n");
	if (PrintHello() < 0)
		return 1;

	printf("hello_app: done (event loop is handled by hellod)\n");
	return 0;
}
