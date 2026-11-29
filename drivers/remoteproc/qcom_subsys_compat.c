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

#include <linux/atomic.h>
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
	struct mutex lock;
	int opens;
	atomic_t crash_count;
	bool system_restart;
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

	switch (READ_ONCE(rproc->state)) {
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
	return sysfs_emit(buf, "%u\n", atomic_read(&to_subsys(dev)->crash_count));
}
static DEVICE_ATTR_RO(crash_count);

static ssize_t firmware_name_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct rproc *rproc = to_subsys(dev)->rproc;

	guard(mutex)(&rproc->lock);
	return sysfs_emit(buf, "%s\n", rproc->firmware ?: "");
}
static DEVICE_ATTR_RO(firmware_name);

static ssize_t restart_level_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", READ_ONCE(to_subsys(dev)->system_restart) ?
			  "SYSTEM" : "RELATED");
}

static ssize_t restart_level_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct subsys_compat *s = to_subsys(dev);

	if (sysfs_streq(buf, "SYSTEM"))
		WRITE_ONCE(s->system_restart, true);
	else if (sysfs_streq(buf, "RELATED"))
		WRITE_ONCE(s->system_restart, false);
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
		atomic_inc(&s->crash_count);
	return NOTIFY_DONE;
}

static void subsys_dev_release(struct device *dev)
{
	struct subsys_compat *s = to_subsys(dev);

	kfree_const(s->name);
	rproc_put(s->rproc);
	kfree(s);
}

static void subsys_dev_put(void *data)
{
	put_device(data);
}

static void subsys_compat_remove_one(void *data)
{
	struct subsys_compat *s = data;

	if (s->ssr_cookie)
		qcom_unregister_ssr_notifier(s->ssr_cookie, &s->ssr_nb);
	device_destroy(subsys_class, s->devt);
	cdev_del(&s->cdev);
	device_del(&s->dev);
}

static int subsys_compat_add(struct subsys_compat *s, struct device_node *np,
			     unsigned int index)
{
	const char *name = s->rproc->name, *ssr_name;
	struct device *cdev_dev;
	u32 id = index;
	int ret;

	of_property_read_u32_index(np, "subsys-ids", index, &id);
	if (id >= SUBSYS_COMPAT_MAX)
		return -EINVAL;

	of_property_read_string_index(np, "subsys-names", index, &name);
	s->name = kstrdup_const(name, GFP_KERNEL);
	if (!s->name)
		return -ENOMEM;

	mutex_init(&s->lock);
	s->dev.bus = &msm_subsys_bus;
	s->dev.parent = s->rproc->dev.parent;
	s->dev.groups = subsys_groups;

	ret = dev_set_name(&s->dev, "subsys%u", id);
	if (ret)
		return ret;
	ret = device_add(&s->dev);
	if (ret)
		return ret;

	s->devt = MKDEV(MAJOR(subsys_devt_base), id);
	cdev_init(&s->cdev, &subsys_fops);
	s->cdev.owner = THIS_MODULE;
	cdev_set_parent(&s->cdev, &s->dev.kobj);
	ret = cdev_add(&s->cdev, s->devt, 1);
	if (ret)
		goto err_dev;

	cdev_dev = device_create(subsys_class, &s->dev, s->devt, s,
				 "subsys_%s", s->name);
	if (IS_ERR(cdev_dev)) {
		ret = PTR_ERR(cdev_dev);
		goto err_cdev;
	}

	if (!of_property_read_string_index(np, "ssr-names", index, &ssr_name)) {
		s->ssr_nb.notifier_call = subsys_ssr_notify;
		s->ssr_cookie = qcom_register_ssr_notifier(ssr_name, &s->ssr_nb);
		if (IS_ERR(s->ssr_cookie))
			s->ssr_cookie = NULL;
	}

	dev_info(&s->dev, "%s -> %s, /dev/subsys_%s\n", s->name,
		 dev_name(s->rproc->dev.parent), s->name);
	return 0;

err_cdev:
	cdev_del(&s->cdev);
err_dev:
	device_del(&s->dev);
	return ret;
}

static int subsys_compat_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct subsys_compat *subs[SUBSYS_COMPAT_MAX];
	int n, i, ret;

	n = of_count_phandle_with_args(np, "rprocs", NULL);
	if (n <= 0 || n > SUBSYS_COMPAT_MAX)
		return dev_err_probe(&pdev->dev, -EINVAL, "bad rprocs\n");

	/* Acquire every remoteproc before publishing any subsystem. */
	for (i = 0; i < n; i++) {
		struct device_node *rp;
		struct subsys_compat *s;
		struct rproc *rproc;

		rp = of_parse_phandle(np, "rprocs", i);
		rproc = rp ? rproc_get_by_phandle(rp->phandle) : NULL;
		of_node_put(rp);
		if (!rproc)
			return -EPROBE_DEFER;

		s = kzalloc_obj(*s);
		if (!s) {
			rproc_put(rproc);
			return -ENOMEM;
		}

		s->rproc = rproc;
		s->dev.release = subsys_dev_release;
		device_initialize(&s->dev);
		ret = devm_add_action_or_reset(&pdev->dev, subsys_dev_put,
					       &s->dev);
		if (ret)
			return ret;
		subs[i] = s;
	}

	for (i = 0; i < n; i++) {
		ret = subsys_compat_add(subs[i], np, i);
		if (ret)
			return ret;
		ret = devm_add_action_or_reset(&pdev->dev,
					       subsys_compat_remove_one, subs[i]);
		if (ret)
			return ret;
	}

	return 0;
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
