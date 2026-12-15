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
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"

static int passed = 0, failed = 0;

static void check(const char *tc, int cond, const char *detail)
{
	if (cond) {
		printf("[PASS] %s: %s\n", tc, detail);
		passed++;
	} else {
		printf("[FAIL] %s: %s (errno=%d: %s)\n", tc, detail, errno, strerror(errno));
		failed++;
	}
}

static void drain_dev(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	char tmp[512];
	if (fd < 0)
		return;
	while (read(fd, tmp, sizeof(tmp)) > 0)
		;
	close(fd);
}

/* TC-02: Device isolation */
static void test_isolation(void)
{
	drain_dev(DEV0);
	drain_dev(DEV1);
	int w0 = open(DEV0, O_WRONLY), r0 = open(DEV0, O_RDONLY);
	int w1 = open(DEV1, O_WRONLY), r1 = open(DEV1, O_RDONLY);
	char b0[16] = {0}, b1[16] = {0};

	write(w0, "DEV_ZERO", 8);
	write(w1, "DEV_ONE!", 8);
	ssize_t n1 = read(r1, b1, 8);
	ssize_t n0 = read(r0, b0, 8);

	check("TC-02", n0 == 8 && n1 == 8 &&
	      memcmp(b0, "DEV_ZERO", 8) == 0 && memcmp(b1, "DEV_ONE!", 8) == 0,
	      "Two devices /dev/sbpipe0 and /dev/sbpipe1 maintain independent ring buffers");
	close(w0); close(r0); close(w1); close(r1);
}

/* TC-03: stream_open -> lseek returns -ESPIPE */
static void test_lseek_espipe(void)
{
	int fd = open(DEV0, O_RDONLY);
	errno = 0;
	off_t off = lseek(fd, 0, SEEK_CUR);
	check("TC-03", off == (off_t)-1 && errno == ESPIPE,
	      "lseek() on stream device returns -1 with errno=ESPIPE");
	close(fd);
}

/* TC-04: FIFO read, partial read, remove on read, ring wrap-around */
static void test_fifo_and_wrap(size_t cap)
{
	drain_dev(DEV0);
	int wfd = open(DEV0, O_WRONLY);
	int rfd = open(DEV0, O_RDONLY);

	/* Fill 75% and read 50%, then write 60% to force wrap-around */
	size_t chunk1 = (cap * 3) / 4;
	size_t chunk2 = cap / 2;
	size_t chunk3 = (cap * 3) / 5;
	unsigned char *in1 = malloc(chunk1);
	unsigned char *in3 = malloc(chunk3);
	unsigned char *out = malloc(cap);

	for (size_t i = 0; i < chunk1; i++) in1[i] = (unsigned char)(i & 0xFF);
	for (size_t i = 0; i < chunk3; i++) in3[i] = (unsigned char)((i + 77) & 0xFF);

	ssize_t w1 = write(wfd, in1, chunk1);
	ssize_t r1 = read(rfd, out, chunk2);
	int ok1 = (w1 == (ssize_t)chunk1 && r1 == (ssize_t)chunk2 && memcmp(out, in1, chunk2) == 0);

	ssize_t w3 = write(wfd, in3, chunk3);
	size_t rem1 = chunk1 - chunk2;
	ssize_t r2 = read(rfd, out, rem1);
	int ok2 = (w3 == (ssize_t)chunk3 && r2 == (ssize_t)rem1 && memcmp(out, in1 + chunk2, rem1) == 0);

	ssize_t r3 = read(rfd, out, chunk3);
	int ok3 = (r3 == (ssize_t)chunk3 && memcmp(out, in3, chunk3) == 0);

	check("TC-04", ok1 && ok2 && ok3,
	      "FIFO order, byte removal, and ring buffer wrap-around verified");

	free(in1); free(in3); free(out);
	close(wfd); close(rfd);
}

/* TC-05: Blocking read when empty & writer open */
struct delay_arg { int fd; const char *msg; int close_only; };

static void *delayed_writer(void *arg)
{
	struct delay_arg *a = arg;
	usleep(150000);
	if (!a->close_only)
		write(a->fd, a->msg, strlen(a->msg));
	close(a->fd);
	return NULL;
}

static void test_blocking_read_and_eof(void)
{
	drain_dev(DEV0);
	int wfd = open(DEV0, O_WRONLY);
	int rfd = open(DEV0, O_RDONLY);
	pthread_t th;
	struct delay_arg arg = { .fd = wfd, .msg = "WAKEUP", .close_only = 0 };
	char buf[16] = {0};

	pthread_create(&th, NULL, delayed_writer, &arg);
	ssize_t n = read(rfd, buf, sizeof(buf));
	pthread_join(th, NULL);
	check("TC-05", n == 6 && memcmp(buf, "WAKEUP", 6) == 0,
	      "read() blocks on empty buffer with active writer and wakes on data");

	/* Now writer closed, buffer empty -> EOF (0) */
	ssize_t eof = read(rfd, buf, sizeof(buf));
	check("TC-06", eof == 0,
	      "read() returns 0 (EOF) when buffer empty and no writer open");
	close(rfd);
}

