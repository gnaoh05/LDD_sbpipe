#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define CAP  128

static volatile sig_atomic_t g_sig = 0;

static void sig_handler(int s)
{
	(void)s;
	g_sig = 1;
}

static double now_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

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

struct rw_task {
	int fd;
	size_t len;
	uint8_t buf[128];
	ssize_t ret;
	double done_time;
	atomic_int done;
};

static void *reader_thread(void *p)
{
	struct rw_task *t = p;

	t->ret = read(t->fd, t->buf, t->len);
	t->done_time = now_sec();
	atomic_store(&t->done, 1);
	return NULL;
}

static void *writer_thread(void *p)
{
	struct rw_task *t = p;

	t->ret = write(t->fd, t->buf, t->len);
	t->done_time = now_sec();
	atomic_store(&t->done, 1);
	return NULL;
}

struct sig_task {
	pthread_t target;
	int delay_ms;
};

static void *killer_thread(void *p)
{
	struct sig_task *s = p;

	msleep(s->delay_ms);
	pthread_kill(s->target, SIGUSR1);
	return NULL;
}

static int report(const char *name, int ok)
{
	printf("%s: %s\n", name, ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}

static int k01_blocking_read(void)
{
	int rfd, wfd, ok;
	struct rw_task t;
	pthread_t th;
	double t0;

	drain(DEV0);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		if (rfd >= 0) close(rfd);
		if (wfd >= 0) close(wfd);
		return 0;
	}
	fcntl(rfd, F_SETFL, fcntl(rfd, F_GETFL) & ~O_NONBLOCK);

	memset(&t, 0, sizeof(t));
	t.fd = rfd;
	t.len = 4;
	atomic_init(&t.done, 0);

	t0 = now_sec();
	pthread_create(&th, NULL, reader_thread, &t);
	msleep(300);
	int blocked = (atomic_load(&t.done) == 0);
	printf("Blocking Read: %s\n", blocked ? "BLOCKED as expected" : "DID NOT BLOCK");
	msleep(700);
	if (write(wfd, "READ", 4) != 4) {
		pthread_join(th, NULL);
		close(wfd);
		close(rfd);
		return 0;
	}
	pthread_join(th, NULL);
	close(wfd);
	close(rfd);

	ok = (blocked && t.ret == 4 && memcmp(t.buf, "READ", 4) == 0 &&
	      t.done_time - t0 >= 0.9);
	return ok;
}

static int k02_blocking_write(void)
{
	int rfd, wfd, ok;
	uint8_t fill[CAP], one;
	struct rw_task t;
	pthread_t th;
	double t0;

	drain(DEV0);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		if (rfd >= 0) close(rfd);
		if (wfd >= 0) close(wfd);
		return 0;
	}
	memset(fill, 'F', sizeof(fill));
	if (write(wfd, fill, CAP) != CAP) {
		close(wfd);
		close(rfd);
		return 0;
	}

	memset(&t, 0, sizeof(t));
	t.fd = wfd;
	t.len = 1;
	t.buf[0] = 'Z';
	atomic_init(&t.done, 0);

	t0 = now_sec();
	pthread_create(&th, NULL, writer_thread, &t);
	msleep(300);
	int blocked = (atomic_load(&t.done) == 0);
	printf("Blocking Write: %s\n", blocked ? "BLOCKED as expected" : "DID NOT BLOCK");
	msleep(700);
	ssize_t r = read(rfd, &one, 1);
	pthread_join(th, NULL);

	close(wfd);
	close(rfd);
	drain(DEV0);

	ok = (blocked && r == 1 && t.ret == 1 && t.done_time - t0 >= 0.9);
	return ok;
}

static int k03_blocking_eof(void)
{
	int rfd, wfd;
	struct rw_task t;
	pthread_t th;
	double t0;

	drain(DEV0);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		if (rfd >= 0) close(rfd);
		if (wfd >= 0) close(wfd);
		return 0;
	}
	fcntl(rfd, F_SETFL, fcntl(rfd, F_GETFL) & ~O_NONBLOCK);

	memset(&t, 0, sizeof(t));
	t.fd = rfd;
	t.len = 16;
	atomic_init(&t.done, 0);

	t0 = now_sec();
	pthread_create(&th, NULL, reader_thread, &t);
	msleep(400);
	int blocked = (atomic_load(&t.done) == 0);
	close(wfd);
	pthread_join(th, NULL);
	close(rfd);

	return (blocked && t.ret == 0 && t.done_time - t0 >= 0.35);
}

