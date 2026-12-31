// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
/*
 * The fingerprint reader's supply, PMIC resource ldob9 (stock name pm_humu_l9), for as long as this module is loaded.
 *
 * The Linux device tree has no node for this LDO and Linux gives user space no way to RPMh. The votes are the ones stock sends:
 * 3300 mV (its device tree has minimum = maximum = 3300000), high-power mode, enable, then 1 ms. Unloading puts back what was
 * read before. If the supply already was on like that, nothing is written at all.
 */
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <soc/qcom/cmd-db.h>
#include <soc/qcom/rpmh.h>
#include <soc/qcom/tcs.h>

/* Registers of a VRM resource and the LDO's high-power mode, as in drivers/regulator/qcom-rpmh-regulator.c. */
enum { VOLTAGE = 0x0, ENABLE = 0x4, MODE = 0x8 };
#define STOCK_MV 3300
#define MODE_HPM 7

static unsigned int before_on, before_mv, before_mode, now_on, now_mv, now_mode;
module_param(before_on, uint, 0444);
module_param(before_mv, uint, 0444);
module_param(before_mode, uint, 0444);
module_param(now_on, uint, 0444);
module_param(now_mv, uint, 0444);
module_param(now_mode, uint, 0444);

static struct platform_device *sibling;   /* a child of the RPMh controller: requests go to a device's parent */
static u32 base;
static bool wrote;

static int get(u32 reg, u32 mask, unsigned int *value)
{
	struct tcs_cmd cmd = { .addr = base + reg };
	int ret = rpmh_read(&sibling->dev, &cmd);

	if (!ret)
		*value = cmd.data & mask;
	return ret;
}

static int get_all(unsigned int *on, unsigned int *mv, unsigned int *mode)
{
	int ret = get(ENABLE, 1, on);

	if (!ret)
		ret = get(VOLTAGE, 0x1fff, mv);
	if (!ret)
		ret = get(MODE, 7, mode);
	return ret;
}

static int put(u32 reg, u32 value)
{
	struct tcs_cmd cmd = { .addr = base + reg, .data = value };

	return rpmh_write(&sibling->dev, RPMH_ACTIVE_ONLY_STATE, &cmd, 1);
}

static int restore(void)
{
	int ret, ret2;

	if (!wrote)
		return 0;
	if (!before_on) {
		ret = put(ENABLE, 0);
	} else {
		ret = put(VOLTAGE, before_mv);
		ret2 = put(MODE, before_mode);
		ret = ret ?: ret2;
	}
	usleep_range(1000, 1100);
	return ret;
}

static struct platform_device *find_sibling(void)
{
	struct device_node *node = of_find_compatible_node(NULL, NULL, "qcom,pm8550-rpmh-regulators");
	struct platform_device *found = node ? of_find_device_by_node(node) : NULL;

	of_node_put(node);
	if (found && !(found->dev.parent && of_device_is_compatible(found->dev.parent->of_node, "qcom,rpmh-rsc") &&
		       dev_get_drvdata(found->dev.parent))) {
		platform_device_put(found);
		found = NULL;
	}
	return found;
}

static int __init piano_fp_l9_init(void)
{
	int ret = cmd_db_ready();

	if (ret)
		return ret;
	base = cmd_db_read_addr("ldob9");
	if (!base || cmd_db_read_slave_id("ldob9") != CMD_DB_HW_VRM)
		return -ENXIO;
	sibling = find_sibling();
	if (!sibling)
		return -ENODEV;
	ret = get_all(&before_on, &before_mv, &before_mode);
	if (ret)
		goto fail;
	pr_info("piano_fp_l9: before: on %u, %u mV, mode %u\n", before_on, before_mv, before_mode);
	if (!before_on || before_mv != STOCK_MV || before_mode != MODE_HPM) {
		wrote = true;
		ret = put(VOLTAGE, STOCK_MV);
		if (!ret)
			ret = put(MODE, MODE_HPM);
		if (!ret)
			ret = put(ENABLE, 1);
		if (ret)
			goto undo;
	}
	usleep_range(1000, 1100);
	ret = get_all(&now_on, &now_mv, &now_mode);
	if (ret)
		goto undo;
	pr_info("piano_fp_l9: now: on %u, %u mV, mode %u\n", now_on, now_mv, now_mode);
	return 0;
undo:
	restore();
fail:
	pr_err("piano_fp_l9: RPMh request failed: %d\n", ret);
	platform_device_put(sibling);
	return ret;
}

static void __exit piano_fp_l9_exit(void)
{
	unsigned int on = 0, mv = 0, mode = 0;
	int ret = restore();
	int read = get_all(&on, &mv, &mode);

	pr_info("piano_fp_l9: put back: %d; reads %d: on %u, %u mV, mode %u\n", ret, read, on, mv, mode);
	platform_device_put(sibling);
}

module_init(piano_fp_l9_init);
module_exit(piano_fp_l9_exit);
MODULE_DESCRIPTION("Xiaomi Pad 8 Pro fingerprint reader supply, on while loaded");
MODULE_LICENSE("GPL");
