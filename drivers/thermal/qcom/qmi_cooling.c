// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2021, The Linux Foundation. All rights reserved.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/net.h>

#include "thermal_mitigation_device_service_v01.h"

#define QMI_CDEV_DRIVER		"qmi-cooling-device"
#define QMI_TMD_RESP_TOUT	msecs_to_jiffies(100)
#define QMI_CLIENT_NAME_LENGTH	40

struct qmi_cooling_device {
	struct device_node		*np;
	char				cdev_name[THERMAL_NAME_LENGTH];
	char				qmi_name[QMI_CLIENT_NAME_LENGTH];
	unsigned long			generation;
	bool				applied;
	struct list_head		qmi_node;
	struct thermal_cooling_device	*cdev;
	unsigned int			mtgn_state;
	unsigned int			max_level;
	struct qmi_tmd_instance		*tmd;
};

struct qmi_tmd_instance {
	struct device			*dev;
	struct qmi_handle		handle;
	struct mutex			state_lock;
	/* QMI receive callbacks must not wait for their own replies. */
	struct mutex			server_lock;
	struct sockaddr_qrtr		server;
	unsigned long			generation;
	bool				stopping;
	uint32_t			inst_id;
	struct list_head		tmd_cdev_list;
	struct work_struct		svc_arrive_work;
};

static const char * const device_clients[] = {
	"pa",
	"pa_fr1",
	"cx_vdd_limit",
	"modem",
	"modem_current",
	"modem_skin",
	"modem_bw",
	"modem_bw_backoff",
	"vbatt_low",
	"charge_state",
	"mmw0",
	"mmw1",
	"mmw2",
	"mmw3",
	"mmw_skin0",
	"mmw_skin1",
	"mmw_skin2",
	"mmw_skin3",
	"wlan",
	"wlan_bw",
	"mmw_skin0_dsc",
	"mmw_skin1_dsc",
	"mmw_skin2_dsc",
	"mmw_skin3_dsc",
	"modem_skin_lte_dsc",
	"modem_skin_nr_dsc",
	"pa_dsc",
	"pa_fr1_dsc",
	"cdsp_sw",
	"cdsp_hw",
	"cpuv_restriction_cold",
	"cpr_cold",
	"modem_lte_dsc",
	"modem_nr_dsc",
	"modem_nr_scg_dsc",
	"sdr0_lte_dsc",
	"sdr1_lte_dsc",
	"sdr0_nr_dsc",
	"sdr1_nr_dsc",
	"pa_lte_sdr0_dsc",
	"pa_lte_sdr1_dsc",
	"pa_nr_sdr0_dsc",
	"pa_nr_sdr1_dsc",
	"pa_nr_sdr0_scg_dsc",
	"pa_nr_sdr1_scg_dsc",
	"mmw0_dsc",
	"mmw1_dsc",
	"mmw2_dsc",
	"mmw3_dsc",
	"mmw_ific_dsc",
};

static int qmi_get_max_state(struct thermal_cooling_device *cdev,
				 unsigned long *state)
{
	struct qmi_cooling_device *qmi_cdev = cdev->devdata;

	if (!qmi_cdev)
		return -EINVAL;

	*state = READ_ONCE(qmi_cdev->max_level);

	return 0;
}

static int qmi_get_cur_state(struct thermal_cooling_device *cdev,
				 unsigned long *state)
{
	struct qmi_cooling_device *qmi_cdev = cdev->devdata;

	if (!qmi_cdev)
		return -EINVAL;

	*state = READ_ONCE(qmi_cdev->mtgn_state);

	return 0;
}

static int qmi_tmd_send_state_request(struct qmi_cooling_device *qmi_cdev,
				struct sockaddr_qrtr *server, u8 state)
{
	int ret = 0;
	struct tmd_set_mitigation_level_req_msg_v01 req;
	struct tmd_set_mitigation_level_resp_msg_v01 tmd_resp;
	struct qmi_tmd_instance *tmd = qmi_cdev->tmd;
	struct qmi_txn txn;

	memset(&req, 0, sizeof(req));
	memset(&tmd_resp, 0, sizeof(tmd_resp));

	strscpy(req.mitigation_dev_id.mitigation_dev_id, qmi_cdev->qmi_name);
	req.mitigation_level = state;

