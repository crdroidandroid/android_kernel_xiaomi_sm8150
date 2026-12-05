// SPDX-License-Identifier: GPL-2.0-only
/*
 * DMABUF Heaps DMA_HEAP_IOCTL_RECYCLE selftests
 *
 * Copyright (C) 2026 Google LLC.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/wrapfd.h>
#include "../kselftest_harness.h"

#define DEVPATH "/dev/dma_heap"
#define ONE_MEG (1024 * 1024)
#define TWO_MEG (2 * ONE_MEG)
#define EMPTY_HEAP_FLAGS 0
#define INVALID_HEAP_FLAGS 1
#define BUSY_RETRIES 2000
#define BUSY_RETRY_US 100

static int dmabuf_heap_alloc_fdflags(int heap_fd, size_t len, uint32_t fd_flags, int *dmabuf_fd)
{
	struct dma_heap_allocation_data data = {
		.len = len,
		.fd = 0,
		.fd_flags = fd_flags,
		.heap_flags = EMPTY_HEAP_FLAGS,
	};
	int ret;

	ret = ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data);
	if (ret < 0)
		return ret;
	*dmabuf_fd = (int)data.fd;
	return 0;
}

static int dmabuf_heap_alloc(int heap_fd, size_t len, int *dmabuf_fd)
{
	return dmabuf_heap_alloc_fdflags(heap_fd, len, O_RDWR | O_CLOEXEC, dmabuf_fd);
}

static int dmabuf_heap_recycle_raw(int heap_fd, uint32_t fd_flags, uint64_t heap_flags,
				   uint32_t in_count, const uint32_t *in_fds, uint32_t out_count,
				   const uint64_t *out_lens, uint32_t *out_fds)
{
	struct dma_heap_recycle_data data = {
		.fd_flags = fd_flags,
		.in_count = in_count,
		.out_count = out_count,
		.flags = 0,
		.heap_flags = heap_flags,
		.in_fds_ptr = (uintptr_t)in_fds,
		.out_lens_ptr = (uintptr_t)out_lens,
		.out_fds_ptr = (uintptr_t)out_fds,
	};

	return ioctl(heap_fd, DMA_HEAP_IOCTL_RECYCLE, &data);
}

/*
 * When CONFIG_DMABUF_SYSFS_STATS is enabled, dma_buf_export() schedules asynchronous sysfs kobject
 * setup that briefly holds an extra reference to the new dmabuf, which makes it look busy. Retry
 * until that finishes. Call dmabuf_heap_recycle_raw() to recycle without retrying.
 */
static int dmabuf_heap_recycle(int heap_fd, uint32_t fd_flags, uint64_t heap_flags,
			       uint32_t in_count, const uint32_t *in_fds, uint32_t out_count,
			       const uint64_t *out_lens, uint32_t *out_fds)
{
	int ret = -1;

	for (int attempt = 0; attempt < BUSY_RETRIES; attempt++) {
		ret = dmabuf_heap_recycle_raw(heap_fd, fd_flags, heap_flags, in_count, in_fds,
					      out_count, out_lens, out_fds);
		if (ret == 0 || errno != EBUSY)
			break;
		usleep(BUSY_RETRY_US);
	}
	return ret;
}

static off_t dmabuf_size(uint64_t fd)
{
	if (fd > INT_MAX) {
		errno = EBADF;
		return -1;
	}
	return lseek((int)fd, 0, SEEK_END);
}

static int dmabuf_sync(uint64_t fd, uint64_t flags)
{
	struct dma_buf_sync sync = {
		.flags = flags,
	};

	if (fd > INT_MAX) {
		errno = EBADF;
		return -1;
	}
	return ioctl((int)fd, DMA_BUF_IOCTL_SYNC, &sync);
}

static int fill_dmabuf(uint64_t fd, size_t len, uint8_t pattern)
{
	void *p;

	if (fd > INT_MAX) {
		errno = EBADF;
		return -1;
	}

	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, (int)fd, 0);
	if (p == MAP_FAILED)
		return -1;

	if (dmabuf_sync(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE)) {
		munmap(p, len);
		return -1;
	}
	memset(p, pattern, len);
	if (dmabuf_sync(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE)) {
		munmap(p, len);
		return -1;
	}

	return munmap(p, len);
}

static bool verify_dmabuf_byte(uint64_t fd, size_t len, uint8_t expected)
{
	const uint8_t *p;
	bool ok = true;

	if (fd > INT_MAX) {
		errno = EBADF;
		return false;
	}

	p = mmap(NULL, len, PROT_READ, MAP_SHARED, (int)fd, 0);
	if (p == MAP_FAILED)
		return false;

	if (dmabuf_sync(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ)) {
		munmap((void *)p, len);
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		if (p[i] != expected) {
			ok = false;
			break;
		}
	}

	if (dmabuf_sync(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ))
		ok = false;

	munmap((void *)p, len);
	return ok;
}

static int read_proc_size_bytes(const char *path, uint64_t *val_out)
{
	unsigned long long val = 0;
	FILE *f;

	f = fopen(path, "re");
	if (!f)
		return -1;
	if (fscanf(f, "%llu", &val) != 1) {
		fclose(f);
		return -1;
	}
	fclose(f);
	*val_out = val;
	return 0;
}

static int count_open_fds(void)
{
	struct dirent *de;
	int count = 0;
	DIR *d;

	d = opendir("/proc/self/fd");
	if (!d)
		return -1;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
			count++;
	}
	closedir(d);
	return count;
}

