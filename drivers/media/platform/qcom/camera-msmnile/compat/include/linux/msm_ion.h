/* SPDX-License-Identifier: GPL-2.0-only */
/* msm-5.4 msm_ion.h / msm_ion_ids.h values the camera driver uses */
#ifndef _CAM_COMPAT_LINUX_MSM_ION_H
#define _CAM_COMPAT_LINUX_MSM_ION_H

#include <linux/ion.h>

#define ION_BIT(nr)			(1U << (nr))
#define ION_HEAP(bit)			bit

#define ION_CAMERA_HEAP_ID		ION_BIT(2)
#define ION_SECURE_DISPLAY_HEAP_ID	ION_BIT(11)
#define ION_SYSTEM_HEAP_ID		ION_BIT(25)

#define ION_FLAG_CP_CAMERA		ION_BIT(21)
#define ION_FLAG_CP_CDSP		ION_BIT(29)
#define ION_FLAG_SECURE			ION_BIT(31)

#endif
