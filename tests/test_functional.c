#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define CAP  4096

#define CHECK(cond, fmt, ...) do { \
	if (!(cond)) { \
		fprintf(stderr, "  [FAIL] %s:%d: " fmt "\n", \
			__func__, __LINE__, ##__VA_ARGS__); \
		return -1; \
	} \
} while (0)

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int drain_dev(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	char buf[512];
	ssize_t r;

	if (fd < 0)
		return -1;
	while ((r = read(fd, buf, sizeof(buf))) > 0)
		;
	close(fd);
	return (r == 0 || (r < 0 && errno == EAGAIN)) ? 0 : -1;
}

static volatile sig_atomic_t sig_caught;
static void sigusr1_handler(int sig)
{
	(void)sig;
	sig_caught = 1;
}

/* TC01: device nodes exist, distinct minors, stream_open -> lseek ESPIPE */
static int tc01_devices_and_stream(void)
{
	struct stat st0, st1;
	int fd;
	off_t off;

	printf("Running TC01: Device nodes & stream_open (lseek ESPIPE)...\n");
	CHECK(stat(DEV0, &st0) == 0, "stat %s failed: %s", DEV0, strerror(errno));
	CHECK(stat(DEV1, &st1) == 0, "stat %s failed: %s", DEV1, strerror(errno));
	CHECK(S_ISCHR(st0.st_mode) && S_ISCHR(st1.st_mode), "not char devices");
	CHECK(major(st0.st_rdev) == major(st1.st_rdev), "majors differ");
	CHECK(minor(st0.st_rdev) != minor(st1.st_rdev), "minors must differ");

	fd = open(DEV0, O_RDWR);
	CHECK(fd >= 0, "open %s failed: %s", DEV0, strerror(errno));
	errno = 0;
	off = lseek(fd, 0, SEEK_SET);
	CHECK(off == -1 && errno == ESPIPE, "expected ESPIPE, got off=%lld errno=%d",
	      (long long)off, errno);
	close(fd);
	printf("  [PASS] TC01\n");
	return 0;
}

/* TC02: /dev/sbpipe0 and /dev/sbpipe1 do not share state */
static int tc02_device_isolation(void)
{
	int w0, r0, r1;
	char buf[32];
	ssize_t n;

	printf("Running TC02: Device state isolation...\n");
	CHECK(drain_dev(DEV0) == 0 && drain_dev(DEV1) == 0, "drain failed");

	w0 = open(DEV0, O_WRONLY);
	r0 = open(DEV0, O_RDONLY | O_NONBLOCK);
	r1 = open(DEV1, O_RDONLY | O_NONBLOCK);
	CHECK(w0 >= 0 && r0 >= 0 && r1 >= 0, "open failed");

	CHECK(write(w0, "DEV0_ONLY", 9) == 9, "write DEV0 failed");

	errno = 0;
	n = read(r1, buf, sizeof(buf));
	CHECK(n == 0 || (n == -1 && errno == EAGAIN),
	      "DEV1 should have no data, got n=%zd errno=%d", n, errno);

	n = read(r0, buf, sizeof(buf));
	CHECK(n == 9 && memcmp(buf, "DEV0_ONLY", 9) == 0, "DEV0 data mismatch");

	close(r1);
	close(r0);
	close(w0);
	printf("  [PASS] TC02\n");
	return 0;
}

