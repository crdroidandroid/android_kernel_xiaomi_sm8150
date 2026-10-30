/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022 Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * RMNET DFC/WDA internals. Based on msm-5.4 datarmnet qmi_rmnet_i.h.
 */

#ifndef _RMNET_QMI_I_H
#define _RMNET_QMI_I_H

#include <linux/netdevice.h>
#include <linux/rcupdate.h>
#include <linux/skbuff.h>
#include <linux/soc/qcom/qmi.h>

struct rmnet_port;

#define MAX_MQ_NUM 16
#define MAX_CLIENT_NUM 2
#define DEFAULT_GRANT 1
#define DEFAULT_CALL_GRANT 20480
#define DFC_MAX_BEARERS_V01 16
#define DEFAULT_MQ_NUM 0
#define ACK_MQ_OFFSET (MAX_MQ_NUM - 1)

/* A bearer queue the modem has left stopped and silent this long is
 * queried, and reopened if the modem doesn't answer for it (a lost grant,
 * RAT switch end or TX on must not stall it). A bearer the modem said is
 * off (TX off, RAT switch) is given longer.
 */
#define DFC_WDOG_TIMEOUT msecs_to_jiffies(3000)
#define DFC_WDOG_HELD_TIMEOUT msecs_to_jiffies(30000)
#define DFC_WDOG_QUERY_WAIT msecs_to_jiffies(2000)
#define DFC_WDOG_PERIOD msecs_to_jiffies(1000)
#define DFC_WDOG_MAX_WAIT msecs_to_jiffies(60000)

/* The only mode msm-5.4 datarmnet supports: one TX queue per bearer plus
 * a TCP ACK queue per bearer at ACK_MQ_OFFSET.
 */
#define DFC_MODE_SA 4

struct qos_info;

struct rmnet_bearer_map {
	struct list_head list;
	u8 bearer_id;
	int flow_ref;
	u32 grant_size;
	u32 grant_thresh;
	u16 seq;
	u8  ack_req;
	u32 last_grant;
	u16 last_seq;
	bool tcp_bidir;
	bool rat_switch;
	bool tx_off;
	unsigned long fc_ref;	/* jiffies of the last flow off or modem word */
	unsigned long wdog_query; /* jiffies of the watchdog's query, 0: none */
	unsigned long wdog_wait; /* backed off timeout after "still off" answers */
	struct qos_info *qos;
};

struct rmnet_flow_map {
	struct list_head list;
	u8 bearer_id;
	u32 flow_id;
	int ip_type;
	u32 mq_idx;
	struct rmnet_bearer_map *bearer;
};

struct svc_info {
	u32 instance;
	u32 ep_type;
	u32 iface_id;
};

struct mq_map {
	struct rmnet_bearer_map *bearer;
	bool drop_on_remove;
};

/* Per rmnet device; readers hold qos_lock */
struct qos_info {
	struct rcu_head rcu;
	struct net_device *real_dev;
	struct net_device *vnd_dev;
	struct list_head flow_head;
	struct list_head bearer_head;
	struct mq_map mq[MAX_MQ_NUM];
	u32 tran_num;
	spinlock_t qos_lock;		/* protects the maps and grants */
	bool dfc_active;		/* a DFC client is bound: account */
	bool exiting;			/* the device is going away */
	struct timer_list wdog;
	/* Counters, shown in debugfs */
	u64 flow_ind;
	u64 fc_disable;
	u64 fc_enable;
	u64 acks;
	u64 wdog_query;
	u64 wdog_force;
};

/* Per rmnet port (rmnet_ipa0); created by NLMSG_CLIENT_SETUP, under RTNL */
struct qmi_info {
	struct rcu_head rcu;
	struct list_head list;
	struct rmnet_port *port;
	int flag;
	void *wda_client;
	void *wda_pending;
	void *dfc_clients[MAX_CLIENT_NUM];
	void *dfc_pending[MAX_CLIENT_NUM];
	bool dfc_client_exiting[MAX_CLIENT_NUM];
	bool dfc_up[MAX_CLIENT_NUM];	/* bound to a running DFC service */
	unsigned long ps_work_active;
	bool ps_enabled;
	bool dl_msg_active;
	bool ps_ignore_grant;
	u64 ps_enter;
	u64 ps_exit;
};

enum data_ep_type_enum_v01 {
	DATA_EP_TYPE_ENUM_MIN_ENUM_VAL_V01 = INT_MIN,
	DATA_EP_TYPE_RESERVED_V01 = 0x00,
	DATA_EP_TYPE_HSIC_V01 = 0x01,
	DATA_EP_TYPE_HSUSB_V01 = 0x02,
	DATA_EP_TYPE_PCIE_V01 = 0x03,
	DATA_EP_TYPE_EMBEDDED_V01 = 0x04,
	DATA_EP_TYPE_ENUM_MAX_ENUM_VAL_V01 = INT_MAX
};

