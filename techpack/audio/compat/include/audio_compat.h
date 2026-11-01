/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Force-included into every techpack/audio file on Linux 6.12: the
 * kernel APIs the msm-5.4 audio-kernel used that 6.12 removed or renamed,
 * and headers 5.4 pulled in implicitly.
 */
#ifndef __AUDIO_COMPAT_H
#define __AUDIO_COMPAT_H

#ifndef __ASSEMBLY__
#include <linux/compiler_types.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/compat.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/time64.h>
#include <linux/timekeeping.h>
#include <linux/device.h>
#include <linux/cpu.h>
#include <linux/gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>

/* removed in 6.8: strlcpy() with its return value (length of src) */
static inline size_t audio_compat_strlcpy(char *dest, const char *src,
					  size_t size)
{
	size_t len = strlen(src);

	if (size) {
		size_t n = len >= size ? size - 1 : len;

		memcpy(dest, src, n);
		dest[n] = '\0';
	}
	return len;
}
#define strlcpy audio_compat_strlcpy

/* removed in 5.6: ioremap() is uncached on arm64 */
#define devm_ioremap_nocache devm_ioremap
#define ioremap_nocache ioremap

/* y2038: struct timeval and do_gettimeofday() are gone */
#define timeval __kernel_old_timeval
static inline void do_gettimeofday(struct __kernel_old_timeval *tv)
{
	struct timespec64 ts;

	ktime_get_real_ts64(&ts);
	tv->tv_sec = ts.tv_sec;
	tv->tv_usec = ts.tv_nsec / NSEC_PER_USEC;
}
/* renamed in 5.9 */
#define kzfree kfree_sensitive

/* y2038: struct timespec and ktime_to_timespec() are gone */
#define timespec timespec64
#define ktime_to_timespec ktime_to_timespec64

/* The msm-5.4 compress extensions are in <sound/compress_params.h> and
 * <sound/compress_offload.h> (UAPI). */
#include <sound/compress_params.h>
#include <sound/compress_offload.h>

/* PM_QOS_CPU_DMA_LATENCY became the CPU latency QoS API in 5.7 */
#define pm_qos_request_active cpu_latency_qos_request_active
#define pm_qos_remove_request cpu_latency_qos_remove_request
#define PM_QOS_CPU_DMA_LATENCY 0
#define pm_qos_update_request cpu_latency_qos_update_request
#undef PM_QOS_DEFAULT_VALUE
#define PM_QOS_DEFAULT_VALUE PM_QOS_CPU_LATENCY_DEFAULT_VALUE
#define pm_qos_add_request(req, cls, val) \
	cpu_latency_qos_add_request(req, val)

/*
 * Android msm-5.4 jack type for headsets the codec can't drive (e.g. wrong
 * pinout); no input switch on 6.12, so only the snd_jack report remains.
 */
#include <sound/jack.h>
#ifndef SND_JACK_UNSUPPORTED
#define SND_JACK_UNSUPPORTED	0x0100
#endif

/* removed/renamed in 6.x */
#ifndef SLAB_MEM_SPREAD
#define SLAB_MEM_SPREAD 0
#endif
#define PM_QOS_CPU_DMA_LAT_DEFAULT_VALUE PM_QOS_CPU_LATENCY_DEFAULT_VALUE
#ifndef GPIOF_DIR_IN
#define GPIOF_DIR_IN GPIOF_IN
#endif
/* devm-requested GPIOs are released with the device anyway */
#define devm_gpio_free(dev, gpio) do { (void)(dev); (void)(gpio); } while (0)

/* removed in 5.9 */
#define snd_soc_component_read32(c, r) snd_soc_component_read(c, r)

/*
 * SOC_SINGLE_MULTI_EXT: a mixer control with count values, from
 * "ANDROID: SoC: core: Introduce macro SOC_SINGLE_MULTI_EXT"
 * (Meng Wang, msm-5.4 / ACK 5.4 sound/soc/soc-core.c).
 */
#include <sound/control.h>
struct soc_multi_mixer_control {
	int min, max, platform_max, count;
	unsigned int reg, rreg, shift, rshift, invert;
};

static inline int snd_soc_info_multi_ext(struct snd_kcontrol *kcontrol,
					 struct snd_ctl_elem_info *uinfo)
{
	struct soc_multi_mixer_control *mc =
		(struct soc_multi_mixer_control *)kcontrol->private_value;
	int platform_max;

	if (!mc->platform_max)
		mc->platform_max = mc->max;
	platform_max = mc->platform_max;

	if (platform_max == 1 && !strnstr(kcontrol->id.name, " Volume", 30))
		uinfo->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
	else
		uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;

	uinfo->count = mc->count;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = platform_max;
	return 0;
}

#define SOC_SINGLE_MULTI_EXT(xname, xreg, xshift, xmax, xinvert, xcount,\
	xhandler_get, xhandler_put) \
{	.iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = xname, \
	.info = snd_soc_info_multi_ext, \
	.get = xhandler_get, .put = xhandler_put, \
	.private_value = (unsigned long)&(struct soc_multi_mixer_control) \
		{.reg = xreg, .shift = xshift, .rshift = xshift, .max = xmax, \
		.count = xcount, .platform_max = xmax, .invert = xinvert} }
#endif /* __ASSEMBLY__ */

#endif
