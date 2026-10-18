// SPDX-License-Identifier: GPL-2.0-only
/*
 * slim_compat, upstream half: an upstream SLIMbus driver for the devices
 * msm-5.4 drivers expect on the downstream bus, and the transfers and
 * streams the downstream API is translated into (see slim_compat_ds.c).
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/slimbus.h>
#include <sound/pcm.h>

#include "../../../drivers/slimbus/slimbus.h"
#include "slim_compat_priv.h"

/* downstream elemental address bytes: instance, device index, product, manufacturer */
static void rslim_eaddr_to_bytes(const struct slim_eaddr *ea, u8 *e)
{
	e[0] = ea->instance;
	e[1] = ea->dev_index;
	e[2] = ea->prod_code & 0xff;
	e[3] = ea->prod_code >> 8;
	e[4] = ea->manf_id & 0xff;
	e[5] = ea->manf_id >> 8;
}

int rslim_read(void *up, u16 offset, u8 len, u8 *buf)
{
	return slim_read(up, offset, len, buf);
}

int rslim_write(void *up, u16 offset, u8 len, const u8 *buf)
{
	return slim_write(up, offset, len, (u8 *)buf);
}

/* slice size code of a value element access, as drivers/slimbus/messaging.c */
static u16 rslim_slicesize(int code)
{
	static const u8 sizetocode[16] = {
		0, 1, 2, 3, 3, 4, 4, 5, 5, 5, 5, 6, 6, 6, 6, 7
	};

	code = clamp(code, 1, (int)ARRAY_SIZE(sizetocode));

	return sizetocode[code - 1];
}

/* user-referred value message (e.g. msm-5.4's REPEAT_CHANGE_VALUE) */
int rslim_user_write(void *up, u8 mt, u8 mc, u16 offset, u8 len,
		     const u8 *buf)
{
	struct slim_device *sdev = up;
	struct slim_val_inf msg = {
		.start_offset = offset,
		.num_bytes = len,
		.wbuf = (u8 *)buf,
	};
	struct slim_msg_txn txn = {
		.mt = mt,
		.mc = mc,
		.dt = SLIM_MSG_DEST_LOGICALADDR,
		.la = sdev->laddr,
		.msg = &msg,
	};
	u16 sl;

	if (!sdev->ctrl)
		return -EINVAL;

	sl = rslim_slicesize(len);
	txn.ec = ((sl | (1 << 3)) | ((offset & 0xFFF) << 4));
	txn.rl = 6 + len;

	return slim_do_transfer(sdev->ctrl, &txn);
}

int rslim_get_laddr(void *up, u8 *laddr)
{
	struct slim_device *sdev = up;
	int ret;

	if (!sdev->is_laddr_valid) {
		ret = slim_get_logical_addr(sdev);
		if (ret)
			return ret;
	}
	*laddr = sdev->laddr;
	return 0;
}

struct rslim_find {
	const u8 *e_addr;
	struct slim_device *found;
};

static int rslim_match_eaddr(struct device *dev, void *data)
{
	struct rslim_find *f = data;
	struct slim_device *sdev;
	u8 e[6];

	if (dev->bus != &slimbus_bus)
		return 0;
	sdev = to_slim_device(dev);
	rslim_eaddr_to_bytes(&sdev->e_addr, e);
	if (memcmp(e, f->e_addr, sizeof(e)))
		return 0;
	f->found = sdev;
	return 1;
}

void *rslim_find_dev(void *up_ctrl, const u8 *e_addr)
{
	struct slim_controller *ctrl = up_ctrl;
	struct rslim_find f = { .e_addr = e_addr };

	device_for_each_child(ctrl->dev, &f, rslim_match_eaddr);
	return f.found;
}

struct device *rslim_dev(void *up)
{
	return &((struct slim_device *)up)->dev;
}

void *rslim_stream_start(void *up, unsigned int rate, unsigned int bps,
			 unsigned int nch, unsigned int *chs,
			 unsigned long port_mask, bool playback)
{
	struct slim_stream_config cfg = {
		.rate = rate,
		.bps = bps,
		.ch_count = nch,
		.chs = chs,
		.port_mask = port_mask,
		.direction = playback ? SNDRV_PCM_STREAM_PLAYBACK :
					SNDRV_PCM_STREAM_CAPTURE,
	};
	struct slim_stream_runtime *rt;
	int ret;

	rt = slim_stream_allocate(up, "slim-compat");
	if (IS_ERR(rt))
		return rt;

	ret = slim_stream_prepare(rt, &cfg);
	if (ret)
		goto err_free;

	ret = slim_stream_enable(rt);
	if (ret)
		goto err_unprepare;

	return rt;

err_unprepare:
	slim_stream_unprepare(rt);
err_free:
	slim_stream_free(rt);
	return ERR_PTR(ret);
}

void rslim_stream_stop(void *stream)
{
	struct slim_stream_runtime *rt = stream;

	if (IS_ERR_OR_NULL(rt))
		return;
	slim_stream_disable(rt);
	slim_stream_unprepare(rt);
	slim_stream_free(rt);
}

static int rslim_probe(struct slim_device *sdev)
{
	const char *name = NULL;
	u8 e[6];

	of_property_read_string(sdev->dev.of_node, "qcom,slim-compat-name",
				&name);
	rslim_eaddr_to_bytes(&sdev->e_addr, e);
	dev_info(&sdev->dev, "slim-compat: %s (%04x:%04x idx %u)\n",
		 name ? name : "interface", sdev->e_addr.manf_id,
		 sdev->e_addr.prod_code, sdev->e_addr.dev_index);

	return dslim_up_probe(sdev, &sdev->dev, sdev->ctrl, name, e);
}

static void rslim_remove(struct slim_device *sdev)
{
	dslim_up_remove(sdev);
}

static int rslim_device_status(struct slim_device *sdev,
			       enum slim_device_status status)
{
	dslim_up_status(sdev, status == SLIM_DEVICE_STATUS_UP);
	return 0;
}

static const struct of_device_id rslim_of_match[] = {
	/* WCD9340/WCD9341 (tavil): PGD and interface device */
	{ .compatible = "slim217,250" },
	{ .compatible = "slim217,220" },	/* WCN399x Bluetooth (btfmslim) */
	{ }
};
MODULE_DEVICE_TABLE(of, rslim_of_match);

static struct slim_driver rslim_driver = {
	.probe = rslim_probe,
	.remove = rslim_remove,
	.device_status = rslim_device_status,
	.driver = {
		.name = "slim-compat",
		.of_match_table = rslim_of_match,
	},
};

int rslim_init(void)
{
	return slim_driver_register(&rslim_driver);
}

void rslim_exit(void)
{
	slim_driver_unregister(&rslim_driver);
}
