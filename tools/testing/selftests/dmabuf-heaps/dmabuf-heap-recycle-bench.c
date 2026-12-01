// SPDX-License-Identifier: GPL-2.0-only
/*
 * Benchmark DMA_HEAP_IOCTL_RECYCLE against closing the input dmabufs and allocating the outputs
 * with DMA_HEAP_IOCTL_ALLOC.
 *
 * Each iteration allocates fresh input buffers (untimed), then times one of:
 *   recycle:     a single DMA_HEAP_IOCTL_RECYCLE turning the inputs into the outputs
 *   close+alloc: close() every input, then DMA_HEAP_IOCTL_ALLOC every output
 * and finally closes the outputs (untimed). The two methods alternate which goes first.
 *
 * Usage: dmabuf-heap-recycle-bench [-n iterations] [heap ...]
 * (default heaps: system system-uncached)
 *
 * Copyright (C) 2026 Google LLC.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>

#include <linux/dma-heap.h>

#include "../kselftest.h"

#define DEVPATH "/dev/dma_heap"
#define EMPTY_HEAP_FLAGS 0
#define FD_FLAGS (O_RDWR | O_CLOEXEC)
#define KiB 1024UL
#define MiB (1024UL * KiB)
#define GiB (1024UL * MiB)
#define MAX_BUFS DMA_HEAP_MAX_RECYCLE_BUFS
#define WARMUP_ITERS 3
/* Let the dma-buf sysfs stats work for new buffers finish, so recycle doesn't find them busy. */
#define SYSFS_STATS_SETTLE_US 10000

struct scenario {
	const char *name;
	uint32_t in_count;
	size_t in_len;
	uint32_t out_count;
	size_t out_len;
};

static const struct scenario scenarios[] = {
	{ "1 x 4KiB -> 1 x 4KiB", 1, 4 * KiB, 1, 4 * KiB },
	{ "1 x 1MiB -> 1 x 1MiB", 1, MiB, 1, MiB },
	{ "1 x 16MiB -> 1 x 16MiB", 1, 16 * MiB, 1, 16 * MiB },
	{ "1 x 64MiB -> 1 x 64MiB", 1, 64 * MiB, 1, 64 * MiB },
	{ "1 x 256MiB -> 1 x 256MiB", 1, 256 * MiB, 1, 256 * MiB },
	{ "1 x 1GiB -> 1 x 1GiB", 1, GiB, 1, GiB },
	{ "1 x 64MiB -> 4 x 16MiB (split)", 1, 64 * MiB, 4, 16 * MiB },
	{ "1 x 1GiB -> 4 x 256MiB (split)", 1, GiB, 4, 256 * MiB },
	{ "16 x 1MiB -> 1 x 16MiB (merge)", 16, MiB, 1, 16 * MiB },
	{ "4 x 256MiB -> 1 x 1GiB (merge)", 4, 256 * MiB, 1, GiB },
	{ "1 x 64MiB -> 1 x 16MiB (shrink)", 1, 64 * MiB, 1, 16 * MiB },
	{ "1 x 1GiB -> 1 x 256MiB (shrink)", 1, GiB, 1, 256 * MiB },
	{ "1 x 16MiB -> 1 x 64MiB (grow)", 1, 16 * MiB, 1, 64 * MiB },
	{ "1 x 256MiB -> 1 x 1GiB (grow)", 1, 256 * MiB, 1, GiB },
	{ "255 x 4KiB -> 255 x 4KiB", 255, 4 * KiB, 255, 4 * KiB },
	{ "64 x 1MiB -> 64 x 1MiB", 64, MiB, 64, MiB },
	{ "255 x 4MiB -> 255 x 4MiB", 255, 4 * MiB, 255, 4 * MiB },
};

enum method { RECYCLE, CLOSE_ALLOC };

struct samples {
	double *us;
	size_t n;
};

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int heap_alloc(int heap_fd, size_t len, uint32_t *fd)
{
	struct dma_heap_allocation_data data = {
		.len = len,
		.fd_flags = FD_FLAGS,
		.heap_flags = EMPTY_HEAP_FLAGS,
	};

	if (ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data))
		return -errno;
	*fd = data.fd;
	return 0;
}

