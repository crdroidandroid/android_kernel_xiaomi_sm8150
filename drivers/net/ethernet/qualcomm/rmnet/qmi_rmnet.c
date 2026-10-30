// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022 Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * RMNET modem data flow control (DFC).
 *
 * Qualcomm's netmgrd configures DFC through rtnetlink: a struct tcmsg in
 * the IFLA_RMNET_DFC_QOS attribute of an rmnet device, whose tcm_family is
 * the command. It binds the DFC (and WDA) QMI clients for the modem data
 * port and maps each IP flow (skb->mark) of a bearer to a TX queue of the
 * rmnet device. The modem then grants bytes per bearer; transmit consumes
 * the grant and stops the bearer's queue when it runs out.
 *
 * Based on msm-5.4 datarmnet qmi_rmnet.c.
 */

#include <linux/debugfs.h>
#include <linux/icmpv6.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/module.h>
#include <linux/ratelimit.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <linux/tcp.h>
#include <net/sch_generic.h>
#include <net/tcp.h>
#include "rmnet_config.h"
#include "qmi_rmnet.h"
#include "qmi_rmnet_i.h"

#define NLMSG_FLOW_ACTIVATE 1
#define NLMSG_FLOW_DEACTIVATE 2
#define NLMSG_CLIENT_SETUP 4
#define NLMSG_CLIENT_DELETE 5
#define NLMSG_SCALE_FACTOR 6
#define NLMSG_WQ_FREQUENCY 7

#define FLAG_DFC_MASK 0x000F
#define FLAG_POWERSAVE_MASK 0x0010
#define FLAG_QMAP_MASK 0x0020

#define FLAG_TO_MODE(f) ((f) & FLAG_DFC_MASK)
#define DFC_SUPPORTED_MODE(m) ((m) == DFC_MODE_SA)

static bool dfc_enable = true;
module_param(dfc_enable, bool, 0644);
MODULE_PARM_DESC(dfc_enable, "Bind the modem DFC service on client setup");

/* Fail open at run time: DFC stays bound, but no grant accounting, all
 * queues awake and no data powersave, as without DFC. For telling a DFC
 * stall from anything else on a live link.
 */
static bool dfc_failopen;
static int dfc_failopen_set(const char *val, const struct kernel_param *kp);
static const struct kernel_param_ops dfc_failopen_ops = {
	.set = dfc_failopen_set,
	.get = param_get_bool,
};
module_param_cb(dfc_failopen, &dfc_failopen_ops, &dfc_failopen, 0644);
MODULE_PARM_DESC(dfc_failopen, "Stop DFC grant accounting and data powersave (fail open)");

/* Log queue stops/wakes, grant changes, TX link and powersave changes */
static bool dfc_trace_on;
module_param_named(dfc_trace, dfc_trace_on, bool, 0644);
MODULE_PARM_DESC(dfc_trace, "Log DFC queue, grant and powersave changes (rate limited)");

static DEFINE_RATELIMIT_STATE(dfc_trace_rs, 5 * HZ, 60);

static int dfc_mode;
static u32 dfc_last_flags;
static unsigned int qmi_rmnet_scale_factor = 5;
unsigned int rmnet_wq_frequency = 1000;

/* qmi_info of every port, under RTNL */
static LIST_HEAD(qmi_list);

static u64 flow_ignored;

