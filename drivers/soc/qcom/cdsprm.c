// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2019-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2023 Qualcomm Innovation Center, Inc. All rights reserved.
 */

/*
 * CDSP resource manager, reduced to what SM8150 raphael uses on 6.12:
 *
 * - CPU L3 requests from the CDSP (SYSMON_CDSP_FEATURE_L3_RX), handed to
 *   the cdspl3 devfreq governor;
 * - the CDSP/NPU CX current limit: the NPU reports its activity and CX
 *   corner, the CDSP answers with the corner it allows and can cap the
 *   NPU later (NPU_LIMIT_RX).
 *
 * Same messages and API as msm-5.4/6.1 cdsprm. Left out: QoS latency,
 * thermal cooling devices, VTCM partitions, compute priority, camera
 * activity, debugfs. Unlike downstream, every wait for the CDSP has a
 * timeout and falls back to the request, so a stopped CDSP cannot block
 * the NPU.
 */

#define pr_fmt(fmt) "cdsprm: " fmt

#include <linux/completion.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rpmsg.h>
#include <linux/soc/qcom/cdsprm.h>
#include <linux/soc/qcom/cdsprm_cxlimit.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#define SYSMON_CDSP_FEATURE_L3_RX		1
#define SYSMON_CDSP_FEATURE_NPU_LIMIT_TX	4
#define SYSMON_CDSP_FEATURE_NPU_LIMIT_RX	5
#define SYSMON_CDSP_FEATURE_NPU_ACTIVITY_TX	6
#define SYSMON_CDSP_FEATURE_NPU_ACTIVITY_RX	7
#define SYSMON_CDSP_FEATURE_NPU_CORNER_TX	8
#define SYSMON_CDSP_FEATURE_NPU_CORNER_RX	9
#define SYSMON_CDSP_FEATURE_VERSION_RX		12

#define CDSPRM_REPLY_TIMEOUT	msecs_to_jiffies(200)
#define CDSPRM_LIMIT_QUEUE	8

/* msm-6.1 struct sysmon_msg: feature, 12-byte union, size */
struct sysmon_msg {
	u32 feature_id;
	union {
		u32 l3_clock_khz;
		u32 npu_corner;		/* NPU_LIMIT_RX, NPU_CORNER_RX */
		u32 version;
		u32 raw[3];
	} fs;
	u32 size;
};

/* msm-6.1 struct sysmon_msg_tx: feature, 4-byte union, size */
struct sysmon_msg_tx {
	u32 feature_id;
	union {
		u32 npu_corner;		/* NPU_LIMIT_TX ack, NPU_CORNER_TX */
		u32 npu_enabled;	/* NPU_ACTIVITY_TX */
	} fs;
	u32 size;
};

static struct {
	struct rpmsg_device *rpdev;
	struct workqueue_struct *wq;
	struct workqueue_struct *limit_wq;	/* may block on the NPU */
	struct mutex send_lock;		/* rpdev->ept vs rpmsg remove */
	spinlock_t lock;		/* the rest of the IRQ-shared state */
	unsigned int version;

	int (*set_l3_freq)(unsigned int freq_khz);
	unsigned int l3_khz;
	struct work_struct l3_work;

	struct mutex npu_lock;		/* NPU activity/corner state */
	struct mutex corner_lock;	/* one NPU request in flight */
	const struct cdsprm_npu_limit_cbs *npu_cbs;
	unsigned int npu_enable_cnt;
	bool npu_enabled;
	enum cdsprm_npu_corner npu_corner;
	enum cdsprm_npu_corner allowed_corner;
	struct completion activity_done;
	struct completion corner_done;
	bool activity_waiting;		/* a reply is expected */
	bool corner_waiting;
	enum cdsprm_npu_corner limit_q[CDSPRM_LIMIT_QUEUE];
	unsigned int limit_head, limit_tail;
	struct work_struct limit_work;
	struct work_struct details_work;
} rm;

