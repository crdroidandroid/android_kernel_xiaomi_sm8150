/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The rmnet data format the IPA modem netdev requires (mainline IPA
 * or the downstream rmnet_ipa0 of CONFIG_RMNET_IPA3).
 *
 * IPA programs the checksum offload and aggregation of its AP<->modem
 * endpoints itself, so the rmnet port on top of the IPA netdev must use the
 * matching MAP format. Qualcomm's userspace (netmgrd/librmnetctl) speaks the
 * datarmnet flag numbering, whose bits 4..6 and 27..31 mean different things
 * upstream; rmnet uses this to take the format from IPA instead.
 */
#ifndef _LINUX_IPA_RMNET_H
#define _LINUX_IPA_RMNET_H

#include <linux/types.h>

struct net_device;

#if IS_REACHABLE(CONFIG_QCOM_IPA) || IS_ENABLED(CONFIG_RMNET_IPA3)
bool ipa_modem_rmnet_format(const struct net_device *netdev, u32 *format);
#else
static inline bool ipa_modem_rmnet_format(const struct net_device *netdev,
					  u32 *format)
{
	return false;
}
#endif

#endif /* _LINUX_IPA_RMNET_H */
