#define _GNU_SOURCE
// SPDX-License-Identifier: GPL-3.0-only
//
// ns_hammer: keep ns / userns hook families busy while another process
// unloads dnsk_ns.
//
// The unload-safety gate used to run on an idle system, which is why it never
// reproduced the real-device crash: on the device a task was inside the module's
// trampoline when the module text went away.  This helper creates that
// condition on purpose.  Children are spread across representative guarded
// families:
//
//   0 unshare(CLONE_NEWIPC|CLONE_NEWPID) + fork
//   1 unix stream socket send/recv
//   2 unix stream socket blocking recv (parked in unix_stream_read_generic)
//   3 unix datagram socket send/recv
//   4 netlink socket send/recv (NETLINK_USERSOCK)
//   5 tmpfs mount/umount loop in a private mount namespace
//   6 /proc/self/status, /proc/self/ns and stat/open/read probe loop
//   7 netlink socket blocking recv (parked in netlink_recvmsg)
//
// Usage: ns_hammer <children> <seconds>
// Prints DNSK_HAMMER_START n=<n> secs=<secs> once every worker is ready,
// DNSK_HAMMER_SETUP_FAIL if a worker cannot initialise, and
// DNSK_HAMMER_DONE when the parent has stopped and reaped all children.
// Each child prints DNSK_HAMMER_CHILD_LOOPS=<total> kind=<k> when it stops.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

enum {
	WK_UNSHARE = 0,
	WK_STREAM_IO,
	WK_STREAM_BLOCK,
	WK_DGRAM_IO,
	WK_NETLINK_IO,
	WK_MOUNT,
	WK_PROC,
	WK_NETLINK_BLOCK,
	WK_COUNT,
};

static volatile sig_atomic_t stop_flag;

static void on_stop(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static void install_signals(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_stop;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
}

static void notify_ready(int fd, int ok)
{
	char c = ok ? '1' : '0';
	ssize_t r = write(fd, &c, 1);

	(void)r;
	close(fd);
}

static unsigned long worker_unshare(int ready_fd)
{
	unsigned long mine = 0;

	notify_ready(ready_fd, 1);
	while (!stop_flag) {
		pid_t q;

		/* bionic does not declare unshare() for all API levels; the
		 * raw syscall is the portable form. */
		syscall(SYS_unshare, CLONE_NEWIPC | CLONE_NEWPID);
		q = fork();
		if (q == 0)
			_exit(0);
		if (q > 0)
			waitpid(q, NULL, 0);
		mine++;
		usleep(1000);
	}
	return mine;
}

static unsigned long worker_stream_io(int ready_fd)
{
	int sv[2];
	unsigned long mine = 0;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
		perror("socketpair stream");
		notify_ready(ready_fd, 0);
		return 0;
	}
	notify_ready(ready_fd, 1);
	while (!stop_flag) {
		char c;

		if (write(sv[1], "x", 1) != 1)
			break;
		if (recv(sv[0], &c, 1, 0) != 1)
			break;
		mine++;
		usleep(1000);
	}
	close(sv[0]);
	close(sv[1]);
	return mine;
}

static unsigned long worker_stream_block(int ready_fd)
{
	int sv[2];
	unsigned long mine = 0;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
		perror("socketpair stream block");
		notify_ready(ready_fd, 0);
		return 0;
	}
	notify_ready(ready_fd, 1);
	/* No writer: recv sleeps inside unix_stream_read_generic until the
	 * gate stops the workload with SIGTERM. */
	while (!stop_flag) {
		char c;
		ssize_t n = recv(sv[0], &c, 1, 0);

		mine++;
		if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
			if (stop_flag)
				break;
		} else if (n <= 0) {
			if (stop_flag)
				break;
			usleep(1000);
		}
	}
	close(sv[0]);
	close(sv[1]);
	return mine;
}

static unsigned long worker_dgram_io(int ready_fd)
{
	int sv[2];
	unsigned long mine = 0;

	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0) {
		perror("socketpair dgram");
		notify_ready(ready_fd, 0);
		return 0;
	}
	notify_ready(ready_fd, 1);
	while (!stop_flag) {
		char buf[16];

		if (send(sv[1], "d", 1, 0) != 1)
			break;
		if (recv(sv[0], buf, sizeof(buf), 0) < 0)
			break;
		mine++;
		usleep(1000);
	}
	close(sv[0]);
	close(sv[1]);
	return mine;
}

static int open_netlink(void)
{
	int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_USERSOCK);
	struct sockaddr_nl addr;

	if (fd < 0) {
		perror("socket netlink");
		return -1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.nl_family = AF_NETLINK;
	addr.nl_pid = 0;
	if (bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind netlink");
		close(fd);
		return -1;
	}
	return fd;
}

static unsigned long worker_netlink_io(int ready_fd)
{
	int fd = open_netlink();
	unsigned long mine = 0;
	struct sockaddr_nl self, dst;

	if (fd < 0) {
		notify_ready(ready_fd, 0);
		return 0;
	}
	memset(&self, 0, sizeof(self));
	{
		socklen_t slen = sizeof(self);

		getsockname(fd, (struct sockaddr *)&self, &slen);
	}
	memset(&dst, 0, sizeof(dst));
	dst.nl_family = AF_NETLINK;
	dst.nl_pid = self.nl_pid;
	notify_ready(ready_fd, 1);
	while (!stop_flag) {
		char buf[64];

		sendto(fd, "n", 1, 0, (const struct sockaddr *)&dst,
		       sizeof(dst));
		if (recv(fd, buf, sizeof(buf), 0) < 0) {
			if (stop_flag || errno == EINTR)
				break;
		}
		mine++;
		usleep(1000);
	}
	close(fd);
	return mine;
}