/* TC03: Basic FIFO read/write and ring buffer wrap-around */
static int tc03_fifo_and_wraparound(void)
{
	int fd;
	unsigned char wbuf[3000], rbuf[3000];
	ssize_t n;
	size_t i;

	printf("Running TC03: FIFO ordering & ring buffer wrap-around...\n");
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	fd = open(DEV0, O_RDWR);
	CHECK(fd >= 0, "open failed");

	for (i = 0; i < sizeof(wbuf); i++)
		wbuf[i] = (unsigned char)(i & 0xff);

	/* Write 3000, read 2000 -> head=2000, tail=3000, count=1000 */
	CHECK(write(fd, wbuf, 3000) == 3000, "first write failed");
	n = read(fd, rbuf, 2000);
	CHECK(n == 2000 && memcmp(rbuf, wbuf, 2000) == 0, "first read mismatch");

	/* Write 3000 again -> wraps around capacity 4096 (1000 + 3000 = 4000) */
	n = write(fd, wbuf, 3000);
	CHECK(n == 3000, "wrap write failed: %zd", n);

	/* Read remaining 1000 from first batch */
	n = read(fd, rbuf, 1000);
	CHECK(n == 1000 && memcmp(rbuf, wbuf + 2000, 1000) == 0,
	      "remaining first batch mismatch");

	/* Read full 3000 from wrapped second batch */
	n = read(fd, rbuf, 3000);
	CHECK(n == 3000 && memcmp(rbuf, wbuf, 3000) == 0,
	      "wrapped batch mismatch");

	close(fd);
	printf("  [PASS] TC03\n");
	return 0;
}

struct block_read_arg {
	int rfd;
	volatile int ready;
	long long elapsed_ms;
	ssize_t n;
	char buf[32];
};

static void *blocking_reader_fn(void *p)
{
	struct block_read_arg *arg = p;
	long long t0;

	arg->ready = 1;
	t0 = now_ms();
	arg->n = read(arg->rfd, arg->buf, sizeof(arg->buf));
	arg->elapsed_ms = now_ms() - t0;
	return NULL;
}

/* TC04: Blocking read() sleeps when empty with writer open, wakes on write */
static int tc04_blocking_read(void)
{
	int wfd, rfd;
	pthread_t tid;
	struct block_read_arg arg = {0};

	printf("Running TC04: Blocking read() wakeup on data...\n");
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	CHECK(wfd >= 0 && rfd >= 0, "open failed");

	arg.rfd = rfd;
	CHECK(pthread_create(&tid, NULL, blocking_reader_fn, &arg) == 0, "pthread_create");
	while (!arg.ready)
		usleep(1000);
	usleep(150000); /* 150ms */

	CHECK(write(wfd, "HELLO_WAIT", 10) == 10, "write failed");
	pthread_join(tid, NULL);

	CHECK(arg.n == 10 && memcmp(arg.buf, "HELLO_WAIT", 10) == 0,
	      "expected 10 bytes 'HELLO_WAIT', got %zd", arg.n);
	CHECK(arg.elapsed_ms >= 100, "reader did not block (elapsed=%lld ms)",
	      arg.elapsed_ms);

	close(rfd);
	close(wfd);
	printf("  [PASS] TC04\n");
	return 0;
}

/* TC05: read() returns 0 (EOF) when empty and no writer open */
static int tc05_read_eof(void)
{
	int wfd, rfd;
	char buf[16];
	pthread_t tid;
	struct block_read_arg arg = {0};

	printf("Running TC05: read() EOF (returns 0 when no writers)...\n");
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	/* Case A: writer already closed */
	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	CHECK(wfd >= 0 && rfd >= 0, "open failed");
	close(wfd);
	CHECK(read(rfd, buf, sizeof(buf)) == 0, "expected EOF 0 (case A)");
	close(rfd);

	/* Case B: reader already sleeping, then last writer closes */
	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	CHECK(wfd >= 0 && rfd >= 0, "open failed");

	arg.rfd = rfd;
	CHECK(pthread_create(&tid, NULL, blocking_reader_fn, &arg) == 0, "pthread_create");
	while (!arg.ready)
		usleep(1000);
	usleep(120000);

	close(wfd);
	pthread_join(tid, NULL);
	CHECK(arg.n == 0, "expected EOF 0 on writer close, got %zd", arg.n);
	CHECK(arg.elapsed_ms >= 80, "reader did not block before close");

	close(rfd);
	printf("  [PASS] TC05\n");
	return 0;
}

