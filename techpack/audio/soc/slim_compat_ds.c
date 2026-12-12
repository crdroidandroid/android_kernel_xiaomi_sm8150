// SPDX-License-Identifier: GPL-2.0-only
/*
 * slim_compat, downstream half: msm-5.4's SLIMbus client API
 * (linux/slimbus/slimbus.h from techpack/audio/compat/include) for the
 * WCD934x codec drivers, translated onto the upstream SLIMbus core and
 * qcom-ngd-ctrl by slim_compat_up.c.
 *
 * On SM8150 the apps NGD is a satellite: the ADSP is the bus manager and
 * moves the data. The codec drivers only access registers and ask for
 * their slave ports to be connected to data channels; each activated
 * channel group becomes one upstream slim_stream on the codec device.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/slab.h>
#include <linux/slimbus/slimbus.h>
#include <linux/sort.h>
#include <linux/workqueue.h>

#include "slim_compat_priv.h"

/* how long to wait for the ADSP's bus manager to enumerate a device */
#define DSLIM_LADDR_TIMEOUT_MS	60000

struct dslim_ctrl {
	struct slim_controller ctrl;	/* downstream view, only a handle */
	void *up_ctrl;
	struct list_head node;
};

struct dslim_drv {
	struct slim_driver *drv;
	struct list_head node;
};

struct dslim_dev {
	struct slim_device *sb;		/* downstream device */
	void *up;			/* upstream struct slim_device */
	bool allocated;			/* sb is ours (from dslim_up_probe) */
	bool probing;
	bool bound;
	struct work_struct probe_work;
	struct work_struct recover_work;
	struct list_head node;
};

static LIST_HEAD(dslim_ctrls);
static LIST_HEAD(dslim_devs);
static LIST_HEAD(dslim_drivers);
static DEFINE_MUTEX(dslim_lock);

static struct dslim_ctrl *dslim_get_ctrl(void *up_ctrl)
{
	struct dslim_ctrl *c;

	list_for_each_entry(c, &dslim_ctrls, node)
		if (c->up_ctrl == up_ctrl)
			return c;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return NULL;
	c->up_ctrl = up_ctrl;
	slim_set_ctrldata(&c->ctrl, c);
	list_add_tail(&c->node, &dslim_ctrls);
	return c;
}

static struct dslim_dev *dslim_find_up(void *up)
{
	struct dslim_dev *d;

	list_for_each_entry(d, &dslim_devs, node)
		if (d->up == up)
			return d;
	return NULL;
}

static struct dslim_dev *dslim_find_sb(struct slim_device *sb)
{
	struct dslim_dev *d;

	list_for_each_entry(d, &dslim_devs, node)
		if (d->sb == sb)
			return d;
	return NULL;
}

static const struct slim_device_id *dslim_match(struct slim_driver *drv,
						 struct slim_device *sb)
{
	const struct slim_device_id *id;

	for (id = drv->id_table; id && id->name[0]; id++)
		if (sb->name && !strcmp(id->name, sb->name))
			return id;
	return NULL;
}

static void dslim_probe_work(struct work_struct *work)
{
	struct dslim_dev *d = container_of(work, struct dslim_dev, probe_work);
	struct slim_device *sb = d->sb;
	struct slim_driver *drv = sb->driver;
	int ret;

	/*
	 * msm-5.4's SLIMbus core bound the device through the driver core,
	 * so drivers could rely on dev->driver (ASoC names a component from
	 * dev->driver->name, as btfm_slim does when it registers its codec).
	 */
	sb->dev.driver = &drv->driver;
	ret = drv->probe(sb);

	mutex_lock(&dslim_lock);
	d->probing = false;
	d->bound = !ret;
	if (ret) {
		sb->dev.driver = NULL;
		sb->driver = NULL;
		sb->compat_id = NULL;
	}
	mutex_unlock(&dslim_lock);

	if (ret)
		dev_err(&sb->dev, "slim-compat: %s probe failed: %d\n",
			drv->driver.name, ret);
	else
		dev_info(&sb->dev, "slim-compat: bound to %s\n",
			 drv->driver.name);
}

/*
 * The probe runs from a work item: msm-5.4 codec probes power the codec up
 * and then wait for the bus to enumerate it, which needs the ADSP booted.
 * Called with dslim_lock held.
 */
