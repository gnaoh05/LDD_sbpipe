#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define CAP  128

static int is_again(int e)
{
	return (e == EAGAIN || e == EWOULDBLOCK);
}

static void drain(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	char tmp[256];

	if (fd < 0)
		return;
	while (read(fd, tmp, sizeof(tmp)) > 0)
		;
	close(fd);
}

static int report(const char *name, int ok)
{
	printf("%s: %s\n", name, ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}

int main(void)
{
	int fail = 0, rfd, wfd, fd, ok;
	uint8_t buf[CAP], tmp[100], out[CAP];
	ssize_t r, w;

	drain(DEV0);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	errno = 0;
	r = (rfd >= 0 && wfd >= 0) ? read(rfd, buf, 16) : -2;
	fail += report("Non-blocking read", (r == -1 && is_again(errno)));

	if (wfd >= 0)
		close(wfd);
	r = (rfd >= 0) ? read(rfd, buf, 16) : -2;
	if (rfd >= 0)
		close(rfd);
	fail += report("Non-blocking EOF", (r == 0));

	drain(DEV0);
	fd = open(DEV0, O_RDWR | O_NONBLOCK);
	memset(buf, 'F', CAP);
	ok = 0;
	if (fd >= 0 && write(fd, buf, CAP) == CAP) {
		errno = 0;
		w = write(fd, "X", 1);
		ok = (w == -1 && is_again(errno));
	}
	if (fd >= 0)
		close(fd);
	fail += report("Non-blocking write", ok);

	drain(DEV0);
	fd = open(DEV0, O_RDWR | O_NONBLOCK);
	memset(buf, 'A', 80);
	memset(tmp, 'X', 100);
	ok = 0;
	if (fd >= 0 && write(fd, buf, 80) == 80 && write(fd, tmp, 100) == 48 &&
	    read(fd, out, CAP) == CAP) {
		ok = 1;
		for (int i = 0; i < 80; i++)
			if (out[i] != 'A') ok = 0;
		for (int i = 80; i < CAP; i++)
			if (out[i] != 'X') ok = 0;
	}
	if (fd >= 0)
		close(fd);
	fail += report("Partial non-blocking write", ok);

	drain(DEV0);
	fd = open(DEV0, O_RDWR | O_NONBLOCK);
	ok = 0;
	if (fd >= 0 && write(fd, buf, 65) == 65) {
		errno = 0;
		w = write(fd, tmp, 64);
		if (w == -1 && is_again(errno) && read(fd, out, CAP) == 65) {
			ok = 1;
			for (int i = 0; i < 65; i++)
				if (out[i] != 'A') ok = 0;
			errno = 0;
			if (read(fd, out, 1) != -1 || !is_again(errno))
				ok = 0;
		}
	}
	if (fd >= 0)
		close(fd);
	fail += report("Non-blocking atomic write", ok);

	printf("NONBLOCK TEST: %s\n", fail == 0 ? "PASS" : "FAIL");
	return fail ? 1 : 0;
}