static int heap_recycle(int heap_fd, uint32_t in_count, const uint32_t *in_fds, uint32_t out_count,
			const uint64_t *out_lens, uint32_t *out_fds)
{
	struct dma_heap_recycle_data data = {
		.fd_flags = FD_FLAGS,
		.in_count = in_count,
		.out_count = out_count,
		.heap_flags = EMPTY_HEAP_FLAGS,
		.in_fds_ptr = (uintptr_t)in_fds,
		.out_lens_ptr = (uintptr_t)out_lens,
		.out_fds_ptr = (uintptr_t)out_fds,
	};

	if (ioctl(heap_fd, DMA_HEAP_IOCTL_RECYCLE, &data))
		return -errno;
	return 0;
}

static void close_all(const uint32_t *fds, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++)
		close((int)fds[i]);
}

static void die(const char *what, int err)
{
	fprintf(stderr, "%s: %s\n", what, strerror(-err));
	exit(1);
}

static size_t mem_available(void)
{
	unsigned long long kb = 0;
	char line[256];
	FILE *f;

	f = fopen("/proc/meminfo", "re");
	if (!f)
		return SIZE_MAX;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1)
			break;
	}
	fclose(f);
	return kb ? (size_t)(kb * KiB) : SIZE_MAX;
}

/*
 * Run one timed operation of @m. Returns false, recording nothing, if the recycle found an input
 * busy, in which case the caller retries.
 */
static bool run_once(int heap_fd, const struct scenario *sc, enum method m, double *total_us,
		     double *close_us, double *alloc_us)
{
	uint32_t in_fds[MAX_BUFS], out_fds[MAX_BUFS];
	uint64_t out_lens[MAX_BUFS];
	uint64_t t0, t1, t2;
	int ret;

	for (uint32_t i = 0; i < sc->in_count; i++) {
		ret = heap_alloc(heap_fd, sc->in_len, &in_fds[i]);
		if (ret)
			die("DMA_HEAP_IOCTL_ALLOC (input)", ret);
	}
	for (uint32_t i = 0; i < sc->out_count; i++)
		out_lens[i] = sc->out_len;
	usleep(SYSFS_STATS_SETTLE_US);

	if (m == RECYCLE) {
		t0 = now_ns();
		ret = heap_recycle(heap_fd, sc->in_count, in_fds, sc->out_count, out_lens, out_fds);
		t1 = now_ns();
		if (ret == -EBUSY) {
			close_all(in_fds, sc->in_count);
			return false;
		}
		if (ret)
			die("DMA_HEAP_IOCTL_RECYCLE", ret);
		t2 = t1;
	} else {
		t0 = now_ns();
		close_all(in_fds, sc->in_count);
		t1 = now_ns();
		for (uint32_t i = 0; i < sc->out_count; i++) {
			ret = heap_alloc(heap_fd, sc->out_len, &out_fds[i]);
			if (ret)
				die("DMA_HEAP_IOCTL_ALLOC (output)", ret);
		}
		t2 = now_ns();
	}

	close_all(out_fds, sc->out_count);
	*total_us = (double)(t2 - t0) / 1000.0;
	*close_us = (double)(t1 - t0) / 1000.0;
	*alloc_us = (double)(t2 - t1) / 1000.0;
	return true;
}

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x > y) - (x < y);
}

static double percentile(struct samples *s, double p)
{
	qsort(s->us, s->n, sizeof(*s->us), cmp_double);
	return s->us[(size_t)(p * (double)(s->n - 1) + 0.5)];
}

