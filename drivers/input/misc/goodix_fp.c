// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Goodix fingerprint sensor (TEE) driver: /dev/goodix_fp for the vendor
 * fingerprint HAL. The sensor itself is driven by the Goodix TA in TZ over
 * the QUP SPI that TZ owns; this driver only provides power, reset, the
 * finger-down interrupt (forwarded to the HAL over netlink) and a key input
 * device, with the msm-5.4 ioctl ABI.
 *
 * Based on the Xiaomi msm-5.4 goodix_ta driver:
 *   Copyright (C) 2016-2017 Goodix
 *   Copyright (C) 2019 XiaoMi, Inc.
 *   Jiangtao Yi <yijiangtao@goodix.com>, Jandy Gou <gouqingsong@goodix.com>
 * Rewritten for Linux 6.12 (gpiod, no global GPIO numbers, safe netlink).
 */

#include <linux/cdev.h>
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netlink.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/skbuff.h>
#include <linux/uaccess.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#define GF_DEV_NAME		"goodix_fp"
#define GF_INPUT_NAME		"uinput-goodix"
#define GF_NETLINK_ROUTE	25	/* NETLINK_TEST in the vendor HAL */
#define GF_NL_MSG_SIZE		32
#define GF_NET_EVENT_IRQ	1
#define GF_WAKELOCK_MS		2000

/* msm-5.4 ioctl ABI used by the vendor HAL */
struct gf_key {
	u32 key;	/* enum gf_key_event */
	u32 value;	/* down = 1, up = 0 */
};

struct gf_ioc_chip_info {
	u8 vendor_id;
	u8 mode;
	u8 operation;
	u8 reserved[5];
};

enum gf_key_event {
	GF_KEY_NONE = 0,
	GF_KEY_HOME,
	GF_KEY_POWER,
	GF_KEY_MENU,
	GF_KEY_BACK,
	GF_KEY_CAMERA,
};

enum gf_nav_event {
	GF_NAV_NONE = 0,
	GF_NAV_FINGER_UP,
	GF_NAV_FINGER_DOWN,
	GF_NAV_UP,
	GF_NAV_DOWN,
	GF_NAV_LEFT,
	GF_NAV_RIGHT,
	GF_NAV_CLICK,
	GF_NAV_HEAVY,
	GF_NAV_LONG_PRESS,
	GF_NAV_DOUBLE_CLICK,
};

#define GF_IOC_MAGIC		'g'
#define GF_IOC_INIT		_IOR(GF_IOC_MAGIC, 0, u8)
#define GF_IOC_EXIT		_IO(GF_IOC_MAGIC, 1)
#define GF_IOC_RESET		_IO(GF_IOC_MAGIC, 2)
#define GF_IOC_ENABLE_IRQ	_IO(GF_IOC_MAGIC, 3)
#define GF_IOC_DISABLE_IRQ	_IO(GF_IOC_MAGIC, 4)
#define GF_IOC_ENABLE_SPI_CLK	_IOW(GF_IOC_MAGIC, 5, u32)
#define GF_IOC_DISABLE_SPI_CLK	_IO(GF_IOC_MAGIC, 6)
#define GF_IOC_ENABLE_POWER	_IO(GF_IOC_MAGIC, 7)
#define GF_IOC_DISABLE_POWER	_IO(GF_IOC_MAGIC, 8)
#define GF_IOC_INPUT_KEY_EVENT	_IOW(GF_IOC_MAGIC, 9, struct gf_key)
#define GF_IOC_ENTER_SLEEP_MODE	_IO(GF_IOC_MAGIC, 10)
#define GF_IOC_GET_FW_INFO	_IOR(GF_IOC_MAGIC, 11, u8)
#define GF_IOC_REMOVE		_IO(GF_IOC_MAGIC, 12)
#define GF_IOC_CHIP_INFO	_IOW(GF_IOC_MAGIC, 13, struct gf_ioc_chip_info)
#define GF_IOC_NAV_EVENT	_IOW(GF_IOC_MAGIC, 14, u32)

struct gf_dev {
	struct device *dev;
	struct cdev cdev;
	struct device node;
	struct class *class;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *irq_gpio;
	struct gpio_desc *power_gpio;
	struct regulator *vdd;
	struct wakeup_source *ws;
	struct sock *nl_sk;
	u32 nl_portid;		/* HAL's netlink port, 0 = unknown */
	struct mutex lock;	/* users, power, irq state */
	unsigned int users;
	int irq;
	bool irq_enabled;
	bool powered;
	bool ready;
};