struct block_write_arg {
	int wfd;
	volatile int ready;
	long long elapsed_ms;
	ssize_t n;
	const char *data;
	size_t len;
};

static void *blocking_writer_fn(void *p)
{
	struct block_write_arg *arg = p;
	long long t0;

	arg->ready = 1;
	t0 = now_ms();
	arg->n = write(arg->wfd, arg->data, arg->len);
	arg->elapsed_ms = now_ms() - t0;
	return NULL;
}

/* TC06: Partial write when space < count (>64B), blocking write when full */
static int tc06_partial_and_blocking_write(void)
{
	int wfd, rfd;
	char fill[CAP], rbuf[CAP];
	pthread_t tid;
	struct block_write_arg arg = {0};
	ssize_t n;

	printf("Running TC06: Partial write & blocking write when full...\n");
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	CHECK(wfd >= 0 && rfd >= 0, "open failed");

	memset(fill, 'X', sizeof(fill));
	CHECK(write(wfd, fill, 4000) == 4000, "write 4000 failed");
	n = write(wfd, fill, 200);
	CHECK(n == 96, "expected partial write 96, got %zd", n);

	/* Buffer is now full (4096 bytes). Next write must block. */
	arg.wfd = wfd;
	arg.data = "UNBLOCKED_MSG";
	arg.len = 13;
	CHECK(pthread_create(&tid, NULL, blocking_writer_fn, &arg) == 0, "pthread_create");
	while (!arg.ready)
		usleep(1000);
	usleep(150000);

	CHECK(read(rfd, rbuf, 128) == 128, "drain 128 failed");
	pthread_join(tid, NULL);
	CHECK(arg.n == 13, "blocked writer returned %zd", arg.n);
	CHECK(arg.elapsed_ms >= 100, "writer did not block (elapsed=%lld ms)",
	      arg.elapsed_ms);

	/* Drain remaining 4096 - 128 + 13 = 3981 bytes and verify suffix */
	size_t rem = CAP - 128 + 13;
	size_t got = 0;
	while (got < rem) {
		n = read(rfd, rbuf + got, rem - got);
		CHECK(n > 0, "read failed");
		got += (size_t)n;
	}
	CHECK(memcmp(rbuf + (CAP - 128), "UNBLOCKED_MSG", 13) == 0,
	      "suffix mismatch");

	close(rfd);
	close(wfd);
	printf("  [PASS] TC06\n");
	return 0;
}

#define TC07_WRITERS 4
#define TC07_MSGS_PER_WRITER 400

static void *tc07_writer_fn(void *p)
{
	int id = *(int *)p;
	static const size_t lens[TC07_WRITERS] = {17, 31, 48, 64};
	size_t len = lens[id];
	unsigned char msg[64];
	char tag = (char)('A' + id);
	int fd = open(DEV0, O_WRONLY);
	int i;

	if (fd < 0)
		return (void *)(intptr_t)-1;

	msg[0] = (unsigned char)tag;
	msg[1] = (unsigned char)len;
	memset(msg + 2, tag, len - 2);

	for (i = 0; i < TC07_MSGS_PER_WRITER; i++) {
		ssize_t n = write(fd, msg, len);
		if (n != (ssize_t)len) {
			close(fd);
			return (void *)(intptr_t)-2;
		}
	}
	close(fd);
	return NULL;
}

