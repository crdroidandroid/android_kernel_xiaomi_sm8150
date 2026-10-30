// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022 Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * RMNET modem data powersave: the WDA QMI client (service 0x1A) and the
 * powersave work. When neither direction moved a packet for a work
 * interval and no bearer is flow disabled, the modem is told to enter
 * data powersave (no DFC indications); the next packet takes it out of
 * powersave and the DFC grants are queried again.
 *
 * Based on msm-5.4 datarmnet wda_qmi.c and the powersave part of
 * qmi_rmnet.c.
 */

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/workqueue.h>
#include "rmnet_config.h"
#include "qmi_rmnet.h"
#include "qmi_rmnet_i.h"

static bool wda_powersave = true;
module_param(wda_powersave, bool, 0644);
MODULE_PARM_DESC(wda_powersave, "Bind the modem WDA service for data powersave; 0 at run time keeps the modem out of powersave");

struct wda_qmi_data {
	struct rmnet_port *rmnet_port;
	struct workqueue_struct *wda_wq;
	struct work_struct svc_arrive;
	struct qmi_handle handle;
	struct sockaddr_qrtr ssctl;
	struct svc_info svc;
	int restart_state;
};

#define WDA_SERVICE_ID_V01 0x1A
#define WDA_SERVICE_VERS_V01 0x01
#define WDA_TIMEOUT_JF  msecs_to_jiffies(1000)

#define QMI_WDA_SET_POWERSAVE_CONFIG_REQ_V01 0x002D
#define QMI_WDA_SET_POWERSAVE_CONFIG_RESP_V01 0x002D
#define QMI_WDA_SET_POWERSAVE_CONFIG_REQ_V01_MAX_MSG_LEN 18
#define QMI_WDA_SET_POWERSAVE_CONFIG_RESP_V01_MAX_MSG_LEN 14

#define QMI_WDA_SET_POWERSAVE_MODE_REQ_V01 0x002E
#define QMI_WDA_SET_POWERSAVE_MODE_RESP_V01 0x002E
#define QMI_WDA_SET_POWERSAVE_MODE_REQ_V01_MAX_MSG_LEN 4
#define QMI_WDA_SET_POWERSAVE_MODE_RESP_V01_MAX_MSG_LEN 7

enum wda_powersave_config_mask_enum_v01 {
	WDA_DATA_POWERSAVE_CONFIG_MASK_ENUM_MIN_ENUM_VAL_V01 = -2147483647,
	WDA_DATA_POWERSAVE_CONFIG_NOT_SUPPORTED = 0x00,
	WDA_DATA_POWERSAVE_CONFIG_DL_MARKER_V01 = 0x01,
	WDA_DATA_POWERSAVE_CONFIG_FLOW_CTL_V01 = 0x02,
	WDA_DATA_POWERSAVE_CONFIG_ALL_MASK_V01 = 0x7FFFFFFF,
	WDA_DATA_POWERSAVE_CONFIG_MASK_ENUM_MAX_ENUM_VAL_V01 = 2147483647
};

struct wda_set_powersave_config_req_msg_v01 {
	/* Mandatory */
	struct data_ep_id_type_v01 ep_id;
	/* Optional */
	u8 req_data_cfg_valid;
	enum wda_powersave_config_mask_enum_v01 req_data_cfg;
};

struct wda_set_powersave_config_resp_msg_v01 {
	/* Mandatory */
	struct qmi_response_type_v01 resp;
	/* Optional */
	u8 data_cfg_valid;
	enum wda_powersave_config_mask_enum_v01 data_cfg;
};

struct wda_set_powersave_mode_req_msg_v01 {
	/* Mandatory */
	u8 powersave_control_flag;
};

struct wda_set_powersave_mode_resp_msg_v01 {
	/* Mandatory */
	struct qmi_response_type_v01 resp;
};

