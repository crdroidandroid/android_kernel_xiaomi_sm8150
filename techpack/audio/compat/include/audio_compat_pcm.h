/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 ASoC platform drivers on Linux 6.12.
 *
 * msm-5.4 platform drivers hand ASoC a struct snd_pcm_ops / snd_compr_ops
 * table (component_driver.ops / .compr_ops) and a pcm_new(rtd) callback.
 * 6.12 calls per-component callbacks instead. The drivers keep their 5.4
 * tables (as struct audio_compat_pcm_ops for PCM) and these macros generate
 * the 6.12 component callbacks that forward to them, with the core's default
 * behaviour where a 5.4 table leaves a callback empty.
 *
 * Usage, after the table definition:
 *	AUDIO_COMPAT_PCM_BRIDGE(msm_pcm_ops);
 *	AUDIO_COMPAT_PCM_NEW(msm_asoc_pcm_new);
 * and in the component driver:
 *	AUDIO_COMPAT_PCM_COMPONENT(msm_pcm_ops),
 *	.pcm_construct = AUDIO_COMPAT_PCM_CONSTRUCT(msm_asoc_pcm_new),
 */
#ifndef __AUDIO_COMPAT_PCM_H
#define __AUDIO_COMPAT_PCM_H

#include <linux/uio.h>
#include <sound/pcm.h>
#include <sound/compress_driver.h>
#include <sound/soc.h>

/* msm-5.4 struct snd_pcm_ops */
struct audio_compat_pcm_ops {
	int (*open)(struct snd_pcm_substream *substream);
	int (*close)(struct snd_pcm_substream *substream);
	int (*ioctl)(struct snd_pcm_substream *substream,
		     unsigned int cmd, void *arg);
	int (*compat_ioctl)(struct snd_pcm_substream *substream,
			    unsigned int cmd, void *arg);
	int (*hw_params)(struct snd_pcm_substream *substream,
			 struct snd_pcm_hw_params *params);
	int (*hw_free)(struct snd_pcm_substream *substream);
	int (*prepare)(struct snd_pcm_substream *substream);
	int (*trigger)(struct snd_pcm_substream *substream, int cmd);
	snd_pcm_uframes_t (*pointer)(struct snd_pcm_substream *substream);
	int (*copy_user)(struct snd_pcm_substream *substream, int channel,
			 unsigned long pos, void __user *buf,
			 unsigned long bytes);
	int (*copy_kernel)(struct snd_pcm_substream *substream, int channel,
			   unsigned long pos, void *buf, unsigned long bytes);
	struct page *(*page)(struct snd_pcm_substream *substream,
			     unsigned long offset);
	int (*mmap)(struct snd_pcm_substream *substream,
		    struct vm_area_struct *vma);
	int (*ack)(struct snd_pcm_substream *substream);
};

/* the core's copy when a driver has no copy callback */
static inline int audio_compat_default_copy(struct snd_pcm_substream *s,
					    unsigned long pos,
					    struct iov_iter *iter,
					    unsigned long bytes)
{
	void *dma = s->runtime->dma_area + pos;

	if (s->stream == SNDRV_PCM_STREAM_PLAYBACK)
		return copy_from_iter(dma, bytes, iter) == bytes ? 0 : -EFAULT;
	return copy_to_iter(dma, bytes, iter) == bytes ? 0 : -EFAULT;
}

