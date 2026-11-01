/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * SDE feature switches for SM8150 (raphael), modelled on the SA8155
 * "augen3" config: DSI only, no DP/HDMI/writeback/RSC/HDCP/VM/HFI/LSR.
 */
#define CONFIG_DRM_MSM 1
#define CONFIG_DRM_MSM_SDE 1
#define CONFIG_DRM_MSM_DSI 1
#define CONFIG_MSM_SDE_ROTATOR 1
#define CONFIG_QCOM_MDSS_PLL 1
#define CONFIG_GKI_DISPLAY 1
#define CONFIG_DRM_SDE_EVTLOG_DEBUG 1


/* HFI is off; its headers' off-branches still return -HFI_ERROR */
#define HFI_ERROR 1
