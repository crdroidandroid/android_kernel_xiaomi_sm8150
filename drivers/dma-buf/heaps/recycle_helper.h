/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Reusable scatterlist and folio recycling helpers for DMA-BUF heap exporters
 *
 * Copyright (C) 2026 Google LLC.
 */

#ifndef _RECYCLE_HELPER_H
#define _RECYCLE_HELPER_H

#include <linux/align.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>

/*
 * Maximum folio order representable in a single scatterlist segment (PAGE_SIZE << ord <= SZ_2G <
 * UINT_MAX on both 32-bit and 64-bit).
 */
#define SG_RECYCLE_MAX_ORDERS (32 - PAGE_SHIFT)
#define SG_RECYCLE_UNASSIGNED U32_MAX

/**
 * typedef sg_recycle_alloc_fn - allocate folio pages for remaining capacity
 * @priv:		exporter private context passed to sg_recycle_plan_prepare()
 * @size_remaining:	remaining size in bytes (PAGE_SIZE aligned)
 * @max_order:		upper bound page order hint
 *
 * Returned pages may be order-0 pages or __GFP_COMP compound head pages of order <= @max_order with
 * page_size(page) <= @size_remaining and must already be zeroed (e.g. __GFP_ZERO).
 *
 * Return: pointer to head struct page on success, or NULL on failure.
 */
typedef struct page *(*sg_recycle_alloc_fn)(void *priv, unsigned long size_remaining,
					    unsigned int max_order);

/**
 * struct sg_recycle_folio - a donor folio and its planned destination output
 * @page:	head page of the donor folio
 * @dst_out:	index of the output buffer receiving this folio, or SG_RECYCLE_UNASSIGNED
 */
struct sg_recycle_folio {
	struct page *page;
	u32 dst_out;
};

/**
 * struct sg_recycle_plan - assignment of donor folios to output sg_tables
 * @out_count:		number of output sg_tables
 * @folios:		donor folios, sorted by order descending
 * @bucket_start:	index in @folios of the first folio of each order
 * @bucket_end:		index in @folios one past the last folio of each order. Each order's
 *			bucket is the half-open range [bucket_start, bucket_end), so its length is
 *			the number of folios of that order.
 * @alloc_lists:	per-output lists of newly allocated folios, in descending order, linked
 *			through page->lru
 * @out_tables:		allocated but unpopulated output sg_tables
 * @cur_sg:		per-output scatterlist cursors used while populating @out_tables
 */
struct sg_recycle_plan {
	u32 out_count;
	struct sg_recycle_folio *folios;
	size_t bucket_start[SG_RECYCLE_MAX_ORDERS];
	size_t bucket_end[SG_RECYCLE_MAX_ORDERS];
	struct list_head *alloc_lists;
	struct sg_table *out_tables;
	struct scatterlist **cur_sg;
};

static inline void sg_recycle_plan_free(struct sg_recycle_plan *plan)
{
	kvfree(plan->folios);
	kfree(plan->alloc_lists);
	kfree(plan->out_tables);
	kfree(plan->cur_sg);
	memset(plan, 0, sizeof(*plan));
}

/**
 * sg_recycle_plan_abort() - free a plan without touching any donor folio
 * @plan:	plan initialized by sg_recycle_plan_prepare(), or zeroed
 */
static inline void sg_recycle_plan_abort(struct sg_recycle_plan *plan)
{
	for (u32 i = 0; i < plan->out_count; i++) {
		struct page *sp, *tmp_sp;

		list_for_each_entry_safe(sp, tmp_sp, &plan->alloc_lists[i], lru) {
			list_del(&sp->lru);
			__free_pages(sp, compound_order(sp));
		}
		sg_free_table(&plan->out_tables[i]);
	}
	sg_recycle_plan_free(plan);
}

/*
 * Validate donor sg_tables and count donor folios by order. The counts size plan->folios and drive
 * the counting sort in sg_recycle_sort_donors().
 */
static inline int sg_recycle_count_donors(u32 in_count, struct sg_table **in_tables,
					  size_t *order_counts)
{
	for (u32 i = 0; i < in_count; i++) {
		struct scatterlist *sg;
		int s;

		if (!in_tables[i] || !in_tables[i]->sgl)
			return -EINVAL;

		for_each_sgtable_sg(in_tables[i], sg, s) {
			unsigned long off = 0;

			if (!sg->length || sg->offset || !PAGE_ALIGNED(sg->length))
				return -EINVAL;

			while (off < sg->length) {
				struct page *pg = nth_page(sg_page(sg), off >> PAGE_SHIFT);
				struct folio *folio = page_folio(pg);
				unsigned int fo = folio_order(folio);
				unsigned long fbytes = PAGE_SIZE << fo;

				/*
				 * Donor pages must be folio head pages with non-zero refcounts
				 * (commit takes extra refs with get_page()) and an order that fits
				 * within the order_counts array.
				 */
				if (WARN_ON_ONCE(folio_page_idx(folio, pg) ||
						 !folio_ref_count(folio) ||
						 fo >= SG_RECYCLE_MAX_ORDERS))
					return -EINVAL;

				/*
				 * The SG entry must cover the entire folio so we never sub-slice a
				 * compound folio.
				 */
				if (WARN_ON_ONCE(sg->length - off < fbytes))
					return -EINVAL;

				order_counts[fo]++;
				off += fbytes;
			}
		}
	}

	return 0;
}