static void dslim_try_bind(struct dslim_dev *d)
{
	struct dslim_drv *dd;
	const struct slim_device_id *id;

	if (!d->allocated || d->sb->driver)
		return;

	list_for_each_entry(dd, &dslim_drivers, node) {
		id = dslim_match(dd->drv, d->sb);
		if (!id)
			continue;
		d->sb->driver = dd->drv;
		d->sb->compat_id = id;
		d->probing = true;
		schedule_work(&d->probe_work);
		return;
	}
}

/*
 * After the ADSP restarted, the codec was put in reset by device_down();
 * take it out of reset so the bus manager can enumerate it again, then
 * device_up() follows from the upstream status callback.
 */
static void dslim_recover_work(struct work_struct *work)
{
	struct dslim_dev *d = container_of(work, struct dslim_dev,
					   recover_work);
	struct slim_driver *drv = d->sb->driver;
	unsigned long timeout = jiffies +
				msecs_to_jiffies(DSLIM_LADDR_TIMEOUT_MS);
	u8 la;

	if (!drv)
		return;
	if (drv->reset_device)
		drv->reset_device(d->sb);

	while (time_before(jiffies, timeout)) {
		if (!rslim_get_laddr(d->up, &la))
			return;
		msleep(100);
	}
	dev_err(&d->sb->dev, "slim-compat: not enumerated after reset\n");
}

static void dslim_dev_release(struct device *dev)
{
}

/*
 * System sleep for the bound msm-5.4 driver. msm-5.4's SLIMbus bus type
 * called slim_driver.suspend/resume from its system sleep callbacks; the
 * wcd9xxx core uses them to mark itself asleep, so its interrupt thread
 * waits for the resume instead of reading the codec over a bus that is
 * not back yet. The device is a child of the upstream slim_device and
 * so of the NGD controller: the PM core suspends it before the
 * controller and resumes it after.
 */
static struct slim_driver *dslim_pm_driver(struct slim_device *sb)
{
	struct slim_driver *drv = NULL;
	struct dslim_dev *d;

	mutex_lock(&dslim_lock);
	d = dslim_find_sb(sb);
	if (d && d->bound && !d->probing)
		drv = sb->driver;
	mutex_unlock(&dslim_lock);
	return drv;
}

static int dslim_pm_suspend(struct device *dev)
{
	struct slim_device *sb = to_slim_device(dev);
	struct slim_driver *drv = dslim_pm_driver(sb);

	if (!drv || !drv->suspend)
		return 0;
	dev_dbg(dev, "slim-compat: suspend\n");
	return drv->suspend(sb, PMSG_SUSPEND);
}

static int dslim_pm_resume(struct device *dev)
{
	struct slim_device *sb = to_slim_device(dev);
	struct slim_driver *drv = dslim_pm_driver(sb);

	if (!drv || !drv->resume)
		return 0;
	dev_dbg(dev, "slim-compat: resume\n");
	return drv->resume(sb);
}

static const struct dev_pm_ops dslim_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(dslim_pm_suspend, dslim_pm_resume)
};

static const struct device_type dslim_dev_type = {
	.name = "slim_compat",
	.pm = &dslim_pm_ops,
};

