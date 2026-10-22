// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2019 The Linux Foundation. All rights reserved.
 *
 * cdspl3: lets the CDSP set the frequency of a devfreq device (the L3
 * floor soc:qcom,cdsp-cdsp-l3-lat on raphael). The CDSP resource manager
 * (drivers/soc/qcom/cdsprm.c) receives the CDSP's L3 requests and calls
 * back here, in process context, while the governor is started.
 */

#define pr_fmt(fmt) "governor_cdspl3: " fmt

#include <linux/devfreq.h>
#include <linux/module.h>
#include <linux/soc/qcom/cdsprm.h>

#include "governor.h"

static struct devfreq *cdspl3_df;
static unsigned int cdspl3_khz;

static int cdspl3_request(unsigned int khz)
{
	struct devfreq *df = READ_ONCE(cdspl3_df);

	if (!df)
		return -ENODEV;

	mutex_lock(&df->lock);
	cdspl3_khz = khz;
	update_devfreq(df);
	mutex_unlock(&df->lock);
	return 0;
}

static struct cdsprm_l3 cdspl3_cb = {
	.set_l3_freq = cdspl3_request,
};

static int cdspl3_get_target_freq(struct devfreq *df, unsigned long *freq)
{
	/* 0 (no request) is raised to min_freq by the devfreq core */
	*freq = (unsigned long)cdspl3_khz * 1000;
	return 0;
}

static int cdspl3_event_handler(struct devfreq *df, unsigned int event,
				void *data)
{
	int ret;

	switch (event) {
	case DEVFREQ_GOV_START:
		/* one CDSP, one L3 vote */
		if (cmpxchg(&cdspl3_df, NULL, df))
			return -EBUSY;
		mutex_lock(&df->lock);
		cdspl3_khz = 0;
		ret = update_devfreq(df);
		mutex_unlock(&df->lock);
		if (ret) {
			WRITE_ONCE(cdspl3_df, NULL);
			return ret;
		}
		cdsprm_register_cdspl3gov(&cdspl3_cb);
		dev_info(df->dev.parent, "CDSP L3 governor started\n");
		break;
	case DEVFREQ_GOV_STOP:
		/* returns once no request is being applied */
		cdsprm_unregister_cdspl3gov();
		WRITE_ONCE(cdspl3_df, NULL);
		break;
	}
	return 0;
}

static struct devfreq_governor cdspl3_governor = {
	.name = "cdspl3",
	.get_target_freq = cdspl3_get_target_freq,
	.event_handler = cdspl3_event_handler,
};

static int __init cdspl3_init(void)
{
	return devfreq_add_governor(&cdspl3_governor);
}
module_init(cdspl3_init);

static void __exit cdspl3_exit(void)
{
	devfreq_remove_governor(&cdspl3_governor);
}
module_exit(cdspl3_exit);

MODULE_DESCRIPTION("devfreq governor for CDSP L3 requests");
MODULE_LICENSE("GPL");