	ret = qmi_txn_init(&tmd->handle, &txn,
		tmd_set_mitigation_level_resp_msg_v01_ei, &tmd_resp);
	if (ret < 0) {
		pr_err("qmi set state:%d txn init failed for %s ret:%d\n",
			state, qmi_cdev->cdev_name, ret);
		return ret;
	}

	ret = qmi_send_request(&tmd->handle, server, &txn,
			QMI_TMD_SET_MITIGATION_LEVEL_REQ_V01,
			TMD_SET_MITIGATION_LEVEL_REQ_MSG_V01_MAX_MSG_LEN,
			tmd_set_mitigation_level_req_msg_v01_ei, &req);
	if (ret < 0) {
		pr_err("qmi set state:%d txn send failed for %s ret:%d\n",
			state, qmi_cdev->cdev_name, ret);
		qmi_txn_cancel(&txn);
		return ret;
	}

	ret = qmi_txn_wait(&txn, QMI_TMD_RESP_TOUT);
	if (ret < 0) {
		pr_err("qmi set state:%d txn wait failed for %s ret:%d\n",
			state, qmi_cdev->cdev_name, ret);
		return ret;
	}
	if (tmd_resp.resp.result != QMI_RESULT_SUCCESS_V01) {
		ret = -EREMOTEIO;
		pr_err("qmi set state:%d NOT success for %s ret:%d\n",
			state, qmi_cdev->cdev_name, ret);
		return ret;
	}
	pr_debug("Requested qmi state:%d for %s\n", state, qmi_cdev->cdev_name);

	return 0;
}

static int qmi_set_cur_state(struct thermal_cooling_device *cdev,
				 unsigned long state)
{
	struct qmi_cooling_device *qmi_cdev = cdev->devdata;
	struct qmi_tmd_instance *tmd = qmi_cdev->tmd;
	struct sockaddr_qrtr server;
	int ret = 0;

	guard(mutex)(&tmd->state_lock);
	if (state > qmi_cdev->max_level)
		return -EINVAL;

	scoped_guard(mutex, &tmd->server_lock) {
		server = tmd->server;
		if (qmi_cdev->generation != tmd->generation)
			server.sq_port = 0;
	}
	if (server.sq_port) {
		if (state == qmi_cdev->mtgn_state && qmi_cdev->applied)
			return 0;
		ret = qmi_tmd_send_state_request(qmi_cdev, &server, state);
	}
	qmi_cdev->applied = server.sq_port && !ret;
	if (!ret)
		WRITE_ONCE(qmi_cdev->mtgn_state, state);

	return ret;
}

static const struct thermal_cooling_device_ops qmi_device_ops = {
	.get_max_state = qmi_get_max_state,
	.get_cur_state = qmi_get_cur_state,
	.set_cur_state = qmi_set_cur_state,
};

static void qmi_cdev_online(struct qmi_cooling_device *cdev, struct sockaddr_qrtr *server,
			    unsigned long generation, unsigned int max_level)
{
	struct qmi_tmd_instance *tmd = cdev->tmd;
	struct thermal_cooling_device *thermal_cdev;
	unsigned int state;
	bool changed;

	scoped_guard(mutex, &tmd->state_lock) {
		scoped_guard(mutex, &tmd->server_lock) {
			if (generation != tmd->generation)
				return;
		}
		changed = cdev->max_level != max_level;
		WRITE_ONCE(cdev->max_level, max_level);
		state = min(cdev->mtgn_state, max_level);
		WRITE_ONCE(cdev->mtgn_state, state);
		cdev->generation = generation;
		cdev->applied = !qmi_tmd_send_state_request(cdev, server, state);
	}

	if (cdev->cdev) {
		if (changed)
			thermal_cooling_device_update(cdev->cdev);
		return;
	}

	thermal_cdev = thermal_of_cooling_device_register(cdev->np, cdev->cdev_name,
							  cdev, &qmi_device_ops);
	if (IS_ERR(thermal_cdev))
		dev_err(tmd->dev, "%s registration failed: %pe\n", cdev->cdev_name, thermal_cdev);
	else
		cdev->cdev = thermal_cdev;
}