/*
 * Counting-sort all donor folios into plan->folios in descending order, laying out one contiguous
 * bucket [bucket_start[ord], bucket_end[ord]) per order.
 */
static inline int sg_recycle_sort_donors(struct sg_recycle_plan *plan, u32 in_count,
					 struct sg_table **in_tables, const size_t *order_counts)
{
	/*
	 * Cursor into each order's bucket: starts at bucket_start[ord], and step 2 of the counting
	 * sort uses write_pos[fo]++ to place each folio in the next free slot of its bucket.
	 */
	size_t write_pos[SG_RECYCLE_MAX_ORDERS];

	/* Running total while laying out the buckets: the index where the next bucket begins. */
	size_t pos = 0;

	/*
	 * Counting sort, step 1: turn the per-order counts into one contiguous bucket per order in
	 * plan->folios, highest order first. E.g. two order-8, three order-4 and five order-0
	 * folios give buckets [0, 2), [2, 5) and [5, 10).
	 */
	for (int ord = SG_RECYCLE_MAX_ORDERS - 1; ord >= 0; ord--) {
		plan->bucket_start[ord] = pos;
		write_pos[ord] = pos;
		pos += order_counts[ord];
		plan->bucket_end[ord] = pos;
	}

	if (!pos)
		return 0;

	plan->folios = kvmalloc_array(pos, sizeof(*plan->folios), GFP_KERNEL);
	if (!plan->folios) {
		memset(plan, 0, sizeof(*plan));
		return -ENOMEM;
	}

	/*
	 * Counting sort, step 2: walk the donors again and place each folio in the bucket for its
	 * order, not yet assigned to an output.
	 */
	for (u32 i = 0; i < in_count; i++) {
		struct scatterlist *sg;
		int s;

		for_each_sgtable_sg(in_tables[i], sg, s) {
			unsigned long off = 0;

			while (off < sg->length) {
				struct page *pg = nth_page(sg_page(sg), off >> PAGE_SHIFT);
				unsigned int fo = compound_order(pg);
				size_t idx = write_pos[fo]++;

				plan->folios[idx].page = pg;
				plan->folios[idx].dst_out = SG_RECYCLE_UNASSIGNED;
				off += PAGE_SIZE << fo;
			}
		}
	}

	return 0;
}

/*
 * Planning Phase 1: Assign whole donor folios to outputs, from the highest order down to 0. A
 * folio is only assigned to an output with at least that much left to fill, so it's never split.
 *
 * When there aren't enough folios of an order for every output, they go first to the smaller
 * aligned tails of the outputs. Remainders that are multiples of large blocks are left intact, so
 * Planning Phase 2 can attempt to fill them with large newly allocated folios, though the allocator
 * may return smaller ones. For example, with a single 64K donor folio, outputs of 1M and 1M + 64K,
 * and 1M max-order folios, the 64K folio goes to the 1M + 64K output, and Planning Phase 2 can
 * attempt a 1M folio for each output. Giving it to the 1M output instead would leave 960K there,
 * which Planning Phase 2 could only fill with 64K or smaller folios.
 */
static inline void sg_recycle_assign_donors(struct sg_recycle_plan *plan, unsigned long *rem,
					    unsigned int *nents, unsigned int max_order)
{
	for (int ord = SG_RECYCLE_MAX_ORDERS - 1; ord >= 0; ord--) {
		size_t cur = plan->bucket_start[ord];
		size_t end = plan->bucket_end[ord];
		unsigned long fbytes = PAGE_SIZE << ord;

		if (cur == end)
			continue;

		/*
		 * Treat rem[i] as a sum of power-of-two chunks (its set bits). Give this order's
		 * folios to the outputs' chunks smallest first, starting with chunks exactly the
		 * size of one folio, because larger chunks are the ones Planning Phase 2 can
		 * attempt to fill with larger newly allocated folios. Chunks of max_order and above
		 * are left to the pass below.
		 */
		for (unsigned int bit = ord; bit < max_order && cur < end; bit++) {
			unsigned long chunk = PAGE_SIZE << bit;

			for (u32 i = 0; i < plan->out_count && cur < end; i++) {
				if (!(rem[i] & chunk))
					continue;

				/* Fill output i's chunk with chunk / fbytes folios of this order */
				for (unsigned long n = chunk / fbytes; n && cur < end; n--) {
					plan->folios[cur++].dst_out = i;
					rem[i] -= fbytes;
					nents[i]++;
				}
			}
		}

		/* Give any folios of this order that are left to the outputs in order. */
		for (u32 i = 0; i < plan->out_count && cur < end; i++) {
			while (rem[i] >= fbytes && cur < end) {
				plan->folios[cur++].dst_out = i;
				rem[i] -= fbytes;
				nents[i]++;
			}
		}
	}
}

