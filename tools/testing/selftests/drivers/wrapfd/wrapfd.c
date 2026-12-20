// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright 2025 Google LLC.
 * Author: Suren Baghdasaryan <surenb@google.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */
/*
 * WrapFD API tests
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <linux/align.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/limits.h>
#include <linux/wrapfd.h>
#include "../../kselftest_harness.h"
#include "load_gate.h"

#define offset_in_page(addr, page_size) ((addr) & (page_size - 1))

/* ioctl wrappers */
static inline int wrapfd_wrap(int dev_fd, int fd, int prot)
{
	struct wrapfd_wrap wrap = {
		.fd = fd,
		.prot = prot,
	};

	return ioctl(dev_fd, WRAPFD_DEV_IOC_WRAP, &wrap);
}

static inline int wrapfd_get_state(int wrapfd, unsigned int *state)
{
	struct wrapfd_get_state wrap_state = { 0 };
	int ret;

	ret = ioctl(wrapfd, WRAPFD_DEV_IOC_GET_STATE, &wrap_state);
	if (!ret && state)
		*state = wrap_state.state;

	return ret;
}

static inline int wrapfd_acquire_ownership(int wrapfd)
{
	return ioctl(wrapfd, WRAPFD_DEV_IOC_ACQUIRE_OWNERSHIP, NULL);
}

static inline int wrapfd_release_ownership(int wrapfd)
{
	return ioctl(wrapfd, WRAPFD_DEV_IOC_RELEASE_OWNERSHIP, NULL);
}

static inline int wrapfd_load(int wrapfd, int fd, unsigned long file_offs,
			      unsigned long buf_offs, unsigned long len)
{
	struct wrapfd_load load = {
		.fd = fd,
		.file_offs = file_offs,
		.buf_offs = buf_offs,
		.len = len,
	};

	return ioctl(wrapfd, WRAPFD_DEV_IOC_LOAD, &load);
}

static inline int wrapfd_rewrap(int wrapfd, int prot)
{
	struct wrapfd_rewrap rewrap = {
		.prot = prot,
	};

	return ioctl(wrapfd, WRAPFD_DEV_IOC_REWRAP, &rewrap);
}

static inline int wrapfd_repopulate(int dev_fd, int wrapfd, int dmabuf_fd)
{
	struct wrapfd_repopulate repopulate = {
		.wrapfd = wrapfd,
		.fd = dmabuf_fd,
	};

	return ioctl(dev_fd, WRAPFD_DEV_IOC_REPOPULATE, &repopulate);
}

static inline int wrapfd_empty(int wrapfd)
{
	return ioctl(wrapfd, WRAPFD_DEV_IOC_EMPTY, NULL);
}

static inline int wrapfd_allow_guests(int wrapfd)
{
	return ioctl(wrapfd, WRAPFD_DEV_IOC_ALLOW_GUESTS, NULL);
}

static inline int wrapfd_prohibit_guests(int wrapfd)
{
	return ioctl(wrapfd, WRAPFD_DEV_IOC_PROHIBIT_GUESTS, NULL);
}

static inline int wrapfd_add_monitors(int dev_fd, struct wrapfd_add_monitor *arr,
				      __s64 *results, __u64 len)
{
	struct wrapfd_add_monitors add_monitors = {
		.monitors = {
			.len = len,
			.arr = (__u64)arr,
			.results = (__u64)results,
		},
	};

	return ioctl(dev_fd, WRAPFD_DEV_IOC_ADD_MONITOR, &add_monitors);
}

static inline int wrapfd_del_monitors(int dev_fd, struct wrapfd_del_monitor *arr,
				      __s64 *results, __u64 len)
{
	struct wrapfd_del_monitors del_monitors = {
		.monitors = {
			.len = len,
			.arr = (__u64)arr,
			.results = (__u64)results,
		},
	};

	return ioctl(dev_fd, WRAPFD_DEV_IOC_DEL_MONITOR, &del_monitors);
}

static inline int wrapfd_query_events(int dev_fd, struct wrapfd_event *arr,
				      __u64 len, __u64 *count)
{
	struct wrapfd_events events = {
		.len = len,
		.arr = (__u64)arr,
	};
	int ret;

	ret = ioctl(dev_fd, WRAPFD_DEV_IOC_QUERY_EVENTS, &events);
	if (!ret && count)
		*count = events.count;

	return ret;
}

/* test utility functions */
static int dmabuf_heap_alloc(int heap_fd, size_t len, int fd_flags)
{
	struct dma_heap_allocation_data data = {
		.len = len,
		.fd = 0,
		.fd_flags = fd_flags | O_CLOEXEC,
		.heap_flags = 0,
	};
	int ret = ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data);

	return ret < 0 ? ret : data.fd;
}

static int dmabuf_sync(int dmabuf_fd, bool start, int access_type)
{
	struct dma_buf_sync sync = {
		.flags = (start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | access_type,
	};

	return ioctl(dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync);
}

static int dmabuf_sync_start(int dmabuf_fd, int access_type)
{
	return dmabuf_sync(dmabuf_fd, true, access_type);
}

static int dmabuf_sync_end(int dmabuf_fd, int access_type)
{
	return dmabuf_sync(dmabuf_fd, false, access_type);
}

static void generate_file_content(char *content, size_t size)
{
	srand(time(NULL));
	/* Generate only printable characters in the range of [32, 126] */
	for (size_t i = 0; i < size; i++)
		content[i] = 32 + rand() % 95;
}

FIXTURE(wrapfd_tests)
{
	size_t page_size;
	char *content;
	size_t size;
	int dev_fd;
	int fd;
	int heap_fd;
	int dmabuf_fd;
	int rdonly_dmabuf_fd;
};

FIXTURE_VARIANT(wrapfd_tests)
{
	const char *dma_heap_name;
};

FIXTURE_VARIANT_ADD(wrapfd_tests, system_heap)
{
	.dma_heap_name = "system",
};

FIXTURE_VARIANT_ADD(wrapfd_tests, cma_heap)
{
	.dma_heap_name = "default_cma_region",
};

static size_t get_file_size(size_t page_size)
{
	size_t min_req_size = 100 * page_size - page_size / 2;
	FILE *min_req_size_fp;

	min_req_size_fp = fopen("/sys/module/wrapfd/parameters/min_bytes_per_req", "r");
	if (!min_req_size_fp)
		return min_req_size;

	if (fscanf(min_req_size_fp, "%zu\n", &min_req_size) != 1)
		goto out;

	/*
	 * Intentionally make the file size large enough so that the driver divides loads into
	 * multiple requests, and make the file size page unaligned if necessary.
	 */
	min_req_size *= 3;
	if (IS_ALIGNED(min_req_size, page_size))
		min_req_size -= page_size / 2;

out:
	fclose(min_req_size_fp);
	return min_req_size;
}

FIXTURE_SETUP(wrapfd_tests)
{
	ssize_t total_wr;
	FILE *ftmp;
	char dma_heap_path[64];

	EXPECT_EQ(getuid(), 0)
		SKIP(return, "Skipping all tests as non-root");

	EXPECT_EQ(access("/dev/wrapfd", F_OK), 0)
		SKIP(return, "Skipping all tests; kernel lacks wrapfd support");

	sprintf(dma_heap_path, "/dev/dma_heap/%s", variant->dma_heap_name);
	self->heap_fd = open(dma_heap_path, O_RDONLY);
	if (self->heap_fd < 0 && errno == ENOENT)
		SKIP(return, "Skipping %s heap tests, as the %s heap is missing",
		     variant->dma_heap_name, variant->dma_heap_name);


	self->page_size = (size_t)sysconf(_SC_PAGESIZE);
	self->size = get_file_size(self->page_size);

	self->dev_fd = open("/dev/wrapfd", O_RDONLY);
	ASSERT_TRUE(self->dev_fd >= 0);

	/* Prepare random content buffer */
	self->content = malloc(self->size);
	generate_file_content(self->content, self->size);

	/* Prepare temporary file with the same content */
	ftmp = tmpfile();
	ASSERT_NE(ftmp, NULL);
	self->fd = dup(fileno(ftmp));
	fclose(ftmp);

	total_wr = 0;
	do {
		ssize_t wr = write(self->fd, self->content + total_wr,
				   self->size - total_wr);
		ASSERT_TRUE(wr >= 0);
		total_wr += wr;
	} while (total_wr < self->size);

	self->dmabuf_fd = dmabuf_heap_alloc(self->heap_fd, self->size, O_RDWR);
	ASSERT_GE(self->dmabuf_fd, 0);
	self->rdonly_dmabuf_fd = dmabuf_heap_alloc(self->heap_fd, self->size, O_RDONLY);
	ASSERT_GE(self->rdonly_dmabuf_fd, 0);
}

FIXTURE_TEARDOWN(wrapfd_tests)
{
	close(self->rdonly_dmabuf_fd);
	close(self->dmabuf_fd);
	close(self->fd);
	free(self->content);
	close(self->heap_fd);
	close(self->dev_fd);
}

static int cmp_content(struct __test_metadata *_metadata,
		       FIXTURE_DATA(wrapfd_tests) *self, int wrapfd, unsigned long file_offs,
		       unsigned long buf_offs, unsigned long len)
{
	/* mmap() operates on page aligned offsets and lengths, so handle that here. */
	unsigned long aligned_buf_offs = ALIGN_DOWN(buf_offs, self->page_size);
	unsigned long buf_pg_offs = offset_in_page(buf_offs, self->page_size);
	unsigned long aligned_len = ALIGN(buf_offs + len, self->page_size) - aligned_buf_offs;
	char *ptr;
	int ret;

	ptr = mmap(NULL, aligned_len, PROT_READ, MAP_SHARED, wrapfd, aligned_buf_offs);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_EQ(dmabuf_sync_start(wrapfd, DMA_BUF_SYNC_READ), 0);
	ret = memcmp(self->content + file_offs, ptr + buf_pg_offs, len);
	ASSERT_EQ(dmabuf_sync_end(wrapfd, DMA_BUF_SYNC_READ), 0);
	ASSERT_EQ(munmap(ptr, aligned_len), 0);

	return ret;
}

static void clear_content(struct __test_metadata *_metadata,
			  FIXTURE_DATA(wrapfd_tests) *self, int wrapfd)
{
	char *ptr;

	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_EQ(dmabuf_sync_start(wrapfd, DMA_BUF_SYNC_WRITE), 0);
	memset(ptr, 0, self->size);
	ASSERT_EQ(dmabuf_sync_end(wrapfd, DMA_BUF_SYNC_WRITE), 0);
	ASSERT_EQ(munmap(ptr, self->size), 0);
}

static bool is_content_clear(struct __test_metadata *_metadata,
		       FIXTURE_DATA(wrapfd_tests) *self, int wrapfd,
		       unsigned long buf_offs, unsigned long len)
{
	/* mmap() operates on page aligned offsets and lengths, so handle that here. */
	unsigned long aligned_buf_offs = ALIGN_DOWN(buf_offs, self->page_size);
	unsigned long buf_pg_offs = offset_in_page(buf_offs, self->page_size);
	unsigned long aligned_len = ALIGN(buf_offs + len, self->page_size) - aligned_buf_offs;
	unsigned long i = 0;
	char *ptr;

	ptr = mmap(NULL, aligned_len, PROT_READ, MAP_SHARED, wrapfd, aligned_buf_offs);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_EQ(dmabuf_sync_start(wrapfd, DMA_BUF_SYNC_READ), 0);
	while (i < len && ptr[buf_pg_offs + i] == 0)
		i++;
	ASSERT_EQ(dmabuf_sync_end(wrapfd, DMA_BUF_SYNC_READ), 0);
	ASSERT_EQ(munmap(ptr, aligned_len), 0);

	return i == len;
}

/* Returns @ret, or -errno if @ret is negative. @ret may be of any signed integer type. */
#define ret_or_errno(ret) ({ \
	__typeof__(ret) __ret = (ret); \
	__ret < 0 ? (__typeof__(ret))-errno : __ret; \
})

/* Returns the WRAPFD_CONTENT_* state of @wrapfd, or -errno. */
static int state_of(int wrapfd)
{
	unsigned int state;

	return wrapfd_get_state(wrapfd, &state) ? -errno : (int)state;
}

/* Maps @fd read-only and unmaps it again. Returns 0, or the -errno of mmap(). */
static int try_map(int fd, size_t len)
{
	void *ptr = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);

	if (ptr == MAP_FAILED)
		return -errno;
	munmap(ptr, len);
	return 0;
}

/*
 * A forked worker process. worker_start() returns 0 in the worker and the worker's pid in the
 * test process, like fork().
 *
 * The two pipes form a lockstep handshake: the worker announces a state with worker_ready() and
 * waits in worker_wait_go(); the test process waits for it with worker_wait_ready() and lets it
 * continue with worker_go(). Workers report failures through EXPECT_*() only, which records them
 * in the shared test metadata: an ASSERT_*() in a worker would run the fixture teardown there.
 * While a worker waits in worker_wait_go(), the test process checks with EXPECT_*() too, so that
 * a failed check still lets the worker go and be joined.
 */
struct worker {
	pid_t pid;
	int ready_fd;	/* worker: write end; test process: read end */
	int go_fd;	/* worker: read end; test process: write end */
};

static pid_t worker_start(struct __test_metadata *_metadata, struct worker *wk)
{
	int ready[2], go[2];

	/* A write to a dead worker's pipe should fail the check, not kill the test. */
	signal(SIGPIPE, SIG_IGN);
	ASSERT_EQ(0, pipe2(ready, O_CLOEXEC));
	ASSERT_EQ(0, pipe2(go, O_CLOEXEC));
	fflush(NULL);
	wk->pid = fork();
	ASSERT_LE(0, wk->pid);
	if (!wk->pid) {
		close(ready[0]);
		close(go[1]);
		wk->ready_fd = ready[1];
		wk->go_fd = go[0];
		return 0;
	}
	close(ready[1]);
	close(go[0]);
	wk->ready_fd = ready[0];
	wk->go_fd = go[1];
	return wk->pid;
}

static void worker_ready(struct worker *wk)
{
	char c = 0;

	if (write(wk->ready_fd, &c, 1) != 1)
		_exit(1);
}

static void worker_wait_go(struct worker *wk)
{
	char c;

	if (read(wk->go_fd, &c, 1) != 1)
		_exit(1);
}

/*
 * Ends the worker. Called from the handler of a failed EXPECT_*(), it must clear the shared
 * trigger that the handler loop would otherwise reset, or the test process's next ASSERT_*()
 * would abort.
 */
static void __attribute__((noreturn)) worker_exit(struct __test_metadata *_metadata)
{
	_metadata->trigger = 0;
	_exit(0);
}

static void worker_wait_ready(struct __test_metadata *_metadata, struct worker *wk)
{
	char c;

	ASSERT_EQ(1, read(wk->ready_fd, &c, 1))
		TH_LOG("worker %d exited before it was ready", wk->pid);
}

static void worker_go(struct __test_metadata *_metadata, struct worker *wk)
{
	char c = 0;

	ASSERT_EQ(1, write(wk->go_fd, &c, 1));
}

/* Reaps the worker and checks that it exited normally. */
static void worker_join(struct __test_metadata *_metadata, struct worker *wk)
{
	int status;

	close(wk->ready_fd);
	close(wk->go_fd);
	ASSERT_EQ(wk->pid, waitpid(wk->pid, &status, 0));
	ASSERT_TRUE(WIFEXITED(status) && !WEXITSTATUS(status))
		TH_LOG("worker %d ended with status 0x%x", wk->pid, status);
}

TEST_F(wrapfd_tests, wrap)
{
	int wrapfd;
	struct stat sb;

	/* Get state of a non-wrapped fd */
	ASSERT_TRUE(wrapfd_get_state(self->dmabuf_fd, NULL) &&
		    errno == ENOTTY);
	ASSERT_TRUE(wrapfd_get_state(self->dev_fd, NULL) &&
		    errno == ENOTTY);

	/* Wrap and get state of a wrapped fd */
	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_get_state(wrapfd, NULL), 0);

	/* Ensure that the size of the wrapfd matches the size of the underlying buffer. */
	ASSERT_EQ(fstat(wrapfd, &sb), 0);
	ASSERT_EQ(sb.st_size, ALIGN(self->size, self->page_size));

	close(wrapfd);
}

TEST_F(wrapfd_tests, wrap_cow_mappings)
{
	int wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);

	ASSERT_GE(wrapfd, 0);

	/* Ensure that the driver rejects any COW mappings. */
	ASSERT_EQ(mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_PRIVATE, wrapfd, 0),
		  MAP_FAILED);
	ASSERT_EQ(errno, EINVAL);
	ASSERT_EQ(mmap(NULL, self->size, PROT_READ, MAP_PRIVATE, wrapfd, 0), MAP_FAILED);
	ASSERT_EQ(errno, EINVAL);

	close(wrapfd);
}

