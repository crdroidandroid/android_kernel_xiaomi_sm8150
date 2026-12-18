// SPDX-License-Identifier: GPL-2.0

/* Copyright (c) 2014-2018, The Linux Foundation. All rights reserved.
 * Copyright (C) 2018-2024 Linaro Ltd.
 */

#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/if_rmnet.h>
#include <linux/ipa_rmnet.h>
#include <linux/msm_rmnet.h>
#include <linux/netdevice.h>
#include <linux/pm_runtime.h>
#include <linux/skbuff.h>
#include <net/pkt_sched.h>

#include <linux/remoteproc/qcom_rproc.h>

#include "ipa.h"
#include "gsi.h"
#include "ipa_endpoint.h"
#include "ipa_mem.h"
#include "ipa_modem.h"
#include "ipa_smp2p.h"
#include "ipa_table.h"
#include "ipa_uc.h"

#define IPA_NETDEV_NAME		"rmnet_ipa%d"
#define IPA_NETDEV_TAILROOM	0	/* for padding by mux layer */
#define IPA_NETDEV_TIMEOUT	10	/* seconds */

/* Keep IPA powered while the modem netdev is open, as msm-5.4 does
 * while a data call is up, instead of autosuspending between packets
 * and relying on the SUSPEND interrupt to wake us for downlink data.
 */
static bool keep_power_on_open = true;
module_param(keep_power_on_open, bool, 0644);
MODULE_PARM_DESC(keep_power_on_open, "Hold IPA power while the modem netdev is open");

enum ipa_modem_state {
	IPA_MODEM_STATE_STOPPED	= 0,
	IPA_MODEM_STATE_STARTING,
	IPA_MODEM_STATE_RUNNING,
	IPA_MODEM_STATE_STOPPING,
};

/**
 * struct ipa_priv - IPA network device private data
 * @ipa:	IPA pointer
 * @tx:		Transmit endpoint pointer
 * @rx:		Receive endpoint pointer
 * @work:	Work structure used to wake the modem netdev TX queue
 * @power_held:	Whether ipa_open() kept its power reference
 */
struct ipa_priv {
	struct ipa *ipa;
	struct ipa_endpoint *tx;
	struct ipa_endpoint *rx;
	struct work_struct work;
	bool power_held;
};

/** ipa_open() - Opens the modem network interface */
static int ipa_open(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa *ipa = priv->ipa;
	struct device *dev;
	int ret;

	dev = ipa->dev;
	ret = pm_runtime_get_sync(dev);
	if (ret < 0)
		goto err_power_put;

	ret = ipa_endpoint_enable_one(priv->tx);
	if (ret)
		goto err_power_put;

	ret = ipa_endpoint_enable_one(priv->rx);
	if (ret)
		goto err_disable_tx;

	netif_start_queue(netdev);

	priv->power_held = keep_power_on_open;
	if (priv->power_held) {
		dev_info(dev, "holding IPA power while %s is open\n", netdev->name);
		return 0;
	}

	pm_runtime_mark_last_busy(dev);
	(void)pm_runtime_put_autosuspend(dev);

	return 0;

err_disable_tx:
	ipa_endpoint_disable_one(priv->tx);
err_power_put:
	pm_runtime_put_noidle(dev);

	return ret;
}

/** ipa_stop() - Stops the modem network interface. */
static int ipa_stop(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa *ipa = priv->ipa;
	struct device *dev;
	int ret;

	dev = ipa->dev;
	ret = pm_runtime_get_sync(dev);
	if (ret < 0)
		goto out_power_put;

	netif_stop_queue(netdev);

	ipa_endpoint_disable_one(priv->rx);
	ipa_endpoint_disable_one(priv->tx);
out_power_put:
	if (priv->power_held) {
		priv->power_held = false;
		pm_runtime_put_noidle(dev);
	}
	pm_runtime_mark_last_busy(dev);
	(void)pm_runtime_put_autosuspend(dev);

	return 0;
}

