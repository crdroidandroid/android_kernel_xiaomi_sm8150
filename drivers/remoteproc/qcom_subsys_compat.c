// SPDX-License-Identifier: GPL-2.0-only
/*
 * msm-5.4 subsystem-restart interface on top of upstream remoteproc.
 *
 * Qualcomm's Android userspace (libmdmdetect: rmt_storage, pm-service,
 * cnss-daemon, qti, ...) finds subsystems under /sys/bus/msm_subsys/devices/
 * subsysN/{name,state} and keeps one powered by holding /dev/subsys_<name>
 * open, as msm-5.4's subsystem_restart framework provided. Each subsystem
 * listed in DT gets:
 *
 *  - a "subsysN" device on the msm_subsys bus, child of the remoteproc's
 *    platform device (so the paths the vendor SELinux policy labels match),
 *    with name, state, crash_count, restart_level and firmware_name;
 *  - /dev/subsys_<name>: the first open boots the remoteproc and waits for
 *    it, the last close shuts it down (rproc_boot()/rproc_shutdown() are
 *    reference counted, so other users are unaffected).
 *
 * restart_level is accepted and reported back but never turns a subsystem
 * crash into a system panic: upstream remoteproc recovery stays in charge.
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/slab.h>
#include <linux/string.h>

#define SUBSYS_COMPAT_MAX	8

struct subsys_compat {
	struct device dev;
	struct cdev cdev;
	dev_t devt;
	struct rproc *rproc;
	const char *name;
	int id;
	struct mutex lock;
	int opens;
	unsigned int crash_count;
	char restart_level[16];
	struct notifier_block ssr_nb;
	void *ssr_cookie;
};

static const struct bus_type msm_subsys_bus = {
	.name = "msm_subsys",
};

static struct class *subsys_class;
static dev_t subsys_devt_base;

#define to_subsys(d) container_of(d, struct subsys_compat, dev)

static ssize_t name_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	return sysfs_emit(buf, "%s\n", to_subsys(dev)->name);
}
static DEVICE_ATTR_RO(name);

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct rproc *rproc = to_subsys(dev)->rproc;
	const char *s;

	switch (rproc->state) {
	case RPROC_RUNNING:
	case RPROC_ATTACHED:
		s = "ONLINE";
		break;
	case RPROC_CRASHED:
		s = "CRASHED";
		break;
	default:
		s = "OFFLINE";
		break;
	}
	return sysfs_emit(buf, "%s\n", s);
}
static DEVICE_ATTR_RO(state);

static ssize_t crash_count_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", to_subsys(dev)->crash_count);
}
static DEVICE_ATTR_RO(crash_count);

static ssize_t firmware_name_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", to_subsys(dev)->rproc->firmware ?: "");
}
static DEVICE_ATTR_RO(firmware_name);

static ssize_t restart_level_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", to_subsys(dev)->restart_level);
}

static ssize_t restart_level_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct subsys_compat *s = to_subsys(dev);

	if (sysfs_streq(buf, "SYSTEM"))
		strscpy(s->restart_level, "SYSTEM", sizeof(s->restart_level));
	else if (sysfs_streq(buf, "RELATED"))
		strscpy(s->restart_level, "RELATED", sizeof(s->restart_level));
	else
		return -EINVAL;
	return count;
}
static DEVICE_ATTR_RW(restart_level);

static struct attribute *subsys_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_state.attr,
	&dev_attr_crash_count.attr,
	&dev_attr_firmware_name.attr,
	&dev_attr_restart_level.attr,
	NULL
};
ATTRIBUTE_GROUPS(subsys);

static int subsys_open(struct inode *inode, struct file *file)
{
	struct subsys_compat *s = container_of(inode->i_cdev,
					       struct subsys_compat, cdev);
	int ret;

	mutex_lock(&s->lock);
	ret = rproc_boot(s->rproc);
	if (!ret)
		s->opens++;
	mutex_unlock(&s->lock);
	if (ret) {
		dev_err(&s->dev, "booting %s failed: %d\n", s->name, ret);
		return ret;
	}

	file->private_data = s;
	dev_info(&s->dev, "%s held up by %s[%d]\n", s->name, current->comm,
		 task_pid_nr(current));
	return 0;
}

static int subsys_release(struct inode *inode, struct file *file)
{
	struct subsys_compat *s = file->private_data;

	mutex_lock(&s->lock);
	s->opens--;
	rproc_shutdown(s->rproc);
	mutex_unlock(&s->lock);
	dev_info(&s->dev, "%s released\n", s->name);
	return 0;
}

static const struct file_operations subsys_fops = {
	.owner = THIS_MODULE,
	.open = subsys_open,
	.release = subsys_release,
	.llseek = noop_llseek,
};

static int subsys_ssr_notify(struct notifier_block *nb, unsigned long event,
			     void *data)
{
	struct subsys_compat *s = container_of(nb, struct subsys_compat, ssr_nb);
	struct qcom_ssr_notify_data *d = data;

	if (event == QCOM_SSR_BEFORE_SHUTDOWN && d && d->crashed)
		s->crash_count++;
	return NOTIFY_DONE;
}

static void subsys_dev_release(struct device *dev)
{
}

static void subsys_compat_remove_one(struct subsys_compat *s)
{
	if (s->ssr_cookie)
		qcom_unregister_ssr_notifier(s->ssr_cookie, &s->ssr_nb);
	device_destroy(subsys_class, s->devt);
	cdev_del(&s->cdev);
	device_unregister(&s->dev);
	rproc_put(s->rproc);
}

static int subsys_compat_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct subsys_compat *subs;
	int n, i, ret;

	n = of_count_phandle_with_args(np, "rprocs", NULL);
	if (n <= 0 || n > SUBSYS_COMPAT_MAX)
		return dev_err_probe(&pdev->dev, -EINVAL, "bad rprocs\n");

	subs = devm_kcalloc(&pdev->dev, n, sizeof(*subs), GFP_KERNEL);
	if (!subs)
		return -ENOMEM;

	/* take every remoteproc first, so a deferral leaves nothing behind */
	for (i = 0; i < n; i++) {
		struct device_node *rp = of_parse_phandle(np, "rprocs", i);

		subs[i].rproc = rp ? rproc_get_by_phandle(rp->phandle) : NULL;
		of_node_put(rp);
		if (!subs[i].rproc) {
			while (i--)
				rproc_put(subs[i].rproc);
			return -EPROBE_DEFER;
		}
	}

	for (i = 0; i < n; i++) {
		struct subsys_compat *s = &subs[i];
		const char *ssr_name = NULL;
		u32 id = i;

		of_property_read_string_index(np, "subsys-names", i, &s->name);
		of_property_read_u32_index(np, "subsys-ids", i, &id);
		of_property_read_string_index(np, "ssr-names", i, &ssr_name);
		if (!s->name)
			s->name = s->rproc->name;
		if (id >= SUBSYS_COMPAT_MAX) {
			ret = -EINVAL;
			goto err;
		}
		s->id = id;
		mutex_init(&s->lock);
		strscpy(s->restart_level, "RELATED", sizeof(s->restart_level));

		s->dev.bus = &msm_subsys_bus;
		s->dev.parent = s->rproc->dev.parent;
		s->dev.groups = subsys_groups;
		s->dev.release = subsys_dev_release;
		dev_set_name(&s->dev, "subsys%d", s->id);
		ret = device_register(&s->dev);
		if (ret) {
			put_device(&s->dev);
			goto err;
		}

		s->devt = MKDEV(MAJOR(subsys_devt_base), s->id);
		cdev_init(&s->cdev, &subsys_fops);
		s->cdev.owner = THIS_MODULE;
		ret = cdev_add(&s->cdev, s->devt, 1);
		if (ret)
			goto err_dev;
		if (IS_ERR(device_create(subsys_class, &s->dev, s->devt, s,
					 "subsys_%s", s->name))) {
			ret = -ENOMEM;
			goto err_cdev;
		}

		if (ssr_name) {
			s->ssr_nb.notifier_call = subsys_ssr_notify;
			s->ssr_cookie = qcom_register_ssr_notifier(ssr_name,
								   &s->ssr_nb);
			if (IS_ERR(s->ssr_cookie))
				s->ssr_cookie = NULL;
		}

		dev_info(&s->dev, "%s -> %s, /dev/subsys_%s\n", s->name,
			 dev_name(s->rproc->dev.parent), s->name);
		continue;

err_cdev:
		cdev_del(&s->cdev);
err_dev:
		device_unregister(&s->dev);
		goto err;
	}

	platform_set_drvdata(pdev, subs);
	return 0;