TEST_F(wrapfd_tests, wrap_rdonly_file)
{
	int wrapfd;
	unsigned int state;

	/* Wrapping a read-only file in a read/write wrap should fail. */
	wrapfd = wrapfd_wrap(self->dev_fd, self->rdonly_dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LT(wrapfd, 0);
	ASSERT_EQ(errno, EACCES);

	wrapfd = wrapfd_wrap(self->dev_fd, self->rdonly_dmabuf_fd, PROT_READ);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_get_state(wrapfd, &state), 0);
	ASSERT_EQ(state, WRAPFD_CONTENT_RDONLY);

	close(wrapfd);
}

static const void *memchr_inv(const void *start, int c, size_t bytes)
{
	const char *src = start;
	char val = c;
	int i;

	for (i = 0; i < bytes; i++)
		if (src[i] != val)
			return &src[i];

	return NULL;
}

static int poison_region(int wrapfd, void *start, int poison, size_t bytes)
{
	int ret = dmabuf_sync_start(wrapfd, DMA_BUF_SYNC_WRITE);

	if (ret)
		return ret;

	memset(start, poison, bytes);

	return dmabuf_sync_end(wrapfd, DMA_BUF_SYNC_WRITE);
}

static int verify_region_poison(int wrapfd, void *start, int poison, size_t bytes)
{
	int ret = dmabuf_sync_start(wrapfd, DMA_BUF_SYNC_READ);
	bool poisoned;

	if (ret)
		return ret;

	poisoned = memchr_inv(start, poison, bytes) == NULL;

	ret = dmabuf_sync_end(wrapfd, DMA_BUF_SYNC_READ);
	if (ret)
		return ret;

	return poisoned ? 0 : -1;
}

static int load_and_cmp(struct __test_metadata *_metadata, FIXTURE_DATA(wrapfd_tests) *self,
			int wrapfd, unsigned long file_offs, unsigned long buf_offs,
			unsigned long len)
{
	const char poison = 0xaa;
	int ret;
	char *head_ptr = NULL;
	unsigned long tail_len, tail_aligned_offset, tail_map_len;
	char *tail_page_ptr = NULL;
	char *tail_ptr = NULL;

	clear_content(_metadata, self, wrapfd);

	ret = cmp_content(_metadata, self, wrapfd, 0, 0, self->size);
	EXPECT_NE(ret, 0)
		return ret;

	if (buf_offs) {
		head_ptr = mmap(NULL, buf_offs, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd, 0);
		EXPECT_NE(head_ptr, MAP_FAILED)
			return -1;

		ret = poison_region(wrapfd, head_ptr, poison, buf_offs);
		EXPECT_EQ(ret, 0)
			goto out_unmap_head;
	}

	if ((buf_offs + len) < self->size) {
		tail_len = self->size - buf_offs - len;
		tail_aligned_offset = ALIGN_DOWN(buf_offs + len, self->page_size);
		tail_map_len = self->size - tail_aligned_offset;
		tail_page_ptr = mmap(NULL, tail_map_len, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd,
				     tail_aligned_offset);
		EXPECT_NE(tail_page_ptr, MAP_FAILED) {
			ret = -1;
			goto out_unmap_head;
		}

		tail_ptr = tail_page_ptr + offset_in_page(buf_offs + len, self->page_size);
		ret = poison_region(wrapfd, tail_ptr, poison, tail_len);
		EXPECT_EQ(ret, 0)
			goto out_unmap_tail;
	}

	ret = wrapfd_load(wrapfd, self->fd, file_offs, buf_offs, len);
	EXPECT_EQ(ret, 0)
		goto out_unmap_tail;

	if (head_ptr) {
		ret = verify_region_poison(wrapfd, head_ptr, poison, buf_offs);
		EXPECT_EQ(ret, 0)
			goto out_unmap_tail;
	}

	ret = cmp_content(_metadata, self, wrapfd, file_offs, buf_offs, len);
	EXPECT_EQ(ret, 0)
		goto out_unmap_tail;

	if (tail_ptr) {
		ret = verify_region_poison(wrapfd, tail_ptr, poison, tail_len);
		EXPECT_EQ(ret, 0);
	}

out_unmap_tail:
	if (tail_page_ptr)
		EXPECT_EQ(munmap(tail_page_ptr, tail_map_len), 0);
out_unmap_head:
	if (head_ptr)
		EXPECT_EQ(munmap(head_ptr, buf_offs), 0);
	return ret;
}

static int __test_loads(struct __test_metadata *_metadata,
			FIXTURE_DATA(wrapfd_tests) *self, int wrapfd)
{
	int ret;

	/* Test a sub-page load and ensure only the requested part was written to. */
	ret = load_and_cmp(_metadata, self, wrapfd, 0, 0, self->page_size / 2);
	EXPECT_EQ(ret, 0)
		return ret;

	ret = load_and_cmp(_metadata, self, wrapfd, self->page_size / 2, 0, self->page_size / 2);
	EXPECT_EQ(ret, 0)
		return ret;

	/* Test tiny read at random offsets. */
	ret = load_and_cmp(_metadata, self, wrapfd, 100, 0, 50);
	EXPECT_EQ(ret, 0)
		return ret;

	/* Cross a page boundary in the file and then in the buffer. */
	ret = load_and_cmp(_metadata, self, wrapfd, self->page_size - 1, 0, self->page_size);
	EXPECT_EQ(ret, 0)
		return ret;

	ret = load_and_cmp(_metadata, self, wrapfd, 0, self->page_size - 1, self->page_size);
	EXPECT_EQ(ret, 0)
		return ret;

	/*
	 * Start bounce buffer, large O_DIRECT read and memmove() logic along with end bounce
	 * buffer.
	 */
	ret = load_and_cmp(_metadata, self, wrapfd, self->page_size / 2, self->page_size / 4,
			   self->page_size * 3);
	EXPECT_EQ(ret, 0)
		return ret;

	/* Test logic for fitting everything within the first bounce page. */
	ret = load_and_cmp(_metadata, self, wrapfd, self->page_size / 2, self->page_size / 2,
			   self->page_size / 2);
	EXPECT_EQ(ret, 0)
		return ret;

	ret = load_and_cmp(_metadata, self, wrapfd, self->page_size, self->page_size,
			   self->size - self->page_size);
	EXPECT_EQ(ret, 0)
		return ret;

	/*
	 * Test logic to use a bounce buffer at the start and end with a large enough request
	 * that gets split into multiple sub-requests.
	 */
	ret = load_and_cmp(_metadata, self, wrapfd, self->page_size / 2, self->page_size / 2,
			   self->size - (self->page_size / 2));
	EXPECT_EQ(ret, 0)
		return ret;

	/*
	 * Test logic to use a bounce buffer at the start and end with 2 bounce buffers at the end.
	 *
	 * 2 bounce buffers get allocated because after accounting for the start buffer, the
	 * remaining length to be copied at the proper offset crosses a page boundary.
	 */
	ret = load_and_cmp(_metadata, self, wrapfd, self->page_size - 1, 0, self->page_size + 4);
	EXPECT_EQ(ret, 0)
		return ret;

	/*
	 * Test a multi-request unaligned load where the final sub-request starts at the second
	 * tail bounce page, past the end of the direct I/O segment.
	 */
	ret = load_and_cmp(_metadata, self, wrapfd, self->page_size / 4, self->page_size / 2,
			   ALIGN(self->size / 3, self->page_size));
	EXPECT_EQ(ret, 0)
		return ret;

	ret = load_and_cmp(_metadata, self, wrapfd, 0, 0, self->size);
	EXPECT_EQ(ret, 0);

	return ret;
}

TEST_F(wrapfd_tests, load_mapped)
{
	int wrapfd;
	char *ptr;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	/* Loading should still work while a buffer is mapped. */
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);

	ASSERT_EQ(__test_loads(_metadata, self, wrapfd), 0);

	ASSERT_EQ(munmap(ptr, self->size), 0);

	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);
	close(wrapfd);
}

TEST_F(wrapfd_tests, load_unmapped)
{
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	ASSERT_EQ(__test_loads(_metadata, self, wrapfd), 0);

	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);
	close(wrapfd);
}

static int __test_not_owned_usage(int wrapfd, int fd, size_t size, bool has_other_owner)
{
	void *buf;
	int ret, wrapfd2;

	/*
	 * If another process owns a buffer, then the current process cannot use it, so it
	 * cannot use load, lseek, map, or use a passthrough ioctl() on it.
	 */
	ret = wrapfd_load(wrapfd, fd, 0, 0, size);
	if (has_other_owner && (ret != -1 || errno != EBUSY))
		return EXIT_FAILURE;

	if (!has_other_owner && ret)
		return EXIT_FAILURE;

	ret = lseek(wrapfd, 0, SEEK_END);
	if (has_other_owner && (ret != -1 || errno != EBUSY))
		return EXIT_FAILURE;

	if (!has_other_owner && (ret != ALIGN(size, getpagesize())))
		return EXIT_FAILURE;

	ret = lseek(wrapfd, 0, SEEK_SET);
	if (has_other_owner && (ret != -1 || errno != EBUSY))
		return EXIT_FAILURE;

	if (!has_other_owner && ret)
		return EXIT_FAILURE;

	ret = ioctl(wrapfd, DMA_BUF_SET_NAME, "test_dmabuf");
	if (has_other_owner && (ret != -1 || errno != EBUSY))
		return EXIT_FAILURE;

	if (!has_other_owner && ret)
		return EXIT_FAILURE;

	buf = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd, 0);
	if (has_other_owner) {
		if (buf != MAP_FAILED) {
			munmap(buf, size);
			return EXIT_FAILURE;
		}

		if (errno != EBUSY)
			return EXIT_FAILURE;
	} else {
		if (buf == MAP_FAILED)
			return EXIT_FAILURE;

		munmap(buf, size);
	}

	ret = wrapfd_acquire_ownership(wrapfd);
	if (has_other_owner && (ret != -1 || errno != EBUSY))
		return EXIT_FAILURE;

	if (has_other_owner) {
		if (wrapfd_release_ownership(wrapfd) != -1 || errno != EBUSY)
			return EXIT_FAILURE;

		if (wrapfd_allow_guests(wrapfd) != -1 || errno != EBUSY)
			return EXIT_FAILURE;

		if (wrapfd_prohibit_guests(wrapfd) != -1 || errno != EBUSY)
			return EXIT_FAILURE;

		wrapfd2 = wrapfd_rewrap(wrapfd, PROT_READ | PROT_WRITE);

		if (wrapfd2 != -1) {
			close(wrapfd2);
			return EXIT_FAILURE;
		}

		if (errno != EBUSY)
			return EXIT_FAILURE;

		if (wrapfd_empty(wrapfd) != -1 || errno != EBUSY)
			return EXIT_FAILURE;
	}

	return EXIT_SUCCESS;
}

TEST_F(wrapfd_tests, not_owned_usage)
{
	int wrapfd, status;
	pid_t pid;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	/*
	 * load, lseek, etc should not work in the context of the child process, since it is owned
	 * by another process (the parent).
	 */
	pid = fork();
	ASSERT_FALSE(pid < 0);
	if (pid == 0) {
		status = __test_not_owned_usage(wrapfd, self->fd, self->size, true);
		close(wrapfd);
		exit(status);
	} else {
		ASSERT_NE(wait(&status), -1);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), 0);
	}
	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);

	/* Now run the tests while the buffer is unowned; load, lseek, etc should all work. */
	pid = fork();
	ASSERT_FALSE(pid < 0);
	if (pid == 0) {
		status = __test_not_owned_usage(wrapfd, self->fd, self->size, false);
		close(wrapfd);
		exit(status);
	} else {
		ASSERT_NE(wait(&status), -1);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), 0);
	}
	close(wrapfd);
}

TEST_F(wrapfd_tests, load_rdonly_file)
{
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->rdonly_dmabuf_fd, PROT_READ);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	ASSERT_TRUE(wrapfd_load(wrapfd, self->fd, 0, 0, self->size) < 0 && errno == EACCES);

	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);
	close(wrapfd);
}

TEST_F(wrapfd_tests, wrap_rdonly)
{
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_load(wrapfd, self->fd, 0, 0, self->size), 0);
	close(wrapfd);

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ);
	ASSERT_TRUE(wrapfd >= 0);

	/* Check content of the buffer */
	ASSERT_EQ(cmp_content(_metadata, self, wrapfd, 0, 0, self->size), 0);

	/* Try mapping as writable */
	ASSERT_EQ(mmap(NULL, self->size, PROT_READ | PROT_WRITE,
		       MAP_SHARED, wrapfd, 0), MAP_FAILED);
	ASSERT_EQ(errno, EACCES);

	close(wrapfd);
}

TEST_F(wrapfd_tests, wrap_rdwr)
{
	int wrapfd;
	char *ptr;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_load(wrapfd, self->fd, 0, 0, self->size), 0);

	/* Check content of the buffer before modification */
	ASSERT_EQ(cmp_content(_metadata, self, wrapfd, 0, 0, self->size), 0);

	/* Modify buffer content */
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_EQ(dmabuf_sync_start(wrapfd, DMA_BUF_SYNC_RW), 0);
	ptr[0]++;

	/* Check content of the buffer after modification */
	ASSERT_NE(cmp_content(_metadata, self, wrapfd, 0, 0, self->size), 0);

	/* Restore buffer content */
	ptr[0]--;
	ASSERT_EQ(dmabuf_sync_end(wrapfd, DMA_BUF_SYNC_RW), 0);


	/* Confirm the final content */
	ASSERT_EQ(cmp_content(_metadata, self, wrapfd, 0, 0, self->size), 0);

	ASSERT_EQ(munmap(ptr, self->size), 0);

	close(wrapfd);
}

static int get_vma_prot(void *addr, int *prot)
{
	unsigned long target = (unsigned long)addr;
	unsigned long start, end;
	char perms[5] = {};
	char *line = NULL;
	size_t len = 0;
	int ret = -ENOENT;
	FILE *fp;

	fp = fopen("/proc/self/maps", "r");
	if (!fp)
		return -errno;

	while (getline(&line, &len, fp) != -1) {
		if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) != 3)
			continue;

		if (target >= start && target < end) {
			*prot = 0;
			if (perms[0] == 'r')
				*prot |= PROT_READ;
			if (perms[1] == 'w')
				*prot |= PROT_WRITE;
			if (perms[2] == 'x')
				*prot |= PROT_EXEC;
			ret = 0;
			break;
		}
	}

	free(line);
	fclose(fp);
	return ret;
}

static const int exec_prots[] = {
	PROT_EXEC,
	PROT_READ | PROT_EXEC,
	PROT_WRITE | PROT_EXEC,
	PROT_READ | PROT_WRITE | PROT_EXEC,
};

static void __test_mprotect_noexec(struct __test_metadata *_metadata,
				   FIXTURE_DATA(wrapfd_tests) *self,
				   int wrapfd)
{
	int prot = PROT_NONE;
	void *ptr;
	size_t i;

	ptr = mmap(NULL, self->size, PROT_READ, MAP_SHARED, wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);

	ASSERT_EQ(get_vma_prot(ptr, &prot), 0);
	ASSERT_EQ(prot, PROT_READ);

	/* Ensure VM_MAYEXEC is cleared so mprotect() cannot make the mapping executable. */
	for (i = 0; i < ARRAY_SIZE(exec_prots); i++) {
		ASSERT_EQ(mprotect(ptr, self->size, exec_prots[i]), -1);
		ASSERT_EQ(errno, EACCES);
	}

	ASSERT_EQ(munmap(ptr, self->size), 0);
}

TEST_F(wrapfd_tests, wrap_exec)
{
	int wrapfd, orig_pers;
	void *ptr;
	size_t i;

	/* Ensure no combination of PROT_EXEC is deemed valid. */
	for (i = 0; i < ARRAY_SIZE(exec_prots); i++) {
		wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, exec_prots[i]);
		ASSERT_LT(wrapfd, 0);
		ASSERT_EQ(errno, EINVAL);
	}

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_GE(wrapfd, 0);

	/* Per personality(2), 0xffffffff retrieves the current personality without changing it. */
	orig_pers = personality(0xffffffffU);
	ASSERT_NE(orig_pers, -1);

	/* Clear READ_IMPLIES_EXEC to ensure a normal personality. */
	ASSERT_NE(personality((unsigned int)orig_pers & ~READ_IMPLIES_EXEC), -1);

	/* Ensure wrapfd cannot be mapped as executable under a normal personality. */
	for (i = 0; i < ARRAY_SIZE(exec_prots); i++) {
		ptr = mmap(NULL, self->size, exec_prots[i], MAP_SHARED, wrapfd, 0);
		ASSERT_EQ(ptr, MAP_FAILED);
		ASSERT_EQ(errno, EPERM);
	}

	/* Ensure non-executable mappings cannot be upgraded via mprotect(). */
	__test_mprotect_noexec(_metadata, self, wrapfd);

	/*
	 * Under READ_IMPLIES_EXEC, readable mappings must succeed without execute permissions
	 * and remain non-upgradable via mprotect(), while explicit PROT_EXEC without PROT_READ
	 * must still fail with EPERM.
	 */
	ASSERT_NE(personality((unsigned int)orig_pers | READ_IMPLIES_EXEC), -1);

	ptr = mmap(NULL, self->size, PROT_EXEC, MAP_SHARED, wrapfd, 0);
	ASSERT_EQ(ptr, MAP_FAILED);
	ASSERT_EQ(errno, EPERM);

	ptr = mmap(NULL, self->size, PROT_WRITE | PROT_EXEC, MAP_SHARED, wrapfd, 0);
	ASSERT_EQ(ptr, MAP_FAILED);
	ASSERT_EQ(errno, EPERM);

	__test_mprotect_noexec(_metadata, self, wrapfd);

	ASSERT_NE(personality((unsigned int)orig_pers), -1);
	close(wrapfd);
}