/*
 * Planning Phase 2: Allocate lower-order or shortfall folios for any remaining output bytes.
 */
static inline int sg_recycle_alloc_shortfall(struct sg_recycle_plan *plan, unsigned long *rem,
					     unsigned int *nents, unsigned int max_order,
					     sg_recycle_alloc_fn alloc_pages_cb, void *alloc_priv)
{
	for (u32 i = 0; i < plan->out_count; i++) {
		unsigned int cur_max_order = max_order;

		if (!rem[i])
			continue;

		if (!alloc_pages_cb)
			return -EINVAL;

		while (rem[i] > 0) {
			struct page *sp;
			unsigned int fo;

			if (fatal_signal_pending(current))
				return -EINTR;

			sp = alloc_pages_cb(alloc_priv, rem[i], cur_max_order);
			if (!sp)
				return -ENOMEM;

			fo = compound_order(sp);
			if (WARN_ON_ONCE(PageTail(sp) || fo > cur_max_order ||
					 (PAGE_SIZE << fo) > rem[i])) {
				__free_pages(sp, fo);
				return -EINVAL;
			}

			/*
			 * Nothing else uses the lru field of a page we just allocated (it isn't on
			 * an LRU list), so borrow it to queue the folio until commit or abort.
			 */
			list_add_tail(&sp->lru, &plan->alloc_lists[i]);
			rem[i] -= PAGE_SIZE << fo;

			/*
			 * Cap later requests for this output at this folio's order. If it's
			 * smaller than requested, the larger size just failed and isn't worth
			 * retrying. The cap also keeps the output's new folios in non-increasing
			 * order, which commit relies on.
			 */
			cur_max_order = fo;
			nents[i]++;
		}
	}

	return 0;
}

/* Planning Phase 3: Allocate all output sg_tables. */
static inline int sg_recycle_alloc_tables(struct sg_recycle_plan *plan, const unsigned int *nents)
{
	for (u32 i = 0; i < plan->out_count; i++) {
		int ret = sg_alloc_table(&plan->out_tables[i], nents[i], GFP_KERNEL);

		if (ret)
			return ret;

		plan->cur_sg[i] = plan->out_tables[i].sgl;
	}

	return 0;
}

/**
 * sg_recycle_plan_prepare() - plan recycling whole folios from donor sg_tables into outputs
 * @plan:		plan to initialize
 * @in_count:		number of donor sg_tables in @in_tables (may be 0 when @alloc_pages_cb is
 *			provided)
 * @in_tables:		donor sg_tables consisting of order-0 pages or __GFP_COMP compound pages;
 *			they are only read, and the donors must stay alive and unchanged until the
 *			plan is committed or aborted
 * @out_count:		number of outputs
 * @out_lens:		PAGE_SIZE-aligned target byte lengths of the outputs
 * @max_order:		maximum folio order supported by @alloc_pages_cb (donor folios may be of
 *			higher order, and are still reused whole)
 * @alloc_pages_cb:	callback to allocate replacement/shortfall folios
 * @alloc_priv:		private context passed to @alloc_pages_cb
 *
 * Performs every fallible step of recycling up front, so that sg_recycle_plan_commit() cannot
 * fail: assigns donor folios to outputs, allocates the folios the donors cannot provide, and
 * allocates the output sg_tables. Donor memory is never modified.
 *
 * Donor folios are sorted by order descending so the highest-order folios are reused first and
 * placed at the front of each output sg_table (preserving large-page alignment and discarding
 * low-order pages first on shrink). Compound (__GFP_COMP) folios are never sub-sliced across or
 * within buffers, guaranteeing that freeing any output buffer immediately releases all of its
 * backing memory without pinning unused tail pages. If an output's remaining size is smaller than
 * any remaining high-order donor folio, lower-order pages are allocated via @alloc_pages_cb and the
 * unconsumed donor folio is left to be freed with its donor.
 *
 * Return: 0 on success, or negative errno on failure (leaving @plan zeroed).
 */
