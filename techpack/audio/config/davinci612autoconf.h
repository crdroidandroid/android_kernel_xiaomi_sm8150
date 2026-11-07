/* SPDX-License-Identifier: GPL-2.0-only */
/* davinci on Linux 6.12: see davinci612auto.conf */
#define CONFIG_MSM_QDSP6_APRV2_RPMSG 1
#define CONFIG_SND_SOC_MSM_QDSP6V2_INTF 1
#define CONFIG_MSM_ADSP_LOADER 1
#define CONFIG_MSM_QDSP6_SSR 1
#define CONFIG_MSM_QDSP6_NOTIFIER 1
#define CONFIG_SND_SOC_QDSP6V2 1
#define CONFIG_SND_SOC_MSM_HOSTLESS_PCM 1
#define CONFIG_SND_SOC_MSM_STUB 1
#define CONFIG_QTI_PP 1
#define CONFIG_SND_HWDEP_ROUTING 1
#define CONFIG_MSM_AVTIMER 1
#define CONFIG_DTS_SRS_TM 1
#define CONFIG_DOLBY_DS2 1
#define CONFIG_DOLBY_LICENSE 1
#define CONFIG_DTS_EAGLE 1
#define CONFIG_MACH_XIAOMI_DAVINCI 1
#define CONFIG_SND_SOC_SM6150 1
#define CONFIG_SND_SOC_TFA9874 1
#define CONFIG_SND_SOC_TFA9874_FOR_DAVI 1
#define CONFIG_MSM_CDC_PINCTRL 1
#define CONFIG_WCD9XXX_CODEC_CORE_V2 1
/* stage 2: #define CONFIG_PINCTRL_LPI 1 */
#define CONFIG_AUDIO_EXT_CLK 1
/* stage 2: #define CONFIG_SND_SOC_WCD9XXX_V2 1 */
/* stage 2: #define CONFIG_SND_SOC_WCD_MBHC 1 */
/* stage 2: #define CONFIG_SND_SOC_WCD_MBHC_ADC 1 */
/* stage 2: #define CONFIG_REGMAP_SWR 1 */
/* stage 2: #define CONFIG_SOUNDWIRE 1 */
/* stage 2: #define CONFIG_SOUNDWIRE_MSTR_CTRL 1 */
/* stage 2: #define CONFIG_SND_SOC_BOLERO 1 */
/* stage 2: #define CONFIG_WSA_MACRO 1 */
/* stage 2: #define CONFIG_VA_MACRO 1 */
/* stage 2: #define CONFIG_RX_MACRO 1 */
/* stage 2: #define CONFIG_TX_MACRO 1 */
/* stage 2: #define CONFIG_SND_SOC_WCD_IRQ 1 */
/* stage 2: #define CONFIG_SND_SOC_WCD937X 1 */
/* stage 2: #define CONFIG_SND_SOC_WCD937X_SLAVE 1 */
#define CONFIG_SND_EVENT 1
/* stage 2: #define CONFIG_DIGITAL_CDC_RSC_MGR 1 */
/* BT A2DP offload: msm-5.4 SLIMbus client API + WCN399x btfm_slim (raphael) */
#define CONFIG_RAPHAEL_SLIM_COMPAT 1
#define CONFIG_RAPHAEL_BTFM_SLIM 1
/* TFA algorithm on the ADSP (send_tfa_cal_apr), as davinci's msm-4.14 config/xiaomi/davinciauto.conf */
#define TFA_NON_DSP_SOLUTION 1
#include "../compat/include/audio_compat.h"
