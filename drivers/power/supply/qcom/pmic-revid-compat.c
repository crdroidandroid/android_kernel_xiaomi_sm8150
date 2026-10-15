// SPDX-License-Identifier: GPL-2.0-only
/*
 * Revision of the PMIC a QTI charger/fuel-gauge peripheral sits on, read
 * through the upstream SPMI PMIC driver. Stands in for the downstream
 * qcom,qpnp-revid device. Kept in its own file because
 * <soc/qcom/qcom-spmi-pmic.h> and <linux/qpnp/qpnp-revid.h> define the same
 * subtype macros.
 */

#include <linux/device.h>
#include <linux/err.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#include "pmic-revid-compat.h"

int qcom_pmic_get_revid(struct device *dev, u8 *subtype, u8 *rev4)
{
	const struct qcom_spmi_pmic *pmic = qcom_pmic_get(dev);

	if (IS_ERR(pmic))
		return PTR_ERR(pmic);

	*subtype = pmic->subtype;
	*rev4 = pmic->major;

	return 0;
}