/* TC-07 & TC-08: Partial write when space available & blocking write when full */
static void *delayed_reader(void *arg)
{
	int rfd = *(int *)arg;
	char tmp[256];
	usleep(150000);
	read(rfd, tmp, sizeof(tmp));
	return NULL;
}

static void test_partial_and_blocking_write(size_t cap)
{
	drain_dev(DEV0);
	int wfd = open(DEV0, O_WRONLY);
	int rfd = open(DEV0, O_RDONLY);
	char *big = malloc(cap + 512);
	memset(big, 'X', cap + 512);

	/* Fill cap - 100 bytes */
	ssize_t w1 = write(wfd, big, cap - 100);
	/* Write 200 bytes (> 64, > 100 free) -> must save 100 bytes and return 100 */
	ssize_t w2 = write(wfd, big, 200);
	check("TC-07", w1 == (ssize_t)(cap - 100) && w2 == 100,
	      "write() (>64B) stores all available space (100B) and returns bytes stored");

	/* Buffer is now full -> write() must block until reader frees space */
	pthread_t th;
	pthread_create(&th, NULL, delayed_reader, &rfd);
	ssize_t w3 = write(wfd, "HELLO", 5);
	pthread_join(th, NULL);
	check("TC-08", w3 == 5,
	      "write() blocks when buffer full and resumes after reader frees space");

	free(big);
	close(wfd); close(rfd);
	drain_dev(DEV0);
}

/* TC-09: Atomic <= 64B write never interleaves */
#define ATOMIC_WRITERS 4
#define ATOMIC_ITERS   400
static void *atomic_writer_fn(void *arg)
{
	int id = *(int *)arg;
	int fd = open(DEV0, O_WRONLY);
	char pkt[64];
	memset(pkt, 'A' + id, sizeof(pkt));
	for (int i = 0; i < ATOMIC_ITERS; i++) {
		ssize_t n = write(fd, pkt, sizeof(pkt));
		if (n != 64) {
			close(fd);
			return (void *)1;
		}
	}
	close(fd);
	return NULL;
}

static void test_atomic_64b(void)
{
	drain_dev(DEV0);
	int rfd = open(DEV0, O_RDONLY);
	pthread_t th[ATOMIC_WRITERS];
	int ids[ATOMIC_WRITERS];

	for (int i = 0; i < ATOMIC_WRITERS; i++) {
		ids[i] = i;
		pthread_create(&th[i], NULL, atomic_writer_fn, &ids[i]);
	}

	int ok = 1, total = 0;
	char pkt[64];
	while (total < ATOMIC_WRITERS * ATOMIC_ITERS) {
		ssize_t got = 0;
		while (got < 64) {
			ssize_t n = read(rfd, pkt + got, 64 - got);
			if (n <= 0) { ok = 0; break; }
			got += n;
		}
		if (!ok) break;
		for (int j = 1; j < 64; j++) {
			if (pkt[j] != pkt[0]) { ok = 0; break; }
		}
		if (!ok) break;
		total++;
	}

	for (int i = 0; i < ATOMIC_WRITERS; i++) {
		void *ret = NULL;
		pthread_join(th[i], &ret);
		if (ret != NULL) ok = 0;
	}
	close(rfd);
	check("TC-09", ok && total == ATOMIC_WRITERS * ATOMIC_ITERS,
	      "Concurrent 64-byte writes are atomic and never interleaved");
}

/* TC-10: O_NONBLOCK returns -EAGAIN */
static void test_nonblock(size_t cap)
{
	drain_dev(DEV0);
	int wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	int rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	char buf[64];

	errno = 0;
	ssize_t r = read(rfd, buf, sizeof(buf));
	int r_ok = (r == -1 && errno == EAGAIN);

	char *full = calloc(1, cap);
	write(wfd, full, cap);
	errno = 0;
	ssize_t w = write(wfd, "Z", 1);
	int w_ok = (w == -1 && errno == EAGAIN);

	free(full);
	close(wfd); close(rfd);
	drain_dev(DEV0);
	check("TC-10", r_ok && w_ok,
	      "O_NONBLOCK read() on empty (with writer) and write() on full both return EAGAIN");
}

/* TC-11: Signal interrupts sleeping read() and write() -> EINTR (-ERESTARTSYS) */
static volatile sig_atomic_t sig_seen = 0;
static void usr1_handler(int sig) { (void)sig; sig_seen = 1; }

struct sig_arg { int fd; int is_write; ssize_t ret; int err; };
static void *blocking_io_fn(void *arg)
{
	struct sig_arg *a = arg;
	char c = 'Q';
	errno = 0;
	a->ret = a->is_write ? write(a->fd, &c, 1) : read(a->fd, &c, 1);
	a->err = errno;
	return NULL;
}