FIXTURE(heap_recycle)
{
	int heap_fd;
	size_t page_size;
};

FIXTURE_VARIANT(heap_recycle)
{
	const char *heap_name;
};

FIXTURE_VARIANT_ADD(heap_recycle, system)
{
	.heap_name = "system",
};

FIXTURE_VARIANT_ADD(heap_recycle, system_uncached)
{
	.heap_name = "system-uncached",
};

FIXTURE_SETUP(heap_recycle)
{
	char path[256];
	long pagesize = sysconf(_SC_PAGESIZE);
	uint32_t probe_in_fd = UINT32_MAX, probe_out_fd = UINT32_MAX;
	uint64_t probe_out_len;

	ASSERT_GT(pagesize, 0);
	self->page_size = (size_t)pagesize;
	probe_out_len = self->page_size;

	snprintf(path, sizeof(path), "%s/%s", DEVPATH, variant->heap_name);
	self->heap_fd = open(path, O_RDONLY | O_CLOEXEC);
	if (self->heap_fd < 0 && errno == ENOENT)
		SKIP(return, "Heap %s not present", path);
	ASSERT_GE(self->heap_fd, 0);

	if (dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
				    1, &probe_in_fd, 1, &probe_out_len, &probe_out_fd) < 0 &&
	    (errno == EOPNOTSUPP || errno == ENOTTY)) {
		close(self->heap_fd);
		self->heap_fd = -1;
		SKIP(return, "Heap %s does not support DMA_HEAP_IOCTL_RECYCLE", path);
	}
}

FIXTURE_TEARDOWN(heap_recycle)
{
	if (self->heap_fd >= 0)
		close(self->heap_fd);
}

TEST_F(heap_recycle, recycle_1_to_1_same_size)
{
	const size_t sizes[] = {
		self->page_size,
		64 * 1024,
		TWO_MEG + self->page_size,
	};

	for (size_t i = 0; i < ARRAY_SIZE(sizes); i++) {
		size_t len = sizes[i];
		struct stat st_in, st_out;
		uint32_t in_fd, out_fd = UINT32_MAX;
		uint64_t out_len = len;
		int fd = -1;

		ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, len, &fd));
		ASSERT_EQ(0, fstat(fd, &st_in));

		in_fd = (uint32_t)fd;
		ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC,
						 EMPTY_HEAP_FLAGS, 1, &in_fd, 1, &out_len,
						 &out_fd));

		EXPECT_EQ(-1, fcntl((int)in_fd, F_GETFD));
		EXPECT_EQ(EBADF, errno);

		ASSERT_EQ(0, fstat((int)out_fd, &st_out));
		EXPECT_NE(st_in.st_ino, st_out.st_ino);
		EXPECT_NE(0, fcntl((int)out_fd, F_GETFD) & FD_CLOEXEC);
		EXPECT_EQ(O_RDWR, fcntl((int)out_fd, F_GETFL) & O_ACCMODE);
		EXPECT_EQ((off_t)len, dmabuf_size(out_fd));

		ASSERT_EQ(0, fill_dmabuf(out_fd, len, 0x5a));
		ASSERT_TRUE(verify_dmabuf_byte(out_fd, len, 0x5a));

		close((int)out_fd);
	}
}

TEST_F(heap_recycle, recycle_reuses_memory)
{
	const size_t len = ONE_MEG + 64 * 1024 + self->page_size;
	uint64_t out_len = len;
	uint32_t in_fd, out_fd = UINT32_MAX;
	size_t reused = 0, zeroed = 0;
	const uint8_t *p;
	int fd = -1;

	/* 1-to-1 same-size recycle preserves every byte rather than allocating zeroed memory. */
	ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, len, &fd));
	ASSERT_EQ(0, fill_dmabuf(fd, len, 0x5a));
	in_fd = (uint32_t)fd;

	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS, 1,
					 &in_fd, 1, &out_len, &out_fd));
	ASSERT_TRUE(verify_dmabuf_byte(out_fd, len, 0x5a));
	close((int)out_fd);

	/* Growing 1 MiB -> 2 MiB preserves 1 MiB of donor contents and zero-fills the rest. */
	fd = -1;
	out_len = TWO_MEG;
	out_fd = UINT32_MAX;
	ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, ONE_MEG, &fd));
	ASSERT_EQ(0, fill_dmabuf(fd, ONE_MEG, 0x5a));
	in_fd = (uint32_t)fd;

	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS, 1,
					 &in_fd, 1, &out_len, &out_fd));

	p = mmap(NULL, TWO_MEG, PROT_READ, MAP_SHARED, (int)out_fd, 0);
	ASSERT_NE(MAP_FAILED, p);
	ASSERT_EQ(0, dmabuf_sync(out_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ));
	for (size_t i = 0; i < TWO_MEG; i++) {
		if (p[i] == 0x5a)
			reused++;
		else if (p[i] == 0x00)
			zeroed++;
	}
	ASSERT_EQ(0, dmabuf_sync(out_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ));
	munmap((void *)p, TWO_MEG);

	EXPECT_EQ((size_t)ONE_MEG, reused);
	EXPECT_EQ((size_t)ONE_MEG, zeroed);
	close((int)out_fd);
}