/* Bionic's implementation of libc does not have a wrapper for remap_file_pages(). */
#ifdef __ANDROID__
static int remap_file_pages(void *addr, size_t size, int prot, size_t pgoff, int flags)
{
	return syscall(__NR_remap_file_pages, addr, size, prot, pgoff, flags);
}
#endif

TEST_F(wrapfd_tests, remap_file_pages)
{
	int wrapfd;
	char *ptr;

	/* remap_file_pages() on the content should succeed */
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   self->dmabuf_fd, 0);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_EQ(remap_file_pages(ptr, self->page_size, 0, 1, 0), 0);
	ASSERT_EQ(munmap(ptr, self->size), 0);

	/* remap_file_pages() on the wrapfd should fail with EINVAL error */
	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);

	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_EQ(remap_file_pages(ptr, self->page_size, 0, 1, 0), -1);
	ASSERT_EQ(errno, EINVAL);
	ASSERT_EQ(munmap(ptr, self->size), 0);

	close(wrapfd);
}

TEST_F(wrapfd_tests, wrap_remap)
{
	char *ptr, *new_ptr;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_load(wrapfd, self->fd, 0, 0, self->size), 0);

	/* Check content of the buffer before modification */
	ASSERT_EQ(cmp_content(_metadata, self, wrapfd, 0, 0, self->size), 0);

	/* Modify buffer content */
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);

	/* Remap to a new address */
	new_ptr = mremap(ptr, self->size, self->size, MREMAP_MAYMOVE);
	ASSERT_NE(new_ptr, MAP_FAILED);
	ASSERT_EQ(memcmp(self->content, new_ptr, self->size), 0);
	ptr = new_ptr;

	/* Resize the mapping */
	new_ptr = mremap(ptr, self->size, self->size / 2, MREMAP_MAYMOVE);
	ASSERT_NE(new_ptr, MAP_FAILED);
	ASSERT_EQ(memcmp(self->content, new_ptr, self->size / 2), 0);
	ptr = new_ptr;
	ASSERT_EQ(munmap(ptr, self->size / 2), 0);

	close(wrapfd);
}

static int proc_find_mapping(unsigned long start, size_t size, bool *mapping_found)
{
	const size_t page_size = getpagesize();
	const unsigned long aligned_start = ALIGN_DOWN(start, page_size);
	const unsigned long aligned_end = ALIGN(start + size, page_size);
	const size_t aligned_len = aligned_end - aligned_start;
	unsigned char *vec = malloc((aligned_len / page_size) * sizeof(*vec));
	int ret;

	if (!vec)
		return -1;

	ret = mincore((void *)aligned_start, aligned_len, vec);
	free(vec);
	if (!ret) {
		*mapping_found = true;
		return 0;
	}

	/* mincore() fails with ENOMEM given an unmapped address range. */
	if (errno == ENOMEM) {
		*mapping_found = false;
		return 0;
	}

	return -1;
}

TEST_F(wrapfd_tests, wrap_fork)
{
	int wrapfd, status;
	char *ptr;
	pid_t pid;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_load(wrapfd, self->fd, 0, 0, self->size), 0);

	/* Check content of the buffer before modification */
	ASSERT_EQ(cmp_content(_metadata, self, wrapfd, 0, 0, self->size), 0);

	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);

	/* Ensure that the mapping is not inherited */
	pid = fork();
	ASSERT_FALSE(pid < 0);
	if (pid == 0) {
		bool mapping_found;

		if (proc_find_mapping((unsigned long)ptr, self->size, &mapping_found) < 0)
			status = EXIT_FAILURE;
		else
			status = mapping_found ? EXIT_FAILURE : EXIT_SUCCESS;

		close(wrapfd);
		exit(status);
	} else {
		ASSERT_NE(wait(&status), -1);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), 0);
	}

	pid = fork();
	ASSERT_FALSE(pid < 0);
	if (pid == 0) {
		ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd, 0);
		ASSERT_NE(ptr, MAP_FAILED);

		/* Check the content from the child */
		ASSERT_EQ(dmabuf_sync_start(wrapfd, DMA_BUF_SYNC_READ), 0);
		ASSERT_EQ(memcmp(self->content, ptr, self->size), 0);
		ASSERT_EQ(dmabuf_sync_end(wrapfd, DMA_BUF_SYNC_READ), 0);
		ASSERT_EQ(munmap(ptr, self->size), 0);
		close(wrapfd);
		exit(EXIT_SUCCESS);
	} else {
		ASSERT_NE(wait(&status), -1);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), 0);
	}

	ASSERT_EQ(munmap(ptr, self->size), 0);

	close(wrapfd);
}

TEST_F(wrapfd_tests, dup)
{
	int wrapfd, wrapfd2;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_load(wrapfd, self->fd, 0, 0, self->size), 0);
	close(wrapfd);

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ);
	ASSERT_TRUE(wrapfd >= 0);

	wrapfd2 = dup(wrapfd);
	ASSERT_TRUE(wrapfd2 >= 0);

	/* Check content of the buffer using both fds */
	ASSERT_EQ(cmp_content(_metadata, self, wrapfd, 0, 0, self->size), 0);
	ASSERT_EQ(cmp_content(_metadata, self, wrapfd2, 0, 0, self->size), 0);

	close(wrapfd2);
	close(wrapfd);
}

TEST_F(wrapfd_tests, owner)
{
	struct worker wk;
	int wrapfd;
	char *ptr;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ);
	ASSERT_TRUE(wrapfd >= 0);

	/* Try taking ownership while another process maps the wrapfd */
	if (!worker_start(_metadata, &wk)) {
		ptr = mmap(NULL, self->size, PROT_READ, MAP_SHARED, wrapfd, 0);
		EXPECT_NE(ptr, MAP_FAILED)
			worker_exit(_metadata);
		worker_ready(&wk);
		worker_wait_go(&wk);
		munmap(ptr, self->size);
		worker_exit(_metadata);
	}
	worker_wait_ready(_metadata, &wk);
	EXPECT_TRUE(wrapfd_acquire_ownership(wrapfd) && errno == EINVAL);
	worker_go(_metadata, &wk);
	worker_join(_metadata, &wk);

	/* The EINVAL came from the other process's mapping */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);
	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);

	/* Try taking ownership of a mapped wrapfd */
	ptr = mmap(NULL, self->size, PROT_READ, MAP_SHARED | MAP_POPULATE,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_TRUE(wrapfd_acquire_ownership(wrapfd) && errno == EINVAL);
	ASSERT_EQ(munmap(ptr, self->size), 0);

	/* Take ownership of an unmapped wrapfd */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	/* Map owned wrapfd */
	ptr = mmap(NULL, self->size, PROT_READ, MAP_SHARED | MAP_POPULATE,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);

	/*
	 * Try releasing ownership while still mapped. This should work, as the content being used
	 * does not mean that we cannot release our ownership of it. If we do, the buffer is unowned
	 * and in-use, which is a legal state for a wrapped buffer to be in.
	 */
	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);
	ASSERT_EQ(munmap(ptr, self->size), 0);

	/* We should not be able to release ownership of a wrap we do not own. */
	ASSERT_TRUE(wrapfd_release_ownership(wrapfd) && errno == EBUSY);
	close(wrapfd);
}

TEST_F(wrapfd_tests, rewrap)
{
	int wrapfd, wrapfd2, wrapfd3;
	unsigned int state;
	char *ptr;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_load(wrapfd, self->fd, 0, 0, self->size), 0);
	close(wrapfd);

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ);
	ASSERT_TRUE(wrapfd >= 0);

	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_RDONLY);

	/* Try rewrapping unowned buffer */
	wrapfd2 = wrapfd_rewrap(wrapfd, PROT_WRITE);
	ASSERT_TRUE(wrapfd2 < 0 && errno == EBUSY);

	/* Take buffer ownership */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	/* Try rewrapping a mapped buffer */
	ptr = mmap(NULL, self->size, PROT_READ, MAP_SHARED | MAP_POPULATE,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);
	wrapfd2 = wrapfd_rewrap(wrapfd, PROT_WRITE);
	ASSERT_TRUE(wrapfd2 < 0 && errno == EINVAL);
	ASSERT_EQ(munmap(ptr, self->size), 0);

	/* Rewrap the buffer to writable */
	wrapfd2 = wrapfd_rewrap(wrapfd, PROT_WRITE);
	ASSERT_TRUE(wrapfd2 >= 0);

	/* Check the states of the new and original buffers */
	ASSERT_TRUE(wrapfd_get_state(wrapfd2, &state) == 0 &&
		    state == WRAPFD_CONTENT_RDWR);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_EMPTY);

	/*
	 * Check rewrapped content which should be cleared
	 * by the wrapfd driver
	 */
	ASSERT_EQ(is_content_clear(_metadata, self, wrapfd2,
				   0, self->size), true);

	/* The rewrapped buffer keeps its size */
	ASSERT_EQ(lseek(wrapfd2, 0, SEEK_END), lseek(self->dmabuf_fd, 0, SEEK_END));

	/* Take ownership of the rewrapped buffer */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd2), 0);
	ASSERT_EQ(wrapfd_load(wrapfd2, self->fd, 0, 0, self->size), 0);

	/* Ensure re-wrapping a buffer as PROT_EXEC fails. */
	ASSERT_LT(wrapfd_rewrap(wrapfd2, PROT_READ | PROT_EXEC), 0);
	ASSERT_EQ(errno, EINVAL);

	/* Convert back to read-only */
	wrapfd3 = wrapfd_rewrap(wrapfd2, PROT_READ);
	ASSERT_TRUE(wrapfd3 >= 0);
	ASSERT_TRUE(wrapfd_get_state(wrapfd3, &state) == 0 &&
		    state == WRAPFD_CONTENT_RDONLY);
	ASSERT_TRUE(wrapfd_get_state(wrapfd2, &state) == 0 &&
		    state == WRAPFD_CONTENT_EMPTY);

	/* Try mapping as writable */
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd3, 0);
	ASSERT_TRUE(ptr == MAP_FAILED && errno == EACCES);

	/*
	 * Check rewrapped content which should be cleared
	 * by the wrapfd driver
	 */
	ASSERT_EQ(is_content_clear(_metadata, self, wrapfd3,
				   0, self->size), true);

	/* Try mapping the original empty wrap file */
	ptr = mmap(NULL, self->size, PROT_READ, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_TRUE(ptr == MAP_FAILED && errno == ENOENT);

	/* Release ownership of the buffers */
	ASSERT_EQ(wrapfd_release_ownership(wrapfd2), 0);
	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);

	close(wrapfd3);
	close(wrapfd2);
	close(wrapfd);
}

TEST_F(wrapfd_tests, rewrap_rdonly_file)
{
	int wrapfd;
	unsigned int state;
	char *ptr;

	wrapfd = wrapfd_wrap(self->dev_fd, self->rdonly_dmabuf_fd, PROT_READ);
	ASSERT_TRUE(wrapfd >= 0);

	ASSERT_EQ(wrapfd_get_state(wrapfd, &state), 0);
	ASSERT_EQ(state, WRAPFD_CONTENT_RDONLY);

	/* Take buffer ownership */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	/* Rewrapping the buffer as writable should fail. */
	ASSERT_TRUE(wrapfd_rewrap(wrapfd, PROT_WRITE) < 0 && errno == EACCES);

	/* Mapping the buffer as writable should also fail. */
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd, 0);
	ASSERT_TRUE(ptr == MAP_FAILED && errno == EACCES);

	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);

	close(wrapfd);
}

static void __test_rewrap_fail_preserves_writability(struct __test_metadata *_metadata,
						     FIXTURE_DATA(wrapfd_tests) *self,
						     int orig_prot, int new_prot)
{
	const bool orig_writable = !!(orig_prot & PROT_WRITE);
	struct rlimit orig_rlim, no_files;
	int wrapfd, ret, err;
	unsigned int state;
	char *ptr;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, orig_prot);
	ASSERT_GE(wrapfd, 0);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	/*
	 * Lower RLIMIT_NOFILE's soft limit to 0 so rewrap fails to allocate a
	 * new fd after toggling the content's writability.
	 */
	ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &orig_rlim), 0);
	no_files = orig_rlim;
	no_files.rlim_cur = 0;
	ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &no_files), 0);

	ret = wrapfd_rewrap(wrapfd, new_prot);
	err = errno;

	ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &orig_rlim), 0);
	ASSERT_LT(ret, 0);
	ASSERT_EQ(err, EMFILE);

	/* Ensure the wrap's original writability was preserved. */
	ASSERT_EQ(wrapfd_get_state(wrapfd, &state), 0);
	ASSERT_EQ(state, orig_writable ? WRAPFD_CONTENT_RDWR : WRAPFD_CONTENT_RDONLY);

	if (orig_writable) {
		ASSERT_EQ(wrapfd_load(wrapfd, self->fd, 0, 0, self->size), 0);
		ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd, 0);
		ASSERT_NE(ptr, MAP_FAILED);
		ASSERT_EQ(munmap(ptr, self->size), 0);
	} else {
		ASSERT_LT(wrapfd_load(wrapfd, self->fd, 0, 0, self->size), 0);
		ASSERT_EQ(errno, EACCES);
		ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd, 0);
		ASSERT_EQ(ptr, MAP_FAILED);
		ASSERT_EQ(errno, EACCES);
	}

	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);
	close(wrapfd);
}

TEST_F(wrapfd_tests, rewrap_fail_preserves_writability)
{
	/* Rewrap failure when transitioning from RDWR to RDONLY. */
	__test_rewrap_fail_preserves_writability(_metadata, self, PROT_READ | PROT_WRITE,
						 PROT_READ);

	/* Rewrap failure when transitioning from RDONLY to RDWR. */
	__test_rewrap_fail_preserves_writability(_metadata, self, PROT_READ,
						 PROT_READ | PROT_WRITE);
}

