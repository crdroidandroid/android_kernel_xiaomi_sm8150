/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 qpnp-flash-v2 interface. There is no qpnp-flash-v2 driver on
 * 6.12: report no regulator control and no current budget, so the flash
 * driver falls back to its trigger-only path.
 */
#ifndef _CAM_COMPAT_LEDS_QPNP_FLASH_H
#define _CAM_COMPAT_LEDS_QPNP_FLASH_H

#include <linux/errno.h>
#include <linux/leds.h>

#define ENABLE_REGULATOR		BIT(0)
#define DISABLE_REGULATOR		BIT(1)
#define QUERY_MAX_CURRENT		BIT(2)
#define QUERY_MAX_AVAIL_CURRENT		BIT(3)

static inline int qpnp_flash_led_prepare(struct led_trigger *trig, int options,
					 int *max_current)
{
	return -ENODEV;
}

static inline int wled_flash_led_prepare(struct led_trigger *trig, int options,
					 int *max_current)
{
	return -ENODEV;
}

#endif