static const unsigned int gf_keys[] = {
	KEY_HOME, KEY_MENU, KEY_BACK, KEY_POWER, KEY_CAMERA,
	KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
	KEY_VOLUMEDOWN, KEY_VOLUMEUP, KEY_SEARCH, KEY_CHAT,
};

static void gf_send_event(struct gf_dev *gf, u8 event)
{
	struct nlmsghdr *nlh;
	struct sk_buff *skb;
	u32 portid = READ_ONCE(gf->nl_portid);

	if (!gf->nl_sk || !portid)
		return;

	skb = nlmsg_new(GF_NL_MSG_SIZE, GFP_KERNEL);
	if (!skb)
		return;

	nlh = nlmsg_put(skb, 0, 0, 0, GF_NL_MSG_SIZE, 0);
	if (!nlh) {
		kfree_skb(skb);
		return;
	}
	memset(nlmsg_data(nlh), 0, GF_NL_MSG_SIZE);
	((u8 *)nlmsg_data(nlh))[0] = event;

	netlink_unicast(gf->nl_sk, skb, portid, MSG_DONTWAIT);
}

static void gf_nl_input(struct sk_buff *skb)
{
	struct gf_dev *gf;

	/* The destination socket owns the sensor associated with this route. */
	rcu_read_lock();
	gf = rcu_dereference_sk_user_data(skb->sk);
	if (gf && skb->len >= NLMSG_HDRLEN)
		WRITE_ONCE(gf->nl_portid, NETLINK_CB(skb).portid);
	rcu_read_unlock();
}

static irqreturn_t gf_irq_thread(int irq, void *data)
{
	struct gf_dev *gf = data;

	__pm_wakeup_event(gf->ws, GF_WAKELOCK_MS);
	gf_send_event(gf, GF_NET_EVENT_IRQ);

	return IRQ_HANDLED;
}

static void gf_irq_enable(struct gf_dev *gf, bool enable)
{
	if (gf->irq_enabled == enable)
		return;
	if (enable)
		enable_irq(gf->irq);
	else
		disable_irq(gf->irq);
	gf->irq_enabled = enable;
}

static void gf_power(struct gf_dev *gf, bool on)
{
	if (gf->powered == on)
		return;
	gpiod_set_value_cansleep(gf->power_gpio, on);
	if (on)
		msleep(10);
	gf->powered = on;
}

static void gf_hw_reset(struct gf_dev *gf, unsigned int delay_ms)
{
	gpiod_set_value_cansleep(gf->reset_gpio, 1);	/* assert (active low) */
	mdelay(3);
	gpiod_set_value_cansleep(gf->reset_gpio, 0);
	mdelay(delay_ms);
}

static void gf_report_key(struct gf_dev *gf, unsigned int code, bool click,
			  u32 value)
{
	if (click) {
		input_report_key(gf->input, code, 1);
		input_sync(gf->input);
		value = 0;
	}
	input_report_key(gf->input, code, value);
	input_sync(gf->input);
}

static void gf_key_event(struct gf_dev *gf, const struct gf_key *k)
{
	switch (k->key) {
	case GF_KEY_POWER:
		if (k->value)
			gf_report_key(gf, KEY_POWER, true, 0);
		break;
	case GF_KEY_CAMERA:
		if (k->value)
			gf_report_key(gf, KEY_CAMERA, true, 0);
		break;
	case GF_KEY_HOME:
		gf_report_key(gf, KEY_HOME, false, k->value);
		break;
	default:
		break;
	}
}

static void gf_nav_event(struct gf_dev *gf, u32 nav)
{
	static const unsigned int map[] = {
		[GF_NAV_UP] = KEY_UP,
		[GF_NAV_DOWN] = KEY_DOWN,
		[GF_NAV_LEFT] = KEY_LEFT,
		[GF_NAV_RIGHT] = KEY_RIGHT,
		[GF_NAV_CLICK] = KEY_VOLUMEDOWN,
		[GF_NAV_HEAVY] = KEY_CHAT,
		[GF_NAV_LONG_PRESS] = KEY_SEARCH,
		[GF_NAV_DOUBLE_CLICK] = KEY_VOLUMEUP,
	};

	if (nav < ARRAY_SIZE(map) && map[nav])
		gf_report_key(gf, map[nav], true, 0);
}