TEST_F(wrapfd_tests, repopulate)
{
	size_t large_size = ALIGN(self->size, self->page_size) + self->page_size;
	int heap_fd = self->heap_fd;
	int dmabuf_fd = self->dmabuf_fd;
	int rdonly_dmabuf_fd = self->rdonly_dmabuf_fd;
	struct wrapfd_repopulate repopulate;
	int small_fd, large_fd;
	int wrapfd, wrapfd2;
	unsigned int state;
	struct stat sb;
	int status, flags;
	char *ptr;
	pid_t pid;

	small_fd = dmabuf_heap_alloc(heap_fd, self->page_size, O_RDWR);
	ASSERT_TRUE(small_fd >= 0);
	large_fd = dmabuf_heap_alloc(heap_fd, large_size, O_RDWR);
	ASSERT_TRUE(large_fd >= 0);

	wrapfd = wrapfd_wrap(self->dev_fd, dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);

	/* Repopulate ioctl on non-device file descriptors should fail */
	ASSERT_TRUE(wrapfd_repopulate(-1, wrapfd, dmabuf_fd) < 0 && errno == EBADF);
	ASSERT_TRUE(wrapfd_repopulate(dmabuf_fd, wrapfd, dmabuf_fd) < 0 && errno == ENOTTY);
	ASSERT_TRUE(wrapfd_repopulate(wrapfd, wrapfd, dmabuf_fd) < 0 && errno == ENOTTY);
	ASSERT_TRUE(wrapfd_repopulate(self->fd, wrapfd, dmabuf_fd) < 0 && errno == ENOTTY);

	/* Repopulate with non-wrapfd target file descriptors should fail */
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, -1, dmabuf_fd) < 0 && errno == EBADF);
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, dmabuf_fd, dmabuf_fd) < 0 && errno == EBADF);
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, self->dev_fd, dmabuf_fd) < 0 &&
		    errno == EBADF);
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, self->fd, dmabuf_fd) < 0 &&
		    errno == EBADF);

	/* Invalid ioctl parameters */
	ASSERT_TRUE(ioctl(self->dev_fd, WRAPFD_DEV_IOC_REPOPULATE, NULL) < 0 &&
		    errno == EFAULT);
	repopulate = (struct wrapfd_repopulate){
		.wrapfd = wrapfd,
		.fd = dmabuf_fd,
		.reserved = 1,
	};
	ASSERT_TRUE(ioctl(self->dev_fd, WRAPFD_DEV_IOC_REPOPULATE, &repopulate) < 0 &&
		    errno == EINVAL);

	/* Try repopulating unowned non-empty buffer */
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, wrapfd, dmabuf_fd) < 0 &&
		    errno == EINVAL);

	/* Take buffer ownership */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	/* Try repopulating a mapped buffer */
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, wrapfd, dmabuf_fd) < 0 &&
		    errno == EINVAL);
	ASSERT_EQ(munmap(ptr, self->size), 0);

	/* Try repopulating a non-empty buffer */
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, wrapfd, dmabuf_fd) < 0 &&
		    errno == EINVAL);

	/* Empty the buffer */
	ASSERT_EQ(wrapfd_empty(wrapfd), 0);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_EMPTY);

	/* Non-owner process cannot repopulate an owned empty buffer */
	pid = fork();
	ASSERT_FALSE(pid < 0);
	if (pid == 0) {
		if (wrapfd_repopulate(self->dev_fd, wrapfd, dmabuf_fd) < 0 && errno == EBUSY)
			exit(EXIT_SUCCESS);
		exit(EXIT_FAILURE);
	} else {
		ASSERT_NE(wait(&status), -1);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), 0);
	}

	/* Try repopulating with invalid or incompatible file descriptors */
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, wrapfd, -1) < 0 &&
		    errno == EBADF);
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, wrapfd, self->fd) < 0 &&
		    errno == EINVAL);
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, wrapfd, self->dev_fd) < 0 &&
		    errno == EINVAL);
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, wrapfd, wrapfd) < 0 &&
		    errno == EINVAL);
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, wrapfd, rdonly_dmabuf_fd) < 0 &&
		    errno == EACCES);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_EMPTY);

	/* Verify that the wrap's intended access permissions are still the same when emptied. */
	flags = fcntl(wrapfd, F_GETFL);
	ASSERT_GT(flags, -1);
	ASSERT_EQ(flags & O_ACCMODE, O_RDWR);

	/* Repopulate with a smaller buffer and verify size and bounds and access permissions. */
	ASSERT_EQ(wrapfd_repopulate(self->dev_fd, wrapfd, small_fd), 0);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_RDWR);
	flags = fcntl(wrapfd, F_GETFL);
	ASSERT_GT(flags, -1);
	ASSERT_EQ(flags & O_ACCMODE, O_RDWR);
	ASSERT_TRUE(wrapfd_repopulate(self->dev_fd, wrapfd, dmabuf_fd) < 0 &&
		    errno == EINVAL);
	ASSERT_EQ(fstat(wrapfd, &sb), 0);
	ASSERT_EQ(sb.st_size, self->page_size);
	ASSERT_EQ(lseek(wrapfd, 0, SEEK_END), self->page_size);
	ASSERT_TRUE(wrapfd_load(wrapfd, self->fd, 0, 0, self->page_size + 1) < 0 &&
		    errno == EINVAL);
	ASSERT_EQ(wrapfd_load(wrapfd, self->fd, 0, 0, self->page_size), 0);
	ASSERT_EQ(cmp_content(_metadata, self, wrapfd, 0, 0, self->page_size), 0);

	/* Empty again and repopulate with a larger buffer */
	ASSERT_EQ(wrapfd_empty(wrapfd), 0);
	ASSERT_EQ(wrapfd_repopulate(self->dev_fd, wrapfd, large_fd), 0);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_RDWR);
	ASSERT_EQ(fstat(wrapfd, &sb), 0);
	ASSERT_EQ(sb.st_size, large_size);
	ASSERT_EQ(lseek(wrapfd, 0, SEEK_END), large_size);
	ptr = mmap(NULL, large_size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_EQ(poison_region(wrapfd, ptr + large_size - self->page_size,
				0x5a, self->page_size), 0);
	ASSERT_EQ(verify_region_poison(wrapfd, ptr + large_size - self->page_size,
				       0x5a, self->page_size), 0);
	ASSERT_EQ(munmap(ptr, large_size), 0);

	/* Empty again and repopulate with the original buffer */
	ASSERT_EQ(wrapfd_empty(wrapfd), 0);
	ASSERT_EQ(wrapfd_repopulate(self->dev_fd, wrapfd, dmabuf_fd), 0);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_RDWR);
	ASSERT_EQ(fstat(wrapfd, &sb), 0);
	ASSERT_EQ(sb.st_size, ALIGN(self->size, self->page_size));
	ASSERT_EQ(load_and_cmp(_metadata, self, wrapfd, 0, 0, self->size), 0);

	/*
	 * Empty and release buffer ownership: acquiring ownership of an empty
	 * buffer fails with ENOENT, while repopulating an unowned empty buffer
	 * succeeds.
	 */
	ASSERT_EQ(wrapfd_empty(wrapfd), 0);
	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);
	ASSERT_TRUE(wrapfd_acquire_ownership(wrapfd) < 0 && errno == ENOENT);
	ASSERT_EQ(wrapfd_repopulate(self->dev_fd, wrapfd, dmabuf_fd), 0);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_RDWR);
	close(wrapfd);

	/* Test repopulating a read-only wrapfd */
	wrapfd = wrapfd_wrap(self->dev_fd, rdonly_dmabuf_fd, PROT_READ);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);
	ASSERT_EQ(wrapfd_empty(wrapfd), 0);

	/* Verify that the wrap's intended access permissions are still the same when emptied. */
	flags = fcntl(wrapfd, F_GETFL);
	ASSERT_GT(flags, -1);
	ASSERT_EQ(flags & O_ACCMODE, O_RDONLY);

	/* Repopulate read-only wrapfd with read-only buffer */
	ASSERT_EQ(wrapfd_repopulate(self->dev_fd, wrapfd, rdonly_dmabuf_fd), 0);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_RDONLY);
	flags = fcntl(wrapfd, F_GETFL);
	ASSERT_GT(flags, -1);
	ASSERT_EQ(flags & O_ACCMODE, O_RDONLY);
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_TRUE(ptr == MAP_FAILED && errno == EACCES);
	ASSERT_TRUE(wrapfd_rewrap(wrapfd, PROT_WRITE) < 0 && errno == EACCES);

	/*
	 * Repopulate read-only wrapfd with writable buffer: wrapfd remains
	 * read-only, but can be rewrapped as writable.
	 */
	ASSERT_EQ(wrapfd_empty(wrapfd), 0);
	ASSERT_EQ(wrapfd_repopulate(self->dev_fd, wrapfd, dmabuf_fd), 0);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_RDONLY);
	flags = fcntl(wrapfd, F_GETFL);
	ASSERT_GT(flags, -1);
	ASSERT_EQ(flags & O_ACCMODE, O_RDONLY);
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_TRUE(ptr == MAP_FAILED && errno == EACCES);
	wrapfd2 = wrapfd_rewrap(wrapfd, PROT_WRITE);
	ASSERT_TRUE(wrapfd2 >= 0);
	ASSERT_TRUE(wrapfd_get_state(wrapfd2, &state) == 0 &&
		    state == WRAPFD_CONTENT_RDWR);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_EMPTY);
	close(wrapfd2);

	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);
	close(wrapfd);

	close(large_fd);
	close(small_fd);
}

TEST_F(wrapfd_tests, empty)
{
	unsigned int state;
	int wrapfd;
	char *ptr;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);

	/* Try emptying unowned buffer */
	ASSERT_TRUE(wrapfd_empty(wrapfd) < 0 && errno == EBUSY);

	/* Take buffer ownership */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	/* Try emptying a mapped buffer */
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_TRUE(wrapfd_empty(wrapfd) < 0 && errno == EINVAL);
	ASSERT_EQ(munmap(ptr, self->size), 0);

	/* Empty the buffer */
	ASSERT_EQ(wrapfd_empty(wrapfd), 0);
	ASSERT_TRUE(wrapfd_get_state(wrapfd, &state) == 0 &&
		    state == WRAPFD_CONTENT_EMPTY);

	/* The wrap file stays open as a handle to the empty wrap */
	ASSERT_NE(fcntl(wrapfd, F_GETFD), -1);

	/* Try emptying the empty buffer */
	ASSERT_TRUE(wrapfd_empty(wrapfd) < 0 && errno == ENOENT);

	/* Try mapping the empty wrap file */
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_TRUE(ptr == MAP_FAILED && errno == ENOENT);

	/* Try loading into an empty wrap file. */
	ASSERT_TRUE(wrapfd_load(wrapfd, self->fd, 0, 0, self->size) < 0 && errno == ENOENT);

	/* Release buffer ownership */
	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);

	/* Ownership survived EMPTY, and is gone now */
	ASSERT_TRUE(wrapfd_release_ownership(wrapfd) < 0 && errno == EBUSY);

	/* Once unowned, the empty wrap file refuses ACQUIRE, LOAD and mmap */
	ASSERT_TRUE(wrapfd_acquire_ownership(wrapfd) < 0 && errno == ENOENT);
	ASSERT_TRUE(wrapfd_load(wrapfd, self->fd, 0, 0, self->size) < 0 && errno == ENOENT);
	ASSERT_EQ(try_map(wrapfd, self->size), -ENOENT);

	close(wrapfd);
}

static int is_close_on_exec(int fd) {
	int flags;

	flags = fcntl(fd, F_GETFD);
	if (flags == -1)
		return -1;

	return (flags & FD_CLOEXEC) ? 1 : 0;
}

static int set_close_on_exec(int fd, bool set) {
	int flags;

	flags = fcntl(fd, F_GETFD);
	if (flags == -1)
		return -1;

	if (set)
		flags |= FD_CLOEXEC;
	else
		flags &= ~FD_CLOEXEC;

	return fcntl(fd, F_SETFD, flags);
}

static void __test_close_on_exec(struct __test_metadata *_metadata,
				 FIXTURE_DATA(wrapfd_tests) *self,
				 int fd, int close_on_exec)
{
	int wrapfd, wrapfd2;

	/* Wrap's attribute should match its content */
	wrapfd = wrapfd_wrap(self->dev_fd, fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(close_on_exec, is_close_on_exec(wrapfd));

	/* Rewrapping should preserve the attribute */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);
	wrapfd2 = wrapfd_rewrap(wrapfd, PROT_WRITE);
	ASSERT_TRUE(wrapfd2 >= 0);
	ASSERT_EQ(close_on_exec, is_close_on_exec(wrapfd2));

	/* Repopulating should update the attribute to match the new content */
	ASSERT_EQ(set_close_on_exec(fd, !close_on_exec), 0);
	ASSERT_EQ(wrapfd_repopulate(self->dev_fd, wrapfd, fd), 0);
	ASSERT_EQ(!close_on_exec, is_close_on_exec(wrapfd));
	ASSERT_EQ(set_close_on_exec(fd, close_on_exec), 0);

	close(wrapfd2);
	close(wrapfd);
}

TEST_F(wrapfd_tests, close_on_exec)
{
	int dmabuf_fd = self->dmabuf_fd;
	int close_on_exec;

	close_on_exec = is_close_on_exec(dmabuf_fd);
	ASSERT_NE(close_on_exec, -1);

	/* Test FD_CLOEXEC inheritance */
	__test_close_on_exec(_metadata, self, self->dmabuf_fd, close_on_exec);

	/* Test FD_CLOEXEC inheritance after toggling the attribute */
	set_close_on_exec(dmabuf_fd, !close_on_exec);
	__test_close_on_exec(_metadata, self, dmabuf_fd, !close_on_exec);

	/* Reset attribute to the original value */
	set_close_on_exec(dmabuf_fd, close_on_exec);
}

TEST_F(wrapfd_tests, guests)
{
	struct worker wk;
	int wrapfd;
	char *ptr;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);

	/* Try changing guest policy for unowned buffer */
	ASSERT_TRUE(wrapfd_allow_guests(wrapfd) < 0 && errno == EBUSY);
	ASSERT_TRUE(wrapfd_prohibit_guests(wrapfd) < 0 && errno == EBUSY);

	/* Take buffer ownership */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	/*
	 * Allowing guests on a mapped buffer succeeds (and is idempotent), while
	 * prohibiting guests on a mapped buffer fails with EINVAL.
	 */
	ptr = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   wrapfd, 0);
	ASSERT_NE(ptr, MAP_FAILED);
	ASSERT_EQ(wrapfd_allow_guests(wrapfd), 0);
	ASSERT_EQ(wrapfd_allow_guests(wrapfd), 0);
	ASSERT_TRUE(wrapfd_prohibit_guests(wrapfd) < 0 && errno == EINVAL);
	ASSERT_EQ(munmap(ptr, self->size), 0);

	/* Once unmapped, prohibiting guests succeeds (and is idempotent) */
	ASSERT_EQ(wrapfd_prohibit_guests(wrapfd), 0);
	ASSERT_EQ(wrapfd_prohibit_guests(wrapfd), 0);

	/*
	 * Emptying an owned wrap still allows prohibiting guests, while allowing
	 * guests on an empty wrap fails with ENOENT.
	 */
	ASSERT_EQ(wrapfd_allow_guests(wrapfd), 0);
	ASSERT_EQ(wrapfd_empty(wrapfd), 0);
	ASSERT_TRUE(wrapfd_allow_guests(wrapfd) < 0 && errno == ENOENT);
	ASSERT_EQ(wrapfd_prohibit_guests(wrapfd), 0);

	/* Ensure that a wrap's guest policy does not change across being repopulated. */
	ASSERT_EQ(wrapfd_repopulate(self->dev_fd, wrapfd, self->dmabuf_fd), 0);
	if (!worker_start(_metadata, &wk)) {
		EXPECT_EQ(try_map(wrapfd, self->size), -EBUSY);
		worker_exit(_metadata);
	}
	worker_join(_metadata, &wk);

	/* Allow guests again */
	ASSERT_EQ(wrapfd_allow_guests(wrapfd), 0);

	/* Another process may map the owned buffer now */
	if (!worker_start(_metadata, &wk)) {
		EXPECT_EQ(try_map(wrapfd, self->size), 0);
		worker_exit(_metadata);
	}
	worker_join(_metadata, &wk);

	/* Release buffer ownership */
	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);

	/* RELEASE prohibited guests again, so the next owner starts with guests prohibited */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);
	if (!worker_start(_metadata, &wk)) {
		EXPECT_EQ(try_map(wrapfd, self->size), -EBUSY);
		worker_exit(_metadata);
	}
	worker_join(_metadata, &wk);
	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);

	close(wrapfd);
}

#define FDINFO_BUF_SIZE	4096

TEST_F(wrapfd_tests, ioctl)
{
	const char *buf_name = "test_dmabuf";
	char str[FDINFO_BUF_SIZE];
	char fdinfo_name[64];
	int fdinfo_fd;
	int wrapfd;
	ssize_t n;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);
	ASSERT_EQ(ioctl(wrapfd, DMA_BUF_SET_NAME, buf_name), 0);

	/* Verify the dmabuf name is changed */
	sprintf(fdinfo_name, "/proc/%d/fdinfo/%d", getpid(), self->dmabuf_fd);
	fdinfo_fd = open(fdinfo_name, O_RDONLY);
	ASSERT_TRUE(fdinfo_fd >= 0);
	n = read(fdinfo_fd, str, sizeof(str) - 1);
	ASSERT_GT(n, 0);
	str[n] = '\0';
	ASSERT_NE(strstr(str, buf_name), NULL);
	close(fdinfo_fd);

	/* Verify the dmabuf name is changed in wrapfd fdinfo too */
	sprintf(fdinfo_name, "/proc/%d/fdinfo/%d", getpid(), wrapfd);
	fdinfo_fd = open(fdinfo_name, O_RDONLY);
	ASSERT_TRUE(fdinfo_fd >= 0);
	n = read(fdinfo_fd, str, sizeof(str) - 1);
	ASSERT_GT(n, 0);
	str[n] = '\0';
	ASSERT_NE(strstr(str, buf_name), NULL);
	close(fdinfo_fd);

	close(wrapfd);
}

TEST_F(wrapfd_tests, lseek)
{
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);

	/* Verify the dmabuf size is what we expect; dmabuf sizes are page aligned. */
	ASSERT_EQ(lseek(wrapfd, 0, SEEK_END), ALIGN(self->size, self->page_size));
	ASSERT_EQ(lseek(wrapfd, 0, SEEK_SET), 0);

	close(wrapfd);
}