static int cdsprm_send(u32 feature, u32 val)
{
	struct sysmon_msg_tx msg = {
		.feature_id = feature,
		.fs.npu_corner = val,
		.size = sizeof(msg),
	};
	int ret = -ENODEV;

	/* remove takes send_lock too, so the endpoint outlives the send */
	mutex_lock(&rm.send_lock);
	if (rm.rpdev && rm.version)
		ret = rpmsg_send(rm.rpdev->ept, &msg, sizeof(msg));
	mutex_unlock(&rm.send_lock);
	return ret;
}

/* arm a reply wait before sending; replies nobody waits for are dropped */
static void cdsprm_expect(bool *waiting, struct completion *done)
{
	unsigned long flags;

	spin_lock_irqsave(&rm.lock, flags);
	reinit_completion(done);
	*waiting = true;
	spin_unlock_irqrestore(&rm.lock, flags);
}

static bool cdsprm_wait(bool *waiting, struct completion *done)
{
	unsigned long flags;
	bool ok;

	ok = wait_for_completion_timeout(done, CDSPRM_REPLY_TIMEOUT);
	spin_lock_irqsave(&rm.lock, flags);
	*waiting = false;
	spin_unlock_irqrestore(&rm.lock, flags);
	return ok;
}

static void cdsprm_cancel(bool *waiting)
{
	unsigned long flags;

	spin_lock_irqsave(&rm.lock, flags);
	*waiting = false;
	spin_unlock_irqrestore(&rm.lock, flags);
}

/* ---- CPU L3 ---------------------------------------------------------- */

static void cdsprm_l3_work(struct work_struct *work)
{
	int (*set_l3_freq)(unsigned int freq_khz);
	unsigned long flags;
	unsigned int khz;

	spin_lock_irqsave(&rm.lock, flags);
	set_l3_freq = rm.set_l3_freq;
	khz = rm.l3_khz;
	spin_unlock_irqrestore(&rm.lock, flags);

	if (set_l3_freq)
		set_l3_freq(khz);
}

/**
 * cdsprm_register_cdspl3gov() - Register a method to set L3 clock
 * @arg: cdsprm_l3 structure with set L3 clock frequency method
 */
void cdsprm_register_cdspl3gov(struct cdsprm_l3 *arg)
{
	unsigned long flags;

	spin_lock_irqsave(&rm.lock, flags);
	rm.set_l3_freq = arg->set_l3_freq;
	spin_unlock_irqrestore(&rm.lock, flags);
	/* replay a request that came before the governor started */
	if (rm.wq)
		queue_work(rm.wq, &rm.l3_work);
}
EXPORT_SYMBOL(cdsprm_register_cdspl3gov);

/**
 * cdsprm_unregister_cdspl3gov() - Unregister the method to set L3 clock;
 * no call of the old method is running once this returns
 */
void cdsprm_unregister_cdspl3gov(void)
{
	unsigned long flags;

	spin_lock_irqsave(&rm.lock, flags);
	rm.set_l3_freq = NULL;
	spin_unlock_irqrestore(&rm.lock, flags);
	if (rm.wq)
		flush_work(&rm.l3_work);
}
EXPORT_SYMBOL(cdsprm_unregister_cdspl3gov);

/* ---- NPU CX limit ---------------------------------------------------- */

int cdsprm_cxlimit_npu_limit_register(const struct cdsprm_npu_limit_cbs *arg)
{
	if (!arg)
		return -EINVAL;

	mutex_lock(&rm.npu_lock);
	rm.npu_cbs = arg;
	mutex_unlock(&rm.npu_lock);
	return 0;
}
EXPORT_SYMBOL(cdsprm_cxlimit_npu_limit_register);

int cdsprm_cxlimit_npu_limit_deregister(void)
{
	mutex_lock(&rm.npu_lock);
	rm.npu_cbs = NULL;
	mutex_unlock(&rm.npu_lock);
	if (rm.limit_wq)
		flush_work(&rm.limit_work);
	return 0;
}
EXPORT_SYMBOL(cdsprm_cxlimit_npu_limit_deregister);

