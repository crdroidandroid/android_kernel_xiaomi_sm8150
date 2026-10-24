// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022, 2024-2025 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include "adreno.h"
#include "adreno_a6xx.h"
#include "adreno_hfi.h"
#include "adreno_rpmh.h"
#include "kgsl_bus.h"
#include "kgsl_device.h"

/*
 * setup_gmu_arc_votes - Build the gmu voting table
 * @adreno_dev: Pointer to adreno device
 * @pri_rail: Pointer to primary power rail vlvl table
 * @sec_rail: Pointer to second/dependent power rail vlvl table
 * @freqs: List of GMU frequencies
 * @vlvls: List of GMU voltage levels
 *
 * This function initializes the cx votes for all gmu frequencies
 * for gmu dcvs
 */
static int setup_cx_arc_votes(struct adreno_device *adreno_dev,
	struct rpmh_arc_vals *pri_rail, struct rpmh_arc_vals *sec_rail,
	u32 *freqs, u32 *vlvls)
{
	/* Hardcoded values of GMU CX voltage levels */
	struct a6xx_gmu_device *gmu = to_a6xx_gmu(adreno_dev);
	struct a6xx_hfi *hfi = &gmu->hfi;
	u16 gmu_cx_vlvl[MAX_CX_LEVELS_LEGACY];
	u32 cx_votes[MAX_CX_LEVELS_LEGACY];
	struct hfi_dcvstable_cmd *table = &hfi->dcvs_table;
	int ret, i;

	gmu_cx_vlvl[0] = 0;
	gmu_cx_vlvl[1] = vlvls[0];
	gmu_cx_vlvl[2] = vlvls[1];

	table->gmu_level_num = 3;

	table->cx_votes[0].freq = 0;
	table->cx_votes[1].freq = freqs[0] / 1000;
	table->cx_votes[2].freq = freqs[1] / 1000;

	ret = adreno_rpmh_setup_volt_dependency_tbl(cx_votes, pri_rail,
			sec_rail, gmu_cx_vlvl, table->gmu_level_num);
	if (!ret) {
		for (i = 0; i < table->gmu_level_num; i++)
			table->cx_votes[i].vote = cx_votes[i];
	}

	return ret;
}

/*
 * setup_gx_arc_votes - Build the gpu dcvs voting table
 * @hfi: Pointer to hfi device
 * @pri_rail: Pointer to primary power rail vlvl table
 * @sec_rail: Pointer to second/dependent power rail vlvl table
 *
 * This function initializes the gx votes for all gpu frequencies
 * for gpu dcvs
 */
static int setup_gx_arc_votes(struct adreno_device *adreno_dev,
	struct rpmh_arc_vals *pri_rail, struct rpmh_arc_vals *sec_rail,
	struct rpmh_arc_vals *cx_rail)
{
	struct kgsl_device *device = KGSL_DEVICE(adreno_dev);
	struct a6xx_gmu_device *gmu = to_a6xx_gmu(adreno_dev);
	struct kgsl_pwrctrl *pwr = &device->pwrctrl;
	struct hfi_dcvstable_cmd *table = &gmu->hfi.dcvs_table;
	u32 index;
	u16 vlvl_tbl[MAX_GX_LEVELS];
	u32 gx_votes[MAX_GX_LEVELS];
	int ret, i;

	/* Add the zero powerlevel for the perf table */
	table->gpu_level_num = device->pwrctrl.num_pwrlevels + 1;

	if (table->gpu_level_num > pri_rail->num ||
		table->gpu_level_num > ARRAY_SIZE(vlvl_tbl)) {
		dev_err(GMU_PDEV_DEV(device),
			"Defined more GPU DCVS levels than RPMh can support\n");
		return -ERANGE;
	}

	memset(vlvl_tbl, 0, sizeof(vlvl_tbl));

	table->gx_votes[0].freq = 0;
	table->gx_votes[0].dep_vote = 0;
	/* Disable cx vote in gmu dcvs table if it is not supported in DT */
	if (pwr->pwrlevels[0].cx_level == 0xffffffff)
		table->gx_votes[0].dep_vote = 0xffffffff;

