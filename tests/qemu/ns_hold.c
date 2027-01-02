// SPDX-License-Identifier: GPL-3.0-only
/*
 * Persistent init-user-namespace socket readers for the concurrent unload
 * gate.  Two children block forever in recv(2) on a unix stream socket and a
 * netlink socket while the parent stays alive.  On a kernel carrying the
 * dnsk_ns receive hooks this reproduces the real-device steady state where
 * long-lived system service threads sit inside the guarded module text; the
 * unload gate requires rmmod dnsk_ns to succeed while this process is alive.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <linux/netlink.h>

int main(void)
{
	int pair[2];
	pid_t p1, p2;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0) {
		perror("socketpair");
		return 1;
	}
	p1 = fork();
	if (p1 < 0) {
		perror("fork");
		return 1;
	}
	if (p1 == 0) {
		char c;

		close(pair[1]);
		if (read(pair[0], &c, 1) < 0)
			_exit(1);
		_exit(0);
	}
	close(pair[0]);

	p2 = fork();
	if (p2 < 0) {
		perror("fork");
		return 1;
	}
	if (p2 == 0) {
		int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
		struct sockaddr_nl addr;

		if (fd < 0)
			_exit(1);
		memset(&addr, 0, sizeof(addr));
		addr.nl_family = AF_NETLINK;
		addr.nl_pid = (unsigned int)getpid();
		if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
			_exit(1);
		if (recv(fd, &addr, sizeof(addr), 0) < 0 && errno != EINTR)
			_exit(1);
		_exit(0);
	}

	sleep(1);
	printf("DNSK_NS_HOLD_READY\n");
	fflush(stdout);
	for (;;)
		pause();
}
