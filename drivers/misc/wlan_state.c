// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/wlan driver-state control for the Qualcomm Wi-Fi HAL.
 *
 * Qualcomm Android builds set WIFI_DRIVER_STATE_CTRL_PARAM := "/dev/wlan":
 * libwifi-hal writes "ON" there to load the WLAN driver and "OFF" to
 * unload it, which the downstream qcacld driver implements. With the
 * upstream ath10k_snoc driver the interface is created when the WLAN
 * firmware is up, so "ON" only waits for wlan0 to exist and reports an
 * error if it never does, and "OFF" is accepted.
 */

#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <net/net_namespace.h>

#define WLAN_IFNAME		"wlan0"
#define WLAN_ON_TIMEOUT_MS	10000
#define WLAN_ON_POLL_MS		100

static bool wlan_state_on;

static bool wlan_iface_present(void)
{
	struct net_device *ndev = dev_get_by_name(&init_net, WLAN_IFNAME);

	if (!ndev)
		return false;
	dev_put(ndev);
	return true;
}

static ssize_t wlan_state_write(struct file *file, const char __user *ubuf,
				size_t count, loff_t *ppos)
{
	char buf[8] = {};
	int waited;

	if (copy_from_user(buf, ubuf, min(count, sizeof(buf) - 1)))
		return -EFAULT;

	if (!strncmp(buf, "ON", 2)) {
		for (waited = 0; !wlan_iface_present(); waited += WLAN_ON_POLL_MS) {
			if (waited >= WLAN_ON_TIMEOUT_MS) {
				pr_warn("wlan_state: %s did not appear\n",
					WLAN_IFNAME);
				return -ENODEV;
			}
			msleep(WLAN_ON_POLL_MS);
		}
		wlan_state_on = true;
	} else if (!strncmp(buf, "OFF", 3)) {
		wlan_state_on = false;
	} else {
		return -EINVAL;
	}

	return count;
}

static ssize_t wlan_state_read(struct file *file, char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	const char *s = wlan_state_on ? "ON\n" : "OFF\n";

	return simple_read_from_buffer(ubuf, count, ppos, s, strlen(s));
}

static const struct file_operations wlan_state_fops = {
	.owner = THIS_MODULE,
	.read = wlan_state_read,
	.write = wlan_state_write,
	.llseek = noop_llseek,
};

static struct miscdevice wlan_state_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "wlan",
	.fops = &wlan_state_fops,
};

module_misc_device(wlan_state_dev);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("/dev/wlan driver state control for the Qualcomm Wi-Fi HAL");