static int verify_devices_and_register(struct qmi_tmd_instance *tmd,
				       struct sockaddr_qrtr *server,
				       unsigned long generation)
{
	struct tmd_get_mitigation_device_list_req_msg_v01 req;
	struct tmd_get_mitigation_device_list_resp_msg_v01 *tmd_resp;
	int ret = 0, i;
	struct qmi_txn txn;

	memset(&req, 0, sizeof(req));
	/* size of tmd_resp is very high, use heap memory rather than stack */
	tmd_resp = kzalloc(sizeof(*tmd_resp), GFP_KERNEL);
	if (!tmd_resp)
		return -ENOMEM;

	ret = qmi_txn_init(&tmd->handle, &txn,
		tmd_get_mitigation_device_list_resp_msg_v01_ei, tmd_resp);
	if (ret < 0) {
		pr_err("Transaction Init error for inst_id:0x%x ret:%d\n",
			tmd->inst_id, ret);
		goto reg_exit;
	}

	ret = qmi_send_request(&tmd->handle, server, &txn,
			QMI_TMD_GET_MITIGATION_DEVICE_LIST_REQ_V01,
			TMD_GET_MITIGATION_DEVICE_LIST_REQ_MSG_V01_MAX_MSG_LEN,
			tmd_get_mitigation_device_list_req_msg_v01_ei,
			&req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		goto reg_exit;
	}

	ret = qmi_txn_wait(&txn, QMI_TMD_RESP_TOUT);
	if (ret < 0) {
		pr_err("Transaction wait error for inst_id:0x%x ret:%d\n",
			tmd->inst_id, ret);
		goto reg_exit;
	}
	if (tmd_resp->resp.result != QMI_RESULT_SUCCESS_V01) {
		ret = -EREMOTEIO;
		pr_err("Get device list NOT success for inst_id:0x%x ret:%d\n",
			tmd->inst_id, ret);
		goto reg_exit;
	}

	if (!tmd_resp->mitigation_device_list_valid)
		goto reg_exit;

	for (i = 0; i < tmd_resp->mitigation_device_list_len; i++) {
		struct tmd_mitigation_dev_list_type_v01 *device =
			&tmd_resp->mitigation_device_list[i];
		struct qmi_cooling_device *cdev;

		list_for_each_entry(cdev, &tmd->tmd_cdev_list, qmi_node) {
			if (strncasecmp(cdev->qmi_name, device->mitigation_dev_id.mitigation_dev_id,
					QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01))
				continue;

			qmi_cdev_online(cdev, server, generation, device->max_mitigation_level);
			break;
		}
	}

reg_exit:
	kfree(tmd_resp);

	return ret;
}

static void qmi_tmd_svc_arrive(struct work_struct *work)
{
	struct qmi_tmd_instance *tmd = container_of(work,
						struct qmi_tmd_instance,
						svc_arrive_work);
	struct sockaddr_qrtr server;
	unsigned long generation;

	scoped_guard(mutex, &tmd->server_lock) {
		server = tmd->server;
		generation = tmd->generation;
	}
	if (server.sq_port)
		verify_devices_and_register(tmd, &server, generation);
}

static void thermal_qmi_del_server(struct qmi_handle *qmi, struct qmi_service *svc)
{
	struct qmi_tmd_instance *tmd = container_of(qmi, struct qmi_tmd_instance, handle);

	guard(mutex)(&tmd->server_lock);
	if (tmd->server.sq_node == svc->node && tmd->server.sq_port == svc->port) {
		tmd->server.sq_port = 0;
		tmd->generation++;
	}
}

static int thermal_qmi_new_server(struct qmi_handle *qmi, struct qmi_service *svc)
{
	struct qmi_tmd_instance *tmd = container_of(qmi, struct qmi_tmd_instance, handle);

	guard(mutex)(&tmd->server_lock);
	if (tmd->stopping)
		return -ENODEV;

	tmd->server.sq_family = AF_QIPCRTR;
	tmd->server.sq_node = svc->node;
	tmd->server.sq_port = svc->port;
	tmd->generation++;
	queue_work(system_highpri_wq, &tmd->svc_arrive_work);
	return 0;
}

static const struct qmi_ops thermal_qmi_event_ops = {
	.new_server = thermal_qmi_new_server,
	.del_server = thermal_qmi_del_server,
};

