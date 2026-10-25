/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021 Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * RMNET modem data flow control (DFC) and powersave hooks, called by the
 * rmnet core. Based on msm-5.4 datarmnet qmi_rmnet.h.
 */

#ifndef _QMI_RMNET_H
#define _QMI_RMNET_H

#include <linux/netdevice.h>
#include <linux/skbuff.h>

struct rmnet_port;
struct tcmsg;

#if IS_ENABLED(CONFIG_RMNET_QMI_DFC)
void qmi_rmnet_change_link(struct net_device *dev, struct rmnet_port *port,
			   const struct tcmsg *tcm);
void qmi_rmnet_qmi_exit(struct rmnet_port *port);
int qmi_rmnet_qos_init(struct net_device *dev);
void qmi_rmnet_qos_exit(struct net_device *dev);
int qmi_rmnet_select_queue(struct net_device *dev, struct sk_buff *skb);
bool qmi_rmnet_tx_drop(struct net_device *dev, struct sk_buff *skb);
void qmi_rmnet_burst_fc_check(struct net_device *dev, int ip_type, u32 mark,
			      unsigned int len);
void qmi_rmnet_init(void);
void qmi_rmnet_exit(void);
#else
static inline void qmi_rmnet_change_link(struct net_device *dev,
					 struct rmnet_port *port,
					 const struct tcmsg *tcm)
{
}

static inline void qmi_rmnet_qmi_exit(struct rmnet_port *port)
{
}

static inline int qmi_rmnet_qos_init(struct net_device *dev)
{
	return 0;
}

static inline void qmi_rmnet_qos_exit(struct net_device *dev)
{
}

static inline int qmi_rmnet_select_queue(struct net_device *dev,
					 struct sk_buff *skb)
{
	return -1;
}

static inline bool qmi_rmnet_tx_drop(struct net_device *dev,
				     struct sk_buff *skb)
{
	return false;
}

static inline void qmi_rmnet_burst_fc_check(struct net_device *dev,
					    int ip_type, u32 mark,
					    unsigned int len)
{
}

static inline void qmi_rmnet_init(void)
{
}

static inline void qmi_rmnet_exit(void)
{
}
#endif /* CONFIG_RMNET_QMI_DFC */

#if IS_ENABLED(CONFIG_RMNET_WDA_POWERSAVE)
void qmi_rmnet_work_maybe_restart(struct rmnet_port *port);
void qmi_rmnet_set_dl_msg_active(struct rmnet_port *port);
#else
static inline void qmi_rmnet_work_maybe_restart(struct rmnet_port *port)
{
}

static inline void qmi_rmnet_set_dl_msg_active(struct rmnet_port *port)
{
}
#endif /* CONFIG_RMNET_WDA_POWERSAVE */

#endif /* _QMI_RMNET_H */