/** ipa_start_xmit() - Transmit an skb
 * @skb:	Socket buffer to be transmitted
 * @netdev:	Network device
 *
 * Return: NETDEV_TX_OK if successful (or dropped), NETDEV_TX_BUSY otherwise

 * Normally NETDEV_TX_OK indicates the buffer was successfully transmitted.
 * If the buffer has an unexpected protocol or its size is out of range it
 * is quietly dropped, returning NETDEV_TX_OK.  NETDEV_TX_BUSY indicates
 * the buffer cannot be sent at this time and should retried later.
 */
static netdev_tx_t
ipa_start_xmit(struct sk_buff *skb, struct net_device *netdev)
{
	struct net_device_stats *stats = &netdev->stats;
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa_endpoint *endpoint;
	struct ipa *ipa = priv->ipa;
	u32 skb_len = skb->len;
	struct device *dev;
	int ret;

	if (!skb_len)
		goto err_drop_skb;

	endpoint = ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX];
	if (endpoint->config.qmap && skb->protocol != htons(ETH_P_MAP))
		goto err_drop_skb;

	/* The hardware must be powered for us to transmit, so if we're not
	 * ready we want the network stack to stop queueing until power is
	 * ACTIVE.  Once runtime resume has completed, we inform the network
	 * stack it's OK to try transmitting again.
	 *
	 * We learn from pm_runtime_get() whether the hardware is powered.
	 * If it was not, powering up is either started or already underway.
	 * And in that case we want to disable queueing, expecting it to be
	 * re-enabled once power is ACTIVE.  But runtime PM and network
	 * transmit run concurrently, and if we're not careful the requests
	 * to stop and start queueing could occur in the wrong order.
	 *
	 * For that reason we *always* stop queueing here, *before* the call
	 * to pm_runtime_get().  If we determine here that power is ACTIVE,
	 * we restart queueing before transmitting the SKB.  Otherwise
	 * queueing will eventually be enabled after resume completes.
	 */
	netif_stop_queue(netdev);

	dev = ipa->dev;
	ret = pm_runtime_get(dev);
	if (ret < 1) {
		/* If a resume won't happen, just drop the packet */
		if (ret < 0 && ret != -EINPROGRESS) {
			netif_wake_queue(netdev);
			pm_runtime_put_noidle(dev);
			goto err_drop_skb;
		}

		pm_runtime_put_noidle(dev);

		return NETDEV_TX_BUSY;
	}

	netif_wake_queue(netdev);

	ret = ipa_endpoint_skb_tx(endpoint, skb);

	pm_runtime_mark_last_busy(dev);
	(void)pm_runtime_put_autosuspend(dev);

	/* Returning NETDEV_TX_BUSY with the queue awake makes the qdisc
	 * requeue and reschedule NET_TX at once; if the endpoint keeps
	 * failing (e.g. its channel is halted while the modem restarts)
	 * that spins a CPU in ksoftirqd.  Drop the packet instead.
	 */
	if (ret) {
		if (ret != -E2BIG)
			dev_warn_ratelimited(dev, "TX failed (%d), dropping\n",
					     ret);
		goto err_drop_skb;
	}

	stats->tx_packets++;
	stats->tx_bytes += skb_len;

	return NETDEV_TX_OK;

err_drop_skb:
	dev_kfree_skb_any(skb);
	stats->tx_dropped++;

	return NETDEV_TX_OK;
}

void ipa_modem_skb_rx(struct net_device *netdev, struct sk_buff *skb)
{
	struct net_device_stats *stats = &netdev->stats;

	if (skb) {
		skb->dev = netdev;
		skb->protocol = htons(ETH_P_MAP);
		stats->rx_packets++;
		stats->rx_bytes += skb->len;

		(void)netif_receive_skb(skb);
	} else {
		stats->rx_dropped++;
	}
}

/*
 * msm-5.4 rmnet_ipa private ioctls, for Qualcomm's netmgrd on Android.
 *
 * netmgrd queries the IPA endpoints it binds the modem's data calls to and
 * pushes data-format settings through RMNET_IOCTL_* on rmnet_ipa0. Upstream
 * IPA configures the modem endpoints (QMAP, aggregation, checksum offload)
 * itself at setup, so the SET calls are accepted as no-ops and the GET calls
 * report the real AP<->modem endpoints. Answers and refusals follow msm-5.4
 * techpack/dataipa rmnet_ipa.c (Copyright (c) The Linux Foundation).
 */
