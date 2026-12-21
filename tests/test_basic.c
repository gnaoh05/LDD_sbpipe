#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define CAP  128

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

static int b01_basic_rw(void)
{
	char buf[16] = {0};
	int fd;
	ssize_t w, r;

	drain(DEV0);
	fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return 0;
	w = write(fd, "HELLO", 5);
	r = read(fd, buf, 5);
	close(fd);
	return (w == 5 && r == 5 && memcmp(buf, "HELLO", 5) == 0);
}

static int b02_fifo(void)
{
	char buf[16] = {0};
	int fd;
	ssize_t r;

	drain(DEV0);
	fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return 0;
	if (write(fd, "ABC", 3) != 3 || write(fd, "DEF", 3) != 3) {
		close(fd);
		return 0;
	}
	r = read(fd, buf, 6);
	close(fd);
	return (r == 6 && memcmp(buf, "ABCDEF", 6) == 0);
}

static int b03_independence(void)
{
	char b0[16] = {0}, b1[16] = {0};
	int fd0, fd1, ok;

	drain(DEV0);
	drain(DEV1);
	fd0 = open(DEV0, O_RDWR);
	fd1 = open(DEV1, O_RDWR);
	if (fd0 < 0 || fd1 < 0) {
		if (fd0 >= 0) close(fd0);
		if (fd1 >= 0) close(fd1);
		return 0;
	}
	ok = (write(fd0, "PIPE0", 5) == 5 &&
	      write(fd1, "PIPE1", 5) == 5 &&
	      read(fd1, b1, 5) == 5 &&
	      read(fd0, b0, 5) == 5 &&
	      memcmp(b0, "PIPE0", 5) == 0 &&
	      memcmp(b1, "PIPE1", 5) == 0);
	close(fd0);
	close(fd1);
	return ok;
}

static int b04_eof(void)
{
	char buf[16];
	int fd;
	ssize_t r;

	drain(DEV0);
	fd = open(DEV0, O_RDONLY);
	if (fd < 0)
		return 0;
	r = read(fd, buf, sizeof(buf));
	close(fd);
	return (r == 0);
}

static int b05_lseek(void)
{
	int fd, ok = 1;
	int whence[3] = { SEEK_SET, SEEK_CUR, SEEK_END };

	fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return 0;
	for (int i = 0; i < 3; i++) {
		errno = 0;
		if (lseek(fd, 0, whence[i]) != -1 || errno != ESPIPE)
			ok = 0;
	}
	close(fd);
	return ok;
}

static int b06_wraparound(void)
{
	uint8_t tx[CAP], rx[CAP], b = 0xA5, rb = 0;
	int fd, ok = 1;

	drain(DEV0);
	fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return 0;
	for (int round = 0; round < 200; round++) {
		for (int i = 0; i < CAP; i++)
			tx[i] = (uint8_t)((round + i) & 0xFF);
		if (write(fd, tx, CAP) != CAP || read(fd, rx, CAP) != CAP ||
		    memcmp(tx, rx, CAP) != 0) {
			ok = 0;
			break;
		}
		if (write(fd, &b, 1) != 1 || read(fd, &rb, 1) != 1 || rb != b) {
			ok = 0;
			break;
		}
	}
	close(fd);
	return ok;
}

static int b07_write_efault(void)
{
	long ps = sysconf(_SC_PAGESIZE);
	uint8_t *area;
	char buf[16] = {0}, extra;
	int fd, ok = 0;

	drain(DEV0);
	fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return 0;
	area = mmap(NULL, (size_t)ps * 2, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (area == MAP_FAILED) {
		close(fd);
		return 0;
	}
	if (mprotect(area + ps, (size_t)ps, PROT_NONE) != 0)
		goto out;
	if (write(fd, "SAFE", 4) != 4)
		goto out;

	errno = 0;
	if (write(fd, area + ps - 2, 4) != -1 || errno != EFAULT)
		goto out;

	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	if (read(fd, buf, sizeof(buf)) != 4 || memcmp(buf, "SAFE", 4) != 0)
		goto out;
	errno = 0;
	if (read(fd, &extra, 1) != -1 || errno != EAGAIN)
		goto out;
	ok = 1;
out:
	munmap(area, (size_t)ps * 2);
	close(fd);
	return ok;
}

static int b08_read_efault(void)
{
	long ps = sysconf(_SC_PAGESIZE);
	uint8_t *area;
	char buf[16] = {0};
	int fd, ok = 0;

	drain(DEV0);
	fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return 0;
	area = mmap(NULL, (size_t)ps, PROT_NONE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (area == MAP_FAILED) {
		close(fd);
		return 0;
	}
	if (write(fd, "DATA", 4) != 4)
		goto out;

	errno = 0;
	if (read(fd, area, 4) != -1 || errno != EFAULT)
		goto out;
	if (read(fd, buf, sizeof(buf)) != 4 || memcmp(buf, "DATA", 4) != 0)
		goto out;
	ok = 1;
out:
	munmap(area, (size_t)ps);
	close(fd);
	return ok;
}

int main(void)
{
	int fail = 0;

	fail += report("Basic read/write", b01_basic_rw());
	fail += report("FIFO", b02_fifo());
	fail += report("Device independence", b03_independence());
	fail += report("EOF", b04_eof());
	fail += report("lseek", b05_lseek());
	fail += report("Wrap-around", b06_wraparound());
	fail += report("Write EFAULT", b07_write_efault());
	fail += report("Read EFAULT", b08_read_efault());

	printf("BASIC TEST: %s\n", fail == 0 ? "PASS" : "FAIL");
	return fail ? 1 : 0;
}
