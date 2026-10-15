// SPDX-License-Identifier: GPL-2.0-only
/*
 * RAM shadows for the modem EFS partitions on raphael test/Android boots.
 *
 * When raphael.ro_parts= makes modemst1, modemst2, fsg or fsc read-only, the
 * partition is instead copied into RAM once and every bio for it is served
 * from that copy: Qualcomm's rmt_storage can read and write the modem's EFS
 * as on msm-5.4, but nothing it writes ever reaches the UFS device. The copy
 * is read through the whole-disk device, which is not shadowed.
 */

#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/completion.h>
#include <linux/highmem.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/raphael-shadow.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#define RAPHAEL_SHADOW_MAX	8
#define RAPHAEL_SHADOW_MAX_SIZE	(64U << 20)

struct raphael_shadow {
	struct block_device *bdev;
	sector_t start;		/* first sector on the whole disk */
	sector_t nr_sects;
	void *buf;
	struct mutex lock;
	struct completion ready;
	int fill_err;
	bool written;
	struct work_struct fill_work;
	char name[PARTITION_META_INFO_VOLNAMELTH + 1];
};

static struct raphael_shadow raphael_shadows[RAPHAEL_SHADOW_MAX];
static int raphael_nr_shadows;

static const char *const raphael_shadow_names[] = {
	"modemst1", "modemst2", "fsg", "fsc",
};

bool raphael_shadow_wanted(const char *name)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(raphael_shadow_names); i++)
		if (!strcmp(name, raphael_shadow_names[i]))
			return true;
	return false;
}

static void raphael_shadow_fill(struct work_struct *work)
{
	struct raphael_shadow *s =
		container_of(work, struct raphael_shadow, fill_work);
	struct block_device *whole = bdev_whole(s->bdev);
	size_t size = (size_t)s->nr_sects << SECTOR_SHIFT;
	size_t off = 0;
	int err = 0;

	while (off < size && !err) {
		struct bio *bio = bio_alloc(whole, BIO_MAX_VECS, REQ_OP_READ,
					    GFP_KERNEL);
		size_t chunk = 0;

		bio->bi_iter.bi_sector = s->start + (off >> SECTOR_SHIFT);
		while (off + chunk < size) {
			void *p = s->buf + off + chunk;
			unsigned int len = min_t(size_t, PAGE_SIZE,
						 size - off - chunk);

			if (bio_add_page(bio, vmalloc_to_page(p), len,
					 offset_in_page(p)) != len)
				break;
			chunk += len;
		}
		err = submit_bio_wait(bio);
		bio_put(bio);
		off += chunk;
	}

	s->fill_err = err;
	if (err)
		pr_err("raphael-shadow: %s: reading the partition failed: %d\n",
		       s->name, err);
	else
		pr_info("raphael-shadow: %s: %zu KiB in RAM, writes stay in RAM\n",
			s->name, size >> 10);
	complete_all(&s->ready);
}

/* Called from add_partition() instead of making the partition read-only */
int raphael_shadow_add(struct block_device *bdev, sector_t start,
		       sector_t nr_sects, const char *name)
{
	struct raphael_shadow *s;
	size_t size = (size_t)nr_sects << SECTOR_SHIFT;

	if (raphael_nr_shadows >= RAPHAEL_SHADOW_MAX || !nr_sects ||
	    size > RAPHAEL_SHADOW_MAX_SIZE)
		return -E2BIG;

	s = &raphael_shadows[raphael_nr_shadows];
	s->buf = vzalloc(size);
	if (!s->buf)
		return -ENOMEM;

	s->bdev = bdev;
	s->start = start;
	s->nr_sects = nr_sects;
	strscpy(s->name, name, sizeof(s->name));
	mutex_init(&s->lock);
	init_completion(&s->ready);
	INIT_WORK(&s->fill_work, raphael_shadow_fill);
	/* publish before the partition can see any I/O */
	smp_store_release(&raphael_nr_shadows, raphael_nr_shadows + 1);
	queue_work(system_unbound_wq, &s->fill_work);

	return 0;
}

static struct raphael_shadow *raphael_shadow_find(struct block_device *bdev)
{
	int i, n = smp_load_acquire(&raphael_nr_shadows);

	for (i = 0; i < n; i++)
		if (raphael_shadows[i].bdev == bdev && bdev->bd_meta_info &&
		    !strcmp(bdev->bd_meta_info->volname,
			    raphael_shadows[i].name))
			return &raphael_shadows[i];
	return NULL;
}

static blk_status_t raphael_shadow_rw(struct raphael_shadow *s, struct bio *bio)
{
	size_t size = (size_t)s->nr_sects << SECTOR_SHIFT;
	bool write = op_is_write(bio_op(bio));
	struct bvec_iter iter;
	struct bio_vec bv;

	bio_for_each_segment(bv, bio, iter) {
		size_t off = (size_t)iter.bi_sector << SECTOR_SHIFT;
		void *p;

		if (off + bv.bv_len > size)
			return BLK_STS_IOERR;
		p = bvec_kmap_local(&bv);
		if (write)
			memcpy(s->buf + off, p, bv.bv_len);
		else
			memcpy(p, s->buf + off, bv.bv_len);
		kunmap_local(p);
	}
	if (write && !s->written) {
		s->written = true;
		pr_info("raphael-shadow: %s: first write, kept in RAM only\n",
			s->name);
	}
	return BLK_STS_OK;
}

/* Returns true when the bio was completed from the RAM shadow */
bool raphael_shadow_bio(struct bio *bio)
{
	struct raphael_shadow *s;
	blk_status_t status;

	if (likely(!smp_load_acquire(&raphael_nr_shadows)))
		return false;
	s = raphael_shadow_find(bio->bi_bdev);
	if (!s)
		return false;

	wait_for_completion(&s->ready);
	if (s->fill_err) {
		bio_io_error(bio);
		return true;
	}

	mutex_lock(&s->lock);
	switch (bio_op(bio)) {
	case REQ_OP_READ:
	case REQ_OP_WRITE:
		status = raphael_shadow_rw(s, bio);
		break;
	case REQ_OP_FLUSH:
		status = BLK_STS_OK;
		break;
	case REQ_OP_DISCARD:
	case REQ_OP_SECURE_ERASE:
	case REQ_OP_WRITE_ZEROES: {
		size_t off = (size_t)bio->bi_iter.bi_sector << SECTOR_SHIFT;
		size_t len = bio->bi_iter.bi_size;

		if (off + len > ((size_t)s->nr_sects << SECTOR_SHIFT)) {
			status = BLK_STS_IOERR;
			break;
		}
		memset(s->buf + off, 0, len);
		status = BLK_STS_OK;
		break;
	}
	default:
		status = BLK_STS_NOTSUPP;
		break;
	}
	mutex_unlock(&s->lock);

	bio->bi_status = status;
	bio_endio(bio);
	return true;
}