TEST_F(heap_recycle, recycle_1_to_many_split_high_order)
{
	uint64_t out_lens[7];
	uint32_t out_fds[7];
	struct stat st_in, st_out;
	size_t total = TWO_MEG;
	size_t used = 0;
	uint32_t in_fd;
	int fd = -1;

	out_lens[0] = self->page_size;
	out_lens[1] = self->page_size;
	out_lens[2] = 64 * 1024;
	out_lens[3] = 128 * 1024;
	out_lens[4] = 512 * 1024;
	out_lens[5] = 256 * 1024;
	for (size_t i = 0; i < ARRAY_SIZE(out_lens) - 1; i++)
		used += out_lens[i];
	ASSERT_LT(used, total);
	out_lens[ARRAY_SIZE(out_lens) - 1] = total - used;

	ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, total, &fd));
	ASSERT_EQ(0, fstat(fd, &st_in));
	in_fd = (uint32_t)fd;

	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS, 1,
					 &in_fd, ARRAY_SIZE(out_lens), out_lens, out_fds));

	EXPECT_EQ(-1, fcntl((int)in_fd, F_GETFD));
	EXPECT_EQ(EBADF, errno);

	for (size_t i = 0; i < ARRAY_SIZE(out_lens); i++) {
		uint8_t pat = (uint8_t)(0x11 * (i + 1));

		ASSERT_EQ(0, fstat((int)out_fds[i], &st_out));
		EXPECT_NE(st_in.st_ino, st_out.st_ino);
		EXPECT_EQ((off_t)out_lens[i], dmabuf_size(out_fds[i]));
		ASSERT_EQ(0, fill_dmabuf(out_fds[i], out_lens[i], pat));
	}

	/* Verify writing each split output did not alias any sibling output. */
	for (size_t i = 0; i < ARRAY_SIZE(out_lens); i++) {
		uint8_t pat = (uint8_t)(0x11 * (i + 1));

		ASSERT_TRUE(verify_dmabuf_byte(out_fds[i], out_lens[i], pat));
		close((int)out_fds[i]);
	}
}

TEST_F(heap_recycle, recycle_many_to_1_merge)
{
	const size_t in_sizes[6] = {
		self->page_size,
		64 * 1024,
		self->page_size * 3,
		256 * 1024,
		ONE_MEG,
		64 * 1024,
	};
	uint32_t in_fds[6];
	uint64_t out_len = 0;
	uint32_t out_fd = UINT32_MAX;

	for (size_t i = 0; i < ARRAY_SIZE(in_sizes); i++) {
		int fd = -1;

		ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, in_sizes[i], &fd));
		in_fds[i] = (uint32_t)fd;
		out_len += in_sizes[i];
	}

	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					 ARRAY_SIZE(in_fds), in_fds, 1, &out_len, &out_fd));

	for (size_t i = 0; i < ARRAY_SIZE(in_fds); i++) {
		EXPECT_EQ(-1, fcntl((int)in_fds[i], F_GETFD));
		EXPECT_EQ(EBADF, errno);
	}

	EXPECT_EQ((off_t)out_len, dmabuf_size(out_fd));
	ASSERT_EQ(0, fill_dmabuf(out_fd, out_len, 0x3c));
	ASSERT_TRUE(verify_dmabuf_byte(out_fd, out_len, 0x3c));
	close((int)out_fd);
}

TEST_F(heap_recycle, recycle_grow_shortfall)
{
	const size_t in_sizes[2] = { self->page_size, 64 * 1024 };
	const uint64_t out_lens[2] = { 512 * 1024, TWO_MEG };
	uint32_t in_fds[2];
	uint32_t out_fds[2];

	for (size_t i = 0; i < ARRAY_SIZE(in_sizes); i++) {
		int fd = -1;

		ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, in_sizes[i], &fd));
		in_fds[i] = (uint32_t)fd;
	}

	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					 ARRAY_SIZE(in_fds), in_fds, ARRAY_SIZE(out_lens),
					 out_lens, out_fds));

	for (size_t i = 0; i < ARRAY_SIZE(out_lens); i++) {
		EXPECT_EQ((off_t)out_lens[i], dmabuf_size(out_fds[i]));
		ASSERT_EQ(0, fill_dmabuf(out_fds[i], out_lens[i], (uint8_t)(0x41 + i)));
		ASSERT_TRUE(verify_dmabuf_byte(out_fds[i], out_lens[i], (uint8_t)(0x41 + i)));
		close((int)out_fds[i]);
	}
}

TEST_F(heap_recycle, recycle_shrink_excess)
{
	const size_t in_sizes[2] = { TWO_MEG, 512 * 1024 };
	const uint64_t out_lens[2] = { self->page_size, 64 * 1024 };
	uint32_t in_fds[2];
	uint32_t out_fds[2];

	for (size_t i = 0; i < ARRAY_SIZE(in_sizes); i++) {
		int fd = -1;

		ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, in_sizes[i], &fd));
		in_fds[i] = (uint32_t)fd;
	}

	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					 ARRAY_SIZE(in_fds), in_fds, ARRAY_SIZE(out_lens),
					 out_lens, out_fds));

	for (size_t i = 0; i < ARRAY_SIZE(in_fds); i++) {
		EXPECT_EQ(-1, fcntl((int)in_fds[i], F_GETFD));
		EXPECT_EQ(EBADF, errno);
	}

	for (size_t i = 0; i < ARRAY_SIZE(out_lens); i++) {
		EXPECT_EQ((off_t)out_lens[i], dmabuf_size(out_fds[i]));
		close((int)out_fds[i]);
	}
}