static void test_signal_interrupt(size_t cap)
{
	struct sigaction sa = {0};
	sa.sa_handler = usr1_handler;
	sa.sa_flags = 0; /* no SA_RESTART so -ERESTARTSYS surfaces as EINTR */
	sigaction(SIGUSR1, &sa, NULL);

	/* 1. Sleeping read() interrupted by SIGUSR1 */
	drain_dev(DEV0);
	int wfd = open(DEV0, O_WRONLY);
	int rfd = open(DEV0, O_RDONLY);
	struct sig_arg ra = { .fd = rfd, .is_write = 0 };
	pthread_t th;
	pthread_create(&th, NULL, blocking_io_fn, &ra);
	usleep(120000);
	pthread_kill(th, SIGUSR1);
	pthread_join(th, NULL);
	int r_ok = (ra.ret == -1 && ra.err == EINTR);

	/* 2. Sleeping write() interrupted by SIGUSR1 */
	char *full = calloc(1, cap);
	write(wfd, full, cap);
	struct sig_arg wa = { .fd = wfd, .is_write = 1 };
	pthread_create(&th, NULL, blocking_io_fn, &wa);
	usleep(120000);
	pthread_kill(th, SIGUSR1);
	pthread_join(th, NULL);
	int w_ok = (wa.ret == -1 && wa.err == EINTR);

	free(full);
	close(wfd); close(rfd);
	drain_dev(DEV0);
	check("TC-11", r_ok && w_ok,
	      "Sleeping read() and write() interrupted by signal return -ERESTARTSYS (EINTR)");
}

/* TC-12: Invalid user pointer -> -EFAULT and buffer untouched */
static void test_efault(void)
{
	drain_dev(DEV0);
	int wfd = open(DEV0, O_WRONLY);
	int rfd = open(DEV0, O_RDONLY);
	void *bad = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char okbuf[16] = {0};

	write(wfd, "KEEP_ME", 7);

	errno = 0;
	ssize_t w = write(wfd, bad, 16);
	int w_ok = (w == -1 && errno == EFAULT);

	errno = 0;
	ssize_t r = read(rfd, bad, 7);
	int r_ok = (r == -1 && errno == EFAULT);

	ssize_t after = read(rfd, okbuf, 7);
	int intact = (after == 7 && memcmp(okbuf, "KEEP_ME", 7) == 0);

	munmap(bad, 4096);
	close(wfd); close(rfd);
	check("TC-12", w_ok && r_ok && intact,
	      "Invalid user pointer returns EFAULT and leaves ring buffer completely intact");
}

/* TC-13: poll() reports readable when data, writable when space, HUP when no writers */
static void test_poll(size_t cap)
{
	drain_dev(DEV0);
	int wfd = open(DEV0, O_WRONLY);
	int rfd = open(DEV0, O_RDONLY);
	struct pollfd pfd = { .fd = rfd, .events = POLLIN | POLLOUT };

	/* Empty with writer: POLLOUT set, POLLIN clear */
	poll(&pfd, 1, 100);
	int s1 = ((pfd.revents & POLLOUT) != 0) && ((pfd.revents & POLLIN) == 0);

	/* Write 4 bytes: both POLLIN and POLLOUT set */
	write(wfd, "TEST", 4);
	poll(&pfd, 1, 100);
	int s2 = ((pfd.revents & POLLIN) != 0) && ((pfd.revents & POLLOUT) != 0);

	/* Fill remaining space: POLLIN set, POLLOUT clear */
	char *rest = calloc(1, cap - 4);
	write(wfd, rest, cap - 4);
	poll(&pfd, 1, 100);
	int s3 = ((pfd.revents & POLLIN) != 0) && ((pfd.revents & POLLOUT) == 0);

	/* Close writer: POLLHUP reported */
	close(wfd);
	poll(&pfd, 1, 100);
	int s4 = ((pfd.revents & POLLHUP) != 0);

	free(rest);
	close(rfd);
	drain_dev(DEV0);
	check("TC-13", s1 && s2 && s3 && s4,
	      "poll() accurately reports POLLIN, POLLOUT, full-buffer state, and POLLHUP");
}

int main(int argc, char **argv)
{
	size_t cap = (argc > 1) ? (size_t)strtoul(argv[1], NULL, 10) : 4096;
	printf("=== Running sbpipe functional test suite (capacity=%zu) ===\n", cap);

	test_isolation();
	test_lseek_espipe();
	test_fifo_and_wrap(cap);
	test_blocking_read_and_eof();
	test_partial_and_blocking_write(cap);
	test_atomic_64b();
	test_nonblock(cap);
	test_signal_interrupt(cap);
	test_efault();
	test_poll(cap);

	printf("=== Functional summary: %d passed, %d failed ===\n", passed, failed);
	return failed ? 1 : 0;
}
