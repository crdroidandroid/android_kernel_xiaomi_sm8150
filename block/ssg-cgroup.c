// SPDX-License-Identifier: GPL-2.0
/*
 *  Control Group of SamSung Generic I/O scheduler
 *
 *  Copyright (C) 2021 Changheun Lee <nanich.lee@samsung.com>
 */

#include <linux/blkdev.h>
#include <linux/blk-mq.h>

#include "blk-cgroup.h"
#include "blk-mq.h"
#include "ssg.h"

static struct blkcg_policy ssg_blkcg_policy;

struct ssg_blkcg {
	struct blkcg_policy_data cpd; /* must be the first member */
	unsigned int max_available_ratio; /* zero selects the group default */
	bool boost_on;
};

struct ssg_blkg {
	struct blkg_policy_data pd; /* must be the first member */
	atomic_t current_rqs;
};

static struct ssg_blkcg *ssg_cpd(struct blkcg *blkcg)
{
	struct blkcg_policy_data *cpd = blkcg_to_cpd(blkcg, &ssg_blkcg_policy);

	return cpd ? container_of(cpd, struct ssg_blkcg, cpd) : NULL;
}

static struct ssg_blkg *ssg_pd(struct blkcg_gq *blkg)
{
	struct blkg_policy_data *pd = blkg_to_pd(blkg, &ssg_blkcg_policy);

	return pd ? container_of(pd, struct ssg_blkg, pd) : NULL;
}

#define MIN_SCHED_TAGS		32
#define MIN_AVAILABLE_RATIO	30 /* note: max_async_write_ratio is 25% */
#define MAX_AVAILABLE_RATIO	100

static const unsigned int ssg_class_ratio[SSG_CLASS_NR] = {
	[SSG_CLASS_ROOT]	= MAX_AVAILABLE_RATIO,
	[SSG_CLASS_TOP]		= MAX_AVAILABLE_RATIO,
	[SSG_CLASS_HIGH]	= 90,
	[SSG_CLASS_NORMAL]	= 60,
	[SSG_CLASS_LOW]		= MIN_AVAILABLE_RATIO,
};

#ifdef CONFIG_CGROUP_SCHED
static const struct {
	const char *path;
	enum ssg_io_class io_class;
} ssg_profiles[] = {
	{ "/top-app",		SSG_CLASS_TOP },
	{ "/rt",		SSG_CLASS_TOP },
	{ "/foreground",	SSG_CLASS_HIGH },
	{ "/foreground_window",	SSG_CLASS_HIGH },
	{ "/camera-daemon",	SSG_CLASS_HIGH },
	{ "/system",		SSG_CLASS_NORMAL },
	{ "/background",	SSG_CLASS_LOW },
	{ "/system-background",	SSG_CLASS_LOW },
	{ "/dex2oat",		SSG_CLASS_LOW },
};

/*
 * CPU and I/O controllers allocate small IDs independently. Give each
 * common ID its own slot and validate the serial on ID reuse. Publish the
 * key, timestamp and class together, without retaining any css pointers.
 */
#define SSG_CLASS_MASK	7U
static_assert(SSG_CLASS_NR - 1 <= SSG_CLASS_MASK);
static atomic64_t ssg_cache[2][64];

static enum ssg_io_class ssg_profile(struct cgroup_subsys_state *css)
{
	atomic64_t *slot = NULL;
	enum ssg_io_class io_class;
	unsigned int i, id;
	u32 now = jiffies;
	char path[32];

	if (!css || css->cgroup->level != 1)
		return SSG_CLASS_ROOT;

	id = css->id;
	if (id < ARRAY_SIZE(ssg_cache[0]) && css->serial_nr <= U32_MAX) {
		u64 cached;

		slot = &ssg_cache[css->ss->id == io_cgrp_id][id];
		cached = atomic64_read(slot);
		/* Revalidate legacy cgroup names after at most one second. */
		if (cached >> 32 == css->serial_nr &&
		    now - ((u32)cached & ~SSG_CLASS_MASK) < HZ)
			return cached & SSG_CLASS_MASK;
	}

	if (cgroup_path(css->cgroup, path, sizeof(path)) < 0)
		return SSG_CLASS_ROOT;

	io_class = SSG_CLASS_ROOT;
	for (i = 0; i < ARRAY_SIZE(ssg_profiles); i++) {
		if (!strcmp(path, ssg_profiles[i].path)) {
			io_class = ssg_profiles[i].io_class;
			break;
		}
	}

	if (slot)
		atomic64_set(slot, (css->serial_nr << 32) |
			     (now & ~SSG_CLASS_MASK) | io_class);

	return io_class;
}
#endif