TEST_F(heap_recycle, recycle_mixed_order_donors)
{
	const size_t in_sizes[3] = {
		self->page_size,
		64 * 1024 + self->page_size,
		TWO_MEG,
	};
	const uint64_t out_lens[2] = { self->page_size, TWO_MEG };
	uint32_t in_fds[3];
	uint32_t out_fds[2];

	for (size_t i = 0; i < ARRAY_SIZE(in_sizes); i++) {
		int fd = -1;

		ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, in_sizes[i], &fd));
		in_fds[i] = (uint32_t)fd;
	}

	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					 ARRAY_SIZE(in_fds), in_fds, ARRAY_SIZE(out_lens),
					 out_lens, out_fds));

	for (size_t i = 0; i < ARRAY_SIZE(out_lens); i++) {
		uint8_t pat = (uint8_t)(0x71 + i);

		EXPECT_EQ((off_t)out_lens[i], dmabuf_size(out_fds[i]));
		ASSERT_EQ(0, fill_dmabuf(out_fds[i], out_lens[i], pat));
		ASSERT_TRUE(verify_dmabuf_byte(out_fds[i], out_lens[i], pat));
		close((int)out_fds[i]);
	}
}

TEST_F(heap_recycle, recycle_unaligned_out_len_rounds_up)
{
	uint64_t out_len = self->page_size + 1;
	uint32_t in_fd, out_fd = UINT32_MAX;
	int fd = -1;

	ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, self->page_size * 2, &fd));
	in_fd = (uint32_t)fd;

	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS, 1,
					 &in_fd, 1, &out_len, &out_fd));
	EXPECT_EQ((off_t)(self->page_size * 2), dmabuf_size(out_fd));
	close((int)out_fd);
}

TEST_F(heap_recycle, recycle_max_buffers)
{
	uint32_t in_fds[DMA_HEAP_MAX_RECYCLE_BUFS];
	uint64_t out_lens[DMA_HEAP_MAX_RECYCLE_BUFS];
	uint32_t out_fds[DMA_HEAP_MAX_RECYCLE_BUFS];

	for (size_t i = 0; i < DMA_HEAP_MAX_RECYCLE_BUFS; i++) {
		int fd = -1;

		ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, self->page_size, &fd));
		in_fds[i] = (uint32_t)fd;
		out_lens[i] = self->page_size;
		out_fds[i] = UINT32_MAX;
	}

	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					 DMA_HEAP_MAX_RECYCLE_BUFS, in_fds,
					 DMA_HEAP_MAX_RECYCLE_BUFS, out_lens, out_fds));

	for (size_t i = 0; i < DMA_HEAP_MAX_RECYCLE_BUFS; i++) {
		EXPECT_EQ((off_t)self->page_size, dmabuf_size(out_fds[i]));
		close((int)out_fds[i]);
	}
}

TEST_F(heap_recycle, recycle_preserves_live_donor)
{
	const size_t len = self->page_size * 2;
	struct stat st_orig, st_cur;
	uint64_t out_len = len;
	uint32_t in_fd, out_fd = UINT32_MAX;
	int fd = -1, dup_fd, parent_done[2], status = 0;
	void *mapped;
	pid_t pid;

	ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, len, &fd));
	ASSERT_EQ(0, fill_dmabuf(fd, len, 0x5a));
	ASSERT_EQ(0, fstat(fd, &st_orig));
	in_fd = (uint32_t)fd;

	/* 1. Another fd in the same process via dup(). */
	dup_fd = dup(fd);
	ASSERT_GE(dup_fd, 0);
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &out_len, &out_fd));
	EXPECT_EQ(EBUSY, errno);
	ASSERT_EQ(0, fstat(fd, &st_cur));
	EXPECT_EQ(st_orig.st_ino, st_cur.st_ino);
	ASSERT_EQ(0, fstat(dup_fd, &st_cur));
	EXPECT_EQ(st_orig.st_ino, st_cur.st_ino);
	EXPECT_TRUE(verify_dmabuf_byte(fd, len, 0x5a));
	EXPECT_TRUE(verify_dmabuf_byte(dup_fd, len, 0x5a));
	ASSERT_EQ(0, close(dup_fd));

	/* 2. Active mmap() mapping. */
	mapped = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, mapped);
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &out_len, &out_fd));
	EXPECT_EQ(EBUSY, errno);
	ASSERT_EQ(0, dmabuf_sync(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE));
	memset(mapped, 0x6b, len);
	ASSERT_EQ(0, dmabuf_sync(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE));
	ASSERT_EQ(0, munmap(mapped, len));
	EXPECT_TRUE(verify_dmabuf_byte(fd, len, 0x6b));

	/* 3. Another process holding the fd via fork(). */
	ASSERT_EQ(0, pipe2(parent_done, O_CLOEXEC));
	pid = fork();
	ASSERT_GE(pid, 0);
	if (pid == 0) {
		char c = 0;
		bool ok;

		close(parent_done[1]);
		if (read(parent_done[0], &c, 1) != 1)
			_exit(2);
		ok = verify_dmabuf_byte(fd, len, 0x6b);
		close(parent_done[0]);
		close(fd);
		_exit(ok ? 0 : 1);
	}
	close(parent_done[0]);
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &out_len, &out_fd));
	EXPECT_EQ(EBUSY, errno);
	EXPECT_EQ(1, write(parent_done[1], "x", 1));
	close(parent_done[1]);
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(0, WEXITSTATUS(status));
	ASSERT_EQ(0, fstat(fd, &st_cur));
	EXPECT_EQ(st_orig.st_ino, st_cur.st_ino);
	EXPECT_TRUE(verify_dmabuf_byte(fd, len, 0x6b));

	/* 4. Once all other holders are gone, recycling succeeds and preserves data. */
	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS, 1,
					 &in_fd, 1, &out_len, &out_fd));
	EXPECT_EQ(-1, fcntl(fd, F_GETFD));
	EXPECT_EQ(EBADF, errno);
	EXPECT_TRUE(verify_dmabuf_byte(out_fd, len, 0x6b));
	ASSERT_EQ(0, fill_dmabuf(out_fd, len, 0x33));
	EXPECT_TRUE(verify_dmabuf_byte(out_fd, len, 0x33));
	close((int)out_fd);
}