static long get_map_count(int wrapfd)
{
	char str[FDINFO_BUF_SIZE];
	char fdinfo_name[64];
	int fdinfo_fd;
	char *maps_str;
	unsigned long map_count;
	ssize_t n;

	sprintf(fdinfo_name, "/proc/%d/fdinfo/%d", getpid(), wrapfd);
	fdinfo_fd = open(fdinfo_name, O_RDONLY);
	if (fdinfo_fd < 0)
		return -1;

	n = read(fdinfo_fd, str, sizeof(str) - 1);
	close(fdinfo_fd);

	if (n < 0)
		return -1;

	str[n] = '\0';

	maps_str = strstr(str, "maps");
	if (!maps_str)
		return -1;

	if (sscanf(maps_str, "maps:\t%lu\n", &map_count) != 1)
		return -1;

	return map_count;
}

TEST_F(wrapfd_tests, map_count)
{
	const int nr_mappings = 4;
	int i, status;
	int wrapfd;
	void *mappings[nr_mappings];
	pid_t pid;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd >= 0);

	ASSERT_EQ(get_map_count(wrapfd), 0);

	for (i = 0; i < nr_mappings; i++) {
		mappings[i] = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd, 0);
		ASSERT_NE(mappings[i], MAP_FAILED);
	}

	/* Ensure mappings are accounted correctly within a process. */
	ASSERT_EQ(get_map_count(wrapfd), nr_mappings);

	/* And across processes. */
	pid = fork();
	ASSERT_FALSE(pid < 0);
	if (pid == 0) {
		/*
		 * Note: none of the addresses in buf are mapped in the child process, because
		 * wrapfd mappings are not inherited across fork().
		 */
		for (i = 0; i < nr_mappings; i++) {
			mappings[i] = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED,
					   wrapfd, 0);
			if (mappings[i] == MAP_FAILED)
				break;
		}

		if (i == nr_mappings && get_map_count(wrapfd) == 2 * nr_mappings)
			status = EXIT_SUCCESS;
		else
			status = EXIT_FAILURE;

		for (i -= 1; i >= 0; i--)
			munmap(mappings[i], self->size);

		close(wrapfd);
		exit(status);
	} else {
		ASSERT_NE(wait(&status), -1);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), EXIT_SUCCESS);
	}

	/* Child process is gone, so we should be back to the amount of mappings we started with. */
	ASSERT_EQ(get_map_count(wrapfd), nr_mappings);

	for (i -= 1; i >= 0; i--)
		ASSERT_EQ(munmap(mappings[i], self->size), 0);

	ASSERT_EQ(get_map_count(wrapfd), 0);
	close(wrapfd);
}

TEST_F(wrapfd_tests, prohibit_guests_on_owner_death)
{
	int wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	int status;
	void *buf;
	pid_t pid;

	ASSERT_TRUE(wrapfd >= 0);

	pid = fork();
	ASSERT_FALSE(pid < 0);
	if (pid == 0) {
		if ((wrapfd_acquire_ownership(wrapfd) < 0) || (wrapfd_allow_guests(wrapfd) < 0))
			status = EXIT_FAILURE;
		else
			status = EXIT_SUCCESS;

		close(wrapfd);
		exit(status);
	} else {
		ASSERT_NE(wait(&status), -1);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), EXIT_SUCCESS);
	}

	/*
	 * Now, we can acquire ownership, and if another process tries to perform an operation that
	 * requires guest access, it should fail, because the ability to allow guests should not
	 * carry over across changes in ownership due to the original owner's death.
	 */
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd), 0);

	pid = fork();
	ASSERT_FALSE(pid < 0);
	if (pid == 0) {
		buf = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd, 0);
		if (buf == MAP_FAILED) {
			status = errno == EBUSY ? EXIT_SUCCESS : EXIT_FAILURE;
		} else {
			munmap(buf, self->size);
			status = EXIT_FAILURE;
		}

		close(wrapfd);
		exit(status);
	} else {
		ASSERT_NE(wait(&status), -1);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), EXIT_SUCCESS);
	}

	ASSERT_EQ(wrapfd_release_ownership(wrapfd), 0);
	close(wrapfd);
}

#define POLL_TIMEOUT_MS	5000

enum test_state {
	POLL_STATE_INIT,
	POLL_STATE_READY,
	POLL_STATE_START,
	POLL_STATE_DONE,
	POLL_STATE_RESET,
};

struct poll_thread_ctl {
	pthread_mutex_t sync_lock;
	pthread_cond_t sync_cond;
	enum test_state curr_state;
	int dev_fd;
	int poll_ret;
	short revents;
	bool exit;
};

/* Thread synchronization routines */
static void poll_thread_wait_for_state(struct poll_thread_ctl *poll_ctl, enum test_state state)
{
	pthread_mutex_lock(&poll_ctl->sync_lock);
	while (poll_ctl->curr_state != state)
		pthread_cond_wait(&poll_ctl->sync_cond, &poll_ctl->sync_lock);
	pthread_mutex_unlock(&poll_ctl->sync_lock);
}

static void poll_thread_signal_state(struct poll_thread_ctl *poll_ctl, enum test_state state)
{
	pthread_mutex_lock(&poll_ctl->sync_lock);
	poll_ctl->curr_state = state;
	pthread_cond_signal(&poll_ctl->sync_cond);
	pthread_mutex_unlock(&poll_ctl->sync_lock);
}

static void poll_thread_stop(struct poll_thread_ctl *poll_ctl)
{
	poll_thread_wait_for_state(poll_ctl, POLL_STATE_READY);
	poll_ctl->exit = true;
	poll_thread_signal_state(poll_ctl, POLL_STATE_START);
}

static void *poll_thread_fn(void *arg)
{
	struct poll_thread_ctl *poll_ctl = arg;
	struct pollfd pollfd = {
		.fd = poll_ctl->dev_fd,
		.events = POLLIN,
	};

	while (true) {
		poll_thread_signal_state(poll_ctl, POLL_STATE_READY);
		poll_thread_wait_for_state(poll_ctl, POLL_STATE_START);
		if (poll_ctl->exit)
			break;

		pollfd.revents = 0;
		poll_ctl->poll_ret = poll(&pollfd, 1, POLL_TIMEOUT_MS);
		poll_ctl->revents = pollfd.revents;

		poll_thread_signal_state(poll_ctl, POLL_STATE_DONE);
		poll_thread_wait_for_state(poll_ctl, POLL_STATE_RESET);
	}

	return NULL;
}

static void poll_thread_start_poll(struct poll_thread_ctl *poll_ctl)
{
	poll_thread_wait_for_state(poll_ctl, POLL_STATE_READY);
	poll_thread_signal_state(poll_ctl, POLL_STATE_START);
}

static void poll_thread_finish_poll(struct __test_metadata *_metadata,
				    struct poll_thread_ctl *poll_ctl)
{
	poll_thread_wait_for_state(poll_ctl, POLL_STATE_DONE);
	ASSERT_EQ(poll_ctl->poll_ret, 1);
	ASSERT_TRUE(poll_ctl->revents & POLLIN);
	poll_thread_signal_state(poll_ctl, POLL_STATE_RESET);
}

static void verify_single_event(struct __test_metadata *_metadata,
				FIXTURE_DATA(wrapfd_tests) *self,
				struct poll_thread_ctl *poll_ctl,
				__u64 expected_id, __u32 expected_events,
				__u64 *last_ts)
{
	struct wrapfd_event events[2] = {};
	__u64 count = 0;

	poll_thread_finish_poll(_metadata, poll_ctl);

	ASSERT_EQ(wrapfd_query_events(self->dev_fd, events, 2, &count), 0);
	ASSERT_EQ(count, 1);
	ASSERT_EQ(events[0].id, expected_id);
	ASSERT_EQ(events[0].events, expected_events);
	ASSERT_TRUE(events[0].timestamp >= *last_ts);
	*last_ts = events[0].timestamp;

	/* Subsequent query without new events should return 0 events */
	ASSERT_EQ(wrapfd_query_events(self->dev_fd, events, 2, &count), 0);
	ASSERT_EQ(count, 0);
}

static void verify_dual_unmap_events(struct __test_metadata *_metadata,
				     FIXTURE_DATA(wrapfd_tests) *self,
				     struct poll_thread_ctl *poll_ctl,
				     __u64 expected_id1, __u64 expected_id2,
				     __u64 *last_ts)
{
	struct wrapfd_event events[2] = {};
	__u64 count = 0;

	poll_thread_finish_poll(_metadata, poll_ctl);

	ASSERT_EQ(wrapfd_query_events(self->dev_fd, events, 2, &count), 0);
	ASSERT_EQ(count, 2);

	ASSERT_EQ(events[0].events, WRAPFD_EVENT_UNMAP);
	ASSERT_EQ(events[1].events, WRAPFD_EVENT_UNMAP);

	if (events[0].id == expected_id1) {
		ASSERT_EQ(events[1].id, expected_id2);
	} else if (events[0].id == expected_id2) {
		ASSERT_EQ(events[1].id, expected_id1);
	} else {
		ASSERT_TRUE(!"Should not be here");
	}

	ASSERT_TRUE(events[0].timestamp >= *last_ts);
	ASSERT_TRUE(events[1].timestamp >= *last_ts);

	if (events[0].timestamp > events[1].timestamp)
		*last_ts = events[0].timestamp;
	else
		*last_ts = events[1].timestamp;

	/* Subsequent query without new events should return 0 events */
	ASSERT_EQ(wrapfd_query_events(self->dev_fd, events, 2, &count), 0);
	ASSERT_EQ(count, 0);
}

/* The rust wrapfd driver sends "unmap" events lazily, the following code forces this by
 * indirectly invoking the driver's "show_fdinfo" method, which queries the wrap's map-count and
 * sends any pending "unmap" events as a side effect.
 */
static int wrapfd_flush_munmap(int fd)
{
	FILE *fdinfo_fp;
	char path[PATH_MAX];
	char *line = NULL;
	size_t len = 0;
	ssize_t nread;

	sprintf(path, "/proc/self/fdinfo/%d", fd);

	fdinfo_fp = fopen(path, "r");
	if (!fdinfo_fp)
		return -ENOENT;

	do {
		nread = getline(&line, &len, fdinfo_fp);
	} while (nread != -1);

	free(line);
	line = NULL;
	fclose(fdinfo_fp);
	fdinfo_fp = NULL;

	return 0;
}

/* Adds a monitor for @events of @wrapfd. Returns the ID of the wrap's monitor, or -errno. */
static __s64 add_monitor(int dev_fd, int wrapfd, __u32 events)
{
	struct wrapfd_add_monitor monitor = { .fd = wrapfd, .events = events };
	__s64 result = -1;

	if (wrapfd_add_monitors(dev_fd, &monitor, &result, 1))
		return -errno;
	return result;
}

/* Stops monitoring @events with the monitor of ID @id. Returns 0, or -errno. */
static __s64 del_monitor(int dev_fd, __u64 id, __u32 events)
{
	struct wrapfd_del_monitor monitor = { .id = id, .events = events };
	__s64 result = -1;

	if (wrapfd_del_monitors(dev_fd, &monitor, &result, 1))
		return -errno;
	return result;
}

/* Queries up to @len events into @events. Returns the number of events reported, or -errno. */
static __s64 query_events(int dev_fd, struct wrapfd_event *events, __u64 len)
{
	__u64 count = 0;

	if (wrapfd_query_events(dev_fd, events, len, &count))
		return -errno;
	return count;
}

/* Returns whether @dev_fd polls readable, that is, has events pending, without waiting. */
static bool events_pending(int dev_fd)
{
	struct pollfd pollfd = { .fd = dev_fd, .events = POLLIN };

	return poll(&pollfd, 1, 0) == 1 && (pollfd.revents & POLLIN);
}

/* Acquires and releases the ownership of @wrapfd, which generates an OWN and an UNOWN event. */
static int cycle_ownership(int wrapfd)
{
	if (wrapfd_acquire_ownership(wrapfd) || wrapfd_release_ownership(wrapfd))
		return -errno;
	return 0;
}

/* Returns the time of CLOCK_MONOTONIC, the clock of the event timestamps, in nanoseconds. */
static __u64 monotonic_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