int dslim_up_probe(void *up, struct device *up_dev, void *up_ctrl,
		   const char *name, const u8 *e_addr)
{
	struct dslim_ctrl *c;
	struct dslim_dev *d;
	struct slim_device *sb;
	int ret;

	/* interface devices are reached through slim_add_device() */
	if (!name)
		return 0;

	/*
	 * slim_device_probe() defers if logical address allocation fails
	 * before the codec powers up, without calling remove(). Reuse the
	 * already-registered downstream device on deferred probe retries.
	 */
	mutex_lock(&dslim_lock);
	if (dslim_find_up(up)) {
		mutex_unlock(&dslim_lock);
		return 0;
	}
	mutex_unlock(&dslim_lock);

	sb = kzalloc(sizeof(*sb), GFP_KERNEL);
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!sb || !d) {
		ret = -ENOMEM;
		goto err_free;
	}

	mutex_lock(&dslim_lock);
	c = dslim_get_ctrl(up_ctrl);
	if (!c) {
		mutex_unlock(&dslim_lock);
		ret = -ENOMEM;
		goto err_free;
	}

	sb->name = kstrdup_const(name, GFP_KERNEL);
	memcpy(sb->e_addr, e_addr, sizeof(sb->e_addr));
	sb->ctrl = &c->ctrl;
	sb->compat_up = up;
	mutex_init(&sb->sldev_reconf);

	device_initialize(&sb->dev);
	sb->dev.parent = up_dev;
	sb->dev.of_node = up_dev->of_node;
	sb->dev.release = dslim_dev_release;
	sb->dev.type = &dslim_dev_type;
	dev_set_name(&sb->dev, "%s", name);
	ret = device_add(&sb->dev);
	if (ret) {
		mutex_unlock(&dslim_lock);
		put_device(&sb->dev);
		goto err_free;
	}

	d->sb = sb;
	d->up = up;
	d->allocated = true;
	INIT_WORK(&d->probe_work, dslim_probe_work);
	INIT_WORK(&d->recover_work, dslim_recover_work);
	list_add_tail(&d->node, &dslim_devs);
	dslim_try_bind(d);
	mutex_unlock(&dslim_lock);
	return 0;

err_free:
	if (sb)
		kfree_const(sb->name);
	kfree(sb);
	kfree(d);
	return ret;
}

void dslim_up_remove(void *up)
{
	struct dslim_dev *d;

	mutex_lock(&dslim_lock);
	d = dslim_find_up(up);
	if (d)
		list_del(&d->node);
	mutex_unlock(&dslim_lock);
	if (!d || !d->allocated)
		return;

	cancel_work_sync(&d->probe_work);
	cancel_work_sync(&d->recover_work);
	if (d->bound && d->sb->driver && d->sb->driver->remove)
		d->sb->driver->remove(d->sb);
	d->sb->dev.driver = NULL;	/* never bound through the driver core */
	device_del(&d->sb->dev);
	put_device(&d->sb->dev);
	kfree_const(d->sb->name);
	kfree(d->sb);
	kfree(d);
}

void dslim_up_status(void *up, bool present)
{
	struct dslim_dev *d;
	struct slim_driver *drv;

	mutex_lock(&dslim_lock);
	d = dslim_find_up(up);
	/* the probe brings the device up itself */
	if (!d || !d->bound || d->probing) {
		mutex_unlock(&dslim_lock);
		return;
	}
	drv = d->sb->driver;
	mutex_unlock(&dslim_lock);

	if (present) {
		if (drv->device_up)
			drv->device_up(d->sb);
	} else {
		if (drv->device_down)
			drv->device_down(d->sb);
		schedule_work(&d->recover_work);
	}
}

/* ------------------------------------------------------------------ */
/* drivers and devices */

int slim_driver_register(struct slim_driver *drv)
{
	struct dslim_drv *dd;
	struct dslim_dev *d;

	dd = kzalloc(sizeof(*dd), GFP_KERNEL);
	if (!dd)
		return -ENOMEM;
	dd->drv = drv;

	mutex_lock(&dslim_lock);
	list_add_tail(&dd->node, &dslim_drivers);
	list_for_each_entry(d, &dslim_devs, node)
		dslim_try_bind(d);
	mutex_unlock(&dslim_lock);
	return 0;
}
EXPORT_SYMBOL(slim_driver_register);

void slim_driver_unregister(struct slim_driver *drv)
{
	struct dslim_drv *dd, *tmp;
	struct dslim_dev *d;
	LIST_HEAD(unbind);

	mutex_lock(&dslim_lock);
	list_for_each_entry_safe(dd, tmp, &dslim_drivers, node) {
		if (dd->drv != drv)
			continue;
		list_del(&dd->node);
		kfree(dd);
	}
	mutex_unlock(&dslim_lock);

	list_for_each_entry(d, &dslim_devs, node) {
		if (d->sb->driver != drv)
			continue;
		cancel_work_sync(&d->probe_work);
		cancel_work_sync(&d->recover_work);
		if (d->bound && drv->remove)
			drv->remove(d->sb);
		d->bound = false;
		d->sb->dev.driver = NULL;
		d->sb->driver = NULL;
		d->sb->compat_id = NULL;
	}
}
EXPORT_SYMBOL(slim_driver_unregister);

