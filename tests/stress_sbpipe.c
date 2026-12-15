#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NWRITERS  4
#define NREADERS  4
#define PKT_SIZE  64
#define PKT_MAGIC 0x53425050U /* "SBPP" */

struct packet {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint8_t  payload[44];
	uint32_t checksum;
} __attribute__((packed));

_Static_assert(sizeof(struct packet) == PKT_SIZE, "packet must be 64 bytes");

static uint32_t calc_checksum(const struct packet *p)
{
	const uint32_t *w = (const uint32_t *)p;
	uint32_t h = 0x811c9dc5U;
	for (size_t i = 0; i < (sizeof(*p) - sizeof(p->checksum)) / 4; i++) {
		h ^= w[i];
		h *= 0x01000193U;
	}
	return h;
}

static const char *dev_path = "/dev/sbpipe0";
static atomic_int stop_flag = 0;

static uint64_t sent_cnt[NWRITERS];
static uint64_t sent_xor[NWRITERS];

static pthread_mutex_t stats_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t recv_cnt[NWRITERS];
static __uint128_t recv_sum[NWRITERS];
static uint64_t recv_xor[NWRITERS];
static uint64_t corrupt_pkts = 0;
static uint64_t short_reads = 0;
static uint64_t write_errors = 0;

static void *writer_thread(void *arg)
{
	int id = *(int *)arg;
	int fd = open(dev_path, O_WRONLY);
	if (fd < 0) {
		perror("writer open");
		return (void *)1;
	}

	uint64_t seq = 0, x = 0;
	struct packet pkt;
	while (!atomic_load(&stop_flag)) {
		pkt.magic = PKT_MAGIC;
		pkt.writer_id = (uint32_t)id;
		pkt.seq = seq;
		memset(pkt.payload, (int)((id * 31 + seq) & 0xFF), sizeof(pkt.payload));
		pkt.checksum = calc_checksum(&pkt);

		ssize_t n = write(fd, &pkt, PKT_SIZE);
		if (n != PKT_SIZE) {
			pthread_mutex_lock(&stats_lock);
			write_errors++;
			pthread_mutex_unlock(&stats_lock);
			break;
		}
		x ^= seq;
		seq++;
	}

	sent_cnt[id] = seq;
	sent_xor[id] = x;
	close(fd);
	return NULL;
}

static void *reader_thread(void *arg)
{
	(void)arg;
	int fd = open(dev_path, O_RDONLY);
	if (fd < 0) {
		perror("reader open");
		return (void *)1;
	}

	uint64_t l_cnt[NWRITERS] = {0};
	__uint128_t l_sum[NWRITERS] = {0};
	uint64_t l_xor[NWRITERS] = {0};
	uint64_t l_corrupt = 0, l_short = 0;

	struct packet pkt;
	for (;;) {
		ssize_t n = read(fd, &pkt, PKT_SIZE);
		if (n == 0)
			break; /* EOF after all writers closed */
		if (n < 0) {
			if (errno == EINTR)
				continue;
			l_corrupt++;
			break;
		}
		if (n != PKT_SIZE) {
			l_short++;
			continue;
		}
		if (pkt.magic != PKT_MAGIC || pkt.writer_id >= NWRITERS ||
		    pkt.checksum != calc_checksum(&pkt)) {
			l_corrupt++;
			continue;
		}
		uint32_t w = pkt.writer_id;
		l_cnt[w]++;
		l_sum[w] += pkt.seq;
		l_xor[w] ^= pkt.seq;
	}

	pthread_mutex_lock(&stats_lock);
	for (int w = 0; w < NWRITERS; w++) {
		recv_cnt[w] += l_cnt[w];
		recv_sum[w] += l_sum[w];
		recv_xor[w] ^= l_xor[w];
	}
	corrupt_pkts += l_corrupt;
	short_reads += l_short;
	pthread_mutex_unlock(&stats_lock);

	close(fd);
	return NULL;
}

int main(int argc, char **argv)
{
	int duration = 60;
	if (argc > 1) dev_path = argv[1];
	if (argc > 2) duration = atoi(argv[2]);

	printf("=== Running TC-15 Stress Test: %dW/%dR on %s for %d seconds ===\n",
	       NWRITERS, NREADERS, dev_path, duration);
	fflush(stdout);

	/* Keep a sentinel writer FD open briefly so readers don't hit early EOF */
	int hold_w = open(dev_path, O_WRONLY);
	if (hold_w < 0) {
		perror("open sentinel writer");
		return 1;
	}

	pthread_t wth[NWRITERS], rth[NREADERS];
	int wids[NWRITERS];

	for (int i = 0; i < NREADERS; i++)
		pthread_create(&rth[i], NULL, reader_thread, NULL);
	for (int i = 0; i < NWRITERS; i++) {
		wids[i] = i;
		pthread_create(&wth[i], NULL, writer_thread, &wids[i]);
	}

	/* Writers are running now; release sentinel so EOF works when writers finish */
	usleep(100000);
	close(hold_w);

	sleep((unsigned int)duration);
	atomic_store(&stop_flag, 1);

	for (int i = 0; i < NWRITERS; i++)
		pthread_join(wth[i], NULL);
	for (int i = 0; i < NREADERS; i++)
		pthread_join(rth[i], NULL);

	int ok = (corrupt_pkts == 0 && short_reads == 0 && write_errors == 0);
	uint64_t total_pkts = 0;

	for (int w = 0; w < NWRITERS; w++) {
		__uint128_t exp_sum = ((__uint128_t)sent_cnt[w] * (sent_cnt[w] - 1)) / 2;
		int w_ok = (recv_cnt[w] == sent_cnt[w] &&
			    recv_sum[w] == exp_sum &&
			    recv_xor[w] == sent_xor[w]);
		printf("  Writer %d: sent=%llu recv=%llu xor_match=%d sum_match=%d\n",
		       w, (unsigned long long)sent_cnt[w], (unsigned long long)recv_cnt[w],
		       recv_xor[w] == sent_xor[w], recv_sum[w] == exp_sum);
		if (!w_ok) ok = 0;
		total_pkts += sent_cnt[w];
	}

	printf("  Total packets=%llu (%llu bytes), corrupt=%llu, short_reads=%llu, write_errors=%llu\n",
	       (unsigned long long)total_pkts,
	       (unsigned long long)(total_pkts * PKT_SIZE),
	       (unsigned long long)corrupt_pkts,
	       (unsigned long long)short_reads,
	       (unsigned long long)write_errors);

	if (ok && total_pkts > 0) {
		printf("[PASS] TC-15: 4W/4R %ds stress test passed with zero lost/duplicate/interleaved bytes\n",
		       duration);
		return 0;
	}
	printf("[FAIL] TC-15: Data integrity violation detected!\n");
	return 1;
}