static int ipa_rmnet_ioctl_data(void __user *data, u32 mode)
{
	struct rmnet_ioctl_data_s d = { .u.operation_mode = mode };

	return copy_to_user(data, &d, sizeof(d)) ? -EFAULT : 0;
}

static int ipa_rmnet_ioctl_extended(struct net_device *netdev,
				    void __user *data)
{
	struct ipa_priv *priv = netdev_priv(netdev);
	struct rmnet_ioctl_extended_s ext;
	bool reply = true;

	if (!ns_capable(dev_net(netdev)->user_ns, CAP_NET_ADMIN))
		return -EPERM;
	if (copy_from_user(&ext, data, sizeof(ext)))
		return -EFAULT;

	switch (ext.extended_ioctl) {
	case RMNET_IOCTL_GET_SUPPORTED_FEATURES:
		ext.u.data = RMNET_IOCTL_FEAT_NOTIFY_MUX_CHANNEL |
			     RMNET_IOCTL_FEAT_SET_EGRESS_DATA_FORMAT |
			     RMNET_IOCTL_FEAT_SET_INGRESS_DATA_FORMAT;
		break;
	case RMNET_IOCTL_GET_MRU:
		ext.u.data = 1000;	/* msm-5.4's fixed answer */
		break;
	case RMNET_IOCTL_GET_SG_SUPPORT:
		ext.u.data = 0;
		break;
	case RMNET_IOCTL_GET_EPID:
		ext.u.data = 1;		/* msm-5.4's fixed answer */
		break;
	case RMNET_IOCTL_GET_EP_PAIR:
		/* consumer: IPA consumes from the AP; producer: IPA to the AP */
		ext.u.ipa_ep_pair.consumer_pipe_num = priv->tx->endpoint_id;
		ext.u.ipa_ep_pair.producer_pipe_num = priv->rx->endpoint_id;
		break;
	case RMNET_IOCTL_GET_DRIVER_NAME:
		strscpy((char *)ext.u.if_name, netdev->name,
			sizeof(ext.u.if_name));
		break;
	case RMNET_IOCTL_GET_MTU:
		ext.u.mtu_params.mtu_v4 = netdev->mtu;
		ext.u.mtu_params.mtu_v6 = netdev->mtu;
		break;
	case RMNET_IOCTL_SET_MRU:
	case RMNET_IOCTL_ADD_MUX_CHANNEL:
	case RMNET_IOCTL_ADD_MUX_CHANNEL_v2:
	case RMNET_IOCTL_SET_EGRESS_DATA_FORMAT:
	case RMNET_IOCTL_SET_INGRESS_DATA_FORMAT:
	case RMNET_IOCTL_SET_XLAT_DEV_INFO:
	case RMNET_IOCTL_GET_AGGREGATION_COUNT:
	case RMNET_IOCTL_SET_AGGREGATION_COUNT:
	case RMNET_IOCTL_GET_AGGREGATION_SIZE:
	case RMNET_IOCTL_SET_AGGREGATION_SIZE:
	case RMNET_IOCTL_FLOW_CONTROL:
	case RMNET_IOCTL_GET_DFLT_CONTROL_CHANNEL:
	case RMNET_IOCTL_GET_HWSW_MAP:
	case RMNET_IOCTL_SET_RX_HEADROOM:
	case RMNET_IOCTL_SET_OFFLOAD:
	case RMNET_IOCTL_SET_SLEEP_STATE:
	case RMNET_IOCTL_SET_MTU:
	case RMNET_IOCTL_DEREGISTER_DEV:
		reply = false;
		break;
	default:
		return -EINVAL;
	}

	if (reply && copy_to_user(data, &ext, sizeof(ext)))
		return -EFAULT;
	return 0;
}