static void qmi_tmd_cleanup(void *data)
{
	struct qmi_tmd_instance *tmd = data;
	struct qmi_cooling_device *cdev;

	scoped_guard(mutex, &tmd->server_lock) {
		tmd->stopping = true;
		tmd->server.sq_port = 0;
		tmd->generation++;
	}
	cancel_work_sync(&tmd->svc_arrive_work);
	list_for_each_entry(cdev, &tmd->tmd_cdev_list, qmi_node)
		thermal_cooling_device_unregister(cdev->cdev);
	qmi_handle_release(&tmd->handle);
}

static void qmi_put_node(void *data)
{
	of_node_put(data);
}

static int qmi_tmd_probe(struct device *dev, struct device_node *np)
{
	struct qmi_tmd_instance *tmd;
	int ret;

	tmd = devm_kzalloc(dev, sizeof(*tmd), GFP_KERNEL);
	if (!tmd)
		return -ENOMEM;
	ret = of_property_read_u32(np, "qcom,instance-id", &tmd->inst_id);
	if (ret)
		return dev_err_probe(dev, ret, "%pOF: missing instance ID\n", np);

	tmd->dev = dev;
	mutex_init(&tmd->state_lock);
	mutex_init(&tmd->server_lock);
	INIT_LIST_HEAD(&tmd->tmd_cdev_list);
	INIT_WORK(&tmd->svc_arrive_work, qmi_tmd_svc_arrive);
	for_each_available_child_of_node_scoped(np, child) {
		struct qmi_cooling_device *cdev;
		const char *name;

		ret = of_property_read_string(child, "qcom,qmi-dev-name", &name);
		if (ret || match_string(device_clients, ARRAY_SIZE(device_clients), name) < 0)
			return dev_err_probe(dev, -EINVAL, "%pOF: invalid mitigation device\n", child);

		cdev = devm_kzalloc(dev, sizeof(*cdev), GFP_KERNEL);
		if (!cdev)
			return -ENOMEM;
		strscpy(cdev->cdev_name, child->name, sizeof(cdev->cdev_name));
		strscpy(cdev->qmi_name, name, sizeof(cdev->qmi_name));
		cdev->np = of_node_get(child);
		ret = devm_add_action_or_reset(dev, qmi_put_node, cdev->np);
		if (ret)
			return ret;
		cdev->tmd = tmd;
		list_add_tail(&cdev->qmi_node, &tmd->tmd_cdev_list);
	}

	if (list_empty(&tmd->tmd_cdev_list))
		return 0;

	ret = qmi_handle_init(&tmd->handle, TMD_GET_MITIGATION_DEVICE_LIST_RESP_MSG_V01_MAX_MSG_LEN,
			      &thermal_qmi_event_ops, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "QMI handle init failed\n");
	ret = devm_add_action_or_reset(dev, qmi_tmd_cleanup, tmd);
	if (ret)
		return ret;

	return qmi_add_lookup(&tmd->handle, TMD_SERVICE_ID_V01,
			      TMD_SERVICE_VERS_V01, tmd->inst_id);
}

static int qmi_device_probe(struct platform_device *pdev)
{
	if (!of_get_available_child_count(pdev->dev.of_node))
		return -EINVAL;
	for_each_available_child_of_node_scoped(pdev->dev.of_node, np) {
		int ret = qmi_tmd_probe(&pdev->dev, np);

		if (ret)
			return ret;
	}
	return 0;
}

static const struct of_device_id qmi_device_match[] = {
	{.compatible = "qcom,qmi-cooling-devices"},
	{}
};

MODULE_DEVICE_TABLE(of, qmi_device_match);

static struct platform_driver qmi_device_driver = {
	.probe          = qmi_device_probe,
	.driver         = {
		.name   = QMI_CDEV_DRIVER,
		.of_match_table = qmi_device_match,
	},
};

static int __init qmi_device_init(void)
{
	return platform_driver_register(&qmi_device_driver);
}
module_init(qmi_device_init);

static void __exit qmi_device_exit(void)
{
	platform_driver_unregister(&qmi_device_driver);
}
module_exit(qmi_device_exit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("QTI QMI cooling device driver");