static long gf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct gf_dev *gf = filp->private_data;
	void __user *uarg = (void __user *)arg;
	struct gf_ioc_chip_info info;
	u8 route = GF_NETLINK_ROUTE;
	struct gf_key key;
	u32 nav;
	long ret = 0;

	if (_IOC_TYPE(cmd) != GF_IOC_MAGIC)
		return -ENODEV;

	mutex_lock(&gf->lock);

	if (!gf->ready || (!gf->powered && cmd != GF_IOC_ENABLE_POWER &&
			   cmd != GF_IOC_DISABLE_POWER)) {
		ret = -ENODEV;
		goto out;
	}

	switch (cmd) {
	case GF_IOC_INIT:
		if (copy_to_user(uarg, &route, sizeof(route)))
			ret = -EFAULT;
		break;
	case GF_IOC_RESET:
		gf_hw_reset(gf, 3);
		break;
	case GF_IOC_ENABLE_IRQ:
		gf_irq_enable(gf, true);
		break;
	case GF_IOC_DISABLE_IRQ:
		gf_irq_enable(gf, false);
		break;
	case GF_IOC_ENABLE_POWER:
		gf_power(gf, true);
		break;
	case GF_IOC_DISABLE_POWER:
		gf_power(gf, false);
		break;
	case GF_IOC_INPUT_KEY_EVENT:
		if (copy_from_user(&key, uarg, sizeof(key)))
			ret = -EFAULT;
		else
			gf_key_event(gf, &key);
		break;
	case GF_IOC_NAV_EVENT:
		if (copy_from_user(&nav, uarg, sizeof(nav)))
			ret = -EFAULT;
		else
			gf_nav_event(gf, nav);
		break;
	case GF_IOC_CHIP_INFO:
		if (copy_from_user(&info, uarg, sizeof(info)))
			ret = -EFAULT;
		else
			dev_dbg(gf->dev, "chip vendor %#x mode %#x op %#x\n",
				info.vendor_id, info.mode, info.operation);
		break;
	case GF_IOC_EXIT:
	case GF_IOC_ENABLE_SPI_CLK:	/* SPI clocks belong to TZ */
	case GF_IOC_DISABLE_SPI_CLK:
	case GF_IOC_ENTER_SLEEP_MODE:
	case GF_IOC_GET_FW_INFO:
	case GF_IOC_REMOVE:
		break;
	default:
		dev_warn(gf->dev, "unsupported cmd %#x\n", cmd);
		break;
	}
out:
	mutex_unlock(&gf->lock);
	return ret;
}

static int gf_open(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf = container_of(inode->i_cdev, struct gf_dev, cdev);
	int ret = 0;

	mutex_lock(&gf->lock);
	if (!gf->ready) {
		ret = -ENODEV;
		goto out;
	}
	if (gf->users++ == 0) {
		ret = regulator_enable(gf->vdd);
		if (ret) {
			gf->users--;
			goto out;
		}
		/* sensor held in reset until the HAL resets it */
		gpiod_set_value_cansleep(gf->reset_gpio, 1);
	}
	filp->private_data = gf;
	stream_open(inode, filp);
out:
	mutex_unlock(&gf->lock);
	return ret;
}

static void gf_power_down(struct gf_dev *gf)
{
	gf_irq_enable(gf, false);
	gf_power(gf, false);
	regulator_disable(gf->vdd);
}

static int gf_release(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf = filp->private_data;

	mutex_lock(&gf->lock);
	if (--gf->users == 0 && gf->ready)
		gf_power_down(gf);
	mutex_unlock(&gf->lock);
	return 0;
}