static int ipa_siocdevprivate(struct net_device *netdev, struct ifreq *ifr,
			      void __user *data, int cmd)
{
	switch (cmd) {
	case RMNET_IOCTL_SET_LLP_ETHERNET:
	case RMNET_IOCTL_SET_LLP_IP:
	case RMNET_IOCTL_SET_QOS_DISABLE:
	case RMNET_IOCTL_OPEN:
	case RMNET_IOCTL_CLOSE:
		return 0;
	case RMNET_IOCTL_GET_LLP:
	case RMNET_IOCTL_GET_OPMODE:
		return ipa_rmnet_ioctl_data(data, RMNET_MODE_LLP_IP);
	case RMNET_IOCTL_GET_QOS:
		return ipa_rmnet_ioctl_data(data, RMNET_MODE_NONE);
	case RMNET_IOCTL_EXTENDED:
		return ipa_rmnet_ioctl_extended(netdev, data);
	case RMNET_IOCTL_FLOW_ENABLE:
	case RMNET_IOCTL_FLOW_DISABLE:
		return -EFAULT;		/* as msm-5.4 */
	default:
		return -EINVAL;	/* incl. SET_QOS_ENABLE, EXTENDED_V2 */
	}
}

static const struct net_device_ops ipa_modem_ops = {
	.ndo_open	= ipa_open,
	.ndo_stop	= ipa_stop,
	.ndo_start_xmit	= ipa_start_xmit,
	.ndo_siocdevprivate = ipa_siocdevprivate,
};

/**
 * ipa_modem_rmnet_format() - rmnet data format the IPA modem netdev needs
 * @netdev:	Network device rmnet is attaching to
 * @format:	Filled with RMNET_FLAGS_* when @netdev is the IPA modem netdev
 *
 * Derived from the AP<->modem endpoint configuration IPA programmed:
 * aggregation on the RX endpoint needs ingress deaggregation, checksum
 * offload needs the MAP checksum trailer (RX) and header (TX), MAPv4 before
 * IPA v4.5 and MAPv5 from it on, matching ipa_endpoint_init_cfg().
 *
 * Return: true if @netdev is the IPA modem netdev
 */
bool ipa_modem_rmnet_format(const struct net_device *netdev, u32 *format)
{
	const struct ipa_priv *priv;
	bool v5;
	u32 f = 0;

	if (!netdev || netdev->netdev_ops != &ipa_modem_ops)
		return false;

	priv = netdev_priv(netdev);
	if (!priv->rx || !priv->tx)
		return false;

	v5 = priv->ipa->version >= IPA_VERSION_4_5;
	if (priv->rx->config.aggregation)
		f |= RMNET_FLAGS_INGRESS_DEAGGREGATION;
	if (priv->rx->config.checksum)
		f |= v5 ? RMNET_FLAGS_INGRESS_MAP_CKSUMV5
			: RMNET_FLAGS_INGRESS_MAP_CKSUMV4;
	if (priv->tx->config.checksum)
		f |= v5 ? RMNET_FLAGS_EGRESS_MAP_CKSUMV5
			: RMNET_FLAGS_EGRESS_MAP_CKSUMV4;

	*format = f;
	return true;
}
EXPORT_SYMBOL_GPL(ipa_modem_rmnet_format);

/** ipa_modem_netdev_setup() - netdev setup function for the modem */
static void ipa_modem_netdev_setup(struct net_device *netdev)
{
	netdev->netdev_ops = &ipa_modem_ops;

	netdev->header_ops = NULL;
	netdev->type = ARPHRD_RAWIP;
	netdev->hard_header_len = 0;
	netdev->min_header_len = ETH_HLEN;
	netdev->min_mtu = ETH_MIN_MTU;
	netdev->max_mtu = IPA_MODEM_MTU;
	netdev->mtu = netdev->max_mtu;
	netdev->addr_len = 0;
	netdev->tx_queue_len = DEFAULT_TX_QUEUE_LEN;
	netdev->flags &= ~(IFF_BROADCAST | IFF_MULTICAST);
	netdev->priv_flags |= IFF_TX_SKB_SHARING;
	eth_broadcast_addr(netdev->broadcast);

	/* The endpoint is configured for QMAP */
	netdev->needed_headroom = sizeof(struct rmnet_map_header);
	netdev->needed_tailroom = IPA_NETDEV_TAILROOM;
	netdev->watchdog_timeo = IPA_NETDEV_TIMEOUT * HZ;
	netdev->hw_features = NETIF_F_SG;
}