/* TC07: Atomic write <= 64B (blocks if free < len, never interleaves) */
static int tc07_atomic_write_le64(void)
{
	int wfd, wfd_nb, rfd;
	char buf[CAP];
	pthread_t tids[TC07_WRITERS];
	int ids[TC07_WRITERS];
	int i;

	printf("Running TC07: Atomic write <= 64 bytes (no partial/interleave)...\n");
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	/* Part A: 32 bytes free -> 64-byte O_NONBLOCK write must fail with EAGAIN */
	wfd = open(DEV0, O_WRONLY);
	wfd_nb = open(DEV0, O_WRONLY | O_NONBLOCK);
	CHECK(wfd >= 0 && wfd_nb >= 0, "open failed");
	memset(buf, 'Z', sizeof(buf));
	CHECK(write(wfd, buf, CAP - 32) == CAP - 32, "prefill failed");

	errno = 0;
	CHECK(write(wfd_nb, buf, 64) == -1 && errno == EAGAIN,
	      "expected EAGAIN when free=32 < write=64");
	close(wfd_nb);
	close(wfd);
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	/* Part B: 4 concurrent writers writing 17/31/48/64 byte records */
	rfd = open(DEV0, O_RDONLY);
	CHECK(rfd >= 0, "open reader failed");

	for (i = 0; i < TC07_WRITERS; i++) {
		ids[i] = i;
		CHECK(pthread_create(&tids[i], NULL, tc07_writer_fn, &ids[i]) == 0,
		      "pthread_create");
	}

	/* Read in odd 23-byte chunks and validate every message boundary */
	size_t expected_total = (size_t)TC07_MSGS_PER_WRITER * (17 + 31 + 48 + 64);
	unsigned char *stream = malloc(expected_total + 64);
	CHECK(stream != NULL, "malloc");
	size_t got = 0;
	while (got < expected_total) {
		ssize_t r = read(rfd, stream + got, 23);
		CHECK(r > 0, "unexpected read return %zd", r);
		got += (size_t)r;
	}
	CHECK(read(rfd, buf, 16) == 0, "expected EOF after all writers exit");

	for (i = 0; i < TC07_WRITERS; i++) {
		void *ret = NULL;
		pthread_join(tids[i], &ret);
		CHECK(ret == NULL, "writer %d failed", i);
	}

	size_t pos = 0;
	int counts[TC07_WRITERS] = {0};
	while (pos < got) {
		unsigned char tag = stream[pos];
		unsigned char len = stream[pos + 1];
		int idx = tag - 'A';
		CHECK(idx >= 0 && idx < TC07_WRITERS, "bad tag 0x%02x at %zu", tag, pos);
		CHECK(pos + len <= got, "truncated packet at %zu", pos);
		for (size_t k = 2; k < len; k++) {
			CHECK(stream[pos + k] == tag,
			      "interleaved byte at %zu+%zu: got 0x%02x expected 0x%02x",
			      pos, k, stream[pos + k], tag);
		}
		counts[idx]++;
		pos += len;
	}
	for (i = 0; i < TC07_WRITERS; i++)
		CHECK(counts[i] == TC07_MSGS_PER_WRITER,
		      "writer %d count=%d", i, counts[i]);

	free(stream);
	close(rfd);
	printf("  [PASS] TC07\n");
	return 0;
}

/* TC08: O_NONBLOCK returns -EAGAIN on would-block read/write */
static int tc08_nonblock(void)
{
	int rfd, wfd;
	char buf[CAP];
	ssize_t n;

	printf("Running TC08: O_NONBLOCK -> -EAGAIN...\n");
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	CHECK(wfd >= 0 && rfd >= 0, "open failed");

	errno = 0;
	n = read(rfd, buf, 10);
	CHECK(n == -1 && errno == EAGAIN, "expected EAGAIN on empty read, got %zd errno=%d",
	      n, errno);

	memset(buf, 'N', sizeof(buf));
	CHECK(write(wfd, buf, CAP) == CAP, "fill failed");

	errno = 0;
	n = write(wfd, "x", 1);
	CHECK(n == -1 && errno == EAGAIN, "expected EAGAIN on full write, got %zd errno=%d",
	      n, errno);

	close(rfd);
	close(wfd);
	CHECK(drain_dev(DEV0) == 0, "drain failed");
	printf("  [PASS] TC08\n");
	return 0;
}

struct sig_io_arg {
	int fd;
	int is_write;
	volatile int ready;
	ssize_t n;
	int err;
};

