#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define CAP  128

static void msleep(int ms)
{
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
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

struct wake_arg {
	int fd;
	int is_write;
};

static void *wake_thread(void *p)
{
	struct wake_arg *a = p;
	char c;

	msleep(300);
	if (a->is_write) {
		ssize_t n = write(a->fd, "WAKE", 4);
		(void)n;
	} else {
		ssize_t n = read(a->fd, &c, 1);
		(void)n;
	}
	return NULL;
}

static int report(const char *name, int ok)
{
	printf("%s: %s\n", name, ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}

int main(void)
{
	int fail = 0, rfd, wfd, pr;
	struct pollfd pfd;
	struct wake_arg wa;
	pthread_t th;
	uint8_t fill[CAP];
	char buf[16] = {0};

	drain(DEV0);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	if (rfd < 0 || wfd < 0)
		return 1;

	pfd = (struct pollfd){ .fd = rfd, .events = POLLIN | POLLOUT };
	pr = poll(&pfd, 1, 100);
	fail += report("Poll empty",
		       (pr == 1 && (pfd.revents & POLLOUT) && !(pfd.revents & POLLIN)));

	if (write(wfd, "A", 1) != 1)
		return 1;
	pr = poll(&pfd, 1, 100);
	fail += report("Poll partial",
		       (pr == 1 && (pfd.revents & POLLIN) && (pfd.revents & POLLOUT)));

	memset(fill, 'F', CAP);
	if (write(wfd, fill, CAP - 1) != CAP - 1)
		return 1;
	pr = poll(&pfd, 1, 100);
	fail += report("Poll full",
		       (pr == 1 && (pfd.revents & POLLIN) && !(pfd.revents & POLLOUT)));

	drain(DEV0);
	wa = (struct wake_arg){ .fd = wfd, .is_write = 1 };
	pthread_create(&th, NULL, wake_thread, &wa);
	pfd = (struct pollfd){ .fd = rfd, .events = POLLIN };
	pr = poll(&pfd, 1, 3000);
	ssize_t r = (pr == 1 && (pfd.revents & POLLIN)) ? read(rfd, buf, 4) : -1;
	pthread_join(th, NULL);
	fail += report("Poll reader wakeup",
		       (r == 4 && memcmp(buf, "WAKE", 4) == 0));

	drain(DEV0);
	if (write(wfd, fill, CAP) != CAP)
		return 1;
	wa = (struct wake_arg){ .fd = rfd, .is_write = 0 };
	pthread_create(&th, NULL, wake_thread, &wa);
	pfd = (struct pollfd){ .fd = wfd, .events = POLLOUT };
	pr = poll(&pfd, 1, 3000);
	pthread_join(th, NULL);
	fail += report("Poll writer wakeup",
		       (pr == 1 && (pfd.revents & POLLOUT)));

	close(wfd);
	close(rfd);
	drain(DEV0);
	printf("POLL TEST: %s\n", fail == 0 ? "PASS" : "FAIL");
	return fail ? 1 : 0;
}