static unsigned long worker_netlink_block(int ready_fd)
{
	int fd = open_netlink();
	unsigned long mine = 0;

	if (fd < 0) {
		notify_ready(ready_fd, 0);
		return 0;
	}
	notify_ready(ready_fd, 1);
	/* No traffic: recv sleeps inside netlink_recvmsg until the gate stops
	 * the workload with SIGTERM. */
	while (!stop_flag) {
		char buf[64];
		ssize_t n = recv(fd, buf, sizeof(buf), 0);

		mine++;
		if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
			if (stop_flag)
				break;
		} else if (n <= 0) {
			if (stop_flag)
				break;
			usleep(1000);
		}
	}
	close(fd);
	return mine;
}

static unsigned long worker_mount(int ready_fd)
{
	char dir[64];
	unsigned long mine = 0;

	snprintf(dir, sizeof(dir), "/tmp/ns_hammer_mnt_%d", (int)getpid());
	if (unshare(CLONE_NEWNS) < 0) {
		perror("unshare mnt");
		notify_ready(ready_fd, 0);
		return 0;
	}
	if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
		perror("mkdir mount");
		notify_ready(ready_fd, 0);
		return 0;
	}
	if (mount("tmpfs", dir, "tmpfs", 0, "size=64k") < 0) {
		perror("probe mount tmpfs");
		rmdir(dir);
		notify_ready(ready_fd, 0);
		return 0;
	}
	umount2(dir, MNT_DETACH);
	notify_ready(ready_fd, 1);
	while (!stop_flag) {
		if (mount("tmpfs", dir, "tmpfs", 0, "size=64k") < 0) {
			if (!stop_flag)
				usleep(1000);
			continue;
		}
		umount2(dir, MNT_DETACH);
		mine++;
		usleep(1000);
	}
	umount2(dir, MNT_DETACH);
	rmdir(dir);
	return mine;
}

static unsigned long worker_proc(int ready_fd)
{
	unsigned long mine = 0;

	notify_ready(ready_fd, 1);
	while (!stop_flag) {
		char buf[512];
		char lbuf[64];
		struct stat st;
		struct dirent *de;
		DIR *d;
		int fd;

		fd = open("/proc/self/status", O_RDONLY);
		if (fd >= 0) {
			(void)read(fd, buf, sizeof(buf));
			close(fd);
		}
		fd = open("/proc/self/stat", O_RDONLY);
		if (fd >= 0) {
			(void)read(fd, buf, sizeof(buf));
			close(fd);
		}
		(void)fstatat(AT_FDCWD, "/proc/self/status", &st, 0);
		(void)stat("/proc/self", &st);
		(void)readlink("/proc/self/ns/user", lbuf, sizeof(lbuf));
		d = opendir("/proc/self/ns");
		if (d) {
			while ((de = readdir(d)) != NULL)
				;
			closedir(d);
		}
		mine++;
		usleep(1000);
	}
	return mine;
}

static unsigned long run_worker(int kind, int ready_fd)
{
	switch (kind) {
	case WK_UNSHARE:
		return worker_unshare(ready_fd);
	case WK_STREAM_IO:
		return worker_stream_io(ready_fd);
	case WK_STREAM_BLOCK:
		return worker_stream_block(ready_fd);
	case WK_DGRAM_IO:
		return worker_dgram_io(ready_fd);
	case WK_NETLINK_IO:
		return worker_netlink_io(ready_fd);
	case WK_MOUNT:
		return worker_mount(ready_fd);
	case WK_PROC:
		return worker_proc(ready_fd);
	case WK_NETLINK_BLOCK:
		return worker_netlink_block(ready_fd);
	default:
		notify_ready(ready_fd, 0);
		return 0;
	}
}

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 4;
	int secs = argc > 2 ? atoi(argv[2]) : 30;
	pid_t kids[64];
	int ready[2];
	int i, ready_ok = 1;

	if (n < 1 || n > 64)
		n = 4;
	if (pipe(ready) < 0) {
		perror("pipe");
		return 1;
	}
	install_signals();

	for (i = 0; i < n; i++) {
		pid_t p = fork();

		if (p < 0) {
			perror("fork");
			n = i;
			break;
		}
		if (p == 0) {
			unsigned long mine;
			int kind = i % WK_COUNT;

			close(ready[0]);
			install_signals();
			mine = run_worker(kind, ready[1]);
			printf("DNSK_HAMMER_CHILD_LOOPS=%lu kind=%d\n", mine,
			       kind);
			fflush(stdout);
			_exit(0);
		}
		kids[i] = p;
	}
	close(ready[1]);
	for (i = 0; i < n; i++) {
		char c = '0';
		ssize_t r = read(ready[0], &c, 1);

		if (r != 1 || c != '1')
			ready_ok = 0;
	}
	close(ready[0]);

	if (!ready_ok) {
		printf("DNSK_HAMMER_SETUP_FAIL n=%d\n", n);
		fflush(stdout);
		for (i = 0; i < n; i++)
			kill(kids[i], SIGTERM);
		for (i = 0; i < n; i++)
			waitpid(kids[i], NULL, 0);
		return 1;
	}

	printf("DNSK_HAMMER_START n=%d secs=%d\n", n, secs);
	fflush(stdout);
	for (i = 0; i < secs && !stop_flag; i++)
		sleep(1);

	for (i = 0; i < n; i++)
		kill(kids[i], SIGTERM);
	for (i = 0; i < n; i++)
		waitpid(kids[i], NULL, 0);

	printf("DNSK_HAMMER_DONE\n");
	fflush(stdout);
	return 0;
}
