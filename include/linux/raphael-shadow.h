/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_RAPHAEL_SHADOW_H
#define _LINUX_RAPHAEL_SHADOW_H

#include <linux/types.h>

struct bio;
struct block_device;

bool raphael_shadow_wanted(const char *name);
int raphael_shadow_add(struct block_device *bdev, sector_t start,
		       sector_t nr_sects, const char *name);
bool raphael_shadow_bio(struct bio *bio);

#endif