TEST_F(heap_recycle, recycle_multi_round_stress)
{
	uint32_t cur_fd;
	int fd = -1;

	ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, ONE_MEG, &fd));
	cur_fd = (uint32_t)fd;

	for (int round = 0; round < 16; round++) {
		uint64_t split_lens[4] = {
			self->page_size * 4,
			64 * 1024,
			256 * 1024,
			ONE_MEG - (self->page_size * 4 + 320 * 1024),
		};
		uint64_t grow_lens[2] = { ONE_MEG, ONE_MEG + 64 * 1024 };
		uint64_t shrink_lens[3] = {
			self->page_size * 2,
			128 * 1024,
			256 * 1024,
		};
		uint64_t merge_len = ONE_MEG;
		uint32_t fds4[4], fds2[2], fds3[3];

		ASSERT_EQ(0, fill_dmabuf(cur_fd, ONE_MEG, 0xd4));
		ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC,
						 EMPTY_HEAP_FLAGS, 1, &cur_fd,
						 ARRAY_SIZE(split_lens), split_lens, fds4));
		for (size_t i = 0; i < ARRAY_SIZE(split_lens); i++) {
			EXPECT_EQ((off_t)split_lens[i], dmabuf_size(fds4[i]));
			ASSERT_EQ(0, fill_dmabuf(fds4[i], split_lens[i], (uint8_t)(0x80 + i)));
		}

		ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC,
						 EMPTY_HEAP_FLAGS, ARRAY_SIZE(fds4), fds4,
						 ARRAY_SIZE(grow_lens), grow_lens, fds2));
		for (size_t i = 0; i < ARRAY_SIZE(grow_lens); i++) {
			EXPECT_EQ((off_t)grow_lens[i], dmabuf_size(fds2[i]));
			ASSERT_EQ(0, fill_dmabuf(fds2[i], grow_lens[i], 0xe1));
		}

		ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC,
						 EMPTY_HEAP_FLAGS, ARRAY_SIZE(fds2), fds2,
						 ARRAY_SIZE(shrink_lens), shrink_lens, fds3));
		for (size_t i = 0; i < ARRAY_SIZE(shrink_lens); i++) {
			EXPECT_EQ((off_t)shrink_lens[i], dmabuf_size(fds3[i]));
			ASSERT_EQ(0, fill_dmabuf(fds3[i], shrink_lens[i], 0xb2));
		}

		ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC,
						 EMPTY_HEAP_FLAGS, ARRAY_SIZE(fds3), fds3, 1,
						 &merge_len, &cur_fd));
		EXPECT_EQ((off_t)merge_len, dmabuf_size(cur_fd));
	}

	close((int)cur_fd);
}

TEST_F(heap_recycle, recycle_task_dmabuf_rss_accounting)
{
	uint64_t probe_rss = 0, probe_hwm = 0;
	int status = 0;
	pid_t pid;

	if (read_proc_size_bytes("/proc/self/dmabuf_rss", &probe_rss) < 0 ||
	    read_proc_size_bytes("/proc/self/dmabuf_rss_hwm", &probe_hwm) < 0)
		SKIP(return, "/proc/self/dmabuf_rss* not available");

	pid = fork();
	ASSERT_GE(pid, 0);
	if (pid == 0) {
		const size_t sz = 4 * ONE_MEG;
		const uint64_t same_len = sz;
		const uint64_t shrink_len = ONE_MEG;
		uint64_t rss = 0, hwm = 0;
		uint32_t in_fd, out_fd = UINT32_MAX, shrunk_fd = UINT32_MAX;
		int fd = -1;

		if (dmabuf_heap_alloc(self->heap_fd, sz, &fd))
			_exit(1);
		if (read_proc_size_bytes("/proc/self/dmabuf_rss", &rss) ||
		    read_proc_size_bytes("/proc/self/dmabuf_rss_hwm", &hwm))
			_exit(2);
		if (rss != sz || hwm != sz)
			_exit(3);

		in_fd = (uint32_t)fd;
		if (dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS, 1,
					&in_fd, 1, &same_len, &out_fd))
			_exit(4);
		if (read_proc_size_bytes("/proc/self/dmabuf_rss", &rss) ||
		    read_proc_size_bytes("/proc/self/dmabuf_rss_hwm", &hwm))
			_exit(5);
		/* HWM must remain 4MB and never spike to 8MB (in + out). */
		if (rss != sz || hwm != sz)
			_exit(6);

		if (dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS, 1,
					&out_fd, 1, &shrink_len, &shrunk_fd))
			_exit(7);
		if (read_proc_size_bytes("/proc/self/dmabuf_rss", &rss))
			_exit(8);
		if (rss != shrink_len)
			_exit(9);

		close((int)shrunk_fd);
		_exit(0);
	}

	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(0, WEXITSTATUS(status));
}

