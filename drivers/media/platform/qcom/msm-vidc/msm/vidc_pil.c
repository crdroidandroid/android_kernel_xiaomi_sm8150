// SPDX-License-Identifier: GPL-2.0-only
/*
 * Venus firmware loading for msm_vidc on 6.12, in place of the msm-5.4
 * PIL subsystem framework (qcom,pil-tz-generic with qcom,pas-id = <9>):
 * the split venus.mdt is loaded into the device's memory-region and
 * authenticated and started by TZ, as upstream venus does.
 */

#include <linux/device.h>
#include <linux/clk.h>
#include <linux/firmware.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/jiffies.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/workqueue.h>
#include <linux/soc/qcom/mdt_loader.h>
#include <soc/qcom/subsystem_restart.h>

#define VENUS_PAS_ID	9

static struct device *vidc_pil_dev;
static struct clk *vidc_proxy_ahb;
static bool vidc_pil_booted;

static void vidc_proxy_unvote(struct work_struct *work)
{
	clk_disable_unprepare(vidc_proxy_ahb);
}

static DECLARE_DELAYED_WORK(vidc_proxy_unvote_work, vidc_proxy_unvote);

int msm_vidc_pil_set_device(struct device *dev)
{
	struct device_node *node;
	int ret = 0;

	vidc_pil_dev = dev;
	if (vidc_proxy_ahb)
		return 0;

	node = of_get_child_by_name(dev->of_node, "venus-pil");
	if (!node)
		return 0;

	vidc_proxy_ahb = of_clk_get_by_name(node, "ahb");
	of_node_put(node);
	if (IS_ERR(vidc_proxy_ahb)) {
		ret = PTR_ERR(vidc_proxy_ahb);
		vidc_proxy_ahb = NULL;
		dev_err(dev, "failed to get PIL AHB clock: %d\n", ret);
	}
	return ret;
}

static int vidc_pil_load(struct device *dev, const char *fw_name)
{
	const struct firmware *fw;
	struct reserved_mem *rmem;
	struct device_node *node;
	char fw_path[64];
	void *mem;
	int ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	node = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!node) {
		dev_err(dev, "no venus memory-region\n");
		return -EINVAL;
	}
	rmem = of_reserved_mem_lookup(node);
	of_node_put(node);
	if (!rmem) {
		dev_err(dev, "venus memory-region not reserved\n");
		return -EINVAL;
	}

	snprintf(fw_path, sizeof(fw_path), "%s.mdt", fw_name);
	ret = request_firmware(&fw, fw_path, dev);
	if (ret) {
		dev_err(dev, "request_firmware(%s): %d\n", fw_path, ret);
		return ret;
	}

	mem = memremap(rmem->base, rmem->size, MEMREMAP_WC);
	if (!mem) {
		ret = -ENOMEM;
		goto release;
	}

	ret = qcom_mdt_load(dev, fw, fw_path, VENUS_PAS_ID, mem, rmem->base,
			    rmem->size, NULL);
	memunmap(mem);
	if (ret) {
		dev_err(dev, "loading %s failed: %d\n", fw_path, ret);
		goto release;
	}

	ret = qcom_scm_pas_auth_and_reset(VENUS_PAS_ID);
	if (ret)
		dev_err(dev, "venus auth_and_reset failed: %d\n", ret);
	else
		dev_info(dev, "%s loaded at %pa, venus started\n", fw_path,
			 &rmem->base);
release:
	release_firmware(fw);
	return ret;
}

void *subsystem_get_with_fwname(const char *name, const char *fw_name)
{
	int ret;

	if (!vidc_pil_dev)
		return ERR_PTR(-ENODEV);
	if (vidc_pil_booted)
		return vidc_pil_dev;

	if (vidc_proxy_ahb) {
		ret = clk_prepare_enable(vidc_proxy_ahb);
		if (ret)
			return ERR_PTR(ret);
	}

	ret = vidc_pil_load(vidc_pil_dev, fw_name ? fw_name : name);
	if (ret) {
		if (vidc_proxy_ahb)
			clk_disable_unprepare(vidc_proxy_ahb);
		return ERR_PTR(ret);
	}

	vidc_pil_booted = true;
	if (vidc_proxy_ahb)
		mod_delayed_work(system_wq, &vidc_proxy_unvote_work,
				 msecs_to_jiffies(100));
	return vidc_pil_dev;
}

void subsystem_put(void *subsystem)
{
	int ret;
	bool proxy_voted = false;
	bool proxy_unvote_cancelled;

	if (!vidc_pil_booted)
		return;

	if (vidc_proxy_ahb) {
		proxy_unvote_cancelled =
			cancel_delayed_work_sync(&vidc_proxy_unvote_work);
		if (proxy_unvote_cancelled)
			clk_disable_unprepare(vidc_proxy_ahb);
		ret = clk_prepare_enable(vidc_proxy_ahb);
		if (ret)
			dev_err(vidc_pil_dev,
				"failed to vote PIL AHB clock: %d\n", ret);
		else
			proxy_voted = true;
	}

	ret = qcom_scm_pas_shutdown(VENUS_PAS_ID);
	if (ret)
		dev_err(vidc_pil_dev, "venus shutdown failed: %d\n", ret);
	if (proxy_voted)
		clk_disable_unprepare(vidc_proxy_ahb);
	vidc_pil_booted = false;
}

/* No subsystem-restart framework: a crash is handled by unloading/reloading */
int subsystem_restart(const char *name)
{
	return -EOPNOTSUPP;
}

void subsystem_crashed(const char *name)
{
}
