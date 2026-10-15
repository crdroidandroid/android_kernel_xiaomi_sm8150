/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 <soc/qcom/subsystem_restart.h> for msm_vidc: the venus firmware
 * is the only subsystem it handles. See compat/vidc_pil.c.
 */
#ifndef _MSM_VIDC_COMPAT_SUBSYSTEM_RESTART_H
#define _MSM_VIDC_COMPAT_SUBSYSTEM_RESTART_H

struct device;

/* The msm_vidc platform device that owns the venus memory-region */
void msm_vidc_pil_set_device(struct device *dev);

void *subsystem_get_with_fwname(const char *name, const char *fw_name);
void subsystem_put(void *subsystem);
int subsystem_restart(const char *name);
void subsystem_crashed(const char *name);

#endif