static void *sig_io_fn(void *p)
{
	struct sig_io_arg *arg = p;
	char buf[16] = "SIGNAL_DATA";

	arg->ready = 1;
	errno = 0;
	if (arg->is_write)
		arg->n = write(arg->fd, buf, 8);
	else
		arg->n = read(arg->fd, buf, 8);
	arg->err = errno;
	return NULL;
}

/* TC09: Signal during sleeping read/write returns -ERESTARTSYS (EINTR in user space) */
static int tc09_signal_erestartsys(void)
{
	struct sigaction sa = {0}, old_sa = {0};
	int wfd, rfd;
	char fill[CAP];
	pthread_t tid;
	struct sig_io_arg arg = {0};

	printf("Running TC09: Signal interrupts sleeping read/write (-ERESTARTSYS -> EINTR)...\n");
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	sa.sa_handler = sigusr1_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0; /* no SA_RESTART so -ERESTARTSYS surfaces as EINTR */
	CHECK(sigaction(SIGUSR1, &sa, &old_sa) == 0, "sigaction");

	wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	CHECK(wfd >= 0 && rfd >= 0, "open failed");

	/* Blocking read interrupted */
	sig_caught = 0;
	arg.fd = rfd;
	arg.is_write = 0;
	arg.ready = 0;
	CHECK(pthread_create(&tid, NULL, sig_io_fn, &arg) == 0, "pthread_create");
	while (!arg.ready)
		usleep(1000);
	usleep(100000);
	pthread_kill(tid, SIGUSR1);
	pthread_join(tid, NULL);
	CHECK(sig_caught == 1 && arg.n == -1 && arg.err == EINTR,
	      "read signal expected EINTR, got n=%zd err=%d", arg.n, arg.err);

	/* Blocking write interrupted */
	memset(fill, 'S', sizeof(fill));
	CHECK(write(wfd, fill, CAP) == CAP, "fill failed");
	sig_caught = 0;
	arg.fd = wfd;
	arg.is_write = 1;
	arg.ready = 0;
	CHECK(pthread_create(&tid, NULL, sig_io_fn, &arg) == 0, "pthread_create");
	while (!arg.ready)
		usleep(1000);
	usleep(100000);
	pthread_kill(tid, SIGUSR1);
	pthread_join(tid, NULL);
	CHECK(sig_caught == 1 && arg.n == -1 && arg.err == EINTR,
	      "write signal expected EINTR, got n=%zd err=%d", arg.n, arg.err);

	close(rfd);
	close(wfd);
	sigaction(SIGUSR1, &old_sa, NULL);
	CHECK(drain_dev(DEV0) == 0, "drain failed");
	printf("  [PASS] TC09\n");
	return 0;
}

/* TC10: Invalid user pointer -> -EFAULT and buffer unchanged */
static int tc10_efault_buffer_unchanged(void)
{
	int wfd, rfd;
	char out[32];
	const char *sentinel = "KEEP_ME_INTACT";
	size_t slen = strlen(sentinel);
	ssize_t n;

	printf("Running TC10: Invalid user pointer (-EFAULT, buffer unchanged)...\n");
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	CHECK(wfd >= 0 && rfd >= 0, "open failed");

	CHECK(write(wfd, sentinel, slen) == (ssize_t)slen, "seed write failed");

	errno = 0;
	n = write(wfd, (const void *)0x1234, 16);
	CHECK(n == -1 && errno == EFAULT, "expected EFAULT on bad write ptr, got %zd errno=%d",
	      n, errno);

	errno = 0;
	n = read(rfd, (void *)0x1234, 8);
	CHECK(n == -1 && errno == EFAULT, "expected EFAULT on bad read ptr, got %zd errno=%d",
	      n, errno);

	n = read(rfd, out, sizeof(out));
	CHECK(n == (ssize_t)slen && memcmp(out, sentinel, slen) == 0,
	      "buffer altered after EFAULT (n=%zd)", n);

	errno = 0;
	n = read(rfd, out, sizeof(out));
	CHECK(n == -1 && errno == EAGAIN, "unexpected extra data after sentinel");

	close(rfd);
	close(wfd);
	printf("  [PASS] TC10\n");
	return 0;
}

