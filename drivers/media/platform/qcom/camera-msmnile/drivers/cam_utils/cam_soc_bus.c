// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2025, Pavel Dubrova <pashadubrova@gmail.com>
 */

#include <linux/interconnect.h>
#include <linux/interconnect-provider.h>
#include <linux/of.h>
#include "cam_soc_bus.h"

/**
 * struct cam_soc_bus_client_data : Bus client data
 *
 * @icc_data: Bus icc path information
 */
struct cam_soc_bus_client_data {
	struct icc_path *icc_data;
};

int cam_soc_bus_client_update_request(void *client, unsigned int idx)
{
	int rc = 0;
	uint64_t ab = 0, ib = 0;
	struct cam_soc_bus_client *bus_client =
		(struct cam_soc_bus_client *) client;
	struct cam_soc_bus_client_data *bus_client_data =
		(struct cam_soc_bus_client_data *) bus_client->client_data;

	if (idx >= bus_client->common_data->num_usecases) {
		CAM_ERR(CAM_UTIL, "Invalid vote level=%d, usecases=%d", idx,
			bus_client->common_data->num_usecases);
		rc = -EINVAL;
		goto end;
	}

	ab = bus_client->common_data->bw_pair[idx].ab;
	ib = bus_client->common_data->bw_pair[idx].ib;

	CAM_DBG(CAM_UTIL, "Bus client=[%s] index[%d]",
		bus_client->common_data->name, idx);

	rc = icc_set_bw(bus_client_data->icc_data, ab, ib);
	if (rc) {
		CAM_ERR(CAM_UTIL,
			"Update request failed, client[%s], idx: %d",
			bus_client->common_data->name, idx);
		goto end;
	}

end:
	return rc;
}

int cam_soc_bus_client_update_bw(void *client, uint64_t ab, uint64_t ib)
{
	struct cam_soc_bus_client *bus_client =
		(struct cam_soc_bus_client *) client;
	struct cam_soc_bus_client_data *bus_client_data =
		(struct cam_soc_bus_client_data *) bus_client->client_data;
	int rc = 0;

	CAM_DBG(CAM_UTIL, "Bus client=[%s] :ab[%llu] ib[%llu]",
		bus_client->common_data->name, ab, ib);
	rc = icc_set_bw(bus_client_data->icc_data,
		Bps_to_icc(ab), Bps_to_icc(ib));
	if (rc) {
		CAM_ERR(CAM_UTIL, "Update request failed, client[%s]",
			bus_client->common_data->name);
		goto end;
	}

end:
	return rc;
}

/* drivers/interconnect/core.c: path between two nodes, by node name */
struct icc_path *icc_get(struct device *dev, const char *src, const char *dst);

/*
 * msm-5.4 looked bus client paths up by global node id. Upstream resolves
 * "interconnects" endpoints through their provider: do that for the bus
 * client's own DT node (a child of the camera device), then ask for the
 * path between the two nodes by name, keeping the endpoint tag.
 */
static struct icc_path *cam_soc_bus_icc_get(struct device *dev,
	struct device_node *np)
{
	struct of_phandle_args src_args, dst_args;
	struct icc_node_data *src, *dst;
	struct icc_path *path;
	int rc;

	if (!np || !of_property_present(np, "interconnects"))
		return ERR_PTR(-ENODEV);

	rc = of_parse_phandle_with_args(np, "interconnects",
		"#interconnect-cells", 0, &src_args);
	if (rc)
		return ERR_PTR(rc);
	of_node_put(src_args.np);

	rc = of_parse_phandle_with_args(np, "interconnects",
		"#interconnect-cells", 1, &dst_args);
	if (rc)
		return ERR_PTR(rc);
	of_node_put(dst_args.np);

	src = of_icc_get_from_provider(&src_args);
	if (IS_ERR(src))
		return ERR_CAST(src);

	dst = of_icc_get_from_provider(&dst_args);
	if (IS_ERR(dst)) {
		kfree(src);
		return ERR_CAST(dst);
	}

	path = icc_get(dev, src->node->name, dst->node->name);
	if (!IS_ERR_OR_NULL(path) && (src->tag || dst->tag))
		icc_set_tag(path, src->tag | dst->tag);

	kfree(src);
	kfree(dst);
	return path;
}

int cam_soc_bus_client_register(struct platform_device *pdev,
	struct device_node *dev_node, void **client,
	struct cam_soc_bus_client_common_data *common_data)
{
	struct cam_soc_bus_client *bus_client = NULL;
	struct cam_soc_bus_client_data *bus_client_data = NULL;
	int rc = 0;

	bus_client = kzalloc(sizeof(struct cam_soc_bus_client), GFP_KERNEL);
	if (!bus_client) {
		CAM_ERR(CAM_UTIL, "soc bus client is NULL");
		rc = -ENOMEM;
		goto end;
	}

	*client = bus_client;

	bus_client_data = kzalloc(sizeof(struct cam_soc_bus_client_data),
		GFP_KERNEL);
	if (!bus_client_data) {
		kfree(bus_client);
		*client = NULL;
		rc = -ENOMEM;
		goto end;
	}

	bus_client->client_data = bus_client_data;
	bus_client->common_data = common_data;
	bus_client_data->icc_data = cam_soc_bus_icc_get(&pdev->dev, dev_node);
	if (IS_ERR_OR_NULL(bus_client_data->icc_data)) {
		bus_client_data->icc_data = NULL;
		CAM_ERR(CAM_UTIL, "failed in register bus client");
		rc = -EINVAL;
		goto error;
	}

	rc = icc_set_bw(bus_client_data->icc_data, 0, 0);
	if (rc) {
		CAM_ERR(CAM_UTIL, "Bus client update request failed, rc = %d",
			rc);
		goto fail_unregister_client;
	}

	CAM_DBG(CAM_UTIL, "Bus Client=[%s] : src=%d, dst=%d",
		bus_client->common_data->name, bus_client->common_data->src_id,
		bus_client->common_data->dst_id);

	return 0;

fail_unregister_client:
	icc_put(bus_client_data->icc_data);
error:
	kfree(bus_client_data);
	bus_client->client_data = NULL;
	kfree(bus_client);
	*client = NULL;
end:
	return rc;

}

void cam_soc_bus_client_unregister(void **client)
{
	struct cam_soc_bus_client *bus_client =
		(struct cam_soc_bus_client *) (*client);
	struct cam_soc_bus_client_data *bus_client_data =
		(struct cam_soc_bus_client_data *) bus_client->client_data;

	icc_put(bus_client_data->icc_data);
	kfree(bus_client_data);
	bus_client->client_data = NULL;
	kfree(bus_client);
	*client = NULL;

}
