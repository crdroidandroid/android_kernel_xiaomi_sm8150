/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2013-2014, 2016-2018, 2021 The Linux Foundation.
 * All rights reserved.
 *
 * RMNET Data configuration engine
 */

#include <linux/skbuff.h>
#include <linux/time.h>
#include <net/gro_cells.h>

#ifndef _RMNET_CONFIG_H_
#define _RMNET_CONFIG_H_

#define RMNET_MAX_LOGICAL_EP 255

struct qmi_info;
struct qos_info;

struct rmnet_endpoint {
	u8 mux_id;
	struct net_device *egress_dev;
	struct hlist_node hlnode;
	struct rcu_head rcu;
};

struct rmnet_egress_agg_params {
	u32 bytes;
	u32 count;
	u64 time_nsec;
};

/* One instance of this structure is instantiated for each real_dev associated
 * with rmnet.
 */
struct rmnet_port {
	struct net_device *dev;
	u32 data_format;
	u8 nr_rmnet_devs;
	u8 rmnet_mode;
	struct hlist_head muxed_ep[RMNET_MAX_LOGICAL_EP];
	struct net_device *bridge_ep;
	struct net_device *rmnet_dev;

	/* Egress aggregation information */
	struct rmnet_egress_agg_params egress_agg_params;
	/* Protect aggregation related elements */
	spinlock_t agg_lock;
	struct sk_buff *skbagg_head;
	struct sk_buff *skbagg_tail;
	int agg_state;
	u8 agg_count;
	struct timespec64 agg_time;
	struct timespec64 agg_last;
	struct hrtimer hrtimer;
	struct work_struct agg_wq;

#if IS_ENABLED(CONFIG_RMNET_QMI_DFC)
	/* DFC/WDA clients, set by netmgrd's client setup */
	struct qmi_info __rcu *qmi_info;
#endif
};

extern struct rtnl_link_ops rmnet_link_ops;

/* rmnet.csum_offload bits; a cleared bit makes the stack's checksum
 * (UL) or a software check (DL) do instead of the modem's
 */
#define RMNET_CSUM_UL_V4	BIT(0)
#define RMNET_CSUM_UL_V6	BIT(1)
#define RMNET_CSUM_DL_V4	BIT(2)
#define RMNET_CSUM_DL_V6	BIT(3)
extern unsigned int rmnet_csum_offload;

void rmnet_count_syn(struct sk_buff *skb, struct net_device *dev, bool rx);

struct rmnet_vnd_stats {
	u64 rx_pkts;
	u64 rx_bytes;
	u64 tx_pkts;
	u64 tx_bytes;
	u32 tx_drops;
};

struct rmnet_pcpu_stats {
	struct rmnet_vnd_stats stats;
	struct u64_stats_sync syncp;
};

struct rmnet_priv_stats {
	u64 csum_ok;
	u64 csum_ip4_header_bad;
	u64 csum_valid_unset;
	u64 csum_validation_failed;
	u64 csum_err_bad_buffer;
	u64 csum_err_invalid_ip_version;
	u64 csum_err_invalid_transport;
	u64 csum_fragmented_pkt;
	u64 csum_skipped;
	u64 csum_sw;
	u64 csum_hw;
};

/* Debug counters, shown in the DFC debugfs state */
struct rmnet_dbg_stats {
	u64 syn_tx[2];		/* TCP SYN sent: [0] IPv4, [1] IPv6 */
	u64 synack_rx[2];	/* TCP SYN+ACK received */
	u64 ul_csum_sw[2];	/* UL checksum done in software (csum_offload) */
	u64 dl_csum_skip[2];	/* DL trailer ignored (csum_offload) */
};

struct rmnet_priv {
	u8 mux_id;
	struct net_device *real_dev;
	struct rmnet_pcpu_stats __percpu *pcpu_stats;
	struct gro_cells gro_cells;
	struct rmnet_priv_stats stats;
	struct rmnet_dbg_stats dbg;
#if IS_ENABLED(CONFIG_RMNET_QMI_DFC)
	/* DFC flows, bearers and TX queue map */
	struct qos_info __rcu *qos_info;
#endif
};

struct rmnet_port *rmnet_get_port_rcu(struct net_device *real_dev);
struct rmnet_endpoint *rmnet_get_endpoint(struct rmnet_port *port, u8 mux_id);
int rmnet_add_bridge(struct net_device *rmnet_dev,
		     struct net_device *slave_dev,
		     struct netlink_ext_ack *extack);
int rmnet_del_bridge(struct net_device *rmnet_dev,
		     struct net_device *slave_dev);
struct rmnet_port*
rmnet_get_port_rtnl(const struct net_device *real_dev);
#endif /* _RMNET_CONFIG_H_ */