struct ssg_issuer {
	struct blkcg *blkcg;
	unsigned int ratio;
	enum ssg_io_class io_class;
};

/* Use the same defaults for admission, merge decisions and readback. */
static struct ssg_issuer ssg_io_policy(struct cgroup_subsys_state *io)
{
	struct ssg_issuer issuer = {
		.blkcg = css_to_blkcg(io),
		.io_class = SSG_CLASS_ROOT,
	};
	struct ssg_blkcg *policy = ssg_cpd(issuer.blkcg);

	if (!policy) {
		issuer.ratio = MAX_AVAILABLE_RATIO;
		return issuer;
	}

	issuer.ratio = READ_ONCE(policy->max_available_ratio);
#ifdef CONFIG_CGROUP_SCHED
	/* Android can pair foreground CPU priority with low I/O. */
	if ((!issuer.ratio || issuer.ratio == MIN_AVAILABLE_RATIO) &&
	    ssg_profile(io) == SSG_CLASS_LOW)
		issuer.io_class = SSG_CLASS_LOW;
#endif
	if (!issuer.ratio)
		issuer.ratio = ssg_class_ratio[issuer.io_class];
	if (READ_ONCE(policy->boost_on))
		issuer.io_class = SSG_CLASS_TOP;

	return issuer;
}

/* Sample both controllers from one css_set under rcu_read_lock(). */
static struct ssg_issuer ssg_current_issuer(void)
{
	struct css_set *cset = task_css_set(current);
	struct cgroup_subsys_state *io = cset->subsys[io_cgrp_id];
	struct ssg_issuer issuer = { .io_class = SSG_CLASS_ROOT };

	if (io->parent)
		return ssg_io_policy(io);

	/* Root has no writable blkio policy or separate charge. */
#ifdef CONFIG_CGROUP_SCHED
	issuer.io_class = ssg_profile(cset->subsys[cpu_cgrp_id]);
#endif
	return issuer;
}

void ssg_set_class_depth(struct ssg_data *ssg, struct blk_mq_tags *tags)
{
	unsigned int depth = tags->bitmap_tags.sb.depth;
	unsigned int i;

	for (i = 0; i < SSG_CLASS_NR; i++) {
		struct ssg_class_data *class = &ssg->classes[i];

		class->max_available_rqs = depth * ssg_class_ratio[i] / 100U;
	}
}

static struct blkcg_policy_data *ssg_blkcg_cpd_alloc(gfp_t gfp)
{
	struct ssg_blkcg *ssg_blkcg;

	ssg_blkcg = kzalloc(sizeof(struct ssg_blkcg), gfp);
	if (ZERO_OR_NULL_PTR(ssg_blkcg))
		return NULL;

	return &ssg_blkcg->cpd;
}

static void ssg_blkcg_cpd_free(struct blkcg_policy_data *cpd)
{
	kfree(container_of(cpd, struct ssg_blkcg, cpd));
}

static struct blkg_policy_data *ssg_blkcg_pd_alloc(struct gendisk *disk,
		struct blkcg *blkcg, gfp_t gfp)
{
	struct ssg_blkg *ssg_blkg;

	ssg_blkg = kzalloc_node(sizeof(struct ssg_blkg), gfp, disk->node_id);
	if (ZERO_OR_NULL_PTR(ssg_blkg))
		return NULL;

	return &ssg_blkg->pd;
}

static void ssg_blkcg_pd_free(struct blkg_policy_data *pd)
{
	kfree(container_of(pd, struct ssg_blkg, pd));
}

unsigned int ssg_blkcg_shallow_depth(struct ssg_data *ssg, struct blk_mq_tags *tags)
{
	struct sbitmap *sb = &tags->bitmap_tags.sb;
	struct ssg_class_data *class;
	struct ssg_issuer issuer;
	unsigned int depth = 0;

	if (sb->depth < MIN_SCHED_TAGS)
		return 0;

	rcu_read_lock();
	issuer = ssg_current_issuer();
	class = &ssg->classes[issuer.io_class];
	if (atomic_read(&class->current_rqs) >= class->max_available_rqs)
		depth = class->max_available_rqs;

	/* Use this tag map and the current ratio without walking other queues. */
	if (issuer.blkcg && issuer.ratio < MAX_AVAILABLE_RATIO) {
		struct blkcg_gq *blkg = blkg_lookup(issuer.blkcg, ssg->queue);
		struct ssg_blkg *group = ssg_pd(blkg);
		unsigned int limit = sb->depth * issuer.ratio / 100U;

		if (group && atomic_read(&group->current_rqs) >= limit)
			depth = min_not_zero(depth, limit);
	}
	rcu_read_unlock();

	return depth;
}