/** ipa_modem_suspend() - suspend callback
 * @netdev:	Network device
 *
 * Suspend the modem's endpoints.
 */
void ipa_modem_suspend(struct net_device *netdev)
{
	struct ipa_priv *priv;

	if (!(netdev->flags & IFF_UP))
		return;

	priv = netdev_priv(netdev);
	ipa_endpoint_suspend_one(priv->rx);
	ipa_endpoint_suspend_one(priv->tx);
}

/**
 * ipa_modem_wake_queue_work() - enable modem netdev queue
 * @work:	Work structure
 *
 * Re-enable transmit on the modem network device.  This is called
 * in (power management) work queue context, scheduled when resuming
 * the modem.  We can't enable the queue directly in ipa_modem_resume()
 * because transmits restart the instant the queue is awakened; but the
 * device power state won't be ACTIVE until *after* ipa_modem_resume()
 * returns.  A transmit restarted before that would stop the queue
 * again and get -EINPROGRESS from pm_runtime_get(), and with this
 * work having already run, nothing would ever wake the queue again.
 * So wait for the resume to complete before waking the queue.
 */
static void ipa_modem_wake_queue_work(struct work_struct *work)
{
	struct ipa_priv *priv = container_of(work, struct ipa_priv, work);
	struct device *dev = priv->ipa->dev;
	int ret;

	ret = pm_runtime_get_sync(dev);

	/* Wake the queue even if the device could not be resumed, so
	 * that pending packets are dropped by the transmit path rather
	 * than stranded behind a stopped queue.
	 */
	netif_wake_queue(priv->tx->netdev);

	if (ret < 0)
		pm_runtime_put_noidle(dev);
	else
		(void)pm_runtime_put_autosuspend(dev);
}

/** ipa_modem_resume() - resume callback for runtime_pm
 * @dev: pointer to device
 *
 * Resume the modem's endpoints.
 */
void ipa_modem_resume(struct net_device *netdev)
{
	struct ipa_priv *priv;

	if (!(netdev->flags & IFF_UP))
		return;

	priv = netdev_priv(netdev);
	ipa_endpoint_resume_one(priv->tx);
	ipa_endpoint_resume_one(priv->rx);

	/* Arrange for the TX queue to be restarted */
	(void)queue_pm_work(&priv->work);
}

int ipa_modem_start(struct ipa *ipa)
{
	enum ipa_modem_state state;
	struct net_device *netdev;
	struct ipa_priv *priv;
	int ret;

	/* Only attempt to start the modem if it's stopped */
	state = atomic_cmpxchg(&ipa->modem_state, IPA_MODEM_STATE_STOPPED,
			       IPA_MODEM_STATE_STARTING);

	/* Silently ignore attempts when running, or when changing state */
	if (state != IPA_MODEM_STATE_STOPPED)
		return 0;

	netdev = alloc_netdev(sizeof(struct ipa_priv), IPA_NETDEV_NAME,
			      NET_NAME_UNKNOWN, ipa_modem_netdev_setup);
	if (!netdev) {
		ret = -ENOMEM;
		goto out_set_state;
	}

	SET_NETDEV_DEV(netdev, ipa->dev);
	priv = netdev_priv(netdev);
	priv->ipa = ipa;
	priv->tx = ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX];
	priv->rx = ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX];
	INIT_WORK(&priv->work, ipa_modem_wake_queue_work);

	priv->tx->netdev = netdev;
	priv->rx->netdev = netdev;

	ipa->modem_netdev = netdev;

	ret = register_netdev(netdev);
	if (ret) {
		ipa->modem_netdev = NULL;
		priv->rx->netdev = NULL;
		priv->tx->netdev = NULL;

		free_netdev(netdev);
	}

