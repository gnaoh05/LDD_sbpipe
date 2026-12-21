CC     = gcc
CFLAGS = -Wall -Wextra -Werror -O2

all: test_basic test_blocking test_nonblock test_poll test_stress

test_basic: test_basic.c
	$(CC) $(CFLAGS) $< -o $@

test_nonblock: test_nonblock.c
	$(CC) $(CFLAGS) $< -o $@

test_blocking: test_blocking.c
	$(CC) $(CFLAGS) -pthread $< -o $@

test_poll: test_poll.c
	$(CC) $(CFLAGS) -pthread $< -o $@

test_stress: test_stress.c
	$(CC) $(CFLAGS) -pthread $< -o $@

clean:
	rm -f test_basic test_blocking test_nonblock test_poll test_stress
