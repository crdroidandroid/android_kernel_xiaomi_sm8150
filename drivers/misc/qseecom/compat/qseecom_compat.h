/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Force-included into the QSEECOM objects: adapts the CLO driver to the
 * upstream 6.12 SCM/tzmem stack (see compat/scm.c and compat/shmbridge.c).
 */
#ifndef __QSEECOM_COMPAT_H
#define __QSEECOM_COMPAT_H

/* qtee_shmbridge.h: declare the real functions (compat/shmbridge.c) */
#define CONFIG_QTEE_SHM_BRIDGE 1

/* upstream qcom_scm.c has a static qcom_scm_qseecom_call() of its own */
#define qcom_scm_qseecom_call qseecom_compat_scm_call

#endif