TEST_F(wrapfd_tests, poll_ioctls)
{
	struct wrapfd_add_monitor max_add_arr[WRAPFD_MAX_NR_MONITORS + 1] = {};
	struct wrapfd_del_monitor max_del_arr[WRAPFD_MAX_NR_MONITORS + 1] = {};
	struct wrapfd_event max_events[WRAPFD_MAX_NR_EVENTS + 1] = {};
	__s64 max_results[WRAPFD_MAX_NR_MONITORS + 1] = {};
	struct wrapfd_add_monitors add_monitors = {};
	struct wrapfd_del_monitors del_monitors = {};
	struct wrapfd_add_monitor invalid_add_arr[7] = {};
	struct wrapfd_del_monitor invalid_del_arr[5] = {};
	struct wrapfd_add_monitor add_entry = {};
	struct wrapfd_del_monitor del_entry = {};
	struct wrapfd_event events[2] = {};
	__s64 invalid_results[7] = {};
	int dmabuf_fd = self->dmabuf_fd;
	__s64 id, stale_id;
	__s64 result = 0;
	__u64 count = 0;
	unsigned int i;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_GE(wrapfd, 0);

	/*
	 * Enforce WRAPFD_MAX_NR_MONITORS and WRAPFD_MAX_NR_EVENTS limits, and delete the monitor
	 * afterwards to obtain a stale_id for invalid-ID checks.
	 */
	for (i = 0; i < ARRAY_SIZE(max_add_arr); i++) {
		max_add_arr[i].fd = wrapfd;
		max_add_arr[i].events = WRAPFD_EVENT_MAP;
	}
	ASSERT_TRUE(wrapfd_add_monitors(self->dev_fd, max_add_arr, max_results,
					WRAPFD_MAX_NR_MONITORS + 1) < 0 &&
		    errno == EINVAL);
	memset(max_results, -1, sizeof(max_results));
	ASSERT_EQ(wrapfd_add_monitors(self->dev_fd, max_add_arr, max_results,
				      WRAPFD_MAX_NR_MONITORS), 0);
	stale_id = max_results[0];
	ASSERT_GE(stale_id, 0);

	/* Since these all target the same wrapfd, they should all have the same monitor ID. */
	for (i = 1; i < WRAPFD_MAX_NR_MONITORS; i++)
		ASSERT_EQ(max_results[i], stale_id);

	ASSERT_EQ(del_monitor(self->dev_fd, stale_id, WRAPFD_EVENT_MAP), 0);
	for (i = 0; i < ARRAY_SIZE(max_del_arr); i++) {
		max_del_arr[i].id = stale_id;
		max_del_arr[i].events = WRAPFD_EVENT_MAP;
	}
	ASSERT_TRUE(wrapfd_del_monitors(self->dev_fd, max_del_arr, max_results,
					WRAPFD_MAX_NR_MONITORS + 1) < 0 &&
		    errno == EINVAL);
	memset(max_results, 0, sizeof(max_results));
	ASSERT_EQ(wrapfd_del_monitors(self->dev_fd, max_del_arr, max_results,
				      WRAPFD_MAX_NR_MONITORS), 0);
	for (i = 0; i < WRAPFD_MAX_NR_MONITORS; i++)
		ASSERT_EQ(max_results[i], -EINVAL);

	ASSERT_TRUE(wrapfd_query_events(self->dev_fd, max_events,
					WRAPFD_MAX_NR_EVENTS + 1, &count) < 0 &&
		    errno == EINVAL);
	ASSERT_EQ(wrapfd_query_events(self->dev_fd, max_events, WRAPFD_MAX_NR_EVENTS, &count), 0);
	ASSERT_EQ(count, 0);

	/* Monitor/event ioctls on non-device fds should fail with ENOTTY */
	add_entry = (struct wrapfd_add_monitor){ .fd = wrapfd, .events = WRAPFD_EVENT_MAP };
	del_entry = (struct wrapfd_del_monitor){ .id = stale_id, .events = WRAPFD_EVENT_MAP };
	ASSERT_TRUE(wrapfd_add_monitors(dmabuf_fd, &add_entry, &result, 1) < 0 &&
		    errno == ENOTTY);
	ASSERT_TRUE(wrapfd_add_monitors(wrapfd, &add_entry, &result, 1) < 0 &&
		    errno == ENOTTY);
	ASSERT_TRUE(wrapfd_del_monitors(dmabuf_fd, &del_entry, &result, 1) < 0 &&
		    errno == ENOTTY);
	ASSERT_TRUE(wrapfd_del_monitors(wrapfd, &del_entry, &result, 1) < 0 &&
		    errno == ENOTTY);
	ASSERT_TRUE(wrapfd_query_events(dmabuf_fd, events, 1, &count) < 0 &&
		    errno == ENOTTY);
	ASSERT_TRUE(wrapfd_query_events(wrapfd, events, 1, &count) < 0 &&
		    errno == ENOTTY);

	/* Invalid top-level parameters for WRAPFD_DEV_IOC_ADD_MONITOR */
	ASSERT_TRUE(ioctl(self->dev_fd, WRAPFD_DEV_IOC_ADD_MONITOR, NULL) < 0 &&
		    errno == EFAULT);
	add_monitors.monitors.len = 1;
	add_monitors.monitors.arr = (__u64)&add_entry;
	add_monitors.monitors.results = (__u64)&result;
	add_monitors.reserved = 1;
	ASSERT_TRUE(ioctl(self->dev_fd, WRAPFD_DEV_IOC_ADD_MONITOR, &add_monitors) < 0 &&
		    errno == EINVAL);
	ASSERT_TRUE(wrapfd_add_monitors(self->dev_fd, &add_entry, &result, 0) < 0 &&
		    errno == EINVAL);
	ASSERT_TRUE(wrapfd_add_monitors(self->dev_fd, NULL, &result, 1) < 0 &&
		    errno == EFAULT);
	ASSERT_TRUE(wrapfd_add_monitors(self->dev_fd, &add_entry, NULL, 1) < 0 &&
		    errno == EFAULT);

	/* Invalid top-level parameters for WRAPFD_DEV_IOC_DEL_MONITOR */
	ASSERT_TRUE(ioctl(self->dev_fd, WRAPFD_DEV_IOC_DEL_MONITOR, NULL) < 0 &&
		    errno == EFAULT);
	del_monitors.monitors.len = 1;
	del_monitors.monitors.arr = (__u64)&del_entry;
	del_monitors.monitors.results = (__u64)&result;
	del_monitors.reserved = 1;
	ASSERT_TRUE(ioctl(self->dev_fd, WRAPFD_DEV_IOC_DEL_MONITOR, &del_monitors) < 0 &&
		    errno == EINVAL);
	ASSERT_TRUE(wrapfd_del_monitors(self->dev_fd, &del_entry, &result, 0) < 0 &&
		    errno == EINVAL);
	ASSERT_TRUE(wrapfd_del_monitors(self->dev_fd, NULL, &result, 1) < 0 &&
		    errno == EFAULT);
	ASSERT_TRUE(wrapfd_del_monitors(self->dev_fd, &del_entry, NULL, 1) < 0 &&
		    errno == EFAULT);

	/* Invalid top-level parameters for WRAPFD_DEV_IOC_QUERY_EVENTS */
	ASSERT_TRUE(ioctl(self->dev_fd, WRAPFD_DEV_IOC_QUERY_EVENTS, NULL) < 0 &&
		    errno == EFAULT);
	ASSERT_TRUE(wrapfd_query_events(self->dev_fd, NULL, 1, &count) < 0 &&
		    errno == EINVAL);
	ASSERT_TRUE(wrapfd_query_events(self->dev_fd, events, 0, &count) < 0 &&
		    errno == EINVAL);

	/* Per-monitor parameter validation for ADD_MONITOR */
	invalid_add_arr[0] = (struct wrapfd_add_monitor){ .fd = -1, .events = WRAPFD_EVENT_MAP };
	invalid_add_arr[1] = (struct wrapfd_add_monitor){ .fd = dmabuf_fd,
							  .events = WRAPFD_EVENT_MAP };
	invalid_add_arr[2] = (struct wrapfd_add_monitor){ .fd = self->dev_fd,
							  .events = WRAPFD_EVENT_MAP };
	invalid_add_arr[3] = (struct wrapfd_add_monitor){ .fd = wrapfd, .events = 0 };
	invalid_add_arr[4] = (struct wrapfd_add_monitor){ .fd = wrapfd,
							  .events = ~WRAPFD_EVENTS_MASK };
	invalid_add_arr[5] = (struct wrapfd_add_monitor){
		.fd = wrapfd,
		.events = WRAPFD_EVENTS_MASK | (WRAPFD_EVENT_LOAD_DONE << 1),
	};
	invalid_add_arr[6] = (struct wrapfd_add_monitor){ .fd = wrapfd,
							  .events = WRAPFD_EVENT_MAP,
							  .pad = 1 };

	ASSERT_EQ(wrapfd_add_monitors(self->dev_fd, invalid_add_arr, invalid_results, 7), 0);
	ASSERT_EQ(invalid_results[0], -EBADF);
	ASSERT_EQ(invalid_results[1], -EBADF);
	ASSERT_EQ(invalid_results[2], -EBADF);
	ASSERT_EQ(invalid_results[3], -EINVAL);
	ASSERT_EQ(invalid_results[4], -EINVAL);
	ASSERT_EQ(invalid_results[5], -EINVAL);
	ASSERT_EQ(invalid_results[6], -EINVAL);

	/* Per-monitor parameter validation for DEL_MONITOR */
	id = add_monitor(self->dev_fd, wrapfd, WRAPFD_EVENT_MAP);
	ASSERT_GE(id, 0);

	invalid_del_arr[0] = (struct wrapfd_del_monitor){ .id = stale_id,
							  .events = WRAPFD_EVENT_MAP };
	invalid_del_arr[1] = (struct wrapfd_del_monitor){ .id = id, .events = 0 };
	invalid_del_arr[2] = (struct wrapfd_del_monitor){ .id = id,
							  .events = ~WRAPFD_EVENTS_MASK };
	invalid_del_arr[3] = (struct wrapfd_del_monitor){
		.id = id,
		.events = WRAPFD_EVENTS_MASK | (WRAPFD_EVENT_LOAD_DONE << 1),
	};
	invalid_del_arr[4] = (struct wrapfd_del_monitor){ .id = id,
							  .events = WRAPFD_EVENT_MAP,
							  .pad = 1 };

	memset(invalid_results, 0, sizeof(invalid_results));
	ASSERT_EQ(wrapfd_del_monitors(self->dev_fd, invalid_del_arr, invalid_results, 5), 0);
	ASSERT_EQ(invalid_results[0], -EINVAL);
	ASSERT_EQ(invalid_results[1], -EINVAL);
	ASSERT_EQ(invalid_results[2], -EINVAL);
	ASSERT_EQ(invalid_results[3], -EINVAL);
	ASSERT_EQ(invalid_results[4], -EINVAL);

	ASSERT_EQ(del_monitor(self->dev_fd, id, WRAPFD_EVENTS_MASK), 0);
	close(wrapfd);
}

TEST_F(wrapfd_tests, poll)
{
	struct poll_thread_ctl poll_ctl = {};
	struct wrapfd_add_monitor add_arr[2] = {};
	struct wrapfd_del_monitor del_arr[2] = {};
	struct wrapfd_event events[2] = {};
	pthread_mutexattr_t mutex_attr;
	pthread_condattr_t cond_attr;
	int wrapfd1, wrapfd2;
	pthread_t poll_thread;
	__s64 results[2] = {};
	__u64 last_ts = 0;
	__u64 count = 0;
	char *ptr1, *ptr2;
	__s64 id1, id2;

	wrapfd1 = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd1 >= 0);
	wrapfd2 = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_TRUE(wrapfd2 >= 0);

	/* Monitor both wrapfd1 and wrapfd2 for MAP, UNMAP, OWN, and UNOWN events */
	add_arr[0].fd = wrapfd1;
	add_arr[0].events = WRAPFD_EVENT_MAP | WRAPFD_EVENT_UNMAP |
			    WRAPFD_EVENT_OWN | WRAPFD_EVENT_UNOWN;
	add_arr[1].fd = wrapfd2;
	add_arr[1].events = WRAPFD_EVENT_MAP | WRAPFD_EVENT_UNMAP |
			    WRAPFD_EVENT_OWN | WRAPFD_EVENT_UNOWN;
	memset(results, -1, sizeof(results));
	ASSERT_EQ(wrapfd_add_monitors(self->dev_fd, add_arr, results, 2), 0);
	id1 = results[0];
	id2 = results[1];
	ASSERT_TRUE(id1 >= 0);
	ASSERT_TRUE(id2 >= 0);
	ASSERT_NE(id1, id2);

	/* Initialize poll thread synchronization primitives and start poll thread */
	pthread_mutexattr_init(&mutex_attr);
	ASSERT_EQ(pthread_mutex_init(&poll_ctl.sync_lock, &mutex_attr), 0);
	pthread_condattr_init(&cond_attr);
	ASSERT_EQ(pthread_cond_init(&poll_ctl.sync_cond, &cond_attr), 0);
	poll_ctl.curr_state = POLL_STATE_INIT;
	poll_ctl.dev_fd = self->dev_fd;
	poll_ctl.exit = false;

	ASSERT_EQ(pthread_create(&poll_thread, NULL, poll_thread_fn, &poll_ctl), 0);

	/* Test WRAPFD_EVENT_MAP on wrapfd1 */
	poll_thread_start_poll(&poll_ctl);
	ptr1 = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd1, 0);
	ASSERT_NE(ptr1, MAP_FAILED);
	verify_single_event(_metadata, self, &poll_ctl, id1, WRAPFD_EVENT_MAP, &last_ts);

	/* Test WRAPFD_EVENT_MAP on wrapfd2 */
	poll_thread_start_poll(&poll_ctl);
	ptr2 = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd2, 0);
	ASSERT_NE(ptr2, MAP_FAILED);
	verify_single_event(_metadata, self, &poll_ctl, id2, WRAPFD_EVENT_MAP, &last_ts);

	/* Test WRAPFD_EVENT_UNMAP on wrapfd1 */
	poll_thread_start_poll(&poll_ctl);
	ASSERT_EQ(munmap(ptr1, self->size), 0);
	ASSERT_EQ(munmap(ptr2, self->size), 0);
	// Force deferred munmap notification.
	ASSERT_EQ(wrapfd_flush_munmap(wrapfd1), 0);
	// Force deferred munmap notification.
	ASSERT_EQ(wrapfd_flush_munmap(wrapfd2), 0);
	verify_dual_unmap_events(_metadata, self, &poll_ctl, id1, id2, &last_ts);

	/* Test WRAPFD_EVENT_OWN on wrapfd1 */
	poll_thread_start_poll(&poll_ctl);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd1), 0);
	verify_single_event(_metadata, self, &poll_ctl, id1, WRAPFD_EVENT_OWN, &last_ts);

	/* Test WRAPFD_EVENT_OWN on wrapfd2 */
	poll_thread_start_poll(&poll_ctl);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd2), 0);
	verify_single_event(_metadata, self, &poll_ctl, id2, WRAPFD_EVENT_OWN, &last_ts);

	/* Test WRAPFD_EVENT_UNOWN on wrapfd1 */
	poll_thread_start_poll(&poll_ctl);
	ASSERT_EQ(wrapfd_release_ownership(wrapfd1), 0);
	verify_single_event(_metadata, self, &poll_ctl, id1, WRAPFD_EVENT_UNOWN, &last_ts);

	/* Test WRAPFD_EVENT_UNOWN on wrapfd2 */
	poll_thread_start_poll(&poll_ctl);
	ASSERT_EQ(wrapfd_release_ownership(wrapfd2), 0);
	verify_single_event(_metadata, self, &poll_ctl, id2, WRAPFD_EVENT_UNOWN, &last_ts);

	/*
	 * Test polling while generating multiple events (OWN, MAP, UNMAP, UNOWN)
	 * across both wrapfd1 and wrapfd2.
	 */
	poll_thread_start_poll(&poll_ctl);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd1), 0);
	ptr1 = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd1, 0);
	ASSERT_NE(ptr1, MAP_FAILED);
	ASSERT_EQ(munmap(ptr1, self->size), 0);
	// Force deferred munmap notification.
	ASSERT_EQ(wrapfd_flush_munmap(wrapfd1), 0);
	ASSERT_EQ(wrapfd_release_ownership(wrapfd1), 0);

	ptr2 = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd2, 0);
	ASSERT_NE(ptr2, MAP_FAILED);
	ASSERT_EQ(munmap(ptr2, self->size), 0);
	// Force deferred munmap notification.
	ASSERT_EQ(wrapfd_flush_munmap(wrapfd2), 0);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd2), 0);
	ASSERT_EQ(wrapfd_release_ownership(wrapfd2), 0);

	poll_thread_finish_poll(_metadata, &poll_ctl);

	ASSERT_EQ(wrapfd_query_events(self->dev_fd, events, 2, &count), 0);
	ASSERT_EQ(count, 2);
	ASSERT_TRUE((events[0].id == id1 && events[1].id == id2) ||
		    (events[0].id == id2 && events[1].id == id1));
	ASSERT_EQ(events[0].events, WRAPFD_EVENT_MAP | WRAPFD_EVENT_UNMAP |
				    WRAPFD_EVENT_OWN | WRAPFD_EVENT_UNOWN);
	ASSERT_EQ(events[1].events, WRAPFD_EVENT_MAP | WRAPFD_EVENT_UNMAP |
				    WRAPFD_EVENT_OWN | WRAPFD_EVENT_UNOWN);
	ASSERT_TRUE(events[0].timestamp >= last_ts);
	ASSERT_TRUE(events[1].timestamp >= last_ts);
	last_ts = events[0].timestamp > events[1].timestamp ?
		  events[0].timestamp : events[1].timestamp;

	/*
	 * Remove OWN and UNOWN monitoring from wrapfd1 and verify only
	 * monitored events (MAP and UNMAP) are reported.
	 */
	del_arr[0].id = id1;
	del_arr[0].events = WRAPFD_EVENT_OWN | WRAPFD_EVENT_UNOWN;
	memset(results, -1, sizeof(results));
	ASSERT_EQ(wrapfd_del_monitors(self->dev_fd, del_arr, results, 1), 0);
	ASSERT_EQ(results[0], 0);

	poll_thread_start_poll(&poll_ctl);
	ASSERT_EQ(wrapfd_acquire_ownership(wrapfd1), 0);
	ptr1 = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_SHARED, wrapfd1, 0);
	ASSERT_NE(ptr1, MAP_FAILED);
	ASSERT_EQ(munmap(ptr1, self->size), 0);
	// Force deferred munmap notification.
	ASSERT_EQ(wrapfd_flush_munmap(wrapfd1), 0);
	ASSERT_EQ(wrapfd_release_ownership(wrapfd1), 0);
	verify_single_event(_metadata, self, &poll_ctl, id1,
			    WRAPFD_EVENT_MAP | WRAPFD_EVENT_UNMAP, &last_ts);

	/* Stop poll thread and clean up */
	poll_thread_stop(&poll_ctl);
	ASSERT_EQ(pthread_join(poll_thread, NULL), 0);
	pthread_cond_destroy(&poll_ctl.sync_cond);
	pthread_condattr_destroy(&cond_attr);
	pthread_mutex_destroy(&poll_ctl.sync_lock);
	pthread_mutexattr_destroy(&mutex_attr);

	/* Remove remaining monitors before closing wrapfd files */
	del_arr[0].id = id1;
	del_arr[0].events = WRAPFD_EVENTS_MASK;
	del_arr[1].id = id2;
	del_arr[1].events = WRAPFD_EVENTS_MASK;
	memset(results, -1, sizeof(results));
	ASSERT_EQ(wrapfd_del_monitors(self->dev_fd, del_arr, results, 2), 0);
	ASSERT_EQ(results[0], 0);
	ASSERT_EQ(results[1], 0);

	close(wrapfd2);
	close(wrapfd1);
}

/*
 * Monitor and event query tests. ADD_MONITOR returns a unique per-wrap ID within each /dev/wrapfd
 * instance, and events are reported under that ID until DEL_MONITOR stops monitoring all events or
 * the wrap / instance is closed.
 */

/*
 * Adding a monitor through any fd of a wrap (including a dup()ed fd, after partially deleting
 * events, and multiple times in one call) returns the same ID, and events of the wrap are reported
 * once under that ID. Deleting all monitored events invalidates the ID, and re-monitoring the wrap
 * allocates a new ID.
 */