#define AUDIO_COMPAT_PCM_BRIDGE(o)					\
static int o##_c_open(struct snd_soc_component *c,			\
		      struct snd_pcm_substream *s)			\
{									\
	return o.open ? o.open(s) : 0;					\
}									\
static int o##_c_close(struct snd_soc_component *c,			\
		       struct snd_pcm_substream *s)			\
{									\
	return o.close ? o.close(s) : 0;				\
}									\
static int o##_c_ioctl(struct snd_soc_component *c,			\
		       struct snd_pcm_substream *s,			\
		       unsigned int cmd, void *arg)			\
{									\
	return o.ioctl ? o.ioctl(s, cmd, arg) :				\
			 snd_pcm_lib_ioctl(s, cmd, arg);		\
}									\
static int o##_c_hw_params(struct snd_soc_component *c,		\
			   struct snd_pcm_substream *s,			\
			   struct snd_pcm_hw_params *p)			\
{									\
	return o.hw_params ? o.hw_params(s, p) : 0;			\
}									\
static int o##_c_hw_free(struct snd_soc_component *c,			\
			 struct snd_pcm_substream *s)			\
{									\
	return o.hw_free ? o.hw_free(s) : 0;				\
}									\
static int o##_c_prepare(struct snd_soc_component *c,			\
			 struct snd_pcm_substream *s)			\
{									\
	return o.prepare ? o.prepare(s) : 0;				\
}									\
static int o##_c_trigger(struct snd_soc_component *c,			\
			 struct snd_pcm_substream *s, int cmd)		\
{									\
	return o.trigger ? o.trigger(s, cmd) : 0;			\
}									\
static snd_pcm_uframes_t o##_c_pointer(struct snd_soc_component *c,	\
				       struct snd_pcm_substream *s)	\
{									\
	return o.pointer ? o.pointer(s) : 0;				\
}									\
static int o##_c_copy(struct snd_soc_component *c,			\
		      struct snd_pcm_substream *s, int channel,		\
		      unsigned long pos, struct iov_iter *iter,		\
		      unsigned long bytes)				\
{									\
	if (!o.copy_user)						\
		return audio_compat_default_copy(s, pos, iter, bytes);	\
	if (!user_backed_iter(iter))					\
		return -EFAULT;						\
	return o.copy_user(s, channel, pos,				\
			   (void __user *)iter_iov_addr(iter), bytes);	\
}									\
static int o##_c_mmap(struct snd_soc_component *c,			\
		      struct snd_pcm_substream *s,			\
		      struct vm_area_struct *vma)			\
{									\
	return o.mmap ? o.mmap(s, vma) :				\
			snd_pcm_lib_default_mmap(s, vma);		\
}									\
static int o##_c_ack(struct snd_soc_component *c,			\
		     struct snd_pcm_substream *s)			\
{									\
	return o.ack ? o.ack(s) : 0;					\
}

#define AUDIO_COMPAT_PCM_COMPONENT(o)					\
	.open = o##_c_open,						\
	.close = o##_c_close,						\
	.ioctl = o##_c_ioctl,						\
	.hw_params = o##_c_hw_params,					\
	.hw_free = o##_c_hw_free,					\
	.prepare = o##_c_prepare,					\
	.trigger = o##_c_trigger,					\
	.pointer = o##_c_pointer,					\
	.copy = o##_c_copy,						\
	.mmap = o##_c_mmap,						\
	.ack = o##_c_ack

/* pcm_new(rtd) -> pcm_construct(component, rtd) */
#define AUDIO_COMPAT_PCM_NEW(fn)					\
static int fn##_construct(struct snd_soc_component *c,			\
			  struct snd_soc_pcm_runtime *rtd)		\
{									\
	return fn(rtd);							\
}
#define AUDIO_COMPAT_PCM_CONSTRUCT(fn) fn##_construct

/* pcm_free(pcm) -> pcm_destruct(component, pcm) */
#define AUDIO_COMPAT_PCM_FREE(fn)					\
static void fn##_destruct(struct snd_soc_component *c,			\
			  struct snd_pcm *pcm)				\
{									\
	fn(pcm);							\
}
#define AUDIO_COMPAT_PCM_DESTRUCT(fn) fn##_destruct