static void run_scenario(int heap_fd, const struct scenario *sc, unsigned int iters)
{
	struct samples rec = { calloc(iters, sizeof(double)), 0 };
	struct samples base = { calloc(iters, sizeof(double)), 0 };
	struct samples base_close = { calloc(iters, sizeof(double)), 0 };
	struct samples base_alloc = { calloc(iters, sizeof(double)), 0 };
	unsigned int busy_retries = 0;
	double rec50, base50;

	if (!rec.us || !base.us || !base_close.us || !base_alloc.us)
		die("calloc", -ENOMEM);

	for (unsigned int it = 0; it < WARMUP_ITERS + iters; it++) {
		for (int i = 0; i < 2; i++) {
			/* Alternate which method runs first. */
			enum method m = ((it + i) % 2) ? CLOSE_ALLOC : RECYCLE;
			double total, cl, al;

			while (!run_once(heap_fd, sc, m, &total, &cl, &al))
				busy_retries++;
			if (it < WARMUP_ITERS)
				continue;
			if (m == RECYCLE) {
				rec.us[rec.n++] = total;
			} else {
				base.us[base.n++] = total;
				base_close.us[base_close.n++] = cl;
				base_alloc.us[base_alloc.n++] = al;
			}
		}
	}

	rec50 = percentile(&rec, 0.5);
	base50 = percentile(&base, 0.5);
	printf("%-33s %5u %9.1f %9.1f   %9.1f %9.1f   %8.1f %8.1f   %6.2fx", sc->name, iters, rec50,
	       percentile(&rec, 0.9), base50, percentile(&base, 0.9), percentile(&base_close, 0.5),
	       percentile(&base_alloc, 0.5), base50 / rec50);
	if (busy_retries)
		printf("   (%u EBUSY retries)", busy_retries);
	printf("\n");
	fflush(stdout);

	free(rec.us);
	free(base.us);
	free(base_close.us);
	free(base_alloc.us);
}

int main(int argc, char **argv)
{
	static const char *const default_heaps[] = { "system", "system-uncached" };
	const char *const *heaps = default_heaps;
	unsigned int fixed_iters = 0;
	int nr_heaps = 2, opt;
	struct utsname uts;

	while ((opt = getopt(argc, argv, "n:")) != -1) {
		if (opt != 'n') {
			fprintf(stderr, "usage: %s [-n iterations] [heap ...]\n", argv[0]);
			return 1;
		}
		fixed_iters = (unsigned int)strtoul(optarg, NULL, 0);
	}
	if (optind < argc) {
		heaps = (const char *const *)&argv[optind];
		nr_heaps = argc - optind;
	}

	uname(&uts);
	printf("DMA_HEAP_IOCTL_RECYCLE vs. close + DMA_HEAP_IOCTL_ALLOC\n");
	printf("kernel %s, %ld CPUs, page size %ld, %zu MiB available\n", uts.release,
	       sysconf(_SC_NPROCESSORS_ONLN), sysconf(_SC_PAGESIZE), mem_available() / MiB);
	printf("Times are microseconds per operation. close+alloc closes every input, then\n");
	printf("allocates every output; [close, alloc] splits its median.\n");
	printf("Speedup = close+alloc p50 / recycle p50.\n");

	for (int i = 0; i < nr_heaps; i++) {
		char path[256];
		int heap_fd;

		snprintf(path, sizeof(path), "%s/%s", DEVPATH, heaps[i]);
		heap_fd = open(path, O_RDONLY | O_CLOEXEC);
		if (heap_fd < 0) {
			fprintf(stderr, "open %s: %s\n", path, strerror(errno));
			continue;
		}

		printf("\nHeap: %s\n", heaps[i]);
		printf("%-33s %5s %9s %9s   %9s %9s   %8s %8s   %7s\n", "", "", "recycle", "",
		       "close+", "alloc", "[close,", "alloc]", "");
		printf("%-33s %5s %9s %9s   %9s %9s   %8s %8s   %7s\n", "scenario", "iters", "p50",
		       "p90", "p50", "p90", "p50", "p50", "speedup");

		for (size_t s = 0; s < ARRAY_SIZE(scenarios); s++) {
			const struct scenario *sc = &scenarios[s];
			size_t in_total = sc->in_count * sc->in_len;
			size_t out_total = sc->out_count * sc->out_len;
			size_t peak = in_total > out_total ? in_total : out_total;
			size_t avail = mem_available();
			unsigned int iters = fixed_iters;

			/* Leave at least as much memory free as the scenario uses. */
			if (peak > avail / 2) {
				printf("%-33s skipped: needs %zu MiB, %zu MiB available\n",
				       sc->name, peak / MiB, avail / MiB);
				continue;
			}
			if (!iters) {
				/* About 1 GiB of buffers per method, 10 to 200 iterations. */
				iters = (unsigned int)(GiB / peak);
				iters = iters < 10 ? 10 : iters > 200 ? 200 : iters;
			}
			run_scenario(heap_fd, sc, iters);
		}
		close(heap_fd);
	}

	return 0;
}