struct poll_arg {
	int fd;
	volatile int ready;
	int ret;
	short revents;
};

static void *poll_waiter_fn(void *p)
{
	struct poll_arg *arg = p;
	struct pollfd pfd = { .fd = arg->fd, .events = POLLIN };

	arg->ready = 1;
	arg->ret = poll(&pfd, 1, 2000);
	arg->revents = pfd.revents;
	return NULL;
}

/* TC11: poll() reports readable when data exists, writable when space exists */
static int tc11_poll(void)
{
	int fd;
	struct pollfd pfd;
	char buf[CAP];
	pthread_t tid;
	struct poll_arg arg = {0};

	printf("Running TC11: poll() readability & writability...\n");
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	fd = open(DEV0, O_RDWR);
	CHECK(fd >= 0, "open failed");

	/* Empty: writable, not readable */
	pfd.fd = fd;
	pfd.events = POLLIN | POLLOUT;
	CHECK(poll(&pfd, 1, 0) == 1, "poll empty failed");
	CHECK((pfd.revents & POLLOUT) && !(pfd.revents & POLLIN),
	      "empty revents=0x%x", pfd.revents);

	/* Partial: both readable and writable */
	CHECK(write(fd, "POLLDATA", 8) == 8, "write failed");
	CHECK(poll(&pfd, 1, 0) == 1, "poll partial failed");
	CHECK((pfd.revents & POLLIN) && (pfd.revents & POLLOUT),
	      "partial revents=0x%x", pfd.revents);

	/* Full: readable, not writable */
	memset(buf, 'P', sizeof(buf));
	CHECK(write(fd, buf, CAP - 8) == CAP - 8, "fill failed");
	CHECK(poll(&pfd, 1, 0) == 1, "poll full failed");
	CHECK((pfd.revents & POLLIN) && !(pfd.revents & POLLOUT),
	      "full revents=0x%x", pfd.revents);

	close(fd);
	CHECK(drain_dev(DEV0) == 0, "drain failed");

	/* Blocking poll wakes when data arrives */
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	CHECK(rfd >= 0 && wfd >= 0, "open failed");
	arg.fd = rfd;
	CHECK(pthread_create(&tid, NULL, poll_waiter_fn, &arg) == 0, "pthread_create");
	while (!arg.ready)
		usleep(1000);
	usleep(100000);
	CHECK(write(wfd, "WAKE", 4) == 4, "write failed");
	pthread_join(tid, NULL);
	CHECK(arg.ret == 1 && (arg.revents & POLLIN),
	      "poll waiter failed: ret=%d revents=0x%x", arg.ret, arg.revents);

	close(wfd);
	close(rfd);
	CHECK(drain_dev(DEV0) == 0, "drain failed");
	printf("  [PASS] TC11\n");
	return 0;
}

int main(void)
{
	int failures = 0;

	if (tc01_devices_and_stream() != 0) failures++;
	if (tc02_device_isolation() != 0) failures++;
	if (tc03_fifo_and_wraparound() != 0) failures++;
	if (tc04_blocking_read() != 0) failures++;
	if (tc05_read_eof() != 0) failures++;
	if (tc06_partial_and_blocking_write() != 0) failures++;
	if (tc07_atomic_write_le64() != 0) failures++;
	if (tc08_nonblock() != 0) failures++;
	if (tc09_signal_erestartsys() != 0) failures++;
	if (tc10_efault_buffer_unchanged() != 0) failures++;
	if (tc11_poll() != 0) failures++;

	printf("\nFunctional test summary: %d failures\n", failures);
	return failures == 0 ? 0 : 1;
}