const struct slim_device_id *slim_get_device_id(const struct slim_device *sdev)
{
	return sdev->compat_id;
}
EXPORT_SYMBOL(slim_get_device_id);

/* @sbdev comes from the caller (an interface device of its codec) */
int slim_add_device(struct slim_controller *ctrl, struct slim_device *sbdev)
{
	struct dslim_ctrl *c = slim_get_ctrldata(ctrl);
	struct dslim_dev *d;
	void *up;
	int ret;

	if (!c)
		return -EINVAL;
	up = rslim_find_dev(c->up_ctrl, sbdev->e_addr);
	if (!up)
		return -ENODEV;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	sbdev->ctrl = ctrl;
	sbdev->compat_up = up;
	mutex_init(&sbdev->sldev_reconf);
	device_initialize(&sbdev->dev);
	sbdev->dev.parent = rslim_dev(up);
	sbdev->dev.of_node = rslim_dev(up)->of_node;
	sbdev->dev.release = dslim_dev_release;
	dev_set_name(&sbdev->dev, "%s", sbdev->name ? sbdev->name : "slim-ifd");
	ret = device_add(&sbdev->dev);
	if (ret) {
		put_device(&sbdev->dev);
		kfree(d);
		return ret;
	}

	d->sb = sbdev;
	d->up = up;
	INIT_WORK(&d->probe_work, dslim_probe_work);
	INIT_WORK(&d->recover_work, dslim_recover_work);
	mutex_lock(&dslim_lock);
	list_add_tail(&d->node, &dslim_devs);
	mutex_unlock(&dslim_lock);
	return 0;
}
EXPORT_SYMBOL(slim_add_device);

void slim_remove_device(struct slim_device *sbdev)
{
	struct dslim_dev *d;

	mutex_lock(&dslim_lock);
	d = dslim_find_sb(sbdev);
	if (d && !d->allocated)
		list_del(&d->node);
	else
		d = NULL;
	mutex_unlock(&dslim_lock);
	if (!d)
		return;

	device_del(&sbdev->dev);
	put_device(&sbdev->dev);
	kfree(d);
}
EXPORT_SYMBOL(slim_remove_device);

/* ------------------------------------------------------------------ */
/* messaging */

int slim_get_logical_addr(struct slim_device *sb, const u8 *e_addr,
			  u8 e_len, u8 *laddr)
{
	struct slim_device *target = sb;
	struct dslim_dev *d;
	unsigned long timeout = jiffies +
				msecs_to_jiffies(DSLIM_LADDR_TIMEOUT_MS);
	int ret;

	if (e_len != sizeof(sb->e_addr))
		return -EINVAL;
	if (memcmp(sb->e_addr, e_addr, e_len)) {
		target = NULL;
		mutex_lock(&dslim_lock);
		list_for_each_entry(d, &dslim_devs, node)
			if (!memcmp(d->sb->e_addr, e_addr, e_len))
				target = d->sb;
		mutex_unlock(&dslim_lock);
		if (!target)
			return -ENODEV;
	}

	/* wait for the ADSP to boot and its manager to enumerate the device */
	do {
		ret = rslim_get_laddr(target->compat_up, laddr);
		if (!ret) {
			target->laddr = *laddr;
			return 0;
		}
		msleep(100);
	} while (time_before(jiffies, timeout));

	return ret;
}
EXPORT_SYMBOL(slim_get_logical_addr);

int slim_request_val_element(struct slim_device *sb,
			     struct slim_ele_access *msg, u8 *buf, u8 len)
{
	return rslim_read(sb->compat_up, msg->start_offset, len, buf);
}
EXPORT_SYMBOL(slim_request_val_element);

int slim_change_val_element(struct slim_device *sb,
			    struct slim_ele_access *msg, const u8 *buf, u8 len)
{
	return rslim_write(sb->compat_up, msg->start_offset, len, buf);
}
EXPORT_SYMBOL(slim_change_val_element);

int slim_user_msg(struct slim_device *sb, u8 la, u8 mt, u8 mc,
		  struct slim_ele_access *msg, u8 *buf, u8 len)
{
	return rslim_user_write(sb->compat_up, mt, mc, msg->start_offset,
				len, buf);
}
EXPORT_SYMBOL(slim_user_msg);