static int k04_read_signal(void)
{
	struct sigaction sa, old;
	struct sig_task st;
	pthread_t th;
	int rfd, wfd, err;
	char buf[16];
	ssize_t r;

	drain(DEV0);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		if (rfd >= 0) close(rfd);
		if (wfd >= 0) close(wfd);
		return 0;
	}
	fcntl(rfd, F_SETFL, fcntl(rfd, F_GETFL) & ~O_NONBLOCK);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, &old);
	g_sig = 0;

	st.target = pthread_self();
	st.delay_ms = 300;
	pthread_create(&th, NULL, killer_thread, &st);
	errno = 0;
	r = read(rfd, buf, sizeof(buf));
	err = errno;
	pthread_join(th, NULL);

	sigaction(SIGUSR1, &old, NULL);
	close(wfd);
	close(rfd);
	return (r == -1 && err == EINTR && g_sig == 1);
}

static int k05_write_signal(void)
{
	struct sigaction sa, old;
	struct sig_task st;
	pthread_t th;
	int rfd, wfd, err;
	uint8_t fill[CAP];
	ssize_t w;

	drain(DEV0);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		if (rfd >= 0) close(rfd);
		if (wfd >= 0) close(wfd);
		return 0;
	}
	memset(fill, 'F', sizeof(fill));
	if (write(wfd, fill, CAP) != CAP) {
		close(wfd);
		close(rfd);
		return 0;
	}

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, &old);
	g_sig = 0;

	st.target = pthread_self();
	st.delay_ms = 300;
	pthread_create(&th, NULL, killer_thread, &st);
	errno = 0;
	w = write(wfd, "X", 1);
	err = errno;
	pthread_join(th, NULL);

	sigaction(SIGUSR1, &old, NULL);
	close(wfd);
	close(rfd);
	drain(DEV0);
	return (w == -1 && err == EINTR && g_sig == 1);
}

static int k06_atomic_write(void)
{
	int rfd, wfd, ok = 1;
	uint8_t pre[65], one, out[128];
	struct rw_task t;
	pthread_t th;
	size_t got = 0;

	drain(DEV0);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		if (rfd >= 0) close(rfd);
		if (wfd >= 0) close(wfd);
		return 0;
	}
	memset(pre, 'A', sizeof(pre));
	if (write(wfd, pre, sizeof(pre)) != (ssize_t)sizeof(pre)) {
		close(wfd);
		close(rfd);
		return 0;
	}

	memset(&t, 0, sizeof(t));
	t.fd = wfd;
	t.len = 64;
	memset(t.buf, 'X', 64);
	atomic_init(&t.done, 0);

	pthread_create(&th, NULL, writer_thread, &t);
	msleep(300);
	if (atomic_load(&t.done) != 0)
		ok = 0;

	if (read(rfd, &one, 1) != 1 || one != 'A')
		ok = 0;
	pthread_join(th, NULL);
	if (t.ret != 64)
		ok = 0;

	while (got < sizeof(out)) {
		ssize_t r = read(rfd, out + got, sizeof(out) - got);
		if (r <= 0)
			break;
		got += (size_t)r;
	}
	if (got != sizeof(out)) {
		ok = 0;
	} else {
		for (int i = 0; i < 64; i++)
			if (out[i] != 'A') ok = 0;
		for (int i = 64; i < 128; i++)
			if (out[i] != 'X') ok = 0;
	}

	close(wfd);
	close(rfd);
	return ok;
}

int main(void)
{
	int fail = 0;

	fail += report("Blocking Read wakeup", k01_blocking_read());
	fail += report("Blocking Write wakeup", k02_blocking_write());
	fail += report("Blocking EOF", k03_blocking_eof());
	fail += report("Signal interrupt", k04_read_signal());
	fail += report("Write signal", k05_write_signal());
	fail += report("Atomic Write", k06_atomic_write());

	printf("BLOCKING TEST: %s\n", fail == 0 ? "PASS" : "FAIL");
	return fail ? 1 : 0;
}