int cdsprm_cxlimit_npu_activity_notify(unsigned int b_enabled)
{
	int ret = 0;

	/* answers carry no request id: one request at a time */
	mutex_lock(&rm.corner_lock);
	mutex_lock(&rm.npu_lock);
	if (b_enabled)
		rm.npu_enable_cnt++;
	else if (rm.npu_enable_cnt)
		rm.npu_enable_cnt--;

	if (!!rm.npu_enable_cnt == rm.npu_enabled)
		goto out;
	rm.npu_enabled = rm.npu_enable_cnt;

	if (rm.npu_enabled)
		cdsprm_expect(&rm.activity_waiting, &rm.activity_done);
	ret = cdsprm_send(SYSMON_CDSP_FEATURE_NPU_ACTIVITY_TX, rm.npu_enabled);
	if (ret || !rm.npu_enabled) {
		cdsprm_cancel(&rm.activity_waiting);
		goto out;
	}

	/* the CDSP acks an NPU start before the NPU may draw CX */
	mutex_unlock(&rm.npu_lock);
	if (!cdsprm_wait(&rm.activity_waiting, &rm.activity_done))
		pr_warn_ratelimited("no NPU activity ack from CDSP\n");
	mutex_unlock(&rm.corner_lock);
	return 0;
out:
	mutex_unlock(&rm.npu_lock);
	mutex_unlock(&rm.corner_lock);
	return ret;
}
EXPORT_SYMBOL(cdsprm_cxlimit_npu_activity_notify);

enum cdsprm_npu_corner cdsprm_cxlimit_npu_corner_notify(
				enum cdsprm_npu_corner corner)
{
	enum cdsprm_npu_corner past, ret = corner;
	bool use_allowed;

	/*
	 * One request at a time: replies carry no request id. Held across
	 * the wait; the limit path, which the CDSP may need acked first,
	 * never takes it.
	 */
	mutex_lock(&rm.corner_lock);
	mutex_lock(&rm.npu_lock);
	past = rm.npu_corner;
	rm.npu_corner = corner;

	/*
	 * The CDSP answers every corner (seen on the phone); always wait so
	 * each answer pairs with its request. Only a raise (or turning off)
	 * takes the corner the CDSP allows.
	 */
	use_allowed = corner > past || corner == CDSPRM_NPU_CLK_OFF;
	cdsprm_expect(&rm.corner_waiting, &rm.corner_done);
	if (cdsprm_send(SYSMON_CDSP_FEATURE_NPU_CORNER_TX, corner)) {
		cdsprm_cancel(&rm.corner_waiting);
		mutex_unlock(&rm.npu_lock);
		goto out;
	}
	mutex_unlock(&rm.npu_lock);

	if (!cdsprm_wait(&rm.corner_waiting, &rm.corner_done)) {
		pr_warn_ratelimited("no NPU corner reply from CDSP\n");
		goto out;
	}

	mutex_lock(&rm.npu_lock);
	if (use_allowed && rm.allowed_corner) {
		ret = rm.allowed_corner;
		rm.npu_corner = rm.allowed_corner;
	}
	mutex_unlock(&rm.npu_lock);
out:
	mutex_unlock(&rm.corner_lock);
	return ret;
}
EXPORT_SYMBOL(cdsprm_cxlimit_npu_corner_notify);

/* one ack per NPU_LIMIT_RX, in order */
static void cdsprm_limit_work(struct work_struct *work)
{
	const struct cdsprm_npu_limit_cbs *cbs;
	enum cdsprm_npu_corner corner;
	unsigned long flags;
	int ret;

	for (;;) {
		spin_lock_irqsave(&rm.lock, flags);
		if (rm.limit_tail == rm.limit_head) {
			spin_unlock_irqrestore(&rm.lock, flags);
			return;
		}
		corner = rm.limit_q[rm.limit_tail++ % CDSPRM_LIMIT_QUEUE];
		spin_unlock_irqrestore(&rm.lock, flags);

		mutex_lock(&rm.npu_lock);
		cbs = rm.npu_cbs;
		mutex_unlock(&rm.npu_lock);

		/*
		 * Not under npu_lock: the NPU's power-level path holds its
		 * own lock while notifying its corner (msm-6.1 held both).
		 */
		ret = -ENODEV;
		if (cbs && cbs->set_corner_limit)
			ret = cbs->set_corner_limit(corner);

		cdsprm_send(SYSMON_CDSP_FEATURE_NPU_LIMIT_TX,
			    ret ? CDSPRM_NPU_CLK_OFF : corner);
	}
}

