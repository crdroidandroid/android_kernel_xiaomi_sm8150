// SPDX-License-Identifier: GPL-2.0-only
/*
 * SDE compat: this kernel builds SDE without the HFI (display firmware)
 * path, but the common code still references a few HFI entry points.
 * Everything here runs the plain register-programming (HWIO) path:
 * hfi_msm_drv_init() keeps its original allocation, dsi_display_setup_ops()
 * only wires the HWIO ops, msm_fbdev_init() leaves fbdev to the generic
 * DRM client, and the remaining HFI calls report -ENODEV.
 */

#include <linux/errno.h>
#include <linux/slab.h>

#include "msm_drv.h"
#include "hfi_msm_drv.h"
#include "hfi_utils.h"
#include "sde_kms.h"
#include "hfi_kms.h"
#include "dsi_display.h"
#include "dsi_display_hfi.h"
#include "dsi_hfi.h"

int hfi_msm_drv_init(struct drm_device *ddev)
{
	struct msm_drm_hfi_private *hfi_priv;
	struct msm_drm_private *priv;

	if (!ddev)
		return -EINVAL;

	hfi_priv = kvzalloc(sizeof(*hfi_priv), GFP_KERNEL);
	if (!hfi_priv)
		return -ENOMEM;

	priv = ddev->dev_private;
	hfi_priv->base = priv;
	priv->hfi_priv = hfi_priv;

	return 0;
}

int hfi_msm_drv_hfi_init(struct msm_drm_private *priv, bool in_trusted_vm)
{
	return -ENODEV;
}

void dsi_display_setup_ops(struct dsi_display *display)
{
	display->display_ops.display_prepare[MSM_DISP_OP_HWIO] = dsi_display_prepare;
	display->display_ops.display_enable[MSM_DISP_OP_HWIO] = dsi_display_enable;
	display->display_ops.post_enable[MSM_DISP_OP_HWIO] = dsi_display_post_enable;
	display->display_ops.pre_disable[MSM_DISP_OP_HWIO] = dsi_display_pre_disable;
	display->display_ops.display_disable[MSM_DISP_OP_HWIO] = dsi_display_disable;
	display->display_ops.display_unprepare[MSM_DISP_OP_HWIO] = dsi_display_unprepare;
}

int dsi_display_hfi_setup_hfi(struct dsi_display *display,
			      struct hfi_adapter_t *hfi_host)
{
	return -ENODEV;
}

enum hfi_panel_esd_status_mode
dsi_get_esd_status_mode_helper(enum esd_check_status_mode mode)
{
	return (enum hfi_panel_esd_status_mode)0;
}

int dsi_hfi_add_dsi_cmd_remap(struct dsi_display *display, u32 *cmd_remap_table,
			      u32 table_size, bool resp_req)
{
	return -ENODEV;
}

int dsi_hfi_add_rt_custom_dcs_cmd(struct dsi_display *display,
				  enum dsi_cmd_set_type cmd_type,
				  const u8 *data, u32 length,
				  enum dsi_cmd_set_state state)
{
	return -ENODEV;
}

int dsi_hfi_exec_dcs_cmd_type(struct dsi_display *display, u32 cmd_type,
			      bool resp_req)
{
	return -ENODEV;
}

int dsi_hfi_host_transfer_sub(struct mipi_dsi_host *host,
			      struct dsi_cmd_desc *cmd)
{
	return -ENODEV;
}

int dsi_hfi_panel_init(struct dsi_display *display, struct dsi_panel *panel)
{
	return -ENODEV;
}

int dsi_hfi_send_dcs_cmd_set_replace_cmd(struct dsi_display *display,
					 bool resp_req)
{
	return -ENODEV;
}

int hfi_kms_get_catalog_data(struct hfi_kms *hfi_kms)
{
	return -ENODEV;
}

int hfi_kms_get_uidle_status(struct hfi_kms *hfi_kms, bool *uidle_enabled,
			     u32 *uidle_state)
{
	return -ENODEV;
}

int hfi_kms_reg_client(struct drm_device *dev)
{
	return -ENODEV;
}

int hfi_kms_send_trace_cfg(struct hfi_kms *hfi_kms, u32 enable)
{
	return -ENODEV;
}

int hfi_kms_set_reg_dma_buffer(struct hfi_kms *hfi_kms,
			       struct sde_reg_dma_buffer *buffer)
{
	return -ENODEV;
}

int hfi_kms_set_uidle_disable(struct hfi_kms *hfi_kms, bool disable)
{
	return -ENODEV;
}

int hfi_kms_set_uidle_perf_cnt(struct hfi_kms *hfi_kms, u32 val)
{
	return -ENODEV;
}

int hfi_kms_set_vm_state(struct drm_crtc *crtc, struct drm_crtc_state *crtc_state,
			 enum hfi_device_res_state vm_state)
{
	return -ENODEV;
}

int hfi_util_u32_prop_helper_add_prop(struct hfi_util_u32_prop_helper *prop_helper,
				      u32 prop_id, enum hfi_util_prop_type type,
				      const void *prop_value, u32 payload_sz)
{
	return -ENODEV;
}

int hfi_util_u32_prop_helper_add_prop_by_obj(struct hfi_util_u32_prop_helper *prop_helper,
					     u32 prop_id, u32 obj_id,
					     enum hfi_util_prop_type type,
					     const void *prop_value,
					     u32 payload_sz)
{
	return -ENODEV;
}

struct drm_fb_helper *msm_fbdev_init(struct drm_device *dev)
{
	return NULL;
}

void msm_fbdev_free(struct drm_device *dev)
{
}