out_set_state:
	if (ret)
		atomic_set(&ipa->modem_state, IPA_MODEM_STATE_STOPPED);
	else
		atomic_set(&ipa->modem_state, IPA_MODEM_STATE_RUNNING);
	smp_mb__after_atomic();

	return ret;
}

int ipa_modem_stop(struct ipa *ipa)
{
	struct net_device *netdev = ipa->modem_netdev;
	enum ipa_modem_state state;

	/* Only attempt to stop the modem if it's running */
	state = atomic_cmpxchg(&ipa->modem_state, IPA_MODEM_STATE_RUNNING,
			       IPA_MODEM_STATE_STOPPING);

	/* Silently ignore attempts when already stopped */
	if (state == IPA_MODEM_STATE_STOPPED)
		return 0;

	/* If we're somewhere between stopped and starting, we're busy */
	if (state != IPA_MODEM_STATE_RUNNING)
		return -EBUSY;

	/* Clean up the netdev and endpoints if it was started */
	if (netdev) {
		struct ipa_priv *priv = netdev_priv(netdev);

		cancel_work_sync(&priv->work);
		/* If it was opened, stop it first */
		if (netdev->flags & IFF_UP)
			(void)ipa_stop(netdev);
		unregister_netdev(netdev);

		ipa->modem_netdev = NULL;
		priv->rx->netdev = NULL;
		priv->tx->netdev = NULL;

		free_netdev(netdev);
	}

	atomic_set(&ipa->modem_state, IPA_MODEM_STATE_STOPPED);
	smp_mb__after_atomic();

	return 0;
}

/* Treat a "clean" modem stop the same as a crash */
static void ipa_modem_crashed(struct ipa *ipa)
{
	struct device *dev = ipa->dev;
	u32 modem_channels;
	u32 endpoint_id;
	bool cmd_ok;
	int ret;

	/* Stop queueing packets to the modem before anything else, as
	 * msm-5.4 does on BEFORE_SHUTDOWN ("Stop netdev first to stop
	 * queueing pkts to Q6", rmnet_ipa.c:2976-2978).  The later
	 * ipa_stop() stops the queue again; that is harmless.
	 */
	if (ipa->modem_netdev)
		netif_stop_queue(ipa->modem_netdev);

	/* Prevent the modem from triggering a call to ipa_setup() */
	ipa_smp2p_irq_disable_setup(ipa);

	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		dev_err(dev, "error %d getting power to handle crash\n", ret);
		goto out_power_put;
	}

	ipa_endpoint_modem_pause_all(ipa, true);

	ipa_endpoint_modem_hol_block_clear_all(ipa);

	/*
	 * The table, exception and memory resets are immediate commands on
	 * the AP command channel. If the modem died while that channel was
	 * not running (seen on raphael: a crash right after a restart leaves
	 * it NOT_ALLOCATED), the commands never complete and the recovery
	 * worker would wait forever, blocking SSR and reboot.
	 */
	cmd_ok = gsi_channel_started(&ipa->gsi,
			ipa->name_map[IPA_ENDPOINT_AP_COMMAND_TX]->channel_id);
	if (!cmd_ok)
		dev_err(dev, "command channel not running, skipping table and memory resets\n");

	if (cmd_ok) {
		ipa_table_reset(ipa, true);

		ret = ipa_table_hash_flush(ipa);
		if (ret)
			dev_err(dev, "error %d flushing hash caches\n", ret);

		ret = ipa_endpoint_modem_exception_reset_all(ipa);
		if (ret)
			dev_err(dev, "error %d resetting exception endpoint\n", ret);
	}

	ipa_endpoint_modem_pause_all(ipa, false);

	/* msm-4.14 tears the AP WAN pipes down at this point
	 * (ipa3_teardown_sys_pipe(), ipa_dp.c:1294-1401): it makes the WAN
	 * consumer drop (ipa3_disable_data_path(), ipa_client.c:104-116),
	 * stops the channels and resets them, so they restart from empty
	 * rings with the next modem.  Do the same; the HOLB drop is undone
	 * when the endpoint is enabled again.
	 */
	ipa_endpoint_hol_block_drop(ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX]);

	ret = ipa_modem_stop(ipa);
	if (ret) {
		dev_err(dev, "error %d stopping modem\n", ret);
	} else {
		ipa_endpoint_reset_stopped(ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX]);
		ipa_endpoint_reset_stopped(ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX]);
	}

	/*
	 * Only now, with the AP's own modem TX/RX endpoints stopped and the
	 * modem's tables and exception path cleaned, halt the modem's own
	 * channels (both directions; taken from the endpoint map, as
	 * gsi->modem_channel_bitmap only lists the channels the AP allocates
	 * for the modem on IPA v4.2). msm-4.14, which raphael shipped with,
	 * does the same on IPA v4.x: ipa3_q6_post_shutdown_cleanup() halts
	 * them after the Q6 table cleanup and after rmnet_ipa tore the AP WAN
	 * pipes down, and first makes sure the modem consumers still drop
	 * (ipa3_q6_avoid_holb(), "the issue where SUSPEND was removed for
	 * some reason"). msm-5.4 (techpack/dataipa) halts them earlier, in
	 * ipa3_q6_pre_shutdown_cleanup() before the table cleanup, and its
	 * post-shutdown cleanup returns before any halt on v4.x. Halting
	 * them while the AP still had packets in flight toward the modem left
	 * the GSI in a state the restarted modem could not bring its channels
	 * up from ("ipa_hal.c:5890 Failed to initialize GSI channel: CHID 1
	 * errval 5", every restart, after a crash during data traffic).
	 */
	ipa_endpoint_modem_hol_block_clear_all(ipa);
	modem_channels = 0;
	for (endpoint_id = 0; endpoint_id < ipa->endpoint_count; endpoint_id++)
		if (ipa->endpoint[endpoint_id].ee_id == GSI_EE_MODEM)
			modem_channels |= BIT(ipa->endpoint[endpoint_id].channel_id);
	dev_info(dev, "halting modem GSI channels %#x\n", modem_channels);
	gsi_modem_channels_halt(&ipa->gsi, modem_channels);

	/* Now prepare for the next modem boot */
	if (cmd_ok) {
		ret = ipa_mem_zero_modem(ipa);
		if (ret)
			dev_err(dev, "error %d zeroing modem memory regions\n", ret);
	}