int slim_bulk_msg_write(struct slim_device *sb, u8 mt, u8 mc,
			struct slim_val_inf msgs[], int n,
			int (*comp_cb)(void *ctx, int err), void *ctx)
{
	int i, ret = 0;

	for (i = 0; i < n && !ret; i++)
		ret = rslim_write(sb->compat_up, msgs[i].start_offset,
				  msgs[i].num_bytes, msgs[i].wbuf);
	if (comp_cb)
		comp_cb(ctx, ret);
	return ret;
}
EXPORT_SYMBOL(slim_bulk_msg_write);

/* the bus manager on the ADSP owns the message bandwidth */
int slim_reservemsg_bw(struct slim_device *sb, u32 bw_bps, bool commit)
{
	return 0;
}
EXPORT_SYMBOL(slim_reservemsg_bw);

/* ------------------------------------------------------------------ */
/* data channels */

#define DSLIM_GRP		0x8000
#define DSLIM_MAX_CH		256
#define DSLIM_MAX_GRP_CH	32

struct dslim_ch {
	bool used;
	bool defined;
	struct slim_ch prop;
	u16 grph;
	bool connected;
	u32 port_h;		/* la << 16 | flow << 8 | port */
};

struct dslim_grp {
	u16 chans[DSLIM_MAX_GRP_CH];
	int nchans;
	void *stream;
};

static struct dslim_ch dslim_chs[DSLIM_MAX_CH];
static struct dslim_grp dslim_grps[DSLIM_MAX_CH];
static DEFINE_MUTEX(dslim_ch_lock);

#define DSLIM_PH_LA(h)		(((h) >> 16) & 0xff)
#define DSLIM_PH_FLOW(h)	(((h) >> 8) & 0xff)
#define DSLIM_PH_PORT(h)	((h) & 0xff)

int slim_get_slaveport(u8 la, int idx, u32 *rh, enum slim_port_flow flw)
{
	if (idx < 0 || idx > 0xff || !rh)
		return -EINVAL;
	*rh = (u32)la << 16 | (u32)flw << 8 | idx;
	return 0;
}
EXPORT_SYMBOL(slim_get_slaveport);

int slim_query_ch(struct slim_device *sb, u8 chan, u16 *chanh)
{
	mutex_lock(&dslim_ch_lock);
	dslim_chs[chan].used = true;
	mutex_unlock(&dslim_ch_lock);
	*chanh = chan;
	return 0;
}
EXPORT_SYMBOL(slim_query_ch);

int slim_alloc_ch(struct slim_device *sb, u16 *chanh)
{
	int i;

	mutex_lock(&dslim_ch_lock);
	/* data channels the apps side may use: above the ADSP's own */
	for (i = DSLIM_MAX_CH - 1; i > 0; i--) {
		if (!dslim_chs[i].used) {
			dslim_chs[i].used = true;
			*chanh = i;
			mutex_unlock(&dslim_ch_lock);
			return 0;
		}
	}
	mutex_unlock(&dslim_ch_lock);
	return -EXFULL;
}
EXPORT_SYMBOL(slim_alloc_ch);

int slim_dealloc_ch(struct slim_device *sb, u16 chanh)
{
	if (chanh >= DSLIM_MAX_CH)
		return -EINVAL;
	mutex_lock(&dslim_ch_lock);
	memset(&dslim_chs[chanh], 0, sizeof(dslim_chs[chanh]));
	mutex_unlock(&dslim_ch_lock);
	return 0;
}
EXPORT_SYMBOL(slim_dealloc_ch);

