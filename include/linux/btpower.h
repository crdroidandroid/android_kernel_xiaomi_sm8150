/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 */

#ifndef __LINUX_BLUETOOTH_POWER_H
#define __LINUX_BLUETOOTH_POWER_H

#include <linux/types.h>

/*
 * /dev/btpower ioctls used by the Qualcomm Bluetooth HAL
 * (android.hardware.bluetooth@1.0-impl-qti), msm-5.4 ABI.
 */
#define BT_CMD_SLIM_TEST		0xbfac
#define BT_CMD_PWR_CTRL			0xbfad
#define BT_CMD_CHIPSET_VERS		0xbfae
#define BT_CMD_GET_CHIPSET_ID		0xbfaf
#define BT_CMD_CHECK_SW_CTRL		0xbfb0
#define BT_CMD_GETVAL_POWER_SRCS	0xbfb1
#define BT_CMD_SET_IPA_TCS_INFO		0xbfc0

struct device;

int btpower_register_slimdev(struct device *dev);
void btpower_register_slim_hw_init(int (*hw_init)(void *priv));
int btpower_get_chipset_version(void);

#endif /* __LINUX_BLUETOOTH_POWER_H */