TEST_F(heap_recycle, recycle_wrapfd_lifecycle)
{
	struct wrapfd_wrap wrap = { 0 };
	uint64_t out_len = ONE_MEG;
	uint32_t in_fd, out_fd = UINT32_MAX;
	struct stat st_before, st_after;
	int wrap_dev_fd, wrapped_fd, fd = -1;

	wrap_dev_fd = open("/dev/wrapfd", O_RDWR | O_CLOEXEC);
	if (wrap_dev_fd < 0 && (errno == ENOENT || errno == EACCES))
		SKIP(return, "/dev/wrapfd not available");
	ASSERT_GE(wrap_dev_fd, 0);

	ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, ONE_MEG, &fd));
	ASSERT_EQ(0, fstat(fd, &st_before));

	wrap.fd = fd;
	wrap.prot = PROT_READ | PROT_WRITE;
	wrapped_fd = ioctl(wrap_dev_fd, WRAPFD_DEV_IOC_WRAP, &wrap);
	ASSERT_GE(wrapped_fd, 0);

	/* While wrapped_fd holds a file reference, recycle must fail EBUSY. */
	in_fd = (uint32_t)fd;
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &out_len, &out_fd));
	EXPECT_EQ(EBUSY, errno);
	ASSERT_EQ(0, fstat(fd, &st_after));
	EXPECT_EQ(st_before.st_ino, st_after.st_ino);

	/* Closing the wrapfd wrapper drops the extra ref and allows recycle. */
	ASSERT_EQ(0, close(wrapped_fd));
	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS, 1,
					 &in_fd, 1, &out_len, &out_fd));
	EXPECT_EQ((off_t)ONE_MEG, dmabuf_size(out_fd));

	close((int)out_fd);
	close(wrap_dev_fd);
}