const struct qmi_elem_info rmnet_data_ep_id_type_v01_ei[] = {
	{
		.data_type	= QMI_SIGNED_4_BYTE_ENUM,
		.elem_len	= 1,
		.elem_size	= sizeof(enum data_ep_type_enum_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
		.offset		= offsetof(struct data_ep_id_type_v01,
					   ep_type),
		.ei_array	= NULL,
	},
	{
		.data_type	= QMI_UNSIGNED_4_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u32),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
		.offset		= offsetof(struct data_ep_id_type_v01,
					   iface_id),
		.ei_array	= NULL,
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

/* Accessors: under rcu_read_lock (either flavour) or RTNL */

struct qmi_info *qmi_rmnet_get_qmi(struct rmnet_port *port)
{
	return rcu_dereference_check(port->qmi_info,
				     rcu_read_lock_held() ||
				     rcu_read_lock_bh_held() ||
				     lockdep_rtnl_is_held());
}

struct qos_info *qmi_rmnet_get_qos(struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);

	return rcu_dereference_check(priv->qos_info,
				     rcu_read_lock_held() ||
				     rcu_read_lock_bh_held() ||
				     lockdep_rtnl_is_held());
}

/* Caller holds rcu_read_lock */
struct net_device *qmi_rmnet_get_dev(struct rmnet_port *port, u8 mux_id)
{
	struct rmnet_endpoint *ep;

	if (mux_id >= RMNET_MAX_LOGICAL_EP)
		return NULL;

	ep = rmnet_get_endpoint(port, mux_id);

	return ep ? ep->egress_dev : NULL;
}

static void *qmi_rmnet_has_dfc_client(struct qmi_info *qmi)
{
	int i;

	for (i = 0; i < MAX_CLIENT_NUM; i++) {
		if (qmi->dfc_clients[i])
			return qmi->dfc_clients[i];
	}

	return NULL;
}

/* A DFC client is bound to a running DFC service: grants will come */
static bool qmi_rmnet_dfc_bound(struct qmi_info *qmi)
{
	int i;

	if (!qmi || qmi_rmnet_failopen())
		return false;

	for (i = 0; i < MAX_CLIENT_NUM; i++) {
		if (qmi->dfc_clients[i] && qmi->dfc_up[i] &&
		    !qmi->dfc_client_exiting[i])
			return true;
	}

	return false;
}

static bool qmi_rmnet_has_client(struct qmi_info *qmi)
{
	return qmi->wda_client || qmi_rmnet_has_dfc_client(qmi);
}

static bool qmi_rmnet_has_pending(struct qmi_info *qmi)
{
	int i;

	if (qmi->wda_pending)
		return true;

	for (i = 0; i < MAX_CLIENT_NUM; i++) {
		if (qmi->dfc_pending[i])
			return true;
	}

	return false;
}

/* Flow and bearer maps, under qos_lock */

struct rmnet_flow_map *
qmi_rmnet_get_flow_map(struct qos_info *qos, u32 flow_id, int ip_type)
{
	struct rmnet_flow_map *itm;

	list_for_each_entry(itm, &qos->flow_head, list) {
		if (itm->flow_id == flow_id && itm->ip_type == ip_type)
			return itm;
	}

	return NULL;
}

struct rmnet_bearer_map *
qmi_rmnet_get_bearer_map(struct qos_info *qos, u8 bearer_id)
{
	struct rmnet_bearer_map *itm;

	list_for_each_entry(itm, &qos->bearer_head, list) {
		if (itm->bearer_id == bearer_id)
			return itm;
	}

	return NULL;
}

unsigned int qmi_rmnet_grant_per(unsigned int grant)
{
	return grant / READ_ONCE(qmi_rmnet_scale_factor);
}

int qmi_rmnet_flow_control(struct net_device *dev, u32 mq_idx, int enable)
{
	struct netdev_queue *q;

	if (unlikely(mq_idx >= dev->num_tx_queues))
		return 0;

	q = netdev_get_tx_queue(dev, mq_idx);
	if (netif_tx_queue_stopped(q) == !enable)
		dfc_trace("%s txq %u %s\n", dev->name, mq_idx,
			  enable ? "wake" : "stop");

	if (enable)
		netif_tx_wake_queue(q);
	else
		netif_tx_stop_queue(q);

	return 0;
}

/* Bearer queues (1..MAX_MQ_NUM-1) and their TCP ACK queues follow the
 * grant of the bearer that owns them. A queue is owned by the bearer of
 * the first flow mapped to it; flows of other bearers mapped to the same
 * queue share it.
 */
bool qmi_rmnet_bearer_has_mq(struct qos_info *qos,
			     struct rmnet_bearer_map *bearer)
{
	int i;

	for (i = DEFAULT_MQ_NUM + 1; i < MAX_MQ_NUM; i++) {
		if (qos->mq[i].bearer == bearer)
			return true;
	}

	return false;
}

/* The bearer's queue stopped: start watching it; under qos_lock */
void qmi_rmnet_wdog_arm(struct qos_info *qos, struct rmnet_bearer_map *bearer)
{
	bearer->fc_ref = jiffies;
	if (!timer_pending(&qos->wdog))
		mod_timer(&qos->wdog, jiffies + DFC_WDOG_PERIOD);
}

static void qmi_rmnet_mq_set(struct net_device *dev, int mq_idx,
			     struct rmnet_bearer_map *bearer)
{
	bool enable = bearer->grant_size;

	/* A queue handed to a bearer without grant */
	if (!enable)
		qmi_rmnet_wdog_arm(bearer->qos, bearer);

	qmi_rmnet_flow_control(dev, mq_idx + ACK_MQ_OFFSET,
			       enable || bearer->tcp_bidir);
	qmi_rmnet_flow_control(dev, mq_idx, enable);
}

/* Set the queues of the bearer from its grant; false if it owns none */
bool qmi_rmnet_bearer_queues(struct net_device *dev, struct qos_info *qos,
			     struct rmnet_bearer_map *bearer)
{
	bool found = false;
	int i;

	for (i = DEFAULT_MQ_NUM + 1; i < MAX_MQ_NUM; i++) {
		if (qos->mq[i].bearer != bearer)
			continue;

		qmi_rmnet_mq_set(dev, i, bearer);
		found = true;
	}

	return found;
}

/* The flows mapped to the queue changed: keep its owner if one of the
 * owner's flows still uses it, else hand it to the bearer of another flow
 * on it, else release it. Packets left queued on a released queue are
 * dropped if @drop (the flow was deactivated).
 */
static void qmi_rmnet_mq_reassign(struct net_device *dev,
				  struct qos_info *qos, u32 mq_idx,
				  bool drop)
{
	struct mq_map *mq = &qos->mq[mq_idx];
	struct rmnet_bearer_map *owner = mq->bearer;
	struct rmnet_bearer_map *next = NULL;
	struct rmnet_flow_map *itm;

	if (mq_idx == DEFAULT_MQ_NUM || mq_idx >= MAX_MQ_NUM)
		return;

	list_for_each_entry(itm, &qos->flow_head, list) {
		if (itm->mq_idx != mq_idx || !itm->bearer)
			continue;

		if (owner && itm->bearer == owner)
			return;

		if (!next)
			next = itm->bearer;
	}

	if (next) {
		WRITE_ONCE(mq->drop_on_remove, false);
		WRITE_ONCE(mq->bearer, next);
		qmi_rmnet_mq_set(dev, mq_idx, next);
		return;
	}

	if (!owner)
		return;

	WRITE_ONCE(mq->drop_on_remove, drop);
	WRITE_ONCE(mq->bearer, NULL);
	qmi_rmnet_flow_control(dev, mq_idx, 1);
	qmi_rmnet_flow_control(dev, mq_idx + ACK_MQ_OFFSET, 1);
}

static struct rmnet_bearer_map *
__qmi_rmnet_bearer_get(struct qos_info *qos, u8 bearer_id)
{
	struct rmnet_bearer_map *bearer;

	bearer = qmi_rmnet_get_bearer_map(qos, bearer_id);
	if (bearer) {
		bearer->flow_ref++;
		return bearer;
	}

	bearer = kzalloc(sizeof(*bearer), GFP_ATOMIC);
	if (!bearer)
		return NULL;

	bearer->bearer_id = bearer_id;
	bearer->flow_ref = 1;
	bearer->grant_size = DEFAULT_CALL_GRANT;
	bearer->grant_thresh = qmi_rmnet_grant_per(bearer->grant_size);
	bearer->fc_ref = jiffies;
	bearer->qos = qos;
	list_add(&bearer->list, &qos->bearer_head);

	return bearer;
}

/* No flow may point to the bearer once its last reference is gone */
static void __qmi_rmnet_bearer_put(struct net_device *dev,
				   struct qos_info *qos,
				   struct rmnet_bearer_map *bearer,
				   bool drop)
{
	int i;

	if (!bearer || --bearer->flow_ref > 0)
		return;

	for (i = DEFAULT_MQ_NUM + 1; i < MAX_MQ_NUM; i++) {
		if (qos->mq[i].bearer == bearer)
			qmi_rmnet_mq_reassign(dev, qos, i, drop);
	}

	/* Readers only use the bearer under qos_lock */
	list_del(&bearer->list);
	kfree(bearer);
}

/* The flow joined its queue */
static void __qmi_rmnet_update_mq(struct net_device *dev,
				  struct qos_info *qos,
				  struct rmnet_flow_map *itm)
{
	struct rmnet_bearer_map *bearer = itm->bearer;
	struct mq_map *mq;

	/* The default queue is not associated with any bearer */
	if (itm->mq_idx == DEFAULT_MQ_NUM || !bearer)
		return;

	mq = &qos->mq[itm->mq_idx];
	if (mq->bearer)
		return;

	WRITE_ONCE(mq->drop_on_remove, false);
	WRITE_ONCE(mq->bearer, bearer);

	/* Always enable flow for the newly associated bearer */
	if (!bearer->grant_size) {
		bearer->grant_size = DEFAULT_GRANT;
		bearer->grant_thresh = qmi_rmnet_grant_per(DEFAULT_GRANT);
	}
	qmi_rmnet_bearer_queues(dev, qos, bearer);
}

static void __qmi_rmnet_del_flow(struct net_device *dev, struct qos_info *qos,
				 struct rmnet_flow_map *itm)
{
	struct rmnet_bearer_map *bearer = itm->bearer;

	dfc_trace("%s flow del: bearer %u flow 0x%x ip %d mq %u\n", dev->name,
		  itm->bearer_id, itm->flow_id, itm->ip_type, itm->mq_idx);

	list_del(&itm->list);
	qmi_rmnet_mq_reassign(dev, qos, itm->mq_idx, true);
	__qmi_rmnet_bearer_put(dev, qos, bearer, true);
	kfree(itm);
}

/* flow activate:
 * tcm->tcm__pad1 - bearer_id, tcm->tcm_parent - flow_id,
 * tcm->tcm_ifindex - ip_type, tcm->tcm_handle - mq_idx
 */
static int qmi_rmnet_add_flow(struct net_device *dev, const struct tcmsg *tcm)
{
	struct qos_info *qos = qmi_rmnet_get_qos(dev);
	struct rmnet_bearer_map *bearer, *old_bearer;
	struct rmnet_flow_map *itm;
	u32 old_mq;
	int rc = 0;

	if (!qos || tcm->tcm_handle >= MAX_MQ_NUM)
		return -EINVAL;

	ASSERT_RTNL();

	dfc_trace("%s flow add: bearer %u flow 0x%x ip %d mq %u\n", dev->name,
		  tcm->tcm__pad1, tcm->tcm_parent, tcm->tcm_ifindex,
		  tcm->tcm_handle);

	spin_lock_bh(&qos->qos_lock);

	itm = qmi_rmnet_get_flow_map(qos, tcm->tcm_parent, tcm->tcm_ifindex);
	if (itm && itm->bearer_id == tcm->tcm__pad1 &&
	    itm->mq_idx == tcm->tcm_handle)
		goto done;

	bearer = __qmi_rmnet_bearer_get(qos, tcm->tcm__pad1);
	if (!bearer) {
		rc = -ENOMEM;
		goto done;
	}

	if (itm) {
		/* Rebind to another bearer and/or move to another queue */
		old_bearer = itm->bearer;
		old_mq = itm->mq_idx;

		itm->bearer_id = tcm->tcm__pad1;
		itm->mq_idx = tcm->tcm_handle;
		itm->bearer = bearer;

		__qmi_rmnet_update_mq(dev, qos, itm);
		if (old_mq != itm->mq_idx)
			qmi_rmnet_mq_reassign(dev, qos, old_mq, false);
		__qmi_rmnet_bearer_put(dev, qos, old_bearer, false);
		goto done;
	}

	itm = kzalloc(sizeof(*itm), GFP_ATOMIC);
	if (!itm) {
		__qmi_rmnet_bearer_put(dev, qos, bearer, false);
		rc = -ENOMEM;
		goto done;
	}

	itm->bearer_id = tcm->tcm__pad1;
	itm->flow_id = tcm->tcm_parent;
	itm->ip_type = tcm->tcm_ifindex;
	itm->mq_idx = tcm->tcm_handle;
	itm->bearer = bearer;
	list_add(&itm->list, &qos->flow_head);

	__qmi_rmnet_update_mq(dev, qos, itm);

done:
	spin_unlock_bh(&qos->qos_lock);

	return rc;
}

/* flow deactivate:
 * tcm->tcm__pad1 - bearer_id, tcm->tcm_parent - flow_id,
 * tcm->tcm_ifindex - ip_type
 */
static int qmi_rmnet_del_flow(struct net_device *dev, const struct tcmsg *tcm)
{
	struct qos_info *qos = qmi_rmnet_get_qos(dev);
	struct rmnet_flow_map *itm;

	if (!qos)
		return -EINVAL;

	ASSERT_RTNL();

	spin_lock_bh(&qos->qos_lock);

	itm = qmi_rmnet_get_flow_map(qos, tcm->tcm_parent, tcm->tcm_ifindex);
	if (itm)
		__qmi_rmnet_del_flow(dev, qos, itm);

	if (list_empty(&qos->flow_head))
		netif_tx_wake_all_queues(dev);

	spin_unlock_bh(&qos->qos_lock);

	return 0;
}

void qmi_rmnet_query_flows(struct qmi_info *qmi)
{
	int i;

	for (i = 0; i < MAX_CLIENT_NUM; i++) {
		if (qmi->dfc_clients[i] && !qmi->dfc_client_exiting[i])
			dfc_qmi_query_flow(qmi->dfc_clients[i]);
	}
}

struct rmnet_bearer_map *qmi_rmnet_get_bearer_noref(struct qos_info *qos,
						    u8 bearer_id)
{
	struct rmnet_bearer_map *bearer;

	bearer = __qmi_rmnet_bearer_get(qos, bearer_id);
	if (bearer)
		bearer->flow_ref--;

	return bearer;
}

/* Grant accounting runs only while a DFC client is bound to the modem's
 * DFC service; otherwise nobody refills the grants. Without it the rmnet
 * devices behave as without DFC: all queues awake, no accounting, the
 * stack's queue selection. Under RTNL.
 */
void qmi_rmnet_update_dfc_active(struct rmnet_port *port)
{
	bool active = qmi_rmnet_dfc_bound(qmi_rmnet_get_qmi(port));
	struct rmnet_bearer_map *bearer;
	struct rmnet_endpoint *ep;
	struct net_device *dev;
	struct qos_info *qos;
	bool changed;
	int i, j;

	ASSERT_RTNL();

	for (i = 0; i < RMNET_MAX_LOGICAL_EP; i++) {
		hlist_for_each_entry(ep, &port->muxed_ep[i], hlnode) {
			dev = ep->egress_dev;
			qos = dev ? qmi_rmnet_get_qos(dev) : NULL;
			if (!qos)
				continue;

			spin_lock_bh(&qos->qos_lock);

			changed = qos->dfc_active != active && !qos->exiting;
			if (changed) {
				WRITE_ONCE(qos->dfc_active, active);

				/* Packets the stack put on a released queue
				 * while DFC was off aren't leftovers
				 */
				for (j = 0; j < MAX_MQ_NUM; j++)
					WRITE_ONCE(qos->mq[j].drop_on_remove,
						   false);

				/* Start over as fresh bearers */
				list_for_each_entry(bearer, &qos->bearer_head,
						    list) {
					bearer->grant_size = DEFAULT_CALL_GRANT;
					bearer->grant_thresh =
						qmi_rmnet_grant_per(DEFAULT_CALL_GRANT);
					bearer->seq = 0;
					bearer->ack_req = 0;
					bearer->tcp_bidir = false;
					bearer->rat_switch = false;
					bearer->tx_off = false;
					bearer->fc_ref = jiffies;
					bearer->wdog_query = 0;
					bearer->wdog_wait = 0;
				}
			}

			spin_unlock_bh(&qos->qos_lock);

			if (changed) {
				netdev_info(dev, "DFC %s\n",
					    active ? "active" : "inactive");
				netif_tx_wake_all_queues(dev);
			}
		}
	}
}

bool qmi_rmnet_tracing(void)
{
	return READ_ONCE(dfc_trace_on);
}

void qmi_rmnet_trace(const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	if (!__ratelimit(&dfc_trace_rs))
		return;

	va_start(args, fmt);
	vaf.fmt = fmt;
	vaf.va = &args;
	pr_info("dfc: %pV", &vaf);
	va_end(args);
}

bool qmi_rmnet_failopen(void)
{
	return READ_ONCE(dfc_failopen);
}

static int dfc_failopen_set(const char *val, const struct kernel_param *kp)
{
	struct qmi_info *qmi;
	int rc;

	rc = param_set_bool(val, kp);
	if (rc || system_state == SYSTEM_BOOTING)
		return rc;

	rtnl_lock();
	list_for_each_entry(qmi, &qmi_list, list)
		qmi_rmnet_update_dfc_active(qmi->port);
	rtnl_unlock();

	pr_info("rmnet: DFC %s\n", dfc_failopen ? "failing open" : "accounting");

	return 0;
}

/* Client setup and delete, under RTNL */

static void qmi_rmnet_free_qmi(struct rmnet_port *port, struct qmi_info *qmi)
{
	ASSERT_RTNL();

	/* The powersave work uses qmi_info */
	qmi_rmnet_work_exit(port);

	RCU_INIT_POINTER(port->qmi_info, NULL);
	list_del(&qmi->list);
	kfree_rcu(qmi, rcu);

	qmi_rmnet_update_dfc_active(port);
}

/* client setup:
 * tcm->tcm_handle - instance, tcm->tcm_info - ep_type,
 * tcm->tcm_parent - iface_id, tcm->tcm_ifindex - flags
 */
static int qmi_rmnet_setup_client(struct rmnet_port *port,
				  struct qmi_info *qmi,
				  const struct tcmsg *tcm)
{
	int idx = tcm->tcm_handle ? 1 : 0;
	struct svc_info svc;
	int err = 0;

	ASSERT_RTNL();

	if (!qmi) {
		qmi = kzalloc(sizeof(*qmi), GFP_KERNEL);
		if (!qmi)
			return -ENOMEM;

		qmi->port = port;
		list_add(&qmi->list, &qmi_list);
		rcu_assign_pointer(port->qmi_info, qmi);
	}

	qmi->flag = tcm->tcm_ifindex;
	svc.instance = tcm->tcm_handle;
	svc.ep_type = tcm->tcm_info;
	svc.iface_id = tcm->tcm_parent;

	if (DFC_SUPPORTED_MODE(dfc_mode) && READ_ONCE(dfc_enable) &&
	    !qmi->dfc_clients[idx] && !qmi->dfc_pending[idx]) {
		err = dfc_qmi_client_init(port, idx, &svc, qmi);
		qmi->dfc_client_exiting[idx] = false;
	}

	if ((tcm->tcm_ifindex & FLAG_POWERSAVE_MASK) && idx == 0 &&
	    qmi_rmnet_powersave_allowed() &&
	    !qmi->wda_client && !qmi->wda_pending)
		err = wda_qmi_client_init(port, &svc, qmi);

	return err;
}

/* Returns true if qmi was freed */
static bool __qmi_rmnet_delete_client(struct rmnet_port *port,
				      struct qmi_info *qmi, int idx)
{
	void *data = NULL;

	ASSERT_RTNL();

	if (qmi->dfc_clients[idx])
		data = qmi->dfc_clients[idx];
	else if (qmi->dfc_pending[idx])
		data = qmi->dfc_pending[idx];

	if (data) {
		WRITE_ONCE(qmi->dfc_clients[idx], NULL);
		qmi->dfc_pending[idx] = NULL;
		qmi->dfc_up[idx] = false;
		/* The watchdog timer may be queueing a query on the client */
		synchronize_rcu();
		dfc_qmi_client_exit(data);
		qmi_rmnet_update_dfc_active(port);
	}

	if (!qmi_rmnet_has_client(qmi) && !qmi_rmnet_has_pending(qmi)) {
		qmi_rmnet_free_qmi(port, qmi);
		return true;
	}

	return false;
}

static void *qmi_rmnet_dfc_data(struct qmi_info *qmi, int idx)
{
	return qmi->dfc_clients[idx] ? qmi->dfc_clients[idx] :
				       qmi->dfc_pending[idx];
}

static void *qmi_rmnet_wda_data(struct qmi_info *qmi)
{
	return qmi->wda_client ? qmi->wda_client : qmi->wda_pending;
}

/* Fail the QMI requests in flight of the clients going away, then stop
 * the powersave work, which may be waiting on one of them.
 */
static void qmi_rmnet_release_clients(struct rmnet_port *port,
				      struct qmi_info *qmi, int idx)
{
	int i;

	for (i = 0; i < MAX_CLIENT_NUM; i++) {
		if (idx < 0 || i == idx) {
			qmi->dfc_client_exiting[i] = true;
			dfc_qmi_client_release(qmi_rmnet_dfc_data(qmi, i));
		}
	}

	if (idx <= 0) {
		wda_qmi_client_release(qmi_rmnet_wda_data(qmi));
		qmi_rmnet_work_exit(port);
	} else {
		qmi_rmnet_flush_ps_wq();
	}

	qmi_rmnet_update_dfc_active(port);
}

static void qmi_rmnet_delete_client(struct rmnet_port *port,
				    struct qmi_info *qmi,
				    const struct tcmsg *tcm)
{
	int idx = tcm->tcm_handle ? 1 : 0;
	void *data;

	ASSERT_RTNL();

	qmi_rmnet_release_clients(port, qmi, idx);

	data = qmi_rmnet_wda_data(qmi);
	if (idx == 0 && data) {
		wda_qmi_client_exit(data);
		qmi->wda_client = NULL;
		qmi->wda_pending = NULL;
	}

	__qmi_rmnet_delete_client(port, qmi, idx);
}

void qmi_rmnet_change_link(struct net_device *dev, struct rmnet_port *port,
			   const struct tcmsg *tcm)
{
	struct qmi_info *qmi = qmi_rmnet_get_qmi(port);
	int mode;

	ASSERT_RTNL();

	switch (tcm->tcm_family) {
	case NLMSG_FLOW_ACTIVATE:
		if (!qmi || !DFC_SUPPORTED_MODE(dfc_mode) ||
		    !qmi_rmnet_has_dfc_client(qmi)) {
			flow_ignored++;
			return;
		}

		qmi_rmnet_add_flow(dev, tcm);
		break;
	case NLMSG_FLOW_DEACTIVATE:
		/* Also after the DFC client went away (netmgrd restart) */
		qmi_rmnet_del_flow(dev, tcm);
		break;
	case NLMSG_CLIENT_SETUP:
		dfc_last_flags = tcm->tcm_ifindex;
		mode = FLAG_TO_MODE(tcm->tcm_ifindex);

		netdev_info(dev, "DFC client setup: instance %u ep %u/0x%x flags 0x%x\n",
			    tcm->tcm_handle, tcm->tcm_info, tcm->tcm_parent,
			    tcm->tcm_ifindex);

		/* QMAP flow control needs an rmnet_ctl channel, which IPA v4.1
		 * doesn't have (msm-5.4 doesn't enable it on SM8150 either):
		 * the QMI DFC service is used for the grants instead.
		 */
		if (tcm->tcm_ifindex & FLAG_QMAP_MASK)
			netdev_warn_once(dev, "QMAP DFC not supported, using QMI DFC\n");

		if (mode && !DFC_SUPPORTED_MODE(mode))
			netdev_warn(dev, "DFC mode %d not supported\n", mode);
		dfc_mode = mode;

		if (!DFC_SUPPORTED_MODE(dfc_mode) &&
		    !(tcm->tcm_ifindex & FLAG_POWERSAVE_MASK))
			return;

		if (qmi_rmnet_setup_client(port, qmi, tcm) < 0) {
			/* qmi may have been allocated by the setup */
			qmi = qmi_rmnet_get_qmi(port);
			if (qmi && !qmi_rmnet_has_client(qmi) &&
			    !qmi_rmnet_has_pending(qmi))
				qmi_rmnet_free_qmi(port, qmi);
			return;
		}

		/* The powersave work needs the WDA client of instance 0 */
		qmi = qmi_rmnet_get_qmi(port);
		if (tcm->tcm_handle == 0 && qmi && qmi_rmnet_wda_data(qmi))
			qmi_rmnet_work_init(port);
		break;
	case NLMSG_CLIENT_DELETE:
		if (!qmi)
			return;

		netdev_info(dev, "DFC client delete: instance %u\n",
			    tcm->tcm_handle);

		qmi_rmnet_delete_client(port, qmi, tcm);
		break;
	case NLMSG_SCALE_FACTOR:
		if (!tcm->tcm_ifindex)
			return;

		WRITE_ONCE(qmi_rmnet_scale_factor, tcm->tcm_ifindex);
		break;
	case NLMSG_WQ_FREQUENCY:
		WRITE_ONCE(rmnet_wq_frequency, tcm->tcm_ifindex);
		break;
	default:
		netdev_dbg(dev, "DFC: no handler for command %u\n",
			   tcm->tcm_family);
		break;
	}
}

/* The port is going away */
void qmi_rmnet_qmi_exit(struct rmnet_port *port)
{
	struct qmi_info *qmi = qmi_rmnet_get_qmi(port);
	void *data;
	int i;

	ASSERT_RTNL();

	if (!qmi) {
		qmi_rmnet_work_exit(port);
		return;
	}

	qmi_rmnet_release_clients(port, qmi, -1);

	data = qmi_rmnet_wda_data(qmi);
	if (data) {
		wda_qmi_client_exit(data);
		qmi->wda_client = NULL;
		qmi->wda_pending = NULL;
	}

	for (i = 0; i < MAX_CLIENT_NUM; i++) {
		if (__qmi_rmnet_delete_client(port, qmi, i))
			return;
	}
}

/* Grant every bearer of the device the default grant, as before
 * powersave, so that pending traffic can wake the modem.
 */
static void qmi_rmnet_enable_dev_flows(struct net_device *dev)
{
	struct rmnet_bearer_map *bearer;
	struct qos_info *qos;
	bool do_wake;

	qos = qmi_rmnet_get_qos(dev);
	if (!qos)
		return;

	spin_lock_bh(&qos->qos_lock);

	list_for_each_entry(bearer, &qos->bearer_head, list) {
		bearer->seq = 0;
		bearer->ack_req = 0;
		bearer->tcp_bidir = false;
		bearer->rat_switch = false;

		if (bearer->tx_off)
			continue;

		do_wake = !bearer->grant_size;
		bearer->grant_size = DEFAULT_GRANT;
		bearer->grant_thresh = qmi_rmnet_grant_per(DEFAULT_GRANT);

		if (do_wake)
			dfc_bearer_flow_ctl(dev, bearer, qos);
	}

	spin_unlock_bh(&qos->qos_lock);
}

/* No bearer queue is flow disabled (bearers without a queue don't count) */
static bool qmi_rmnet_dev_flows_enabled(struct net_device *dev)
{
	struct rmnet_bearer_map *bearer;
	struct qos_info *qos;
	bool ret = true;

	qos = qmi_rmnet_get_qos(dev);
	if (!qos)
		return true;

	spin_lock_bh(&qos->qos_lock);

	if (!qos->dfc_active)
		goto out;

	list_for_each_entry(bearer, &qos->bearer_head, list) {
		if (!bearer->grant_size &&
		    qmi_rmnet_bearer_has_mq(qos, bearer)) {
			ret = false;
			break;
		}
	}

out:
	spin_unlock_bh(&qos->qos_lock);

	return ret;
}

void qmi_rmnet_enable_all_flows(struct rmnet_port *port)
{
	struct rmnet_endpoint *ep;
	int i;

	rcu_read_lock_bh();
	for (i = 0; i < RMNET_MAX_LOGICAL_EP; i++) {
		hlist_for_each_entry_rcu(ep, &port->muxed_ep[i], hlnode)
			if (ep->egress_dev)
				qmi_rmnet_enable_dev_flows(ep->egress_dev);
	}
	rcu_read_unlock_bh();
}

bool qmi_rmnet_all_flows_enabled(struct rmnet_port *port)
{
	struct rmnet_endpoint *ep;
	bool ret = true;
	int i;

	rcu_read_lock_bh();
	for (i = 0; i < RMNET_MAX_LOGICAL_EP && ret; i++) {
		hlist_for_each_entry_rcu(ep, &port->muxed_ep[i], hlnode) {
			if (ep->egress_dev &&
			    !qmi_rmnet_dev_flows_enabled(ep->egress_dev)) {
				ret = false;
				break;
			}
		}
	}
	rcu_read_unlock_bh();

	return ret;
}

void qmi_rmnet_get_packets(struct rmnet_port *port, u64 *rx, u64 *tx)
{
	struct rmnet_pcpu_stats *ps;
	struct rmnet_endpoint *ep;
	struct rmnet_priv *priv;
	unsigned int cpu, start;
	u64 rxp, txp;
	int i;

	*rx = 0;
	*tx = 0;

	rcu_read_lock();
	for (i = 0; i < RMNET_MAX_LOGICAL_EP; i++) {
		hlist_for_each_entry_rcu(ep, &port->muxed_ep[i], hlnode) {
			if (!ep->egress_dev)
				continue;

			priv = netdev_priv(ep->egress_dev);
			for_each_possible_cpu(cpu) {
				ps = per_cpu_ptr(priv->pcpu_stats, cpu);
				do {
					start = u64_stats_fetch_begin(&ps->syncp);
					rxp = ps->stats.rx_pkts;
					txp = ps->stats.tx_pkts;
				} while (u64_stats_fetch_retry(&ps->syncp, start));

				*rx += rxp;
				*tx += txp;
			}
		}
	}
	rcu_read_unlock();
}

/* Transmit path */

/* If the bearer of the queue is gone, packets may need to be dropped */
bool qmi_rmnet_tx_drop(struct net_device *dev, struct sk_buff *skb)
{
	struct qos_info *qos = qmi_rmnet_get_qos(dev);
	int txq = skb->queue_mapping;

	if (!qos || !READ_ONCE(qos->dfc_active))
		return false;

	if (txq > ACK_MQ_OFFSET)
		txq -= ACK_MQ_OFFSET;

	if (txq == DEFAULT_MQ_NUM || txq >= MAX_MQ_NUM)
		return false;

	if (READ_ONCE(qos->mq[txq].bearer) ||
	    !READ_ONCE(qos->mq[txq].drop_on_remove))
		return false;

	dfc_trace("%s txq %u: dropping a packet of a removed bearer\n",
		  dev->name, skb->queue_mapping);
	return true;
}

void qmi_rmnet_burst_fc_check(struct net_device *dev, int ip_type, u32 mark,
			      unsigned int len)
{
	struct qos_info *qos = qmi_rmnet_get_qos(dev);

	if (qos && READ_ONCE(qos->dfc_active))
		dfc_qmi_burst_check(dev, qos, ip_type, mark, len);
}

/* A TCP segment without payload and with only ACK set */
static bool qmi_rmnet_is_tcp_ack(struct sk_buff *skb, unsigned int thoff,
				 unsigned int l4_len)
{
	struct tcphdr _th;
	const struct tcphdr *th;

	th = skb_header_pointer(skb, thoff, sizeof(_th), &_th);
	if (!th)
		return false;

	return l4_len == th->doff * 4 &&
	       (tcp_flag_word(th) & cpu_to_be32(0x00FF0000)) == TCP_FLAG_ACK;
}

static int qmi_rmnet_get_queue_sa(struct qos_info *qos, struct sk_buff *skb)
{
	unsigned int nhoff = skb_network_offset(skb);
	struct rmnet_flow_map *itm;
	bool tcp_ack = false;
	int txq = DEFAULT_MQ_NUM;
	int ip_type;

	if (skb->protocol == htons(ETH_P_IPV6)) {
		struct ipv6hdr _ip6h;
		const struct ipv6hdr *ip6h;

		ip6h = skb_header_pointer(skb, nhoff, sizeof(_ip6h), &_ip6h);
		if (!ip6h)
			return DEFAULT_MQ_NUM;

		/* Put NDP in the default queue */
		if (ip6h->nexthdr == IPPROTO_ICMPV6) {
			u8 _type;
			const u8 *type;

			type = skb_header_pointer(skb, nhoff + sizeof(*ip6h),
						  sizeof(_type), &_type);
			if (type && *type >= NDISC_ROUTER_SOLICITATION &&
			    *type <= NDISC_REDIRECT)
				return DEFAULT_MQ_NUM;
		}

		tcp_ack = ip6h->nexthdr == IPPROTO_TCP &&
			  qmi_rmnet_is_tcp_ack(skb, nhoff + sizeof(*ip6h),
					       ntohs(ip6h->payload_len));
		ip_type = AF_INET6;
	} else if (skb->protocol == htons(ETH_P_IP)) {
		struct iphdr _iph;
		const struct iphdr *iph;

		iph = skb_header_pointer(skb, nhoff, sizeof(_iph), &_iph);
		if (!iph || iph->ihl < 5)
			return DEFAULT_MQ_NUM;

		tcp_ack = iph->protocol == IPPROTO_TCP &&
			  ntohs(iph->tot_len) > iph->ihl * 4 &&
			  qmi_rmnet_is_tcp_ack(skb, nhoff + iph->ihl * 4,
					       ntohs(iph->tot_len) -
					       iph->ihl * 4);
		ip_type = AF_INET;
	} else {
		return DEFAULT_MQ_NUM;
	}

	tcp_ack |= skb_is_tcp_pure_ack(skb);

	spin_lock_bh(&qos->qos_lock);

	itm = qmi_rmnet_get_flow_map(qos, skb->mark, ip_type);
	if (itm) {
		txq = itm->mq_idx;

		/* TCP ACKs of a bearer queue go to its ACK queue */
		if (tcp_ack && txq != DEFAULT_MQ_NUM)
			txq += ACK_MQ_OFFSET;
	}

	spin_unlock_bh(&qos->qos_lock);

	return txq;
}

/* The TX queue for the packet, or -1 to let the stack pick one: DFC
 * inactive, not configured or disabled.
 */
int qmi_rmnet_select_queue(struct net_device *dev, struct sk_buff *skb)
{
	struct qos_info *qos = qmi_rmnet_get_qos(dev);

	if (!qos || !READ_ONCE(qos->dfc_active) ||
	    !DFC_SUPPORTED_MODE(dfc_mode))
		return -1;

	return qmi_rmnet_get_queue_sa(qos, skb);
}

/* Per device state */

/* Reopen bearer queues the modem left stopped without a word. The modem
 * refreshes a real flow off with every indication about the bearer;
 * silence means a lost grant, RAT switch end or TX on (or a failed
 * powersave exit), which would otherwise stall the bearer (a VoLTE call's
 * audio, say) until it is torn down. After DFC_WDOG_TIMEOUT (or
 * DFC_WDOG_HELD_TIMEOUT for a bearer the modem turned off) the grants are
 * queried; only if the modem still says nothing about the bearer is it
 * reopened. Worst case the modem gets traffic it didn't grant, as without
 * DFC.
 */
/* Packets wait on one of the bearer's queues; timer (BH) context */
static bool qmi_rmnet_bearer_backlog(struct qos_info *qos,
				     struct rmnet_bearer_map *bearer)
{
	struct net_device *dev = qos->vnd_dev;
	struct Qdisc *q;
	int i, j;

	for (i = DEFAULT_MQ_NUM + 1; i < MAX_MQ_NUM; i++) {
		if (qos->mq[i].bearer != bearer)
			continue;

		for (j = i; j < dev->real_num_tx_queues;
		     j += ACK_MQ_OFFSET) {
			q = rcu_dereference_bh(netdev_get_tx_queue(dev, j)->qdisc);
			if (q && qdisc_qlen_sum(q))
				return true;
			if (j != i)
				break;
		}
	}

	return false;
}

static void qmi_rmnet_wdog(struct timer_list *t)
{
	struct qos_info *qos = from_timer(qos, t, wdog);
	struct rmnet_bearer_map *bearer;
	struct rmnet_port *port = NULL;
	unsigned long timeout;
	bool rearm = false;

	spin_lock(&qos->qos_lock);

	if (qos->exiting || !qos->dfc_active)
		goto out;

	list_for_each_entry(bearer, &qos->bearer_head, list) {
		if (bearer->grant_size ||
		    !qmi_rmnet_bearer_has_mq(qos, bearer)) {
			bearer->wdog_query = 0;
			bearer->wdog_wait = 0;
			continue;
		}

		timeout = bearer->tx_off || bearer->rat_switch ?
			  DFC_WDOG_HELD_TIMEOUT : DFC_WDOG_TIMEOUT;

		/* The modem answered the query and still holds the bearer:
		 * ask again later and later
		 */
		if (bearer->wdog_query &&
		    time_after(bearer->fc_ref, bearer->wdog_query)) {
			bearer->wdog_query = 0;
			bearer->wdog_wait = min(max(bearer->wdog_wait, timeout) * 2,
						DFC_WDOG_MAX_WAIT);
		}
		timeout = max(timeout, bearer->wdog_wait);

		if (time_before(jiffies, bearer->fc_ref + timeout)) {
			rearm = true;
			continue;
		}

		if (!bearer->wdog_query) {
			/* Nothing waiting to be sent: nothing stalls */
			if (!qmi_rmnet_bearer_backlog(qos, bearer)) {
				rearm = true;
				continue;
			}

			/* Ask the modem first */
			dfc_trace("%s bearer %u stopped %u ms with packets waiting (tx_off %d rat_switch %d), querying\n",
				  qos->vnd_dev->name, bearer->bearer_id,
				  jiffies_to_msecs(jiffies - bearer->fc_ref),
				  bearer->tx_off, bearer->rat_switch);
			bearer->wdog_query = jiffies | 1;
			qos->wdog_query++;
			port = rmnet_get_port_rcu(qos->real_dev);
			rearm = true;
			continue;
		}

		if (time_before(jiffies,
				bearer->wdog_query + DFC_WDOG_QUERY_WAIT)) {
			rearm = true;
			continue;
		}

		net_warn_ratelimited("%s: DFC bearer %u stopped with no grant for %u ms, reopening\n",
				     qos->vnd_dev->name, bearer->bearer_id,
				     jiffies_to_msecs(jiffies - bearer->fc_ref));

		bearer->rat_switch = false;
		bearer->tx_off = false;
		bearer->seq = 0;
		bearer->ack_req = 0;
		bearer->grant_size = DEFAULT_CALL_GRANT;
		bearer->grant_thresh = qmi_rmnet_grant_per(DEFAULT_CALL_GRANT);
		bearer->fc_ref = jiffies;
		bearer->wdog_query = 0;
		bearer->wdog_wait = 0;
		qos->wdog_force++;
		dfc_bearer_flow_ctl(qos->vnd_dev, bearer, qos);
	}

	if (rearm)
		mod_timer(&qos->wdog, jiffies + DFC_WDOG_PERIOD);
out:
	spin_unlock(&qos->qos_lock);

	/* The timer runs with BH disabled: an RCU reader for the port */
	if (port)
		dfc_qmi_request_query(port);
}

int qmi_rmnet_qos_init(struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_port *port;
	struct qos_info *qos;

	qos = kzalloc(sizeof(*qos), GFP_KERNEL);
	if (!qos)
		return -ENOMEM;

	qos->real_dev = priv->real_dev;
	qos->vnd_dev = dev;
	INIT_LIST_HEAD(&qos->flow_head);
	INIT_LIST_HEAD(&qos->bearer_head);
	spin_lock_init(&qos->qos_lock);
	/* An idle CPU needn't wake for it: a stall has packets waiting */
	timer_setup(&qos->wdog, qmi_rmnet_wdog, TIMER_DEFERRABLE);

	/* A device created after the DFC client bound */
	port = priv->real_dev ? rmnet_get_port_rtnl(priv->real_dev) : NULL;
	if (port)
		qos->dfc_active = qmi_rmnet_dfc_bound(qmi_rmnet_get_qmi(port));

	rcu_assign_pointer(priv->qos_info, qos);

	return 0;
}

void qmi_rmnet_qos_exit(struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_bearer_map *bearer, *br_tmp;
	struct rmnet_flow_map *itm, *fl_tmp;
	struct qos_info *qos;

	qos = rtnl_dereference(priv->qos_info);
	if (!qos)
		return;

	RCU_INIT_POINTER(priv->qos_info, NULL);

	/* Later mod_timer() calls (an indication still holding qos) are no-ops */
	timer_shutdown_sync(&qos->wdog);

	/* A DFC indication that looked the device up before it was unlinked
	 * may still hold qos: empty the maps under its lock, keep it from
	 * adding bearers, and free it after a grace period.
	 */
	spin_lock_bh(&qos->qos_lock);

	qos->exiting = true;
	WRITE_ONCE(qos->dfc_active, false);

	list_for_each_entry_safe(itm, fl_tmp, &qos->flow_head, list) {
		list_del(&itm->list);
		kfree(itm);
	}

	list_for_each_entry_safe(bearer, br_tmp, &qos->bearer_head, list) {
		list_del(&bearer->list);
		kfree(bearer);
	}

	memset(qos->mq, 0, sizeof(qos->mq));

	spin_unlock_bh(&qos->qos_lock);

	kfree_rcu(qos, rcu);
}

/* debugfs: rmnet_dfc/state */

#ifdef CONFIG_DEBUG_FS
static struct dentry *qmi_rmnet_debugfs;

static void qmi_rmnet_show_dev(struct seq_file *s, struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_bearer_map *bearer;
	struct rmnet_flow_map *itm;
	struct qos_info *qos;
	int i;

	qos = qmi_rmnet_get_qos(dev);
	if (!qos)
		return;

	spin_lock_bh(&qos->qos_lock);

	seq_printf(s, "%s mux %u txq %u dfc_active %d: flow_ind %llu fc_disable %llu fc_enable %llu acks %llu wdog_query %llu wdog_force %llu\n",
		   dev->name, priv->mux_id, dev->real_num_tx_queues,
		   qos->dfc_active, qos->flow_ind, qos->fc_disable,
		   qos->fc_enable, qos->acks, qos->wdog_query,
		   qos->wdog_force);

	seq_printf(s, "  features%s%s%s syn_tx v4 %llu v6 %llu synack_rx v4 %llu v6 %llu ul_csum hw %llu sw %llu forced_sw v4 %llu v6 %llu dl_csum ok %llu bad %llu iphdr_bad %llu unset %llu skip v4 %llu v6 %llu\n",
		   dev->features & NETIF_F_IP_CSUM ? " ip_csum" : "",
		   dev->features & NETIF_F_IPV6_CSUM ? " ipv6_csum" : "",
		   dev->features & NETIF_F_RXCSUM ? " rxcsum" : "",
		   priv->dbg.syn_tx[0], priv->dbg.syn_tx[1],
		   priv->dbg.synack_rx[0], priv->dbg.synack_rx[1],
		   priv->stats.csum_hw, priv->stats.csum_sw,
		   priv->dbg.ul_csum_sw[0], priv->dbg.ul_csum_sw[1],
		   priv->stats.csum_ok, priv->stats.csum_validation_failed,
		   priv->stats.csum_ip4_header_bad, priv->stats.csum_valid_unset,
		   priv->dbg.dl_csum_skip[0], priv->dbg.dl_csum_skip[1]);

	list_for_each_entry(bearer, &qos->bearer_head, list) {
		seq_printf(s, "  bearer %3u: refs %d grant %u thresh %u seq %u ack_req %u last_grant %u tcp_bidir %d rat_switch %d tx_off %d mq",
			   bearer->bearer_id, bearer->flow_ref,
			   bearer->grant_size, bearer->grant_thresh,
			   bearer->seq, bearer->ack_req, bearer->last_grant,
			   bearer->tcp_bidir, bearer->rat_switch,
			   bearer->tx_off);
		for (i = DEFAULT_MQ_NUM + 1; i < MAX_MQ_NUM; i++)
			if (qos->mq[i].bearer == bearer)
				seq_printf(s, " %d", i);
		seq_puts(s, "\n");
	}

	list_for_each_entry(itm, &qos->flow_head, list)
		seq_printf(s, "  flow 0x%08x ip %d: bearer %u mq %u\n",
			   itm->flow_id, itm->ip_type, itm->bearer_id,
			   itm->mq_idx);

	spin_unlock_bh(&qos->qos_lock);

	for (i = 0; i < dev->real_num_tx_queues; i++) {
		struct netdev_queue *txq = netdev_get_tx_queue(dev, i);
		struct Qdisc *q = rtnl_dereference(txq->qdisc);
		bool stopped = netif_tx_queue_stopped(txq);
		u32 qlen = q ? qdisc_qlen_sum(q) : 0;

		if (stopped || qlen)
			seq_printf(s, "  txq %d%s qlen %u\n", i,
				   stopped ? " stopped" : "", qlen);
	}
}

static int qmi_rmnet_state_show(struct seq_file *s, void *unused)
{
	struct rmnet_endpoint *ep;
	struct qmi_info *qmi;
	int i;

	rtnl_lock();

	seq_printf(s, "dfc_enable %d failopen %d mode %d last_flags 0x%x scale_factor %u wq_frequency %u flow_ignored %llu\n",
		   READ_ONCE(dfc_enable), READ_ONCE(dfc_failopen), dfc_mode,
		   dfc_last_flags,
		   qmi_rmnet_scale_factor, rmnet_wq_frequency, flow_ignored);

	list_for_each_entry(qmi, &qmi_list, list) {
		seq_printf(s, "port %s: flags 0x%x dfc0 %s%s dfc1 %s%s wda %s ps_enabled %d ignore_grant %d ps_enter %llu ps_exit %llu\n",
			   qmi->port->dev->name, qmi->flag,
			   qmi->dfc_clients[0] ? "bound" :
			   qmi->dfc_pending[0] ? "pending" : "none",
			   qmi->dfc_clients[0] && !qmi->dfc_up[0] ? "(down)" : "",
			   qmi->dfc_clients[1] ? "bound" :
			   qmi->dfc_pending[1] ? "pending" : "none",
			   qmi->dfc_clients[1] && !qmi->dfc_up[1] ? "(down)" : "",
			   qmi->wda_client ? "bound" :
			   qmi->wda_pending ? "pending" : "none",
			   qmi->ps_enabled, qmi->ps_ignore_grant,
			   qmi->ps_enter, qmi->ps_exit);

		for (i = 0; i < RMNET_MAX_LOGICAL_EP; i++) {
			hlist_for_each_entry(ep, &qmi->port->muxed_ep[i], hlnode)
				if (ep->egress_dev)
					qmi_rmnet_show_dev(s, ep->egress_dev);
		}
	}

	rtnl_unlock();

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(qmi_rmnet_state);

void qmi_rmnet_init(void)
{
	qmi_rmnet_debugfs = debugfs_create_dir("rmnet_dfc", NULL);
	debugfs_create_file("state", 0444, qmi_rmnet_debugfs, NULL,
			    &qmi_rmnet_state_fops);
}

void qmi_rmnet_exit(void)
{
	debugfs_remove_recursive(qmi_rmnet_debugfs);
}
#else
void qmi_rmnet_init(void)
{
}

void qmi_rmnet_exit(void)
{
}
#endif /* CONFIG_DEBUG_FS */