static inline int sg_recycle_plan_prepare(struct sg_recycle_plan *plan, u32 in_count,
					  struct sg_table **in_tables, u32 out_count,
					  const u64 *out_lens, unsigned int max_order,
					  sg_recycle_alloc_fn alloc_pages_cb, void *alloc_priv)
{
	size_t order_counts[SG_RECYCLE_MAX_ORDERS] = {};
	unsigned int *nents = NULL;
	unsigned long *rem = NULL;
	int ret;

	memset(plan, 0, sizeof(*plan));

	if (!out_count)
		return -EINVAL;

	for (u32 i = 0; i < out_count; i++) {
		if (!out_lens[i] || out_lens[i] > ULONG_MAX ||
		    !PAGE_ALIGNED((unsigned long)out_lens[i]))
			return -EINVAL;
	}

	ret = sg_recycle_count_donors(in_count, in_tables, order_counts);
	if (ret)
		return ret;

	ret = sg_recycle_sort_donors(plan, in_count, in_tables, order_counts);
	if (ret)
		return ret;

	if (!plan->folios && !alloc_pages_cb)
		return -EINVAL;

	rem = kmalloc_array(out_count, sizeof(*rem), GFP_KERNEL);
	nents = kcalloc(out_count, sizeof(*nents), GFP_KERNEL);
	plan->alloc_lists = kmalloc_array(out_count, sizeof(*plan->alloc_lists), GFP_KERNEL);
	plan->out_tables = kcalloc(out_count, sizeof(*plan->out_tables), GFP_KERNEL);
	plan->cur_sg = kmalloc_array(out_count, sizeof(*plan->cur_sg), GFP_KERNEL);
	if (!rem || !nents || !plan->alloc_lists || !plan->out_tables || !plan->cur_sg) {
		ret = -ENOMEM;
		goto err_abort;
	}

	/* Every output starts with its whole length unfilled and no newly allocated folios. */
	for (u32 i = 0; i < out_count; i++) {
		rem[i] = (unsigned long)out_lens[i];
		INIT_LIST_HEAD(&plan->alloc_lists[i]);
	}
	plan->out_count = out_count;

	max_order = min_t(unsigned int, max_order, SG_RECYCLE_MAX_ORDERS - 1);

	sg_recycle_assign_donors(plan, rem, nents, max_order);

	ret = sg_recycle_alloc_shortfall(plan, rem, nents, max_order,
					 alloc_pages_cb, alloc_priv);
	if (ret)
		goto err_abort;

	ret = sg_recycle_alloc_tables(plan, nents);
	if (ret)
		goto err_abort;

	kfree(nents);
	kfree(rem);
	return 0;

err_abort:
	kfree(nents);
	kfree(rem);
	sg_recycle_plan_abort(plan);
	return ret;
}

/**
 * sg_recycle_plan_commit() - populate output sg_tables according to a prepared plan
 * @plan:	plan initialized by sg_recycle_plan_prepare()
 * @out_tables:	destination of each populated output sg_table
 *
 * Takes a reference on every donor folio assigned to an output, leaving the donors' own references
 * (and the contents of the folios) untouched, so it must be called while the donors are still
 * alive. Each donor frees only its own references when it is released, whenever that happens.
 * Cannot fail.
 */
static inline void sg_recycle_plan_commit(struct sg_recycle_plan *plan,
					  struct sg_table **out_tables)
{
	for (int ord = SG_RECYCLE_MAX_ORDERS - 1; ord >= 0; ord--) {
		unsigned long fbytes = PAGE_SIZE << ord;

		for (size_t i = plan->bucket_start[ord]; i < plan->bucket_end[ord]; i++) {
			struct sg_recycle_folio *f = &plan->folios[i];

			if (f->dst_out == SG_RECYCLE_UNASSIGNED)
				continue;

			get_page(f->page);
			sg_set_page(plan->cur_sg[f->dst_out], f->page, fbytes, 0);
			plan->cur_sg[f->dst_out] = sg_next(plan->cur_sg[f->dst_out]);
		}

		for (u32 i = 0; i < plan->out_count; i++) {
			while (!list_empty(&plan->alloc_lists[i])) {
				struct page *sp;

				sp = list_first_entry(&plan->alloc_lists[i], struct page, lru);
				if (compound_order(sp) != (unsigned int)ord)
					break;

				list_del(&sp->lru);
				sg_set_page(plan->cur_sg[i], sp, fbytes, 0);
				plan->cur_sg[i] = sg_next(plan->cur_sg[i]);
			}
		}
	}

	for (u32 i = 0; i < plan->out_count; i++)
		*out_tables[i] = plan->out_tables[i];

	sg_recycle_plan_free(plan);
}

#endif /* _RECYCLE_HELPER_H */