static const struct qmi_elem_info wda_set_powersave_config_req_msg_v01_ei[] = {
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct data_ep_id_type_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x01,
		.offset		= offsetof(struct
				wda_set_powersave_config_req_msg_v01,
				ep_id),
		.ei_array	= rmnet_data_ep_id_type_v01_ei,
	},
	{
		.data_type	= QMI_OPT_FLAG,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x10,
		.offset		= offsetof(struct
				wda_set_powersave_config_req_msg_v01,
				req_data_cfg_valid),
		.ei_array	= NULL,
	},
	{
		.data_type	= QMI_SIGNED_4_BYTE_ENUM,
		.elem_len	= 1,
		.elem_size	= sizeof(enum
					 wda_powersave_config_mask_enum_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x10,
		.offset		= offsetof(struct
				wda_set_powersave_config_req_msg_v01,
				req_data_cfg),
		.ei_array	= NULL,
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info wda_set_powersave_config_resp_msg_v01_ei[] = {
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct qmi_response_type_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x02,
		.offset		= offsetof(struct
					wda_set_powersave_config_resp_msg_v01,
					   resp),
		.ei_array	= qmi_response_type_v01_ei,
	},
	{
		.data_type	= QMI_OPT_FLAG,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x10,
		.offset		= offsetof(struct
					wda_set_powersave_config_resp_msg_v01,
					   data_cfg_valid),
		.ei_array	= NULL,
	},
	{
		.data_type	= QMI_SIGNED_4_BYTE_ENUM,
		.elem_len	= 1,
		.elem_size	= sizeof(enum
					 wda_powersave_config_mask_enum_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x10,
		.offset		= offsetof(struct
					wda_set_powersave_config_resp_msg_v01,
					   data_cfg),
		.ei_array	= NULL,
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info wda_set_powersave_mode_req_msg_v01_ei[] = {
	{
		.data_type	= QMI_UNSIGNED_1_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x01,
		.offset		= offsetof(struct
					   wda_set_powersave_mode_req_msg_v01,
					   powersave_control_flag),
		.ei_array	= NULL,
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info wda_set_powersave_mode_resp_msg_v01_ei[] = {
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct qmi_response_type_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x02,
		.offset		= offsetof(struct
					   wda_set_powersave_mode_resp_msg_v01,
					   resp),
		.ei_array	= qmi_response_type_v01_ei,
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

bool qmi_rmnet_powersave_allowed(void)
{
	return READ_ONCE(wda_powersave);
}

static int wda_set_powersave_mode_req(struct wda_qmi_data *data, u8 enable)
{
	struct wda_set_powersave_mode_resp_msg_v01 *resp;
	struct wda_set_powersave_mode_req_msg_v01 *req;
	struct qmi_txn txn;
	int ret;

	if (READ_ONCE(data->restart_state))
		return -ENETRESET;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	resp = kzalloc(sizeof(*resp), GFP_KERNEL);
	if (!resp) {
		kfree(req);
		return -ENOMEM;
	}

	ret = qmi_txn_init(&data->handle, &txn,
			   wda_set_powersave_mode_resp_msg_v01_ei, resp);
	if (ret < 0) {
		pr_err("%s() Failed init for response, err: %d\n",
		       __func__, ret);
		goto out;
	}

	req->powersave_control_flag = enable;
	ret = qmi_send_request(&data->handle, &data->ssctl, &txn,
			       QMI_WDA_SET_POWERSAVE_MODE_REQ_V01,
			       QMI_WDA_SET_POWERSAVE_MODE_REQ_V01_MAX_MSG_LEN,
			       wda_set_powersave_mode_req_msg_v01_ei, req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		pr_err("%s() Failed sending request, err: %d\n",
		       __func__, ret);
		goto out;
	}

	ret = qmi_txn_wait(&txn, WDA_TIMEOUT_JF);
	if (ret < 0) {
		pr_err("%s() Response waiting failed, err: %d\n",
		       __func__, ret);
	} else if (resp->resp.result != QMI_RESULT_SUCCESS_V01) {
		pr_err("%s() Request rejected, result: %d, err: %d\n",
		       __func__, resp->resp.result, resp->resp.error);
		ret = -resp->resp.result;
	}

out:
	kfree(resp);
	kfree(req);
	return ret;
}

static int wda_set_powersave_config_req(struct wda_qmi_data *data)
{
	struct wda_set_powersave_config_resp_msg_v01 *resp;
	struct wda_set_powersave_config_req_msg_v01 *req;
	struct qmi_txn txn;
	int ret;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	resp = kzalloc(sizeof(*resp), GFP_KERNEL);
	if (!resp) {
		kfree(req);
		return -ENOMEM;
	}

	ret = qmi_txn_init(&data->handle, &txn,
			   wda_set_powersave_config_resp_msg_v01_ei, resp);
	if (ret < 0) {
		pr_err("%s() Failed init for response, err: %d\n",
		       __func__, ret);
		goto out;
	}

	/* rmnet doesn't parse DL markers: powersave covers flow control */
	req->ep_id.ep_type = data->svc.ep_type;
	req->ep_id.iface_id = data->svc.iface_id;
	req->req_data_cfg_valid = 1;
	req->req_data_cfg = WDA_DATA_POWERSAVE_CONFIG_FLOW_CTL_V01;
	ret = qmi_send_request(&data->handle, &data->ssctl, &txn,
			       QMI_WDA_SET_POWERSAVE_CONFIG_REQ_V01,
			       QMI_WDA_SET_POWERSAVE_CONFIG_REQ_V01_MAX_MSG_LEN,
			       wda_set_powersave_config_req_msg_v01_ei, req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		pr_err("%s() Failed sending request, err: %d\n", __func__, ret);
		goto out;
	}

	ret = qmi_txn_wait(&txn, WDA_TIMEOUT_JF);
	if (ret < 0) {
		pr_err("%s() Response waiting failed, err: %d\n",
		       __func__, ret);
	} else if (resp->resp.result != QMI_RESULT_SUCCESS_V01) {
		pr_err("%s() Request rejected, result: %d, error: %d\n",
		       __func__, resp->resp.result, resp->resp.error);
		ret = -resp->resp.result;
	}

out:
	kfree(resp);
	kfree(req);
	return ret;
}

static void wda_svc_config(struct work_struct *work)
{
	struct wda_qmi_data *data = container_of(work, struct wda_qmi_data,
						 svc_arrive);
	struct qmi_info *qmi;
	int rc;

	if (READ_ONCE(data->restart_state))
		return;

	rc = wda_set_powersave_config_req(data);
	if (rc < 0) {
		pr_err("%s Failed to init service, err[%d]\n", __func__, rc);
		return;
	}

	/* The client exit holds RTNL while it waits for this work */
	while (!rtnl_trylock()) {
		if (READ_ONCE(data->restart_state))
			return;
		usleep_range(500, 1000);
	}

	qmi = qmi_rmnet_get_qmi(data->rmnet_port);
	if (!qmi || READ_ONCE(data->restart_state)) {
		rtnl_unlock();
		return;
	}

	qmi->wda_pending = NULL;
	qmi->wda_client = data;

	rtnl_unlock();

	pr_info("Connection established with the WDA Service, DL Marker disabled\n");
}

static int wda_svc_arrive(struct qmi_handle *qmi, struct qmi_service *svc)
{
	struct wda_qmi_data *data = container_of(qmi, struct wda_qmi_data,
						 handle);

	data->ssctl.sq_family = AF_QIPCRTR;
	data->ssctl.sq_node = svc->node;
	data->ssctl.sq_port = svc->port;

	queue_work(data->wda_wq, &data->svc_arrive);

	return 0;
}

static void wda_svc_exit(struct qmi_handle *qmi, struct qmi_service *svc)
{
}

static const struct qmi_ops server_ops = {
	.new_server = wda_svc_arrive,
	.del_server = wda_svc_exit,
};

int wda_qmi_client_init(struct rmnet_port *port, struct svc_info *psvc,
			struct qmi_info *qmi)
{
	struct wda_qmi_data *data;
	int rc;

	data = kzalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->wda_wq = alloc_ordered_workqueue("wda_wq", 0);
	if (!data->wda_wq) {
		rc = -ENOMEM;
		goto err0;
	}

	data->rmnet_port = port;
	memcpy(&data->svc, psvc, sizeof(data->svc));
	INIT_WORK(&data->svc_arrive, wda_svc_config);

	rc = qmi_handle_init(&data->handle,
			     QMI_WDA_SET_POWERSAVE_CONFIG_RESP_V01_MAX_MSG_LEN,
			     &server_ops, NULL);
	if (rc < 0) {
		pr_err("%s: Failed qmi_handle_init, err: %d\n", __func__, rc);
		goto err1;
	}

	rc = qmi_add_lookup(&data->handle, WDA_SERVICE_ID_V01,
			    WDA_SERVICE_VERS_V01, psvc->instance);
	if (rc < 0) {
		pr_err("%s(): Failed qmi_add_lookup, err: %d\n", __func__, rc);
		goto err2;
	}

	qmi->wda_pending = data;

	return 0;

err2:
	qmi_handle_release(&data->handle);
err1:
	destroy_workqueue(data->wda_wq);
err0:
	kfree(data);
	return rc;
}

/* Fail any request in flight; under RTNL, before the powersave work stops */
void wda_qmi_client_release(void *wda_data)
{
	struct wda_qmi_data *data = wda_data;

	if (!data || READ_ONCE(data->restart_state))
		return;

	WRITE_ONCE(data->restart_state, 1);
	qmi_handle_release(&data->handle);
}

/* Under RTNL, after the powersave work stopped */
void wda_qmi_client_exit(void *wda_data)
{
	struct wda_qmi_data *data = wda_data;

	wda_qmi_client_release(data);
	destroy_workqueue(data->wda_wq);
	kfree(data);
}

/* Powersave work */

#define PS_WORK_ACTIVE_BIT 0
#define PS_BACKOFF_MAX_MS 60000

struct rmnet_powersave_work {
	struct delayed_work work;
	struct workqueue_struct *wq;
	struct rmnet_port *port;
	u64 old_rx_pkts;
	u64 old_tx_pkts;
	unsigned int backoff_ms;	/* retry delay after a failure, 0: none */
	unsigned long exit_kick;	/* jiffies before which packets don't
					 * retry a failed powersave exit
					 */
};

/* Set under RTNL; the data path reads it under RCU */
static struct rmnet_powersave_work __rcu *rmnet_work;

static unsigned int qmi_rmnet_ps_interval_ms(void)
{
	return max(READ_ONCE(rmnet_wq_frequency), 10U);
}

/* Poll again after the interval, or later and later while the modem
 * can't be put in or taken out of powersave (WDA not bound, requests
 * failing) or a bearer stays flow disabled on an idle link.
 */
static void qmi_rmnet_ps_requeue(struct rmnet_powersave_work *w, bool fail)
{
	unsigned int ms = qmi_rmnet_ps_interval_ms();

	if (fail) {
		w->backoff_ms = w->backoff_ms ?
				min(w->backoff_ms * 2, PS_BACKOFF_MAX_MS) : ms;
		ms = max(w->backoff_ms, ms);
	} else {
		w->backoff_ms = 0;
	}

	queue_delayed_work(w->wq, &w->work, msecs_to_jiffies(ms));
}

static int qmi_rmnet_set_powersave_mode(struct qmi_info *qmi, u8 enable)
{
	int rc;

	if (!qmi->wda_client)
		return -EINVAL;

	rc = wda_set_powersave_mode_req(qmi->wda_client, enable);
	if (rc < 0) {
		pr_err("%s() failed set powersave mode[%u], err=%d\n",
		       __func__, enable, rc);
		return rc;
	}

	return 0;
}

static void qmi_rmnet_check_stats(struct work_struct *work)
{
	struct rmnet_powersave_work *real_work;
	struct qmi_info *qmi;
	bool dl_msg_active;
	u64 rxd, txd;
	u64 rx, tx;

	real_work = container_of(to_delayed_work(work),
				 struct rmnet_powersave_work, work);

	/* qmi_info is freed only after this work was cancelled */
	qmi = rcu_dereference_protected(real_work->port->qmi_info, 1);
	if (unlikely(!qmi))
		return;

	qmi_rmnet_get_packets(real_work->port, &rx, &tx);
	rxd = rx - real_work->old_rx_pkts;
	txd = tx - real_work->old_tx_pkts;
	real_work->old_rx_pkts = rx;
	real_work->old_tx_pkts = tx;

	dl_msg_active = READ_ONCE(qmi->dl_msg_active);
	WRITE_ONCE(qmi->dl_msg_active, false);

	if (qmi->ps_enabled) {
		/* Ready to accept grant */
		WRITE_ONCE(qmi->ps_ignore_grant, false);

		/* Register to get QMI DFC indications again. On failure
		 * retry at the normal interval, and let packets kick it: the
		 * bearers sit at the powersave grant until it succeeds.
		 */
		WRITE_ONCE(real_work->exit_kick,
			   jiffies + msecs_to_jiffies(100));
		if (qmi_rmnet_set_powersave_mode(qmi, 0) < 0) {
			dfc_trace("powersave exit failed (rx %llu tx %llu)\n",
				  rxd, txd);
			WRITE_ONCE(real_work->exit_kick,
				   jiffies + msecs_to_jiffies(100));
			goto end;
		}

		WRITE_ONCE(qmi->ps_enabled, false);
		qmi->ps_exit++;
		dfc_trace("powersave exit (rx %llu tx %llu)\n", rxd, txd);

		/* Do a query when coming out of powersave */
		qmi_rmnet_query_flows(qmi);

		goto end;
	}

	if (!rxd && !txd) {
		/* Powersave switched off at run time (wda_powersave=0, or DFC
		 * failing open): stay out of it
		 */
		if (!qmi_rmnet_powersave_allowed() || qmi_rmnet_failopen())
			goto end;

		/* If no DL message was received and a flow is disabled
		 * (likely in RLF), don't enter powersave.
		 */
		if (!dl_msg_active &&
		    !qmi_rmnet_all_flows_enabled(real_work->port)) {
			dfc_trace("idle with a bearer flow disabled, no powersave\n");
			goto fail;
		}

		/* Deregister to suppress QMI DFC indications */
		if (qmi_rmnet_set_powersave_mode(qmi, 1) < 0)
			goto fail;

		real_work->backoff_ms = 0;

		WRITE_ONCE(qmi->ps_enabled, true);
		qmi->ps_enter++;
		dfc_trace("powersave enter\n");

		/* Ignore grant after going into powersave */
		WRITE_ONCE(qmi->ps_ignore_grant, true);

		/* Clear the bit before enabling flow so pending packets
		 * can trigger the work again
		 */
		clear_bit(PS_WORK_ACTIVE_BIT, &qmi->ps_work_active);
		qmi_rmnet_enable_all_flows(real_work->port);

		return;
	}
end:
	qmi_rmnet_ps_requeue(real_work, false);
	return;
fail:
	qmi_rmnet_ps_requeue(real_work, true);
}

/* Under RTNL */
void qmi_rmnet_work_init(struct rmnet_port *port)
{
	struct rmnet_powersave_work *w;
	struct qmi_info *qmi;

	if (rtnl_dereference(rmnet_work))
		return;

	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (!w)
		return;

	w->wq = alloc_ordered_workqueue("rmnet_powersave_work", 0);
	if (!w->wq) {
		kfree(w);
		return;
	}

	/* An idle CPU needn't wake up for it */
	INIT_DEFERRABLE_WORK(&w->work, qmi_rmnet_check_stats);
	w->port = port;
	qmi_rmnet_get_packets(port, &w->old_rx_pkts, &w->old_tx_pkts);

	qmi = qmi_rmnet_get_qmi(port);
	if (qmi)
		set_bit(PS_WORK_ACTIVE_BIT, &qmi->ps_work_active);

	rcu_assign_pointer(rmnet_work, w);
	queue_delayed_work(w->wq, &w->work,
			   msecs_to_jiffies(qmi_rmnet_ps_interval_ms()));
}

/* Under RTNL */
void qmi_rmnet_work_exit(struct rmnet_port *port)
{
	struct rmnet_powersave_work *w = rtnl_dereference(rmnet_work);
	struct qmi_info *qmi;

	if (!w || w->port != port)
		return;

	RCU_INIT_POINTER(rmnet_work, NULL);
	synchronize_rcu();

	cancel_delayed_work_sync(&w->work);
	destroy_workqueue(w->wq);
	kfree(w);

	qmi = qmi_rmnet_get_qmi(port);
	if (qmi)
		clear_bit(PS_WORK_ACTIVE_BIT, &qmi->ps_work_active);
}

/* Data path: a packet moved, leave powersave if needed */
void qmi_rmnet_work_maybe_restart(struct rmnet_port *port)
{
	struct rmnet_powersave_work *w;
	struct qmi_info *qmi;

	rcu_read_lock();

	w = rcu_dereference(rmnet_work);
	if (unlikely(w && w->port == port)) {
		qmi = rcu_dereference(port->qmi_info);
		if (!qmi)
			goto out;

		if (!test_and_set_bit(PS_WORK_ACTIVE_BIT,
				      &qmi->ps_work_active))
			queue_delayed_work(w->wq, &w->work, 0);
		else if (unlikely(READ_ONCE(qmi->ps_enabled)) &&
			 time_after(jiffies, READ_ONCE(w->exit_kick)))
			/* A powersave exit failed: retry it now */
			mod_delayed_work(w->wq, &w->work, 0);
	}
out:
	rcu_read_unlock();
}

void qmi_rmnet_set_dl_msg_active(struct rmnet_port *port)
{
	struct qmi_info *qmi;

	rcu_read_lock();
	qmi = rcu_dereference(port->qmi_info);
	if (qmi)
		WRITE_ONCE(qmi->dl_msg_active, true);
	rcu_read_unlock();
}

/* Under RTNL */
void qmi_rmnet_flush_ps_wq(void)
{
	struct rmnet_powersave_work *w = rtnl_dereference(rmnet_work);

	if (w)
		flush_workqueue(w->wq);
}

/* Caller holds rcu_read_lock */
bool qmi_rmnet_ignore_grant(struct rmnet_port *port)
{
	struct qmi_info *qmi = rcu_dereference(port->qmi_info);

	return qmi && READ_ONCE(qmi->ps_ignore_grant);
}