static const struct file_operations gf_fops = {
	.owner = THIS_MODULE,
	.open = gf_open,
	.release = gf_release,
	.unlocked_ioctl = gf_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static void gf_cleanup_wakeup(void *data)
{
	wakeup_source_unregister(data);
}

static void gf_cleanup_chrdev(void *data)
{
	struct gf_dev *gf = data;

	mutex_lock(&gf->lock);
	gf->ready = false;
	if (gf->users)
		gf_power_down(gf);
	mutex_unlock(&gf->lock);

	cdev_device_del(&gf->cdev, &gf->node);
	class_destroy(gf->class);
	unregister_chrdev_region(gf->node.devt, 1);
}

static void gf_cleanup_netlink(void *data)
{
	struct gf_dev *gf = data;

	rcu_assign_sk_user_data(gf->nl_sk, NULL);
	synchronize_rcu();
	netlink_kernel_release(gf->nl_sk);
}

static void gf_disable_irq_wake(void *data)
{
	struct gf_dev *gf = data;

	disable_irq_wake(gf->irq);
}

static void gf_node_release(struct device *dev)
{
	kfree(container_of(dev, struct gf_dev, node));
}

static void gf_node_put(void *data)
{
	put_device(data);
}

static int gf_probe(struct platform_device *pdev)
{
	struct netlink_kernel_cfg nl_cfg = { .input = gf_nl_input };
	struct device *dev = &pdev->dev;
	struct gf_dev *gf;
	unsigned int i;
	int ret;

	gf = kzalloc_obj(*gf);
	if (!gf)
		return -ENOMEM;
	device_initialize(&gf->node);
	gf->node.release = gf_node_release;
	ret = devm_add_action_or_reset(dev, gf_node_put, &gf->node);
	if (ret)
		return ret;
	gf->dev = dev;
	mutex_init(&gf->lock);

	gf->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(gf->vdd))
		return dev_err_probe(dev, PTR_ERR(gf->vdd), "vdd supply\n");

	/* reset is held asserted (sensor off) until the HAL opens the node */
	gf->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(gf->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(gf->reset_gpio), "reset gpio\n");

	gf->power_gpio = devm_gpiod_get_optional(dev, "power", GPIOD_OUT_LOW);
	if (IS_ERR(gf->power_gpio))
		return dev_err_probe(dev, PTR_ERR(gf->power_gpio), "power gpio\n");

	gf->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(gf->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(gf->irq_gpio), "irq gpio\n");

	gf->irq = gpiod_to_irq(gf->irq_gpio);
	if (gf->irq < 0)
		return dev_err_probe(dev, gf->irq, "irq\n");

	gf->ws = wakeup_source_register(dev, "fp_wakelock");
	if (!gf->ws)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, gf_cleanup_wakeup, gf->ws);
	if (ret)
		return ret;

	gf->input = devm_input_allocate_device(dev);
	if (!gf->input)
		return -ENOMEM;
	gf->input->name = GF_INPUT_NAME;
	for (i = 0; i < ARRAY_SIZE(gf_keys); i++)
		input_set_capability(gf->input, EV_KEY, gf_keys[i]);
	ret = input_register_device(gf->input);
	if (ret)
		return ret;

	/* requested disabled: the HAL enables it with GF_IOC_ENABLE_IRQ */
	ret = devm_request_threaded_irq(dev, gf->irq, NULL, gf_irq_thread,
					IRQF_TRIGGER_RISING | IRQF_ONESHOT |
					IRQF_NO_AUTOEN, "gf", gf);
	if (ret)
		return dev_err_probe(dev, ret, "request irq\n");
	ret = enable_irq_wake(gf->irq);
	if (!ret) {
		ret = devm_add_action_or_reset(dev, gf_disable_irq_wake, gf);
		if (ret)
			return ret;
	}

	gf->nl_sk = netlink_kernel_create(&init_net, GF_NETLINK_ROUTE, &nl_cfg);
	if (!gf->nl_sk)
		return dev_err_probe(dev, -ENOMEM, "netlink %d\n",
				     GF_NETLINK_ROUTE);
	rcu_assign_sk_user_data(gf->nl_sk, gf);
	ret = devm_add_action_or_reset(dev, gf_cleanup_netlink, gf);
	if (ret)
		return ret;

	ret = dev_set_name(&gf->node, GF_DEV_NAME);
	if (ret)
		return ret;
	ret = alloc_chrdev_region(&gf->node.devt, 0, 1, GF_DEV_NAME);
	if (ret)
		return ret;
	gf->class = class_create(GF_DEV_NAME);
	if (IS_ERR(gf->class)) {
		unregister_chrdev_region(gf->node.devt, 1);
		return PTR_ERR(gf->class);
	}
	gf->node.class = gf->class;
	gf->node.parent = dev;
	dev_set_drvdata(&gf->node, gf);
	cdev_init(&gf->cdev, &gf_fops);
	gf->cdev.owner = THIS_MODULE;
	/* Open files pin the containing device until their final cdev_put(). */
	mutex_lock(&gf->lock);
	ret = cdev_device_add(&gf->cdev, &gf->node);
	gf->ready = !ret;
	mutex_unlock(&gf->lock);
	if (ret) {
		class_destroy(gf->class);
		unregister_chrdev_region(gf->node.devt, 1);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, gf_cleanup_chrdev, gf);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, gf);
	dev_info(dev, "goodix fingerprint: irq %d, netlink %d\n", gf->irq,
		 GF_NETLINK_ROUTE);
	return 0;
}

static const struct of_device_id gf_of_match[] = {
	{ .compatible = "goodix,fingerprint" },
	{ }
};
MODULE_DEVICE_TABLE(of, gf_of_match);

static struct platform_driver gf_driver = {
	.probe = gf_probe,
	.driver = {
		.name = GF_DEV_NAME,
		.of_match_table = gf_of_match,
	},
};
module_platform_driver(gf_driver);

MODULE_AUTHOR("Jiangtao Yi <yijiangtao@goodix.com>");
MODULE_AUTHOR("Jandy Gou <gouqingsong@goodix.com>");
MODULE_DESCRIPTION("Goodix TEE fingerprint sensor driver");
MODULE_LICENSE("GPL");