struct data_ep_id_type_v01 {
	enum data_ep_type_enum_v01 ep_type;
	u32 iface_id;
};

extern const struct qmi_elem_info rmnet_data_ep_id_type_v01_ei[];
extern unsigned int rmnet_wq_frequency;

/* qmi_rmnet.c */
struct qmi_info *qmi_rmnet_get_qmi(struct rmnet_port *port);
struct qos_info *qmi_rmnet_get_qos(struct net_device *dev);
struct net_device *qmi_rmnet_get_dev(struct rmnet_port *port, u8 mux_id);
struct rmnet_flow_map *qmi_rmnet_get_flow_map(struct qos_info *qos,
					      u32 flow_id, int ip_type);
struct rmnet_bearer_map *qmi_rmnet_get_bearer_map(struct qos_info *qos,
						  u8 bearer_id);
struct rmnet_bearer_map *qmi_rmnet_get_bearer_noref(struct qos_info *qos,
						    u8 bearer_id);
unsigned int qmi_rmnet_grant_per(unsigned int grant);
int qmi_rmnet_flow_control(struct net_device *dev, u32 mq_idx, int enable);
bool qmi_rmnet_bearer_has_mq(struct qos_info *qos,
			     struct rmnet_bearer_map *bearer);
bool qmi_rmnet_bearer_queues(struct net_device *dev, struct qos_info *qos,
			     struct rmnet_bearer_map *bearer);
void qmi_rmnet_wdog_arm(struct qos_info *qos, struct rmnet_bearer_map *bearer);
void qmi_rmnet_update_dfc_active(struct rmnet_port *port);
bool qmi_rmnet_failopen(void);
bool qmi_rmnet_tracing(void);
__printf(1, 2) void qmi_rmnet_trace(const char *fmt, ...);

/* Rate-limited DFC/WDA state trace (rmnet.dfc_trace) */
#define dfc_trace(fmt, ...)						\
	do {								\
		if (unlikely(qmi_rmnet_tracing()))			\
			qmi_rmnet_trace(fmt, ##__VA_ARGS__);		\
	} while (0)
void qmi_rmnet_query_flows(struct qmi_info *qmi);
void qmi_rmnet_enable_all_flows(struct rmnet_port *port);
bool qmi_rmnet_all_flows_enabled(struct rmnet_port *port);
void qmi_rmnet_get_packets(struct rmnet_port *port, u64 *rx, u64 *tx);

/* dfc_qmi.c */
int dfc_qmi_client_init(struct rmnet_port *port, int index,
			struct svc_info *psvc, struct qmi_info *qmi);
void dfc_qmi_client_release(void *dfc_data);
void dfc_qmi_client_exit(void *dfc_data);
void dfc_qmi_burst_check(struct net_device *dev, struct qos_info *qos,
			 int ip_type, u32 mark, unsigned int len);
void dfc_qmi_query_flow(void *dfc_data);
void dfc_qmi_request_query(struct rmnet_port *port);
int dfc_bearer_flow_ctl(struct net_device *dev,
			struct rmnet_bearer_map *bearer,
			struct qos_info *qos);

/* wda_qmi.c */
#if IS_ENABLED(CONFIG_RMNET_WDA_POWERSAVE)
bool qmi_rmnet_powersave_allowed(void);
int wda_qmi_client_init(struct rmnet_port *port, struct svc_info *psvc,
			struct qmi_info *qmi);
void wda_qmi_client_exit(void *wda_data);
void wda_qmi_client_release(void *wda_data);
void qmi_rmnet_work_init(struct rmnet_port *port);
void qmi_rmnet_work_exit(struct rmnet_port *port);
void qmi_rmnet_flush_ps_wq(void);
bool qmi_rmnet_ignore_grant(struct rmnet_port *port);
#else
static inline bool qmi_rmnet_powersave_allowed(void)
{
	return false;
}

static inline int wda_qmi_client_init(struct rmnet_port *port,
				      struct svc_info *psvc,
				      struct qmi_info *qmi)
{
	return -EOPNOTSUPP;
}

static inline void wda_qmi_client_exit(void *wda_data)
{
}

static inline void wda_qmi_client_release(void *wda_data)
{
}

static inline void qmi_rmnet_work_init(struct rmnet_port *port)
{
}

static inline void qmi_rmnet_work_exit(struct rmnet_port *port)
{
}

static inline void qmi_rmnet_flush_ps_wq(void)
{
}

static inline bool qmi_rmnet_ignore_grant(struct rmnet_port *port)
{
	return false;
}
#endif /* CONFIG_RMNET_WDA_POWERSAVE */

#endif /* _RMNET_QMI_I_H */
