#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEV0        "/dev/sbpipe0"
#define N_WRITERS   4
#define N_READERS   4
#define DEFAULT_SEC 60

struct record {
	uint32_t writer_id;
	uint32_t seq;
	unsigned char payload[56];
};

_Static_assert(sizeof(struct record) == 64, "record must be 64 bytes");

struct bitset {
	uint8_t *words;
	size_t   cap_bytes;
};

static int bitset_mark(struct bitset *bs, uint32_t seq, bool *was_set)
{
	size_t need = ((size_t)seq >> 3) + 1;

	if (need > bs->cap_bytes) {
		size_t ncap = bs->cap_bytes ? bs->cap_bytes : 262144;
		uint8_t *nw;

		while (ncap < need)
			ncap *= 2;
		nw = realloc(bs->words, ncap);
		if (!nw)
			return -1;
		memset(nw + bs->cap_bytes, 0, ncap - bs->cap_bytes);
		bs->words = nw;
		bs->cap_bytes = ncap;
	}
	uint8_t mask = (uint8_t)(1U << (seq & 7U));
	*was_set = (bs->words[seq >> 3] & mask) != 0;
	bs->words[seq >> 3] |= mask;
	return 0;
}

static bool bitset_get(const struct bitset *bs, uint32_t seq)
{
	size_t idx = (size_t)seq >> 3;

	if (idx >= bs->cap_bytes)
		return false;
	return (bs->words[idx] & (1U << (seq & 7U))) != 0;
}

static void make_payload(unsigned char out[56], uint32_t wid, uint32_t seq)
{
	for (size_t i = 0; i < 56; i++)
		out[i] = (unsigned char)((wid * 37U + seq * 13U + i * 7U) & 0xFFU);
}

static double now_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static struct {
	pthread_barrier_t start_bar;
	pthread_mutex_t   seen_lock;
	struct bitset     seen[N_WRITERS];
	uint64_t          written[N_WRITERS];
	uint64_t          read_cnt[N_READERS];
	uint64_t          total_received;
	uint64_t          corrupt;
	uint64_t          dup;
	uint64_t          unexpected;
	uint64_t          short_reads;
	uint64_t          write_errors;
	uint64_t          oom;
	double            deadline;
} g;

static void *writer_fn(void *arg)
{
	uint32_t wid = *(uint32_t *)arg;
	int fd = open(DEV0, O_WRONLY);
	struct record rec;
	uint32_t seq = 0;

	if (fd < 0) {
		pthread_mutex_lock(&g.seen_lock);
		g.write_errors++;
		pthread_mutex_unlock(&g.seen_lock);
		pthread_barrier_wait(&g.start_bar);
		return NULL;
	}

	pthread_barrier_wait(&g.start_bar);
	while (now_sec() < g.deadline) {
		rec.writer_id = wid;
		rec.seq = seq;
		make_payload(rec.payload, wid, seq);

		ssize_t w;
		do {
			w = write(fd, &rec, sizeof(rec));
		} while (w < 0 && errno == EINTR);

		if (w != (ssize_t)sizeof(rec)) {
			pthread_mutex_lock(&g.seen_lock);
			g.write_errors++;
			pthread_mutex_unlock(&g.seen_lock);
			break;
		}
		seq++;
	}

	g.written[wid] = seq;
	close(fd);
	return NULL;
}

static void *reader_fn(void *arg)
{
	uint32_t rid = *(uint32_t *)arg;
	int fd = open(DEV0, O_RDONLY);
	struct record rec;
	unsigned char exp[56];
	uint64_t local_cnt = 0;

	if (fd < 0) {
		pthread_barrier_wait(&g.start_bar);
		return NULL;
	}

	pthread_barrier_wait(&g.start_bar);
	for (;;) {
		ssize_t r = read(fd, &rec, sizeof(rec));
		if (r < 0) {
			if (errno == EINTR)
				continue;
			pthread_mutex_lock(&g.seen_lock);
			g.short_reads++;
			pthread_mutex_unlock(&g.seen_lock);
			break;
		}
		if (r == 0)
			break;
		if (r != (ssize_t)sizeof(rec)) {
			pthread_mutex_lock(&g.seen_lock);
			g.short_reads++;
			pthread_mutex_unlock(&g.seen_lock);
			continue;
		}

		local_cnt++;
		pthread_mutex_lock(&g.seen_lock);
		g.total_received++;
		if (rec.writer_id >= N_WRITERS) {
			g.unexpected++;
		} else {
			make_payload(exp, rec.writer_id, rec.seq);
			if (memcmp(rec.payload, exp, sizeof(exp)) != 0) {
				g.corrupt++;
			} else {
				bool was_set = false;
				if (bitset_mark(&g.seen[rec.writer_id], rec.seq, &was_set) != 0)
					g.oom++;
				else if (was_set)
					g.dup++;
			}
		}
		pthread_mutex_unlock(&g.seen_lock);
	}

	g.read_cnt[rid] = local_cnt;
	close(fd);
	return NULL;
}