err:
	/* entry i is torn down but still holds its rproc, as do the rest */
	for (n--; n >= i; n--)
		rproc_put(subs[n].rproc);
	while (i--)
		subsys_compat_remove_one(&subs[i]);
	return ret;
}

static const struct of_device_id subsys_compat_of_match[] = {
	{ .compatible = "raphael,msm-subsys-compat" },
	{ }
};
MODULE_DEVICE_TABLE(of, subsys_compat_of_match);

static struct platform_driver subsys_compat_driver = {
	.probe = subsys_compat_probe,
	.driver = {
		.name = "qcom-subsys-compat",
		.of_match_table = subsys_compat_of_match,
		.suppress_bind_attrs = true,
	},
};

static int __init subsys_compat_init(void)
{
	int ret;

	ret = bus_register(&msm_subsys_bus);
	if (ret)
		return ret;

	ret = alloc_chrdev_region(&subsys_devt_base, 0, SUBSYS_COMPAT_MAX,
				  "subsys");
	if (ret)
		goto err_bus;

	subsys_class = class_create("subsys");
	if (IS_ERR(subsys_class)) {
		ret = PTR_ERR(subsys_class);
		goto err_chrdev;
	}

	ret = platform_driver_register(&subsys_compat_driver);
	if (ret)
		goto err_class;
	return 0;

err_class:
	class_destroy(subsys_class);
err_chrdev:
	unregister_chrdev_region(subsys_devt_base, SUBSYS_COMPAT_MAX);
err_bus:
	bus_unregister(&msm_subsys_bus);
	return ret;
}
module_init(subsys_compat_init);

MODULE_DESCRIPTION("msm-5.4 subsystem-restart interface on remoteproc");
MODULE_LICENSE("GPL");