/* struct snd_compr_ops table -> component compress_ops */
#define AUDIO_COMPAT_COMPR_BRIDGE(o)					\
static int o##_c_open(struct snd_soc_component *c,			\
		      struct snd_compr_stream *s)			\
{									\
	return o.open ? o.open(s) : 0;					\
}									\
static int o##_c_free(struct snd_soc_component *c,			\
		      struct snd_compr_stream *s)			\
{									\
	return o.free ? o.free(s) : 0;					\
}									\
static int o##_c_set_params(struct snd_soc_component *c,		\
			    struct snd_compr_stream *s,			\
			    struct snd_compr_params *p)			\
{									\
	return o.set_params ? o.set_params(s, p) : 0;			\
}									\
static int o##_c_get_params(struct snd_soc_component *c,		\
			    struct snd_compr_stream *s,			\
			    struct snd_codec *p)				\
{									\
	return o.get_params ? o.get_params(s, p) : 0;			\
}									\
static int o##_c_set_metadata(struct snd_soc_component *c,		\
			      struct snd_compr_stream *s,		\
			      struct snd_compr_metadata *m)		\
{									\
	return o.set_metadata ? o.set_metadata(s, m) : 0;		\
}									\
static int o##_c_get_metadata(struct snd_soc_component *c,		\
			      struct snd_compr_stream *s,		\
			      struct snd_compr_metadata *m)		\
{									\
	return o.get_metadata ? o.get_metadata(s, m) : 0;		\
}									\
static int o##_c_trigger(struct snd_soc_component *c,			\
			 struct snd_compr_stream *s, int cmd)		\
{									\
	return o.trigger ? o.trigger(s, cmd) : 0;			\
}									\
static int o##_c_pointer(struct snd_soc_component *c,			\
			 struct snd_compr_stream *s,			\
			 struct snd_compr_tstamp *t)			\
{									\
	return o.pointer ? o.pointer(s, t) : 0;				\
}									\
static int o##_c_copy(struct snd_soc_component *c,			\
		      struct snd_compr_stream *s, char __user *buf,	\
		      size_t count)					\
{									\
	return o.copy ? o.copy(s, buf, count) : -EINVAL;		\
}									\
static int o##_c_mmap(struct snd_soc_component *c,			\
		      struct snd_compr_stream *s,			\
		      struct vm_area_struct *vma)			\
{									\
	return o.mmap ? o.mmap(s, vma) : -EINVAL;			\
}									\
static int o##_c_ack(struct snd_soc_component *c,			\
		     struct snd_compr_stream *s, size_t bytes)		\
{									\
	return o.ack ? o.ack(s, bytes) : 0;				\
}									\
static int o##_c_get_caps(struct snd_soc_component *c,			\
			  struct snd_compr_stream *s,			\
			  struct snd_compr_caps *caps)			\
{									\
	return o.get_caps ? o.get_caps(s, caps) : -EINVAL;		\
}									\
static int o##_c_get_codec_caps(struct snd_soc_component *c,		\
				struct snd_compr_stream *s,		\
				struct snd_compr_codec_caps *codec)	\
{									\
	return o.get_codec_caps ? o.get_codec_caps(s, codec) : -EINVAL;\
}									\
static const struct snd_compress_ops o##_cops = {			\
	.open = o##_c_open,						\
	.free = o##_c_free,						\
	.set_params = o##_c_set_params,					\
	.get_params = o##_c_get_params,					\
	.set_metadata = o##_c_set_metadata,				\
	.get_metadata = o##_c_get_metadata,				\
	.trigger = o##_c_trigger,					\
	.pointer = o##_c_pointer,					\
	.copy = o##_c_copy,						\
	.mmap = o##_c_mmap,						\
	.ack = o##_c_ack,						\
	.get_caps = o##_c_get_caps,					\
	.get_codec_caps = o##_c_get_codec_caps,				\
}
#define AUDIO_COMPAT_COMPRESS_OPS(o) (&o##_cops)

/*
 * msm-5.4 machine drivers look runtimes up by dai_link name;
 * 6.12's snd_soc_get_pcm_runtime() takes the dai_link.
 */
static inline struct snd_soc_pcm_runtime *
audio_compat_get_pcm_runtime(struct snd_soc_card *card, const char *name)
{
	struct snd_soc_pcm_runtime *rtd;

	for_each_card_rtds(card, rtd)
		if (rtd->dai_link->name && !strcmp(rtd->dai_link->name, name))
			return rtd;
	return NULL;
}
#define snd_soc_get_pcm_runtime(card, name) \
	audio_compat_get_pcm_runtime(card, name)

/*
 * Xiaomi hwinfo on msm-5.4: sm8150.c adds the TFA9874 QUAT MI2S speaker
 * links on raphael. This kernel only runs on raphael.
 */
#define HARDWARE_PLATFORM_RAPHAEL	2
static inline int get_hw_version_platform(void)
{
	return HARDWARE_PLATFORM_RAPHAEL;
}

#endif
