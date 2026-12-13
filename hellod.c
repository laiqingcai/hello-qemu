// SPDX-License-Identifier: GPL-2.0
/*
 * hellod：独立守护进程，负责运行 HelloEventLoop()。
 *
 * 内核通过 /dev/hello_event 发来的事件由本进程处理并调用
 * UserRunHw() / UserCheckHw()，与 hello_app 完全解耦。
 * hello_app 现在只做用户主动的 PrintHello()。
 *
 * 用法：
 *   ./hellod              后台守护（默认，每轮之间等待 3 秒）
 *   ./hellod -f           前台运行
 *   ./hellod -f -o        前台只处理一轮事件后退出
 *   ./hellod -r 5000      调整两轮事件之间的等待时间
 *
 * 停止守护进程：kill $(pidof hellod)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>

int HelloEventLoop(void);
void HelloEventLoopStop(void);

static volatile sig_atomic_t stop_requested;

static void on_signal(int sig)
{
	(void)sig;
	stop_requested = 1;
	HelloEventLoopStop();
}

static void nap_ms(long ms)
{
	struct timespec ts;

	if (ms <= 0)
		return;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR && !stop_requested)
		;
}

static int daemonize(void)
{
	pid_t pid;
	int cfd, nfd;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid > 0)
		_exit(0);

	if (setsid() < 0)
		return -1;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid > 0)
		_exit(0);

	if (chdir("/") < 0) {
		/* 忽略：initramfs 根目录 */
	}

	nfd = open("/dev/null", O_RDONLY);
	if (nfd >= 0) {
		dup2(nfd, STDIN_FILENO);
		if (nfd > STDERR_FILENO)
			close(nfd);
	}

	/* stdout/stderr 保留在控制台，方便在 QEMU 里看到日志 */
	cfd = open("/dev/console", O_RDWR);
	if (cfd >= 0) {
		dup2(cfd, STDOUT_FILENO);
		dup2(cfd, STDERR_FILENO);
		if (cfd > STDERR_FILENO)
			close(cfd);
	}

	return 0;
}

static void usage(const char *prog)
{
	printf("usage: %s [-f] [-o] [-r ms]\n"
	       "  -f      run in foreground (do not daemonize)\n"
	       "  -o      process one event round, then exit\n"
	       "  -r ms   delay between rounds (default 3000 ms)\n", prog);
}

int main(int argc, char **argv)
{
	struct sigaction sa;
	int foreground = 0, oneshot = 0;
	long rearm_ms = 3000;
	int opt;

	while ((opt = getopt(argc, argv, "for:h")) != -1) {
		switch (opt) {
		case 'f':
			foreground = 1;
			break;
		case 'o':
			oneshot = 1;
			break;
		case 'r':
			rearm_ms = strtol(optarg, NULL, 0);
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	if (!foreground && daemonize() < 0) {
		perror("hellod: daemonize");
		return 1;
	}

	printf("hellod: started pid=%d mode=%s rearm=%ldms\n",
	       (int)getpid(), oneshot ? "one-shot" : "persistent", rearm_ms);
	fflush(stdout);

	while (!stop_requested) {
		int ret = HelloEventLoop();

		if (stop_requested)
			break;
		if (ret < 0) {
			fprintf(stderr, "hellod: HelloEventLoop failed\n");
			nap_ms(1000);
			continue;
		}
		if (oneshot)
			break;

		nap_ms(rearm_ms);
	}

	printf("hellod: exiting\n");
	fflush(stdout);
	return 0;
}
