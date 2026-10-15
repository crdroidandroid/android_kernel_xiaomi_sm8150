/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * slim_compat: msm-5.4's downstream SLIMbus client API on top of the
 * upstream SLIMbus core and qcom-ngd-ctrl.
 *
 * slim_compat_ds.c only sees the downstream header (linux/slimbus/slimbus.h
 * from compat/include), slim_compat_up.c only the upstream <linux/slimbus.h>:
 * both define struct slim_device & co. This header is the plain-C interface
 * between the two halves; upstream objects are passed as void *.
 */
#ifndef __SLIM_COMPAT_PRIV_H
#define __SLIM_COMPAT_PRIV_H

#include <linux/types.h>

struct device;

/* upstream side (slim_compat_up.c) */
int rslim_init(void);
void rslim_exit(void);
int rslim_read(void *up, u16 offset, u8 len, u8 *buf);
int rslim_write(void *up, u16 offset, u8 len, const u8 *buf);
int rslim_user_write(void *up, u8 mt, u8 mc, u16 offset, u8 len,
		     const u8 *buf);
int rslim_get_laddr(void *up, u8 *laddr);
void *rslim_find_dev(void *up_ctrl, const u8 *e_addr);
struct device *rslim_dev(void *up);
void *rslim_stream_start(void *up, unsigned int rate, unsigned int bps,
			 unsigned int nch, unsigned int *chs,
			 unsigned long port_mask, bool playback);
void rslim_stream_stop(void *stream);

/*
 * downstream side (slim_compat_ds.c), called by the upstream slim_driver:
 * @name is the downstream device name (DT "qcom,slim-compat-name"), NULL
 * for devices only reached through slim_add_device() (interface devices).
 */
int dslim_up_probe(void *up, struct device *up_dev, void *up_ctrl,
		   const char *name, const u8 *e_addr);
void dslim_up_remove(void *up);
void dslim_up_status(void *up, bool present);

#endif