/* in IRQ context */
static void cdsprm_queue_limit(enum cdsprm_npu_corner corner)
{
	unsigned long flags;

	spin_lock_irqsave(&rm.lock, flags);
	if (rm.limit_head - rm.limit_tail < CDSPRM_LIMIT_QUEUE)
		rm.limit_q[rm.limit_head++ % CDSPRM_LIMIT_QUEUE] = corner;
	else
		pr_warn_ratelimited("NPU limit queue full\n");
	spin_unlock_irqrestore(&rm.lock, flags);
	queue_work(rm.limit_wq, &rm.limit_work);
}

/*
 * CDSP (re)started: give it the NPU state, as msm-6.1 send_details. Its
 * answers are waited for like any request, so they cannot complete an
 * NPU request's wait.
 */
static void cdsprm_details_work(struct work_struct *work)
{
	enum cdsprm_npu_corner corner;
	bool enabled;

	mutex_lock(&rm.corner_lock);
	mutex_lock(&rm.npu_lock);
	corner = rm.npu_corner;
	enabled = rm.npu_enabled;
	if (corner) {
		cdsprm_expect(&rm.corner_waiting, &rm.corner_done);
		if (cdsprm_send(SYSMON_CDSP_FEATURE_NPU_CORNER_TX, corner))
			corner = 0;
	}
	mutex_unlock(&rm.npu_lock);
	if (corner)
		cdsprm_wait(&rm.corner_waiting, &rm.corner_done);
	else
		cdsprm_cancel(&rm.corner_waiting);

	mutex_lock(&rm.npu_lock);
	if (enabled) {
		cdsprm_expect(&rm.activity_waiting, &rm.activity_done);
		if (cdsprm_send(SYSMON_CDSP_FEATURE_NPU_ACTIVITY_TX, 1))
			enabled = false;
	}
	mutex_unlock(&rm.npu_lock);
	if (enabled)
		cdsprm_wait(&rm.activity_waiting, &rm.activity_done);
	else
		cdsprm_cancel(&rm.activity_waiting);
	mutex_unlock(&rm.corner_lock);
}

/* ---- rpmsg ----------------------------------------------------------- */

/* glink calls back in IRQ context */
static int cdsprm_rpmsg_cb(struct rpmsg_device *rpdev, void *data, int len,
			   void *priv, u32 addr)
{
	struct sysmon_msg *msg = data;
	unsigned long flags;

	if (len < offsetofend(struct sysmon_msg, fs.raw[0]))
		return 0;

	switch (msg->feature_id) {
	case SYSMON_CDSP_FEATURE_L3_RX:
		spin_lock_irqsave(&rm.lock, flags);
		rm.l3_khz = msg->fs.l3_clock_khz;
		spin_unlock_irqrestore(&rm.lock, flags);
		queue_work(rm.wq, &rm.l3_work);
		break;
	case SYSMON_CDSP_FEATURE_VERSION_RX:
		spin_lock_irqsave(&rm.lock, flags);
		rm.version = msg->fs.version;
		spin_unlock_irqrestore(&rm.lock, flags);
		dev_info(&rpdev->dev, "CDSP version 0x%x\n", msg->fs.version);
		/*
		 * Not rm.wq (L3) nor limit_wq: it waits for answers that may
		 * need a limit acked first.
		 */
		queue_work(system_unbound_wq, &rm.details_work);
		break;
	case SYSMON_CDSP_FEATURE_NPU_ACTIVITY_RX:
		spin_lock_irqsave(&rm.lock, flags);
		if (rm.activity_waiting)
			complete(&rm.activity_done);
		spin_unlock_irqrestore(&rm.lock, flags);
		break;
	case SYSMON_CDSP_FEATURE_NPU_CORNER_RX:
		spin_lock_irqsave(&rm.lock, flags);
		if (rm.corner_waiting) {
			rm.allowed_corner = msg->fs.npu_corner;
			complete(&rm.corner_done);
		}
		spin_unlock_irqrestore(&rm.lock, flags);
		break;
	case SYSMON_CDSP_FEATURE_NPU_LIMIT_RX:
		cdsprm_queue_limit(msg->fs.npu_corner);
		break;
	default:
		dev_dbg(&rpdev->dev, "feature %u ignored\n", msg->feature_id);
		break;
	}
	return 0;
}