TEST_F(heap_recycle, recycle_negative_validation_preserves_donors)
{
	struct dma_heap_recycle_data raw;
	const char *other_name = strcmp(variant->heap_name, "system") == 0 ?
				 "system-uncached" : "system";
	char other_path[256];
	struct stat st_orig, st_cur;
	uint64_t valid_len = self->page_size;
	uint64_t zero_len = 0;
	uint64_t overflow_len = UINT64_MAX;
	uint64_t sum_overflow_lens[2] = {
		(SIZE_MAX & ~(self->page_size - 1)),
		(SIZE_MAX & ~(self->page_size - 1)),
	};
	uint64_t overlap_u64[2] = { valid_len, valid_len };
	uint32_t overlap_u32[4] = { 0, 0, 0, 0 };
	uint32_t in_fd, out_fd = UINT32_MAX, out_fds2[2];
	uint32_t dup_in_fds[2];
	int pipe_fds[2] = { -1, -1 };
	int fd = -1, dup_fd = -1, other_heap_fd = -1, other_buf_fd = -1;
	void *ro_page, *mapped;

	ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, self->page_size, &fd));
	ASSERT_EQ(0, fstat(fd, &st_orig));
	in_fd = (uint32_t)fd;
	overlap_u32[0] = in_fd;
	overlap_u32[1] = in_fd;

	/* 1. in_count == 0 */
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      0, &in_fd, 1, &valid_len, &out_fd));
	EXPECT_EQ(EINVAL, errno);

	/* 2. out_count == 0 */
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 0, &valid_len, &out_fd));
	EXPECT_EQ(EINVAL, errno);

	/* 2b. in_count > DMA_HEAP_MAX_RECYCLE_BUFS and out_count > DMA_HEAP_MAX_RECYCLE_BUFS */
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      DMA_HEAP_MAX_RECYCLE_BUFS + 1, &in_fd, 1, &valid_len,
					      &out_fd));
	EXPECT_EQ(EINVAL, errno);

	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, DMA_HEAP_MAX_RECYCLE_BUFS + 1, &valid_len,
					      &out_fd));
	EXPECT_EQ(EINVAL, errno);

	/* 2c. Overlapping user pointer ranges and u64 range wraparound */
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &valid_len, &in_fd));
	EXPECT_EQ(EINVAL, errno);

	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      2, &overlap_u32[0], 2, overlap_u64, &overlap_u32[1]));
	EXPECT_EQ(EINVAL, errno);

	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, (uint32_t *)overlap_u64, 1, overlap_u64, &out_fd));
	EXPECT_EQ(EINVAL, errno);

	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, overlap_u64, (uint32_t *)overlap_u64));
	EXPECT_EQ(EINVAL, errno);

	memset(&raw, 0, sizeof(raw));
	raw.fd_flags = O_RDWR | O_CLOEXEC;
	raw.in_count = 1;
	raw.out_count = 1;
	raw.in_fds_ptr = UINT64_MAX - 1;
	raw.out_lens_ptr = (uintptr_t)&valid_len;
	raw.out_fds_ptr = (uintptr_t)&out_fd;
	EXPECT_EQ(-1, ioctl(self->heap_fd, DMA_HEAP_IOCTL_RECYCLE, &raw));
	EXPECT_EQ(EINVAL, errno);

	/* 3. Non-zero flags */
	memset(&raw, 0, sizeof(raw));
	raw.fd_flags = O_RDWR | O_CLOEXEC;
	raw.in_count = 1;
	raw.out_count = 1;
	raw.flags = 1;
	raw.in_fds_ptr = (uintptr_t)&in_fd;
	raw.out_lens_ptr = (uintptr_t)&valid_len;
	raw.out_fds_ptr = (uintptr_t)&out_fd;
	EXPECT_EQ(-1, ioctl(self->heap_fd, DMA_HEAP_IOCTL_RECYCLE, &raw));
	EXPECT_EQ(EINVAL, errno);

	/* 4. Invalid fd_flags */
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, ~(uint32_t)(O_CLOEXEC | O_ACCMODE),
					      EMPTY_HEAP_FLAGS, 1, &in_fd, 1, &valid_len, &out_fd));
	EXPECT_EQ(EINVAL, errno);

	/* 5. Invalid heap_flags */
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, INVALID_HEAP_FLAGS,
					      1, &in_fd, 1, &valid_len, &out_fd));
	EXPECT_EQ(EINVAL, errno);

	/* 6. Zero out_len */
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &zero_len, &out_fd));
	EXPECT_EQ(EINVAL, errno);

	/* 7. Overflow single out_len */
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &overflow_len, &out_fd));
	EXPECT_EQ(EINVAL, errno);

	/* 8. Overflow total out_lens sum */
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 2, sum_overflow_lens, out_fds2));
	EXPECT_EQ(EINVAL, errno);

	/* 9. Bad in_fds_ptr / out_lens_ptr / out_fds_ptr */
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, NULL, 1, &valid_len, &out_fd));
	EXPECT_EQ(EFAULT, errno);

	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, NULL, &out_fd));
	EXPECT_EQ(EFAULT, errno);

	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &valid_len, NULL));
	EXPECT_EQ(EFAULT, errno);

	ro_page = mmap(NULL, self->page_size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(MAP_FAILED, ro_page);
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &valid_len, (uint32_t *)ro_page));
	EXPECT_EQ(EFAULT, errno);
	munmap(ro_page, self->page_size);

	/* 10. Invalid FD in in_fds */
	dup_in_fds[0] = in_fd;
	dup_in_fds[1] = UINT32_MAX;
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      2, dup_in_fds, 1, &valid_len, &out_fd));
	EXPECT_EQ(EBADF, errno);

	/* 11. Non-dmabuf FD (pipe) */
	ASSERT_EQ(0, pipe2(pipe_fds, O_CLOEXEC));
	dup_in_fds[0] = in_fd;
	dup_in_fds[1] = (uint32_t)pipe_fds[0];
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      2, dup_in_fds, 1, &valid_len, &out_fd));
	EXPECT_EQ(EINVAL, errno);
	close(pipe_fds[0]);
	close(pipe_fds[1]);

	/* 12. Cross-heap dmabuf FD */
	snprintf(other_path, sizeof(other_path), "%s/%s", DEVPATH, other_name);
	other_heap_fd = open(other_path, O_RDONLY | O_CLOEXEC);
	if (other_heap_fd >= 0) {
		ASSERT_EQ(0, dmabuf_heap_alloc(other_heap_fd, self->page_size, &other_buf_fd));
		dup_in_fds[0] = in_fd;
		dup_in_fds[1] = (uint32_t)other_buf_fd;
		EXPECT_EQ(-1, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC,
						  EMPTY_HEAP_FLAGS, 2, dup_in_fds, 1, &valid_len,
						  &out_fd));
		EXPECT_EQ(EINVAL, errno);
		close(other_buf_fd);
		close(other_heap_fd);
	}

	/* 13. Same buffer listed twice, through the same FD and through a dup()ed FD */
	dup_in_fds[0] = in_fd;
	dup_in_fds[1] = in_fd;
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      2, dup_in_fds, 1, &valid_len, &out_fd));
	EXPECT_EQ(EINVAL, errno);

	dup_fd = dup(fd);
	ASSERT_GE(dup_fd, 0);
	dup_in_fds[1] = (uint32_t)dup_fd;
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      2, dup_in_fds, 1, &valid_len, &out_fd));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_GE(fcntl(dup_fd, F_GETFD), 0);
	close(dup_fd);

	/* 14. dup()ed FD open */
	dup_fd = dup(fd);
	ASSERT_GE(dup_fd, 0);
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &valid_len, &out_fd));
	EXPECT_EQ(EBUSY, errno);
	close(dup_fd);

	/* 15. Active mmap VMA on donor buffer */
	mapped = mmap(NULL, self->page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, mapped);
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      1, &in_fd, 1, &valid_len, &out_fd));
	EXPECT_EQ(EBUSY, errno);
	ASSERT_EQ(0, munmap(mapped, self->page_size));

	/* Donor FD must still be open with the exact same inode after all! */
	ASSERT_EQ(0, fstat(fd, &st_cur));
	EXPECT_EQ(st_orig.st_ino, st_cur.st_ino);

	/* And now that all extra refs/mappings are gone, recycle succeeds! */
	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS, 1,
					 &in_fd, 1, &valid_len, &out_fd));
	close((int)out_fd);
}

