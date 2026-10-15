// SPDX-License-Identifier: GPL-2.0-only
/*
 * QSEECOM's SCM entry point on top of the upstream SCM driver.
 */

#include <linux/firmware/qcom/qcom_scm.h>
#include <soc/qcom/qseecom_scm.h>

int qcom_scm_qseecom_call(u32 cmd_id, struct qseecom_scm_desc *desc, bool retry)
{
	/* qcom_scm_call() already retries while TZ reports busy */
	return qcom_scm_qseecom_legacy_call(cmd_id, desc->arginfo, desc->args,
					    desc->ret);
}