static int cdsprm_rpmsg_probe(struct rpmsg_device *rpdev)
{
	mutex_lock(&rm.send_lock);
	rm.rpdev = rpdev;
	mutex_unlock(&rm.send_lock);
	return 0;
}

/*
 * CDSP stopped or crashed: drop its L3 vote, release NPU waiters and lift
 * a CDSP limit on the NPU (as msm-6.1).
 */
static void cdsprm_rpmsg_remove(struct rpmsg_device *rpdev)
{
	unsigned long flags;

	mutex_lock(&rm.send_lock);
	rm.rpdev = NULL;
	mutex_unlock(&rm.send_lock);

	spin_lock_irqsave(&rm.lock, flags);
	rm.version = 0;
	rm.l3_khz = 0;
	rm.allowed_corner = CDSPRM_NPU_CLK_OFF;
	if (rm.activity_waiting)
		complete(&rm.activity_done);
	if (rm.corner_waiting)
		complete(&rm.corner_done);
	spin_unlock_irqrestore(&rm.lock, flags);
	queue_work(rm.wq, &rm.l3_work);

	/* idempotent, and covers limits still queued */
	cdsprm_queue_limit(CDSPRM_NPU_TURBO_L1);
}

static const struct rpmsg_device_id cdsprm_rpmsg_match[] = {
	{ "cdsprmglink-apps-dsp" },
	{ }
};

static struct rpmsg_driver cdsprm_rpmsg_driver = {
	.probe = cdsprm_rpmsg_probe,
	.remove = cdsprm_rpmsg_remove,
	.callback = cdsprm_rpmsg_cb,
	.id_table = cdsprm_rpmsg_match,
	.drv.name = "cdsprm",
};

static int __init cdsprm_init(void)
{
	int ret;

	spin_lock_init(&rm.lock);
	mutex_init(&rm.send_lock);
	mutex_init(&rm.npu_lock);
	mutex_init(&rm.corner_lock);
	init_completion(&rm.activity_done);
	init_completion(&rm.corner_done);
	INIT_WORK(&rm.l3_work, cdsprm_l3_work);
	INIT_WORK(&rm.limit_work, cdsprm_limit_work);
	INIT_WORK(&rm.details_work, cdsprm_details_work);

	rm.wq = alloc_ordered_workqueue("cdsprm", WQ_HIGHPRI);
	rm.limit_wq = alloc_ordered_workqueue("cdsprm_limit", WQ_HIGHPRI);
	if (!rm.wq || !rm.limit_wq) {
		ret = -ENOMEM;
		goto err;
	}

	ret = register_rpmsg_driver(&cdsprm_rpmsg_driver);
	if (!ret)
		return 0;
err:
	if (rm.limit_wq)
		destroy_workqueue(rm.limit_wq);
	if (rm.wq)
		destroy_workqueue(rm.wq);
	rm.limit_wq = NULL;
	rm.wq = NULL;
	return ret;
}
subsys_initcall(cdsprm_init);

MODULE_DESCRIPTION("CDSP resource manager: L3 requests and NPU CX limit");
MODULE_LICENSE("GPL");