TEST_F(wrapfd_tests, monitor_ids)
{
	const __u32 own_unown = WRAPFD_EVENT_OWN | WRAPFD_EVENT_UNOWN;
	struct wrapfd_add_monitor add_arr[3] = {};
	struct wrapfd_event events[3] = {};
	int wrapfd1, wrapfd1_dup, wrapfd2;
	__s64 id1, id2, new_id;
	__s64 results[3];

	wrapfd1 = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_GE(wrapfd1, 0);
	wrapfd1_dup = dup(wrapfd1);
	ASSERT_GE(wrapfd1_dup, 0);
	wrapfd2 = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_GE(wrapfd2, 0);

	id1 = add_monitor(self->dev_fd, wrapfd1, WRAPFD_EVENT_OWN);
	ASSERT_GE(id1, 0);
	ASSERT_EQ(add_monitor(self->dev_fd, wrapfd1, WRAPFD_EVENT_OWN), id1);
	ASSERT_EQ(add_monitor(self->dev_fd, wrapfd1_dup, WRAPFD_EVENT_UNOWN), id1);
	ASSERT_EQ(del_monitor(self->dev_fd, id1, WRAPFD_EVENT_OWN), 0);

	add_arr[0] = (struct wrapfd_add_monitor){ .fd = wrapfd2, .events = WRAPFD_EVENT_OWN };
	add_arr[1] = (struct wrapfd_add_monitor){ .fd = wrapfd1_dup, .events = WRAPFD_EVENT_OWN };
	add_arr[2] = (struct wrapfd_add_monitor){ .fd = wrapfd2, .events = WRAPFD_EVENT_UNOWN };
	memset(results, -1, sizeof(results));
	ASSERT_EQ(wrapfd_add_monitors(self->dev_fd, add_arr, results, 3), 0);
	id2 = results[0];
	ASSERT_GE(id2, 0);
	ASSERT_NE(id2, id1);
	ASSERT_EQ(results[1], id1);
	ASSERT_EQ(results[2], id2);

	ASSERT_EQ(cycle_ownership(wrapfd1_dup), 0);
	ASSERT_EQ(query_events(self->dev_fd, events, 3), 1);
	ASSERT_EQ(events[0].id, (__u64)id1);
	ASSERT_EQ(events[0].events, own_unown);

	ASSERT_EQ(cycle_ownership(wrapfd2), 0);
	ASSERT_EQ(query_events(self->dev_fd, events, 3), 1);
	ASSERT_EQ(events[0].id, (__u64)id2);
	ASSERT_EQ(events[0].events, own_unown);

	/* Deleting all monitored events frees the ID; re-monitoring allocates a new ID */
	ASSERT_EQ(del_monitor(self->dev_fd, id1, own_unown), 0);
	ASSERT_EQ(del_monitor(self->dev_fd, id1, WRAPFD_EVENTS_MASK), -EINVAL);
	new_id = add_monitor(self->dev_fd, wrapfd1, WRAPFD_EVENT_OWN);
	ASSERT_GE(new_id, 0);
	ASSERT_NE(new_id, id1);
	ASSERT_NE(new_id, id2);
	ASSERT_EQ(del_monitor(self->dev_fd, id1, WRAPFD_EVENTS_MASK), -EINVAL);
	ASSERT_EQ(del_monitor(self->dev_fd, new_id, WRAPFD_EVENTS_MASK), 0);
	ASSERT_EQ(del_monitor(self->dev_fd, id2, WRAPFD_EVENTS_MASK), 0);

	close(wrapfd2);
	close(wrapfd1_dup);
	close(wrapfd1);
}

/*
 * DEL_MONITOR discards the pending events that it stops monitoring, and leaves the other pending
 * events of the monitor to be reported.
 */
TEST_F(wrapfd_tests, del_monitor_discards_pending_events)
{
	struct wrapfd_event events[2] = {};
	int wrapfd;
	__s64 id;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_GE(wrapfd, 0);
	id = add_monitor(self->dev_fd, wrapfd, WRAPFD_EVENT_OWN | WRAPFD_EVENT_UNOWN);
	ASSERT_GE(id, 0);

	ASSERT_EQ(cycle_ownership(wrapfd), 0);
	ASSERT_EQ(del_monitor(self->dev_fd, id, WRAPFD_EVENT_UNOWN), 0);
	ASSERT_EQ(query_events(self->dev_fd, events, 2), 1);
	ASSERT_EQ(events[0].id, (__u64)id);
	ASSERT_EQ(events[0].events, WRAPFD_EVENT_OWN);

	/* Stopping monitoring the last event deletes the monitor along with its pending events */
	ASSERT_EQ(cycle_ownership(wrapfd), 0);
	ASSERT_EQ(del_monitor(self->dev_fd, id, WRAPFD_EVENT_OWN), 0);
	ASSERT_EQ(query_events(self->dev_fd, events, 2), 0);
	close(wrapfd);
}

/*
 * A monitor belongs to its wrap, not to the fd it was added through: it stays while the wrap has
 * another fd, and is destroyed with the wrap, together with its pending events. A new wrap gets a
 * new ID, also when it gets the fd number of the old wrap.
 */
TEST_F(wrapfd_tests, monitor_is_destroyed_with_wrap)
{
	struct wrapfd_event events[2] = {};
	int wrapfd, wrapfd_dup;
	__s64 id, new_id;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_GE(wrapfd, 0);
	wrapfd_dup = dup(wrapfd);
	ASSERT_GE(wrapfd_dup, 0);
	id = add_monitor(self->dev_fd, wrapfd, WRAPFD_EVENT_OWN | WRAPFD_EVENT_UNOWN);
	ASSERT_GE(id, 0);

	close(wrapfd);
	ASSERT_EQ(cycle_ownership(wrapfd_dup), 0);
	ASSERT_EQ(query_events(self->dev_fd, events, 2), 1);
	ASSERT_EQ(events[0].id, (__u64)id);

	ASSERT_EQ(cycle_ownership(wrapfd_dup), 0);
	close(wrapfd_dup);
	ASSERT_EQ(query_events(self->dev_fd, events, 2), 0);
	ASSERT_EQ(del_monitor(self->dev_fd, id, WRAPFD_EVENTS_MASK), -EINVAL);

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_GE(wrapfd, 0);
	new_id = add_monitor(self->dev_fd, wrapfd, WRAPFD_EVENT_OWN);
	ASSERT_GE(new_id, 0);
	ASSERT_NE(new_id, id);
	close(wrapfd);
}

/*
 * Monitors and their IDs belong to the /dev/wrapfd instance that added them: another instance that
 * monitors the same wrap reports its events under an ID of its own, and deleting its monitor, or
 * closing it, leaves the monitor of the first instance in place.
 */
TEST_F(wrapfd_tests, monitors_are_per_dev_wrapfd_instance)
{
	const __u32 own_unown = WRAPFD_EVENT_OWN | WRAPFD_EVENT_UNOWN;
	struct wrapfd_event events[2] = {};
	int wrapfd, dev_fd2;
	__s64 id, id2;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_GE(wrapfd, 0);
	dev_fd2 = open("/dev/wrapfd", O_RDONLY | O_CLOEXEC);
	ASSERT_GE(dev_fd2, 0);
	id = add_monitor(self->dev_fd, wrapfd, own_unown);
	ASSERT_GE(id, 0);
	id2 = add_monitor(dev_fd2, wrapfd, own_unown);
	ASSERT_GE(id2, 0);

	ASSERT_EQ(cycle_ownership(wrapfd), 0);
	ASSERT_EQ(query_events(dev_fd2, events, 2), 1);
	ASSERT_EQ(events[0].id, (__u64)id2);
	ASSERT_EQ(events[0].events, own_unown);
	ASSERT_EQ(query_events(self->dev_fd, events, 2), 1);
	ASSERT_EQ(events[0].id, (__u64)id);
	ASSERT_EQ(events[0].events, own_unown);

	ASSERT_EQ(del_monitor(dev_fd2, id2, WRAPFD_EVENTS_MASK), 0);
	ASSERT_EQ(cycle_ownership(wrapfd), 0);
	ASSERT_EQ(query_events(dev_fd2, events, 2), 0);
	ASSERT_EQ(query_events(self->dev_fd, events, 2), 1);
	ASSERT_EQ(events[0].id, (__u64)id);

	ASSERT_GE(add_monitor(dev_fd2, wrapfd, own_unown), 0);
	close(dev_fd2);
	ASSERT_EQ(cycle_ownership(wrapfd), 0);
	ASSERT_EQ(query_events(self->dev_fd, events, 2), 1);
	ASSERT_EQ(events[0].id, (__u64)id);
	ASSERT_EQ(events[0].events, own_unown);
	close(wrapfd);
}

/*
 * QUERY_EVENTS returns 0 when idle, drains up to @len pending events per call, and restores
 * drained events (preserving POLLIN and their original timestamp) if copying either the events
 * array or the event count to userspace fails with EFAULT.
 */
TEST_F(wrapfd_tests, query_events)
{
	const __u32 own_unown = WRAPFD_EVENT_OWN | WRAPFD_EVENT_UNOWN;
	struct wrapfd_event events[2] = {};
	struct wrapfd_events *query_args;
	__u64 before_ts, after_ts;
	int wrapfd1, wrapfd2;
	__u64 remaining_id;
	__s64 id1, id2;
	void *rdonly;

	wrapfd1 = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_GE(wrapfd1, 0);
	wrapfd2 = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_GE(wrapfd2, 0);
	id1 = add_monitor(self->dev_fd, wrapfd1, own_unown);
	ASSERT_GE(id1, 0);
	id2 = add_monitor(self->dev_fd, wrapfd2, own_unown);
	ASSERT_GE(id2, 0);

	/* Querying when no events have triggered returns 0 */
	ASSERT_FALSE(events_pending(self->dev_fd));
	ASSERT_EQ(query_events(self->dev_fd, events, 2), 0);

	/* Querying with len == 1 when 2 monitors have pending events drains 1 at a time */
	before_ts = monotonic_ns();
	ASSERT_EQ(cycle_ownership(wrapfd1), 0);
	ASSERT_EQ(cycle_ownership(wrapfd2), 0);
	after_ts = monotonic_ns();
	ASSERT_TRUE(events_pending(self->dev_fd));

	ASSERT_EQ(query_events(self->dev_fd, events, 1), 1);
	ASSERT_TRUE(events[0].id == (__u64)id1 || events[0].id == (__u64)id2);
	remaining_id = events[0].id == (__u64)id1 ? (__u64)id2 : (__u64)id1;
	ASSERT_TRUE(events_pending(self->dev_fd));

	/*
	 * Failing to copy the events array or the event count (EFAULT) restores the drained event
	 * so /dev/wrapfd still polls readable and the next query reports it.
	 */
	rdonly = mmap(NULL, self->page_size, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(rdonly, MAP_FAILED);
	query_args = rdonly;
	*query_args = (struct wrapfd_events){ .len = 2, .arr = (__u64)events };
	ASSERT_EQ(mprotect(rdonly, self->page_size, PROT_READ), 0);

	ASSERT_EQ(query_events(self->dev_fd, rdonly, 2), -EFAULT);
	ASSERT_TRUE(events_pending(self->dev_fd));

	memset(events, 0, sizeof(events));
	ASSERT_TRUE(ioctl(self->dev_fd, WRAPFD_DEV_IOC_QUERY_EVENTS, query_args) < 0 &&
		    errno == EFAULT);
	ASSERT_TRUE(events_pending(self->dev_fd));
	ASSERT_EQ(munmap(rdonly, self->page_size), 0);

	memset(events, 0, sizeof(events));
	ASSERT_EQ(query_events(self->dev_fd, events, 2), 1);
	ASSERT_EQ(events[0].id, remaining_id);
	ASSERT_EQ(events[0].events, own_unown);
	ASSERT_GE(events[0].timestamp, before_ts);
	ASSERT_LE(events[0].timestamp, after_ts);
	ASSERT_FALSE(events_pending(self->dev_fd));
	ASSERT_EQ(query_events(self->dev_fd, events, 2), 0);

	close(wrapfd2);
	close(wrapfd1);
}

/*
 * Behaviour tests. Each pins one behaviour of the wrapfd uapi that userspace buffer management
 * relies on: ownership across processes and threads, mappings held by other processes, dead
 * owners, and the state transitions of EMPTY, REWRAP and LOAD. Each runs on a wrap and a dma-buf
 * of its own, so that every behaviour has a result of its own.
 */

/* Loads the whole content file into @wrapfd. Returns 0, or -errno. */
static int load_all(FIXTURE_DATA(wrapfd_tests) *self, int wrapfd)
{
	return ret_or_errno(wrapfd_load(wrapfd, self->fd, 0, 0, self->size));
}

/*
 * Threads hand their results back to the test thread, which checks them: the harness is not
 * thread-safe. A thread function returns its int result as its exit value. The probes of the
 * LOAD-gate tests run the same functions.
 */
#define THREAD_RET(ret) ((void *)(intptr_t)(ret))

/* Runs @fn(@arg) on another thread of this process and returns its result. */
static int run_on_thread(struct __test_metadata *_metadata, void *(*fn)(void *), void *arg)
{
	pthread_t thread;
	void *ret;

	ASSERT_EQ(0, pthread_create(&thread, NULL, fn, arg));
	ASSERT_EQ(0, pthread_join(thread, &ret));
	return (int)(intptr_t)ret;
}

static void *thread_acquire(void *wrapfd)
{
	return THREAD_RET(ret_or_errno(wrapfd_acquire_ownership(*(int *)wrapfd)));
}

static void *thread_release(void *wrapfd)
{
	return THREAD_RET(ret_or_errno(wrapfd_release_ownership(*(int *)wrapfd)));
}

static void *thread_empty(void *wrapfd)
{
	return THREAD_RET(ret_or_errno(wrapfd_empty(*(int *)wrapfd)));
}

static void *thread_get_state(void *wrapfd)
{
	return THREAD_RET(state_of(*(int *)wrapfd));
}

/* A LOAD of @len bytes of @fd at @offs into @wrapfd, at the same offset in the buffer. */
struct load_args {
	int wrapfd;
	int fd;
	size_t offs;
	size_t len;
};

static void *thread_load(void *p)
{
	struct load_args *args = p;

	return THREAD_RET(ret_or_errno(wrapfd_load(args->wrapfd, args->fd, args->offs, args->offs,
						   args->len)));
}

struct rewrap_args {
	int wrapfd;
	int new_fd;	/* out: the result of REWRAP */
	int new_state;	/* out: the state of the new wrap */
};

static void *thread_rewrap(void *p)
{
	struct rewrap_args *args = p;

	args->new_fd = ret_or_errno(wrapfd_rewrap(args->wrapfd, PROT_READ));
	if (args->new_fd < 0)
		return THREAD_RET(args->new_fd);
	args->new_state = state_of(args->new_fd);
	return THREAD_RET(0);
}

/*
 * The wrap that REWRAP returns starts unowned, so another process can acquire it while the old
 * wrap is still owned. Closing the old wrap leaves the new wrap's state intact, and the new wrap
 * can still be acquired.
 */
TEST_F(wrapfd_tests, rewrapped_wrap_is_independent_of_old_wrap)
{
	struct worker wk;
	int wrapfd, wrapfd2;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, load_all(self, wrapfd));
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	wrapfd2 = ret_or_errno(wrapfd_rewrap(wrapfd, PROT_READ));
	ASSERT_LE(0, wrapfd2);

	if (!worker_start(_metadata, &wk)) {
		EXPECT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd2)));
		EXPECT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd2)));
		worker_exit(_metadata);
	}
	worker_join(_metadata, &wk);

	close(wrapfd);
	ASSERT_EQ(WRAPFD_CONTENT_RDONLY, state_of(wrapfd2));
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd2)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd2)));
	close(wrapfd2);
}

/*
 * Ownership belongs to the process: another thread of the owner can LOAD into and EMPTY the
 * wrap.
 */
TEST_F(wrapfd_tests, other_thread_of_owner_can_load_and_empty)
{
	struct load_args load;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));

	load = (struct load_args){ .wrapfd = wrapfd, .fd = self->fd, .len = self->size };
	ASSERT_EQ(0, run_on_thread(_metadata, thread_load, &load));
	ASSERT_EQ(0, cmp_content(_metadata, self, wrapfd, 0, 0, self->size));

	ASSERT_EQ(0, run_on_thread(_metadata, thread_empty, &wrapfd));
	ASSERT_EQ(WRAPFD_CONTENT_EMPTY, state_of(wrapfd));
	ASSERT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
	close(wrapfd);
}

#define LEADER_EXIT_WAIT_MS	5000

struct owner_leader_exit_args {
	struct __test_metadata *_metadata;
	int wrapfd;
	pid_t leader_tid;
};

static void *owner_leader_exit_thread(void *arg)
{
	struct owner_leader_exit_args *args = arg;
	struct __test_metadata *_metadata = args->_metadata;
	char state = 0;

	/* Wait until the main thread (thread group leader) becomes a zombie ('Z'). */
	for (int ms = 0; ms < LEADER_EXIT_WAIT_MS; ms++) {
		state = task_state(args->leader_tid);
		if (state == 'Z')
			break;
		usleep(1000);
	}
	EXPECT_EQ('Z', state) {
		close(args->wrapfd);
		worker_exit(_metadata);
	}

	EXPECT_EQ(0, ret_or_errno(wrapfd_empty(args->wrapfd))) {
		close(args->wrapfd);
		worker_exit(_metadata);
	}
	EXPECT_EQ(WRAPFD_CONTENT_EMPTY, state_of(args->wrapfd));
	EXPECT_EQ(0, ret_or_errno(wrapfd_release_ownership(args->wrapfd)));
	close(args->wrapfd);
	worker_exit(_metadata);
}

/*
 * Ownership belongs to the process, not its main thread (thread group leader): after the main
 * thread creates a wrap, acquires ownership and exits via pthread_exit(), another thread of the
 * process can still EMPTY the wrap, showing that ownership survives in spite of the thread group
 * leader's death.
 *
 * This runs inside a forked worker so the test process itself never calls pthread_exit(), keeping
 * test fixture teardown and ASSERT_* handling in kselftest_harness.h intact.
 */