int slim_define_ch(struct slim_device *sb, struct slim_ch *prop, u16 *chanh,
		   u8 nchan, bool grp, u16 *grph)
{
	struct dslim_grp *g;
	int i;

	if (!nchan || nchan > DSLIM_MAX_GRP_CH)
		return -EINVAL;
	for (i = 0; i < nchan; i++)
		if (chanh[i] >= DSLIM_MAX_CH)
			return -EINVAL;

	mutex_lock(&dslim_ch_lock);
	g = &dslim_grps[chanh[0]];
	if (g->stream) {
		mutex_unlock(&dslim_ch_lock);
		return -EBUSY;
	}
	g->nchans = nchan;
	for (i = 0; i < nchan; i++) {
		struct dslim_ch *ch = &dslim_chs[chanh[i]];

		ch->used = true;
		ch->defined = true;
		ch->prop = *prop;
		ch->grph = DSLIM_GRP | chanh[0];
		g->chans[i] = chanh[i];
	}
	mutex_unlock(&dslim_ch_lock);

	if (grph)
		*grph = grp ? (DSLIM_GRP | chanh[0]) : chanh[0];
	return 0;
}
EXPORT_SYMBOL(slim_define_ch);

static int dslim_connect(u32 ph, u16 chanh, enum slim_port_flow flow)
{
	if (chanh >= DSLIM_MAX_CH || DSLIM_PH_FLOW(ph) != flow)
		return -EINVAL;
	mutex_lock(&dslim_ch_lock);
	dslim_chs[chanh].port_h = ph;
	dslim_chs[chanh].connected = true;
	mutex_unlock(&dslim_ch_lock);
	return 0;
}

int slim_connect_src(struct slim_device *sb, u32 srch, u16 chanh)
{
	return dslim_connect(srch, chanh, SLIM_SRC);
}
EXPORT_SYMBOL(slim_connect_src);

int slim_connect_sink(struct slim_device *sb, u32 *sinkh, int nsink,
		      u16 chanh)
{
	int i, ret = 0;

	/* one port per channel: what the msm-5.4 codecs do */
	for (i = 0; i < nsink && !ret; i++)
		ret = dslim_connect(sinkh[i], chanh, SLIM_SINK);
	return ret;
}
EXPORT_SYMBOL(slim_connect_sink);

/* with dslim_ch_lock held */
static void dslim_stop_if_idle(struct dslim_ch *ch)
{
	struct dslim_grp *g;
	int i;

	if (!ch->grph)
		return;
	g = &dslim_grps[ch->grph & ~DSLIM_GRP];
	if (!g->stream)
		return;
	for (i = 0; i < g->nchans; i++)
		if (dslim_chs[g->chans[i]].connected)
			return;
	rslim_stream_stop(g->stream);
	g->stream = NULL;
}

/*
 * In msm-5.4 disconnecting a port is an immediate bus operation, and the
 * codec drivers depend on it: wcd934x disconnects its ports and then waits
 * up to a second for their PORT_CLOSED interrupt before it removes the
 * channel. On the upstream core the ports only go away when the stream is
 * disabled, so stop the stream here once no port of its group is still
 * connected, instead of on the later SLIM_CH_REMOVE.
 */
int slim_disconnect_ports(struct slim_device *sb, u32 *ph, int nph)
{
	int i, c;

	mutex_lock(&dslim_ch_lock);
	for (i = 0; i < nph; i++)
		for (c = 0; c < DSLIM_MAX_CH; c++)
			if (dslim_chs[c].connected &&
			    dslim_chs[c].port_h == ph[i]) {
				dslim_chs[c].connected = false;
				dslim_stop_if_idle(&dslim_chs[c]);
			}
	mutex_unlock(&dslim_ch_lock);
	return 0;
}
EXPORT_SYMBOL(slim_disconnect_ports);

static unsigned int dslim_rate(const struct slim_ch *prop)
{
	switch (prop->baser) {
	case SLIM_RATE_4000HZ:
		return 4000 * prop->ratem;
	case SLIM_RATE_11025HZ:
		return 11025 * prop->ratem;
	default:
		return prop->ratem;
	}
}

struct dslim_portch {
	unsigned int port;
	unsigned int ch;
};

static int dslim_portch_cmp(const void *a, const void *b)
{
	const struct dslim_portch *x = a, *y = b;

	return x->port - y->port;
}