int main(int argc, char **argv)
{
	int dur = (argc > 1) ? atoi(argv[1]) : DEFAULT_SEC;
	pthread_t wt[N_WRITERS], rt[N_READERS];
	uint32_t wids[N_WRITERS], rids[N_READERS];
	int dfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	char tmp[256];

	if (dur <= 0)
		dur = DEFAULT_SEC;
	if (dfd >= 0) {
		while (read(dfd, tmp, sizeof(tmp)) > 0)
			;
		close(dfd);
	}

	memset(&g, 0, sizeof(g));
	pthread_barrier_init(&g.start_bar, NULL, N_WRITERS + N_READERS);
	pthread_mutex_init(&g.seen_lock, NULL);

	double t_start = now_sec();
	g.deadline = t_start + (double)dur;

	for (uint32_t i = 0; i < N_READERS; i++) {
		rids[i] = i;
		pthread_create(&rt[i], NULL, reader_fn, &rids[i]);
	}
	for (uint32_t i = 0; i < N_WRITERS; i++) {
		wids[i] = i;
		pthread_create(&wt[i], NULL, writer_fn, &wids[i]);
	}

	uint64_t total_written = 0;
	for (int i = 0; i < N_WRITERS; i++) {
		pthread_join(wt[i], NULL);
		total_written += g.written[i];
	}
	double elapsed = now_sec() - t_start;
	for (int i = 0; i < N_READERS; i++)
		pthread_join(rt[i], NULL);

	uint64_t missing = 0;
	for (int w = 0; w < N_WRITERS; w++) {
		for (uint64_t s = 0; s < g.written[w]; s++) {
			if (!bitset_get(&g.seen[w], (uint32_t)s))
				missing++;
		}
		for (size_t b = 0; b < g.seen[w].cap_bytes; b++) {
			uint8_t byte = g.seen[w].words[b];
			if (!byte)
				continue;
			for (int k = 0; k < 8; k++) {
				if (byte & (1U << k)) {
					uint64_t s = ((uint64_t)b << 3) + (uint64_t)k;
					if (s >= g.written[w])
						g.unexpected++;
				}
			}
		}
		free(g.seen[w].words);
	}

	bool all_active = true;
	for (int i = 0; i < N_WRITERS; i++) {
		printf("Writer %d: %" PRIu64 " blocks\n", i, g.written[i]);
		if (g.written[i] == 0)
			all_active = false;
	}
	for (int i = 0; i < N_READERS; i++) {
		printf("Reader %d: %" PRIu64 " blocks\n", i, g.read_cnt[i]);
		if (g.read_cnt[i] == 0)
			all_active = false;
	}

	printf("Total received: %" PRIu64 "\n", g.total_received);
	printf("Duration: %.2f seconds\n", elapsed);
	printf("Total blocks: %" PRIu64 "\n", total_written);
	printf("Missing blocks: %" PRIu64 "\n", missing);
	printf("Unexpected blocks: %" PRIu64 "\n", g.unexpected);
	printf("Corrupt blocks: %" PRIu64 "\n", g.corrupt);
	printf("Duplicate blocks: %" PRIu64 "\n", g.dup);
	printf("Short reads: %" PRIu64 "\n", g.short_reads);

	pthread_mutex_destroy(&g.seen_lock);
	pthread_barrier_destroy(&g.start_bar);

	bool ok = (all_active && elapsed >= (double)dur - 0.1 &&
		   total_written == g.total_received &&
		   missing == 0 && g.unexpected == 0 && g.corrupt == 0 &&
		   g.dup == 0 && g.short_reads == 0 &&
		   g.write_errors == 0 && g.oom == 0);

	printf("STRESS TEST: %s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