out_power_put:
	pm_runtime_mark_last_busy(dev);
	(void)pm_runtime_put_autosuspend(dev);
}

/* Longest wait from modem power-up to the end of its INIT_DRIVER handshake */
#define IPA_MODEM_BOOT_POWER_TIMEOUT_S	60

/*
 * Keep the IPA powered while the modem boots after a restart, as msm-4.14
 * and msm-5.4 do: rmnet_ipa.c takes ipa3_proxy_clk_vote() at
 * SUBSYS_BEFORE_POWERUP and drops it in ipa3_q6_handshake_complete() once
 * the INIT_MODEM_DRIVER response arrived (msm-4.14 rmnet_ipa.c:3160-3168,
 * 4147-4158, ipa_qmi_service.c:1616; msm-5.4 rmnet_ipa.c:3025-3038, 4397).
 * Without it the IPA can runtime-suspend (stopping the AP channels and
 * dropping its clocks) while the modem brings its own GSI channels up.
 *
 * The first boot is covered by the microcontroller proxy reference taken
 * in ipa_uc_power().
 */
static void ipa_modem_boot_power_get(struct ipa *ipa)
{
	struct device *dev = ipa->dev;
	int ret;

	/* A timeout left over from an earlier boot must not drop this one */
	cancel_delayed_work_sync(&ipa->modem_boot_timeout);

	mutex_lock(&ipa->modem_boot_lock);

	if (!ipa->modem_boot_power) {
		ret = pm_runtime_get_sync(dev);
		if (ret < 0) {
			pm_runtime_put_noidle(dev);
			dev_err(dev, "error %d getting power for modem boot\n",
				ret);
			goto out_unlock;
		}
		ipa->modem_boot_power = true;
		dev_info(dev, "holding power for modem boot\n");
	}

	schedule_delayed_work(&ipa->modem_boot_timeout,
			      IPA_MODEM_BOOT_POWER_TIMEOUT_S * HZ);

out_unlock:
	mutex_unlock(&ipa->modem_boot_lock);
}