TEST_F(heap_recycle, recycle_failure_restores_all_inputs)
{
	const uint8_t patterns[3] = { 0x11, 0x22, 0x33 };
	uint64_t out_lens[2] = { self->page_size * 2, self->page_size };
	uint64_t rss_before = 0, rss_after = 0;
	struct stat st_before[3], st_after;
	uint32_t in_fds[3], bad_in_fds[3];
	uint32_t out_fds[2] = { UINT32_MAX, UINT32_MAX };
	int fd_flags_before[3];
	int nr_fds, dup_fd;
	bool have_rss;
	void *ro_page;

	for (size_t i = 0; i < ARRAY_SIZE(in_fds); i++) {
		/* Leave the last donor without O_CLOEXEC to check both states are restored. */
		uint32_t fd_flags = i < ARRAY_SIZE(in_fds) - 1 ? O_RDWR | O_CLOEXEC : O_RDWR;
		int fd = -1;

		ASSERT_EQ(0, dmabuf_heap_alloc_fdflags(self->heap_fd, self->page_size, fd_flags,
						       &fd));
		ASSERT_EQ(0, fill_dmabuf(fd, self->page_size, patterns[i]));
		ASSERT_EQ(0, fstat(fd, &st_before[i]));
		fd_flags_before[i] = fcntl(fd, F_GETFD);
		ASSERT_GE(fd_flags_before[i], 0);
		in_fds[i] = (uint32_t)fd;
	}
	have_rss = read_proc_size_bytes("/proc/self/dmabuf_rss", &rss_before) == 0;
	nr_fds = count_open_fds();
	ASSERT_GT(nr_fds, 0);

	/* EBUSY: another fd refers to the last donor. */
	dup_fd = dup((int)in_fds[2]);
	ASSERT_GE(dup_fd, 0);
	nr_fds++;
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      ARRAY_SIZE(in_fds), in_fds, ARRAY_SIZE(out_lens),
					      out_lens, out_fds));
	EXPECT_EQ(EBUSY, errno);
	EXPECT_EQ(nr_fds, count_open_fds());
	ASSERT_EQ(0, close(dup_fd));
	nr_fds--;

	/* EFAULT: the output fd array is not writable. */
	ro_page = mmap(NULL, self->page_size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(MAP_FAILED, ro_page);
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      ARRAY_SIZE(in_fds), in_fds, ARRAY_SIZE(out_lens),
					      out_lens, (uint32_t *)ro_page));
	EXPECT_EQ(EFAULT, errno);
	EXPECT_EQ(nr_fds, count_open_fds());
	ASSERT_EQ(0, munmap(ro_page, self->page_size));

	/* EBADF: the last input fd is not open. */
	memcpy(bad_in_fds, in_fds, sizeof(bad_in_fds));
	bad_in_fds[2] = UINT32_MAX;
	EXPECT_EQ(-1, dmabuf_heap_recycle_raw(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					      ARRAY_SIZE(bad_in_fds), bad_in_fds,
					      ARRAY_SIZE(out_lens), out_lens, out_fds));
	EXPECT_EQ(EBADF, errno);
	EXPECT_EQ(nr_fds, count_open_fds());

	/* Every input fd must still refer to the same, intact buffer with the same fd flags. */
	for (size_t i = 0; i < ARRAY_SIZE(in_fds); i++) {
		ASSERT_EQ(0, fstat((int)in_fds[i], &st_after));
		EXPECT_EQ(st_before[i].st_ino, st_after.st_ino);
		EXPECT_EQ(fd_flags_before[i], fcntl((int)in_fds[i], F_GETFD));
		EXPECT_TRUE(verify_dmabuf_byte(in_fds[i], self->page_size, patterns[i]));
	}
	if (have_rss) {
		ASSERT_EQ(0, read_proc_size_bytes("/proc/self/dmabuf_rss", &rss_after));
		EXPECT_EQ(rss_before, rss_after);
	}

	/* Once the extra users are gone, the same request succeeds and consumes every input. */
	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS,
					 ARRAY_SIZE(in_fds), in_fds, ARRAY_SIZE(out_lens),
					 out_lens, out_fds));
	for (size_t i = 0; i < ARRAY_SIZE(in_fds); i++) {
		EXPECT_EQ(-1, fcntl((int)in_fds[i], F_GETFD));
		EXPECT_EQ(EBADF, errno);
	}
	for (size_t i = 0; i < ARRAY_SIZE(out_lens); i++) {
		EXPECT_EQ((off_t)out_lens[i], dmabuf_size(out_fds[i]));
		close((int)out_fds[i]);
	}
}

TEST_F(heap_recycle, recycle_epoll_watched_donor)
{
	struct epoll_event ev = { .events = EPOLLIN };
	uint64_t out_len = self->page_size;
	uint32_t in_fd, out_fd = UINT32_MAX;
	int epfd, fd = -1;

	ASSERT_EQ(0, dmabuf_heap_alloc(self->heap_fd, self->page_size, &fd));
	in_fd = (uint32_t)fd;

	epfd = epoll_create1(EPOLL_CLOEXEC);
	ASSERT_GE(epfd, 0);
	ASSERT_EQ(0, epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev));

	/* epoll doesn't hold a reference to the donor, so watching it doesn't make it busy. */
	ASSERT_EQ(0, dmabuf_heap_recycle(self->heap_fd, O_RDWR | O_CLOEXEC, EMPTY_HEAP_FLAGS, 1,
					 &in_fd, 1, &out_len, &out_fd));
	EXPECT_EQ(-1, fcntl((int)in_fd, F_GETFD));
	EXPECT_EQ(EBADF, errno);
	close((int)out_fd);
	close(epfd);
}

TEST_HARNESS_MAIN