void ssg_blkcg_prepare_request(struct ssg_data *ssg, struct ssg_request_info *rqi)
{
	struct ssg_issuer issuer;

	/* The task may have moved while waiting for a scheduler tag. */
	rcu_read_lock();
	issuer = ssg_current_issuer();
	rqi->io_class = issuer.io_class;
	if (issuer.blkcg) {
		struct blkcg_gq *blkg = blkg_lookup(issuer.blkcg, ssg->queue);
		struct ssg_blkg *group = ssg_pd(blkg);

		if (group && blkg_tryget(blkg)) {
			rqi->blkg = blkg;
			atomic_inc(&group->current_rqs);
		}
	}
	rcu_read_unlock();

	atomic_inc(&ssg->classes[rqi->io_class].current_rqs);
	rqi->rq_type = rqi->io_class == SSG_CLASS_TOP ? BOOST : RQ_TYPE_UNKNOWN;
}

void ssg_blkcg_finish_request(struct ssg_data *ssg, struct ssg_request_info *rqi)
{
	atomic_dec(&ssg->classes[rqi->io_class].current_rqs);
	if (!rqi->blkg)
		return;

	atomic_dec(&ssg_pd(rqi->blkg)->current_rqs);
	blkg_put(rqi->blkg);
	rqi->blkg = NULL;
}

enum ssg_io_class ssg_bio_class(void)
{
	enum ssg_io_class io_class;

	rcu_read_lock();
	io_class = ssg_current_issuer().io_class;
	rcu_read_unlock();

	return io_class;
}

static int ssg_blkcg_show_max_available_ratio(struct seq_file *sf, void *v)
{
	seq_printf(sf, "%u\n", ssg_io_policy(seq_css(sf)).ratio);
	return 0;
}

static int ssg_blkcg_set_max_available_ratio(struct cgroup_subsys_state *css,
		struct cftype *cftype, u64 ratio)
{
	struct ssg_blkcg *ssg_blkcg = ssg_cpd(css_to_blkcg(css));

	if (!ssg_blkcg)
		return -EINVAL;

	if (ratio < MIN_AVAILABLE_RATIO || ratio > MAX_AVAILABLE_RATIO)
		return -EINVAL;

	WRITE_ONCE(ssg_blkcg->max_available_ratio, ratio);
	return 0;
}

static int ssg_blkcg_show_boost_on(struct seq_file *sf, void *v)
{
	struct ssg_blkcg *ssg_blkcg = ssg_cpd(css_to_blkcg(seq_css(sf)));

	if (!ssg_blkcg)
		return -EINVAL;

	seq_printf(sf, "%d\n", READ_ONCE(ssg_blkcg->boost_on));
	return 0;
}

static int ssg_blkcg_set_boost_on(struct cgroup_subsys_state *css,
		struct cftype *cftype, u64 boost_on)
{
	struct ssg_blkcg *ssg_blkcg = ssg_cpd(css_to_blkcg(css));

	if (!ssg_blkcg)
		return -EINVAL;

	WRITE_ONCE(ssg_blkcg->boost_on, !!boost_on);
	return 0;
}

struct cftype ssg_blkg_files[] = {
	{
		.name = "ssg.max_available_ratio",
		.flags = CFTYPE_NOT_ON_ROOT,
		.seq_show = ssg_blkcg_show_max_available_ratio,
		.write_u64 = ssg_blkcg_set_max_available_ratio,
	},
	{
		.name = "ssg.boost_on",
		.flags = CFTYPE_NOT_ON_ROOT,
		.seq_show = ssg_blkcg_show_boost_on,
		.write_u64 = ssg_blkcg_set_boost_on,
	},

	{} /* terminate */
};

static struct blkcg_policy ssg_blkcg_policy = {
	.legacy_cftypes = ssg_blkg_files,

	.cpd_alloc_fn = ssg_blkcg_cpd_alloc,
	.cpd_free_fn = ssg_blkcg_cpd_free,

	.pd_alloc_fn = ssg_blkcg_pd_alloc,
	.pd_free_fn = ssg_blkcg_pd_free,
};

int ssg_blkcg_activate(struct request_queue *q)
{
	return blkcg_activate_policy(q->disk, &ssg_blkcg_policy);
}

void ssg_blkcg_deactivate(struct request_queue *q)
{
	blkcg_deactivate_policy(q->disk, &ssg_blkcg_policy);
}

int ssg_blkcg_init(void)
{
	return blkcg_policy_register(&ssg_blkcg_policy);
}

void ssg_blkcg_exit(void)
{
	blkcg_policy_unregister(&ssg_blkcg_policy);
}