static bool ipa_modem_boot_power_drop(struct ipa *ipa)
{
	struct device *dev = ipa->dev;
	bool held;

	mutex_lock(&ipa->modem_boot_lock);

	held = ipa->modem_boot_power;
	if (held) {
		ipa->modem_boot_power = false;
		pm_runtime_mark_last_busy(dev);
		(void)pm_runtime_put_autosuspend(dev);
	}

	mutex_unlock(&ipa->modem_boot_lock);

	return held;
}

/* Drop the modem boot power reference, if it is held */
void ipa_modem_boot_power_put(struct ipa *ipa, const char *reason)
{
	/* The timeout work takes the lock itself; it finds nothing to drop */
	cancel_delayed_work(&ipa->modem_boot_timeout);

	if (ipa_modem_boot_power_drop(ipa))
		dev_info(ipa->dev, "released modem boot power (%s)\n", reason);
}

static void ipa_modem_boot_timeout(struct work_struct *work)
{
	struct ipa *ipa = container_of(to_delayed_work(work), struct ipa,
				       modem_boot_timeout);

	if (ipa_modem_boot_power_drop(ipa))
		dev_warn(ipa->dev,
			 "modem boot not complete after %u s, releasing power\n",
			 IPA_MODEM_BOOT_POWER_TIMEOUT_S);
}

static int ipa_modem_notify(struct notifier_block *nb, unsigned long action,
			    void *data)
{
	struct ipa *ipa = container_of(nb, struct ipa, nb);
	struct qcom_ssr_notify_data *notify_data = data;
	struct device *dev = ipa->dev;

	switch (action) {
	case QCOM_SSR_BEFORE_POWERUP:
		dev_info(dev, "received modem starting event\n");
		ipa_uc_power(ipa);
		/* The first boot holds the microcontroller proxy reference */
		if (!ipa->uc_powered)
			ipa_modem_boot_power_get(ipa);
		ipa_smp2p_notify_reset(ipa);
		break;

	case QCOM_SSR_AFTER_POWERUP:
		dev_info(dev, "received modem running event\n");
		break;

	case QCOM_SSR_BEFORE_SHUTDOWN:
		dev_info(dev, "received modem %s event\n",
			 notify_data->crashed ? "crashed" : "stopping");
		if (ipa->setup_complete)
			ipa_modem_crashed(ipa);
		/* A modem that stops while booting no longer needs power */
		ipa_modem_boot_power_put(ipa, "modem stopping");
		break;

	case QCOM_SSR_AFTER_SHUTDOWN:
		dev_info(dev, "received modem offline event\n");
		break;

	default:
		dev_err(dev, "received unrecognized event %lu\n", action);
		break;
	}

	return NOTIFY_OK;
}

int ipa_modem_config(struct ipa *ipa)
{
	void *notifier;

	ipa->modem_boot_power = false;
	mutex_init(&ipa->modem_boot_lock);
	INIT_DELAYED_WORK(&ipa->modem_boot_timeout, ipa_modem_boot_timeout);

	ipa->nb.notifier_call = ipa_modem_notify;

	notifier = qcom_register_ssr_notifier("mpss", &ipa->nb);
	if (IS_ERR(notifier))
		return PTR_ERR(notifier);

	ipa->notifier = notifier;

	return 0;
}

void ipa_modem_deconfig(struct ipa *ipa)
{
	struct device *dev = ipa->dev;
	int ret;

	ret = qcom_unregister_ssr_notifier(ipa->notifier, &ipa->nb);
	if (ret)
		dev_err(dev, "error %d unregistering notifier", ret);

	ipa->notifier = NULL;
	memset(&ipa->nb, 0, sizeof(ipa->nb));

	/* No more SSR events; drop a reference still held for a modem boot */
	cancel_delayed_work_sync(&ipa->modem_boot_timeout);
	(void)ipa_modem_boot_power_drop(ipa);
	mutex_destroy(&ipa->modem_boot_lock);
}