TEST_F(wrapfd_tests, ownership_survives_main_thread_exit)
{
	static struct owner_leader_exit_args args;
	struct worker wk;

	if (!worker_start(_metadata, &wk)) {
		pthread_t thread;
		int wrapfd, ret;

		wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
		EXPECT_LE(0, wrapfd)
			worker_exit(_metadata);

		EXPECT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)))
			worker_exit(_metadata);

		args = (struct owner_leader_exit_args){
			._metadata = _metadata,
			.wrapfd = wrapfd,
			.leader_tid = getpid(),
		};
		ret = pthread_create(&thread, NULL, owner_leader_exit_thread, &args);
		if (ret) {
			EXPECT_EQ(0, ret);
			worker_exit(_metadata);
		}
		pthread_exit(NULL);
	}
	worker_join(_metadata, &wk);
}

/*
 * RELEASE from another thread of the owner ends the process's ownership: EMPTY from the acquiring
 * thread then fails with EBUSY, and another process can acquire the wrap.
 */
TEST_F(wrapfd_tests, release_by_other_thread_of_owner_ends_ownership)
{
	struct worker wk;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, load_all(self, wrapfd));
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));

	ASSERT_EQ(0, run_on_thread(_metadata, thread_release, &wrapfd));
	ASSERT_EQ(-EBUSY, ret_or_errno(wrapfd_empty(wrapfd)));

	if (!worker_start(_metadata, &wk)) {
		EXPECT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
		EXPECT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
		worker_exit(_metadata);
	}
	worker_join(_metadata, &wk);

	/* The EBUSY came from the lost ownership. */
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_empty(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
	close(wrapfd);
}

/*
 * While another process owns the wrap, ACQUIRE fails with EBUSY, also after the owner emptied it:
 * the owner check comes before the content check. ENOENT appears only once the owner released the
 * empty wrap.
 */
TEST_F(wrapfd_tests, acquire_fails_ebusy_while_other_process_owns)
{
	struct worker wk;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, load_all(self, wrapfd));

	if (!worker_start(_metadata, &wk)) {
		EXPECT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
		worker_ready(&wk);
		worker_wait_go(&wk);
		EXPECT_EQ(0, ret_or_errno(wrapfd_empty(wrapfd)));
		worker_ready(&wk);
		worker_wait_go(&wk);
		EXPECT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
		worker_exit(_metadata);
	}
	worker_wait_ready(_metadata, &wk);
	/* owned, with content */
	EXPECT_EQ(-EBUSY, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	worker_go(_metadata, &wk);
	worker_wait_ready(_metadata, &wk);
	/* owned, empty */
	EXPECT_EQ(-EBUSY, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	worker_go(_metadata, &wk);
	worker_join(_metadata, &wk);
	/* unowned, empty */
	ASSERT_EQ(-ENOENT, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	close(wrapfd);
}

/* A second ACQUIRE by the owner succeeds, and ownership is not counted: one RELEASE ends it. */
TEST_F(wrapfd_tests, owner_reacquire_succeeds_and_one_release_ends_ownership)
{
	struct worker wk;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, load_all(self, wrapfd));
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));

	if (!worker_start(_metadata, &wk)) {
		EXPECT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
		EXPECT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
		worker_exit(_metadata);
	}
	worker_join(_metadata, &wk);
	close(wrapfd);
}

/*
 * The owner can RELEASE while a guest process maps the wrap; ownership ends and the mapping stays
 * valid.
 */
TEST_F(wrapfd_tests, release_succeeds_while_mapped)
{
	struct worker wk;
	void *ptr;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, load_all(self, wrapfd));
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_allow_guests(wrapfd)));

	if (!worker_start(_metadata, &wk)) {
		ptr = mmap(NULL, self->size, PROT_READ, MAP_SHARED, wrapfd, 0);
		EXPECT_NE(MAP_FAILED, ptr)
			worker_exit(_metadata);
		worker_ready(&wk);
		worker_wait_go(&wk);
		munmap(ptr, self->size);
		worker_exit(_metadata);
	}
	worker_wait_ready(_metadata, &wk);
	EXPECT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
	worker_go(_metadata, &wk);
	worker_join(_metadata, &wk);

	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
	close(wrapfd);
}

/*
 * While a guest process maps the wrap, the owner's EMPTY and REWRAP fail with EINVAL and leave the
 * content in place. Once the guest has unmapped, EMPTY succeeds.
 */
TEST_F(wrapfd_tests, empty_and_rewrap_fail_einval_when_mapped_by_other_process)
{
	struct worker wk;
	void *ptr;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, load_all(self, wrapfd));
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_allow_guests(wrapfd)));

	if (!worker_start(_metadata, &wk)) {
		ptr = mmap(NULL, self->size, PROT_READ, MAP_SHARED, wrapfd, 0);
		EXPECT_NE(MAP_FAILED, ptr)
			worker_exit(_metadata);
		worker_ready(&wk);
		worker_wait_go(&wk);
		munmap(ptr, self->size);
		worker_exit(_metadata);
	}
	worker_wait_ready(_metadata, &wk);
	EXPECT_EQ(-EINVAL, ret_or_errno(wrapfd_empty(wrapfd)));
	EXPECT_EQ(-EINVAL, ret_or_errno(wrapfd_rewrap(wrapfd, PROT_READ)));
	EXPECT_EQ(WRAPFD_CONTENT_RDWR, state_of(wrapfd));
	worker_go(_metadata, &wk);
	worker_join(_metadata, &wk);

	/* The EINVALs came from the mapping. */
	ASSERT_EQ(0, ret_or_errno(wrapfd_empty(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
	close(wrapfd);
}

/*
 * After another thread of the owner moved the content out with REWRAP, EMPTY on the old wrap fails
 * with ENOENT: REWRAP is atomic, so EMPTY never sees a half-moved wrap.
 */
TEST_F(wrapfd_tests, empty_after_rewrap_by_other_thread_fails_enoent)
{
	struct rewrap_args rewrap;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, load_all(self, wrapfd));
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));

	rewrap = (struct rewrap_args){ .wrapfd = wrapfd };
	ASSERT_EQ(0, run_on_thread(_metadata, thread_rewrap, &rewrap));
	ASSERT_EQ(WRAPFD_CONTENT_RDONLY, rewrap.new_state);

	ASSERT_EQ(-ENOENT, ret_or_errno(wrapfd_empty(wrapfd)));
	close(rewrap.new_fd);
	close(wrapfd);
}

/*
 * A REWRAP that fails after its checks passed (here no fd can be allocated, EMFILE) leaves the
 * content in the old wrap with its state unchanged.
 */
TEST_F(wrapfd_tests, rewrap_failure_leaves_content_in_place)
{
	const struct rlimit no_files = { 0, 0 };
	struct worker wk;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, load_all(self, wrapfd));

	if (!worker_start(_metadata, &wk)) {
		EXPECT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
		EXPECT_EQ(0, setrlimit(RLIMIT_NOFILE, &no_files));
		EXPECT_EQ(-EMFILE, ret_or_errno(wrapfd_rewrap(wrapfd, PROT_READ | PROT_WRITE)));
		EXPECT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
		worker_exit(_metadata);
	}
	worker_join(_metadata, &wk);

	ASSERT_EQ(WRAPFD_CONTENT_RDWR, state_of(wrapfd));
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
	close(wrapfd);
}

/*
 * LOAD fails with EINVAL when the range runs past the end of the source file or of the buffer,
 * and the wrap stays usable.
 */
TEST_F(wrapfd_tests, load_rejects_out_of_range_einval)
{
	off_t bufsize;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	/* The buffer is page-rounded, so it ends after the content file. */
	bufsize = ret_or_errno(lseek(wrapfd, 0, SEEK_END));
	ASSERT_EQ((off_t)ALIGN(self->size, self->page_size), bufsize);
	ASSERT_EQ(-EINVAL, ret_or_errno(wrapfd_load(wrapfd, self->fd, 1, 0, self->size)));
	ASSERT_EQ(-EINVAL, ret_or_errno(wrapfd_load(wrapfd, self->fd, 0, bufsize, 1)));
	ASSERT_EQ(0, load_all(self, wrapfd));
	close(wrapfd);
}

/* GET_STATE has no owner check: it works from a process that does not own the wrap. */
TEST_F(wrapfd_tests, get_state_by_non_owner_process_succeeds_while_owned)
{
	struct worker wk;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, load_all(self, wrapfd));
	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));

	if (!worker_start(_metadata, &wk)) {
		EXPECT_EQ(WRAPFD_CONTENT_RDWR, state_of(wrapfd));
		worker_exit(_metadata);
	}
	worker_join(_metadata, &wk);

	ASSERT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
	close(wrapfd);
}

/*
 * A failed lseek on an empty wrap has no side effect: ACQUIRE afterwards still fails with ENOENT
 * (empty), not EINVAL. The C driver (android16-6.12) returns EINVAL here, b/567187927.
 */
TEST_F(wrapfd_tests, wrap_lseek_end_on_empty_wrap_has_no_side_effect)
{
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_empty(wrapfd)));
	ASSERT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));

	ASSERT_EQ(-ENOENT, ret_or_errno(lseek(wrapfd, 0, SEEK_END)));
	ASSERT_EQ(-ENOENT, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	close(wrapfd);
}

/*
 * LOAD succeeds while another process maps the unowned wrap, and that existing mapping shows the
 * loaded bytes once LOAD has returned.
 */
TEST_F(wrapfd_tests, mapping_held_across_load_shows_loaded_bytes)
{
	struct worker wk;
	void *ptr;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	if (!worker_start(_metadata, &wk)) {
		ptr = mmap(NULL, self->size, PROT_READ, MAP_SHARED, wrapfd, 0);
		EXPECT_NE(MAP_FAILED, ptr)
			worker_exit(_metadata);
		worker_ready(&wk);
		worker_wait_go(&wk);
		EXPECT_EQ(0, memcmp(ptr, self->content, self->size));
		munmap(ptr, self->size);
		worker_exit(_metadata);
	}
	worker_wait_ready(_metadata, &wk);
	EXPECT_EQ(0, load_all(self, wrapfd));
	worker_go(_metadata, &wk);
	worker_join(_metadata, &wk);
	close(wrapfd);
}

/*
 * Behaviour while a LOAD is in flight. The LOAD is held inside the driver (load_gate.h), and the
 * call under test runs on another thread as a probe, which either returns while the LOAD is held
 * or waits for it.
 */

/*
 * Holds a LOAD of @len bytes at offset @offs of the content file into @wrapfd, at the same offset
 * in the buffer. Returns false if the test was skipped because the kernel cannot hold a LOAD.
 */
static bool hold_load(struct __test_metadata *_metadata, FIXTURE_DATA(wrapfd_tests) *self,
		      struct load_gate *gate, int wrapfd, size_t offs, size_t len)
{
	int ret = load_gate_hold(gate, wrapfd, self->fd, offs, offs, len);

	if (ret == -ENODEV)
		SKIP(return false, "cannot hold a LOAD: the kernel lacks sw_sync or debugfs");
	ASSERT_EQ(0, ret);
	ASSERT_EQ(0, load_gate_wait_held(gate));
	return true;
}

/*
 * While a LOAD is in flight on an unowned wrap, ACQUIRE fails with EINVAL at once instead of
 * waiting for the LOAD.
 */
TEST_F(wrapfd_tests, acquire_fails_einval_during_load)
{
	enum probe_outcome outcome;
	struct load_gate gate;
	struct probe probe;
	int wrapfd, ret;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	if (!hold_load(_metadata, self, &gate, wrapfd, 0, self->size))
		return;
	ASSERT_EQ(0, probe_start(&probe, thread_acquire, wrapfd, &wrapfd));
	outcome = probe_settle(&probe);
	ASSERT_EQ(0, load_gate_release(&gate));
	ret = probe_join(&probe);
	/* Undo an ACQUIRE that waited for the LOAD and succeeded. */
	if (!ret)
		wrapfd_release_ownership(wrapfd);

	ASSERT_EQ(PROBE_RETURNED, outcome);
	ASSERT_EQ(-EINVAL, ret);
	close(wrapfd);
}

/*
 * While a LOAD is in flight, the owner's EMPTY and REWRAP fail with EINVAL at once, and the loaded
 * content stays.
 */
TEST_F(wrapfd_tests, empty_and_rewrap_fail_einval_during_load)
{
	enum probe_outcome empty_outcome, rewrap_outcome;
	int wrapfd, empty_ret, rewrap_ret;
	struct rewrap_args rewrap_args;
	struct probe empty, rewrap;
	struct load_gate gate;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	/* The loader is another thread of the owner. */
	if (!hold_load(_metadata, self, &gate, wrapfd, 0, self->size))
		return;
	ASSERT_EQ(0, probe_start(&empty, thread_empty, wrapfd, &wrapfd));
	rewrap_args = (struct rewrap_args){ .wrapfd = wrapfd };
	ASSERT_EQ(0, probe_start(&rewrap, thread_rewrap, wrapfd, &rewrap_args));
	empty_outcome = probe_settle(&empty);
	rewrap_outcome = probe_settle(&rewrap);
	ASSERT_EQ(0, load_gate_release(&gate));
	empty_ret = probe_join(&empty);
	rewrap_ret = probe_join(&rewrap);
	if (!rewrap_ret)
		close(rewrap_args.new_fd);

	ASSERT_EQ(PROBE_RETURNED, empty_outcome);
	ASSERT_EQ(PROBE_RETURNED, rewrap_outcome);
	ASSERT_EQ(-EINVAL, empty_ret);
	ASSERT_EQ(-EINVAL, rewrap_ret);
	ASSERT_EQ(WRAPFD_CONTENT_RDWR, state_of(wrapfd));
	ASSERT_EQ(0, ret_or_errno(wrapfd_release_ownership(wrapfd)));
	close(wrapfd);
}

/*
 * While a LOAD is in flight, the owner's RELEASE succeeds, and returns at once instead of waiting
 * for the LOAD.
 */
TEST_F(wrapfd_tests, release_succeeds_during_load)
{
	enum probe_outcome outcome;
	struct load_gate gate;
	struct probe probe;
	int wrapfd, ret;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	ASSERT_EQ(0, ret_or_errno(wrapfd_acquire_ownership(wrapfd)));
	if (!hold_load(_metadata, self, &gate, wrapfd, 0, self->size))
		return;
	ASSERT_EQ(0, probe_start(&probe, thread_release, wrapfd, &wrapfd));
	outcome = probe_settle(&probe);
	ASSERT_EQ(0, load_gate_release(&gate));
	ret = probe_join(&probe);
	/* Undo a RELEASE that failed. */
	if (ret)
		wrapfd_release_ownership(wrapfd);

	ASSERT_EQ(PROBE_RETURNED, outcome);
	ASSERT_EQ(0, ret);
	close(wrapfd);
}

/* GET_STATE returns the current state at once while a LOAD is in flight. */
TEST_F(wrapfd_tests, get_state_returns_without_waiting_during_load)
{
	enum probe_outcome outcome;
	struct load_gate gate;
	struct probe probe;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	if (!hold_load(_metadata, self, &gate, wrapfd, 0, self->size))
		return;
	ASSERT_EQ(0, probe_start(&probe, thread_get_state, wrapfd, &wrapfd));
	outcome = probe_settle(&probe);
	ASSERT_EQ(0, load_gate_release(&gate));
	ASSERT_EQ(WRAPFD_CONTENT_RDWR, probe_join(&probe));

	ASSERT_EQ(PROBE_RETURNED, outcome);
	close(wrapfd);
}

/*
 * Two LOADs into disjoint halves of one unowned wrap, the second started while the first is held
 * in flight, both succeed, and the buffer then holds both halves.
 */
TEST_F(wrapfd_tests, concurrent_loads_into_same_wrap_succeed)
{
	size_t half = self->size / 2;
	enum probe_outcome outcome;
	struct load_args second;
	struct load_gate gate;
	struct probe probe;
	int wrapfd;

	wrapfd = wrapfd_wrap(self->dev_fd, self->dmabuf_fd, PROT_READ | PROT_WRITE);
	ASSERT_LE(0, wrapfd);

	if (!hold_load(_metadata, self, &gate, wrapfd, 0, half))
		return;
	second = (struct load_args){ .wrapfd = wrapfd, .fd = self->fd, .offs = half,
				     .len = self->size - half };
	ASSERT_EQ(0, probe_start(&probe, thread_load, wrapfd, &second));
	/*
	 * The second LOAD blocks inside the driver: on the same fence or, with a driver that holds
	 * the wrap's lock across a LOAD, on that lock. Which of the two is not asserted.
	 */
	outcome = probe_settle(&probe);
	ASSERT_EQ(0, load_gate_release(&gate));
	ASSERT_EQ(0, probe_join(&probe));

	ASSERT_NE(PROBE_RUNNING, outcome);
	ASSERT_EQ(0, cmp_content(_metadata, self, wrapfd, 0, 0, self->size));
	close(wrapfd);
}

TEST_HARNESS_MAIN
