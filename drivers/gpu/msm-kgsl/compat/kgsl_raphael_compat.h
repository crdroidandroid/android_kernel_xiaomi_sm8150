/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Forced into every KGSL file: on 6.3+ kernels KGSL includes only the
 * upstream <linux/firmware/qcom/qcom_scm.h>, so the CLO SCM extras it calls
 * come in through here. <linux/of.h> isn't pulled in implicitly any more.
 */
#ifndef __KGSL_RAPHAEL_COMPAT_H
#define __KGSL_RAPHAEL_COMPAT_H

#include <linux/of.h>
#include <linux/qcom_scm.h>

#endif
