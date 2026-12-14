#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEV_PATH     "/dev/sbpipe0"
#define NUM_WRITERS  4
#define NUM_READERS  4
#define PKT_SIZE     64
#define PKT_MAGIC    0x53425050u /* "SBPP" */
#define PAYLOAD_LEN  (PKT_SIZE - 24)

struct __attribute__((packed)) packet {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint64_t checksum;
	uint8_t  payload[PAYLOAD_LEN];
};

_Static_assert(sizeof(struct packet) == PKT_SIZE, "packet must be 64 bytes");

static uint64_t compute_checksum(const struct packet *p)
{
	uint64_t h = 14695981039346656037ULL;
	const uint8_t *raw = (const uint8_t *)p;
	size_t i;

	for (i = 0; i < sizeof(*p); i++) {
		if (i >= 16 && i < 24) /* skip checksum field */
			continue;
		h ^= raw[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int duration_sec = 60;
static volatile int stop_flag = 0;
static pthread_barrier_t start_barrier;

struct writer_ctx {
	int id;
	uint64_t sent;
	int err;
};

struct reader_ctx {
	int id;
	uint64_t read_pkts;
	uint64_t corrupt_pkts;
	uint64_t dup_pkts;
	int err;
};

static pthread_mutex_t verify_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *seen_map[NUM_WRITERS];
static size_t seen_cap[NUM_WRITERS];
static uint64_t total_verified = 0;

static int record_packet(uint32_t wid, uint64_t seq)
{
	int dup = 0;

	pthread_mutex_lock(&verify_lock);
	if (seq >= seen_cap[wid]) {
		size_t new_cap = seen_cap[wid] ? seen_cap[wid] * 2 : 65536;
		while (new_cap <= seq)
			new_cap *= 2;
		uint8_t *nb = realloc(seen_map[wid], new_cap);
		if (!nb) {
			pthread_mutex_unlock(&verify_lock);
			return -1;
		}
		memset(nb + seen_cap[wid], 0, new_cap - seen_cap[wid]);
		seen_map[wid] = nb;
		seen_cap[wid] = new_cap;
	}
	if (seen_map[wid][seq] != 0)
		dup = 1;
	seen_map[wid][seq]++;
	total_verified++;
	pthread_mutex_unlock(&verify_lock);
	return dup ? 1 : 0;
}

static void *writer_thread(void *arg)
{
	struct writer_ctx *ctx = arg;
	int fd = open(DEV_PATH, O_WRONLY);
	struct packet pkt;
	uint64_t seq = 0;

	if (fd < 0) {
		ctx->err = errno;
		pthread_barrier_wait(&start_barrier);
		return NULL;
	}

	/* Ensure all writers & readers have opened DEV_PATH before I/O begins */
	pthread_barrier_wait(&start_barrier);

	while (!stop_flag) {
		ssize_t n;
		size_t i;

		pkt.magic = PKT_MAGIC;
		pkt.writer_id = (uint32_t)ctx->id;
		pkt.seq = seq;
		for (i = 0; i < PAYLOAD_LEN; i++)
			pkt.payload[i] = (uint8_t)((ctx->id * 31 + seq + i) & 0xff);
		pkt.checksum = compute_checksum(&pkt);

		n = write(fd, &pkt, sizeof(pkt));
		if (n != (ssize_t)sizeof(pkt)) {
			ctx->err = (n < 0) ? errno : EIO;
			break;
		}
		seq++;
	}

	ctx->sent = seq;
	close(fd);
	return NULL;
}

static void *reader_thread(void *arg)
{
	struct reader_ctx *ctx = arg;
	int fd = open(DEV_PATH, O_RDONLY);
	struct packet pkt;

	if (fd < 0) {
		ctx->err = errno;
		pthread_barrier_wait(&start_barrier);
		return NULL;
	}

	/* Ensure all writers & readers have opened DEV_PATH before I/O begins */
	pthread_barrier_wait(&start_barrier);

	for (;;) {
		ssize_t n = read(fd, &pkt, sizeof(pkt));
		if (n == 0)
			break; /* EOF */
		if (n < 0) {
			ctx->err = errno;
			break;
		}
		if (n != (ssize_t)sizeof(pkt)) {
			ctx->corrupt_pkts++;
			continue;
		}
		if (pkt.magic != PKT_MAGIC || pkt.writer_id >= NUM_WRITERS ||
		    pkt.checksum != compute_checksum(&pkt)) {
			ctx->corrupt_pkts++;
			continue;
		}
		int r = record_packet(pkt.writer_id, pkt.seq);
		if (r < 0) {
			ctx->err = ENOMEM;
			break;
		}
		if (r > 0)
			ctx->dup_pkts++;
		ctx->read_pkts++;
	}

	close(fd);
	return NULL;
}

int main(int argc, char **argv)
{
	pthread_t wtids[NUM_WRITERS], rtids[NUM_READERS];
	struct writer_ctx wctx[NUM_WRITERS] = {0};
	struct reader_ctx rctx[NUM_READERS] = {0};
	uint64_t total_sent = 0, total_read = 0, total_corrupt = 0, total_dup = 0;
	uint64_t missing = 0;
	int i;

	if (argc >= 2) {
		duration_sec = atoi(argv[1]);
		if (duration_sec <= 0)
			duration_sec = 60;
	}

	printf("Running TC13: Stress test (%d writers, %d readers, %ds)...\n",
	       NUM_WRITERS, NUM_READERS, duration_sec);

	pthread_barrier_init(&start_barrier, NULL, NUM_WRITERS + NUM_READERS);

	for (i = 0; i < NUM_READERS; i++) {
		rctx[i].id = i;
		if (pthread_create(&rtids[i], NULL, reader_thread, &rctx[i]) != 0) {
			perror("pthread_create reader");
			return 1;
		}
	}
	for (i = 0; i < NUM_WRITERS; i++) {
		wctx[i].id = i;
		if (pthread_create(&wtids[i], NULL, writer_thread, &wctx[i]) != 0) {
			perror("pthread_create writer");
			return 1;
		}
	}

	long long start = now_ms();
	while (now_ms() - start < (long long)duration_sec * 1000LL)
		usleep(200000);
	stop_flag = 1;

	for (i = 0; i < NUM_WRITERS; i++)
		pthread_join(wtids[i], NULL);
	for (i = 0; i < NUM_READERS; i++)
		pthread_join(rtids[i], NULL);

	for (i = 0; i < NUM_WRITERS; i++) {
		if (wctx[i].err) {
			fprintf(stderr, "  [FAIL] writer %d error: %s\n",
				i, strerror(wctx[i].err));
			return 1;
		}
		total_sent += wctx[i].sent;
	}
	for (i = 0; i < NUM_READERS; i++) {
		if (rctx[i].err) {
			fprintf(stderr, "  [FAIL] reader %d error: %s\n",
				i, strerror(rctx[i].err));
			return 1;
		}
		total_read += rctx[i].read_pkts;
		total_corrupt += rctx[i].corrupt_pkts;
		total_dup += rctx[i].dup_pkts;
	}

	for (i = 0; i < NUM_WRITERS; i++) {
		uint64_t s;
		for (s = 0; s < wctx[i].sent; s++) {
			if (s >= seen_cap[i] || seen_map[i][s] != 1) {
				if (missing < 10)
					fprintf(stderr,
						"  [FAIL] writer %d seq %llu seen=%u\n",
						i, (unsigned long long)s,
						(s < seen_cap[i]) ? seen_map[i][s] : 0);
				missing++;
			}
		}
		free(seen_map[i]);
	}

	printf("  Sent packets   : %llu (%llu bytes)\n",
	       (unsigned long long)total_sent,
	       (unsigned long long)(total_sent * PKT_SIZE));
	printf("  Read packets   : %llu (%llu bytes)\n",
	       (unsigned long long)total_read,
	       (unsigned long long)(total_read * PKT_SIZE));
	printf("  Corrupt/mixed  : %llu\n", (unsigned long long)total_corrupt);
	printf("  Duplicates     : %llu\n", (unsigned long long)total_dup);
	printf("  Missing/wrong  : %llu\n", (unsigned long long)missing);

	if (total_sent == 0 || total_sent != total_read ||
	    total_corrupt > 0 || total_dup > 0 || missing > 0) {
		fprintf(stderr, "  [FAIL] TC13 stress verification failed\n");
		return 1;
	}

	printf("  [PASS] TC13\n");
	return 0;
}
