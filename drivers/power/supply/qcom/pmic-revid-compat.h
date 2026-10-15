/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __PMIC_REVID_COMPAT_H
#define __PMIC_REVID_COMPAT_H

#include <linux/types.h>

struct device;

int qcom_pmic_get_revid(struct device *dev, u8 *subtype, u8 *rev4);

#endif