/* with dslim_ch_lock held */
static int dslim_activate(struct slim_device *sb, struct dslim_grp *g)
{
	struct dslim_portch pc[DSLIM_MAX_GRP_CH];
	unsigned int chs[DSLIM_MAX_GRP_CH];
	unsigned long port_mask = 0;
	struct dslim_ch *first = &dslim_chs[g->chans[0]];
	struct slim_device *port_dev = sb;
	struct dslim_dev *d;
	bool playback;
	void *stream;
	u8 la;
	int i;

	if (g->stream)
		return 0;

	for (i = 0; i < g->nchans; i++) {
		struct dslim_ch *ch = &dslim_chs[g->chans[i]];

		if (!ch->defined || !ch->connected)
			return -EINVAL;
		pc[i].port = DSLIM_PH_PORT(ch->port_h);
		pc[i].ch = g->chans[i];
		port_mask |= BIT(pc[i].port);
	}
	sort(pc, g->nchans, sizeof(pc[0]), dslim_portch_cmp, NULL);
	for (i = 0; i < g->nchans; i++)
		chs[i] = pc[i].ch;

	/*
	 * The ports belong to the device with the handle's logical address
	 * on this bus. Logical addresses are per controller: with a second
	 * SLIMbus (SM8150's BT/FM bus next to the audio bus) the same value
	 * exists on both, so match the controller as well.
	 */
	la = DSLIM_PH_LA(first->port_h);
	mutex_lock(&dslim_lock);
	list_for_each_entry(d, &dslim_devs, node)
		if (d->sb->laddr == la && d->sb->ctrl == sb->ctrl)
			port_dev = d->sb;
	mutex_unlock(&dslim_lock);

	playback = DSLIM_PH_FLOW(first->port_h) == SLIM_SINK;
	if (!dslim_rate(&first->prop)) {
		WARN_ONCE(1, "slim_compat: %s port %u ch %u activated with rate 0\n",
			  playback ? "rx" : "tx", pc[0].port, g->chans[0]);
		return -EINVAL;
	}
	stream = rslim_stream_start(port_dev->compat_up, dslim_rate(&first->prop),
				    first->prop.sampleszbits, g->nchans, chs,
				    port_mask, playback);
	if (IS_ERR(stream))
		return PTR_ERR(stream);
	g->stream = stream;
	return 0;
}

int slim_control_ch(struct slim_device *sb, u16 grpchanh,
		    enum slim_ch_control chctrl, bool commit)
{
	struct dslim_grp *g;
	u16 first = grpchanh & ~DSLIM_GRP;
	int ret = 0;

	if (first >= DSLIM_MAX_CH)
		return -EINVAL;

	mutex_lock(&dslim_ch_lock);
	if (!(grpchanh & DSLIM_GRP) && dslim_chs[first].grph)
		first = dslim_chs[first].grph & ~DSLIM_GRP;
	g = &dslim_grps[first];

	switch (chctrl) {
	case SLIM_CH_ACTIVATE:
		ret = dslim_activate(sb, g);
		break;
	case SLIM_CH_SUSPEND:
	case SLIM_CH_REMOVE:
		rslim_stream_stop(g->stream);
		g->stream = NULL;
		if (chctrl == SLIM_CH_REMOVE) {
			int i;

			for (i = 0; i < g->nchans; i++)
				dslim_chs[g->chans[i]].defined = false;
		}
		break;
	default:
		ret = -EINVAL;
	}
	mutex_unlock(&dslim_ch_lock);
	return ret;
}
EXPORT_SYMBOL(slim_control_ch);

/*
 * Manager (host-owned) ports: data moved by the apps processor itself, as
 * msm-dai-slim does. The apps NGD is only a satellite here, the ADSP owns
 * all data ports, so there are none to hand out.
 */
int slim_alloc_mgrports(struct slim_device *sb, enum slim_port_req req,
			int nports, u32 *rh, int hsz)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(slim_alloc_mgrports);

int slim_dealloc_mgrports(struct slim_device *sb, u32 *hdl, int hsz)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(slim_dealloc_mgrports);

int slim_config_mgrports(struct slim_device *sb, u32 *ph, int nports,
			 struct slim_port_cfg *cfg)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(slim_config_mgrports);

/* ------------------------------------------------------------------ */

static int __init slim_compat_init(void)
{
	return rslim_init();
}
module_init(slim_compat_init);

static void __exit slim_compat_exit(void)
{
	rslim_exit();
}
module_exit(slim_compat_exit);

MODULE_DESCRIPTION("msm-5.4 SLIMbus client API on the upstream SLIMbus core");
MODULE_LICENSE("GPL v2");