	/* GMU power levels are in ascending order */
	for (index = 1, i = pwr->num_pwrlevels - 1; i >= 0; i--, index++) {
		u32 cx_vlvl = pwr->pwrlevels[i].cx_level;

		vlvl_tbl[index] = pwr->pwrlevels[i].voltage_level;
		table->gx_votes[index].freq = pwr->pwrlevels[i].gpu_freq / 1000;

		ret = adreno_rpmh_to_cx_hlvl(cx_rail, cx_vlvl,
				&table->gx_votes[index].dep_vote);
		if (ret) {
			dev_err(GMU_PDEV_DEV(device), "Unsupported cx corner: %u\n",
					cx_vlvl);
			return ret;
		}
	}

	ret = adreno_rpmh_setup_volt_dependency_tbl(gx_votes, pri_rail,
			sec_rail, vlvl_tbl, table->gpu_level_num);
	if (!ret) {
		for (i = 0; i < table->gpu_level_num; i++)
			table->gx_votes[i].vote = gx_votes[i];
	}

	return ret;

}

/* DEBUG raphael 6.12 bring-up: trace the RPMh table build; drop once it works */
#define KGSL_RPMH_STEP(fmt, ...) \
	dev_info(GMU_PDEV_DEV(KGSL_DEVICE(adreno_dev)), "rpmh: " fmt "\n", ##__VA_ARGS__)

static int build_dcvs_table(struct adreno_device *adreno_dev)
{
	struct a6xx_gmu_device *gmu = to_a6xx_gmu(adreno_dev);
	struct kgsl_device *device = KGSL_DEVICE(adreno_dev);
	struct a6xx_hfi *hfi = &gmu->hfi;
	struct rpmh_arc_vals gx_arc, cx_arc, mx_arc;
	int ret;

	ret = CMD_MSG_HDR(hfi->dcvs_table, H2F_MSG_PERF_TBL);
	if (ret)
		return ret;

	ret = adreno_rpmh_arc_cmds(&gx_arc, "gfx.lvl");
	KGSL_RPMH_STEP("gfx.lvl ret %d num %u", ret, gx_arc.num);
	if (ret)
		return ret;

	ret = adreno_rpmh_arc_cmds(&cx_arc, "cx.lvl");
	KGSL_RPMH_STEP("cx.lvl ret %d num %u", ret, cx_arc.num);
	if (ret)
		return ret;

	ret = adreno_rpmh_arc_cmds(&mx_arc, "mx.lvl");
	KGSL_RPMH_STEP("mx.lvl ret %d num %u", ret, mx_arc.num);
	if (ret)
		return ret;

	ret = setup_cx_arc_votes(adreno_dev, &cx_arc, &mx_arc,
					device->gmu_core.freqs, device->gmu_core.vlvls);
	KGSL_RPMH_STEP("cx votes ret %d", ret);
	if (ret)
		return ret;

	ret = setup_gx_arc_votes(adreno_dev, &gx_arc, &mx_arc, &cx_arc);
	KGSL_RPMH_STEP("gx votes ret %d (%d pwrlevels)", ret,
		device->pwrctrl.num_pwrlevels);
	return ret;
}

/* BIT(3) is used to vote for GPU performance mode through GMU */
#define ACV_GPU_PERFMODE_VOTE	BIT(3)

/*
 * A640 (SM8150): msm-4.14 built the GMU DDR votes with the msm_bus TCS
 * query of the gfx3d -> EBI path. That lists the BCMs in VCD order (MC0
 * vcd 0, SH0 vcd 1, ACV vcd 11) and, through its wait bitmask calculation,
 * asks for completion on the first command only. freedreno's
 * a640_build_bw_table() has the same addresses and wait bitmask 0x01.
 */
static struct bcm a640_ddr_bcms[] = {
	{ .name = "MC0", .buswidth = 4 },
	{ .name = "SH0", .buswidth = 16 },
	{ .name = "ACV", .fixed = true },
};

#define A640_DDR_WAIT_BITMASK	BIT(0)

/*
 * The msm-4.14 GMU CNOC client voted gfx3d -> SNOC_CNOC_SLV (off / 100 KBps),
 * a path through SH2 (qns_gem_noc_snoc), SN15 (qnm_gemnoc) and SN3
 * (qns_cnoc). With qcom,bus-table-cnoc = <0 100> this gives the same
 * commands as freedreno's a640_build_bw_table(): 0x40000000/0/0x40000000
 * off, 0x60000001/0x20000001/0x60000001 on, completion on SH2 only.
 */
static struct bcm a640_cnoc_bcms[] = {
	{ .name = "SH2", .buswidth = 8 },
	{ .name = "SN15", .buswidth = 8 },
	{ .name = "SN3", .buswidth = 8 },
};

#define A640_CNOC_WAIT_BITMASK	BIT(0)

static int build_bw_table(struct adreno_device *adreno_dev)
{
	struct a6xx_gmu_device *gmu = to_a6xx_gmu(adreno_dev);
	struct kgsl_device *device = KGSL_DEVICE(adreno_dev);
	struct kgsl_pwrctrl *pwr = &device->pwrctrl;
	struct rpmh_bw_votes *ddr, *cnoc = NULL;
	u32 *cnoc_table;
	u32 count = 0;
	int ret;

	if (adreno_is_a640(adreno_dev))
		ddr = adreno_rpmh_build_bw_votes(a640_ddr_bcms,
			ARRAY_SIZE(a640_ddr_bcms), pwr->ddr_table,
			pwr->ddr_table_count, ACV_GPU_PERFMODE_VOTE, 0,
			adreno_dev->gmu_ab);
	else
		ddr = adreno_rpmh_build_bw_votes(adreno_ddr_bcms,
			ARRAY_SIZE(adreno_ddr_bcms), pwr->ddr_table,
			pwr->ddr_table_count, ACV_GPU_PERFMODE_VOTE, 0,
			adreno_dev->gmu_ab);
	KGSL_RPMH_STEP("ddr votes %d (%d levels)", PTR_ERR_OR_ZERO(ddr),
		pwr->ddr_table_count);
	if (IS_ERR(ddr))
		return PTR_ERR(ddr);

	if (adreno_is_a640(adreno_dev))
		ddr->wait_bitmask = A640_DDR_WAIT_BITMASK;

	/* The CNOC table is optional: kgsl_bus_get_table() returns an ERR_PTR without it */
	cnoc_table = kgsl_bus_get_table(device->pdev, "qcom,bus-table-cnoc",
		&count);
	if (IS_ERR(cnoc_table)) {
		cnoc_table = NULL;
		count = 0;
	}

	if (count > 0 && adreno_is_a640(adreno_dev))
		cnoc = adreno_rpmh_build_bw_votes(a640_cnoc_bcms,
			ARRAY_SIZE(a640_cnoc_bcms), cnoc_table, count, 0, 0,
			adreno_dev->gmu_ab);
	else if (count > 0)
		cnoc = adreno_rpmh_build_bw_votes(adreno_cnoc_bcms,
			ARRAY_SIZE(adreno_cnoc_bcms), cnoc_table, count, 0, 0,
			adreno_dev->gmu_ab);

	kfree(cnoc_table);
	KGSL_RPMH_STEP("cnoc table count %u votes %d", count, PTR_ERR_OR_ZERO(cnoc));

	if (IS_ERR(cnoc)) {
		adreno_rpmh_free_bw_votes(ddr);
		return PTR_ERR(cnoc);
	}

	if (cnoc && adreno_is_a640(adreno_dev))
		cnoc->wait_bitmask = A640_CNOC_WAIT_BITMASK;

	ret = CMD_MSG_HDR(gmu->hfi.bw_table, H2F_MSG_BW_VOTE_TBL);
	if (ret)
		return ret;

	adreno_rpmh_build_bw_table_cmd(&gmu->hfi.bw_table, ddr, cnoc);

	adreno_rpmh_free_bw_votes(ddr);
	adreno_rpmh_free_bw_votes(cnoc);

	return 0;
}

int a6xx_build_rpmh_tables(struct adreno_device *adreno_dev)
{
	int ret;

	ret = build_dcvs_table(adreno_dev);
	if (ret)
		return ret;

	KGSL_RPMH_STEP("dcvs table done");
	ret = build_bw_table(adreno_dev);
	KGSL_RPMH_STEP("bw table ret %d", ret);
	return ret;
}
