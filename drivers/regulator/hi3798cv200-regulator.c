// SPDX-License-Identifier: GPL-2.0-only
/*
 * PWM controlled supplies of the HiSilicon Hi3798CV200, driven from the power
 * controller. Conversion taken from the stock TT01 kernel.
 */
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>

#define PWM_PERIOD	201
#define N_VOLTAGES	201	/* 650 to 1150 mV, a longer pulse is a lower voltage */

static int hi3798cv200_reg_set(struct regulator_dev *rdev, unsigned int sel)
{
	writel((N_VOLTAGES - sel) << 16 | PWM_PERIOD, rdev_get_drvdata(rdev));
	return 0;
}

static int hi3798cv200_reg_get(struct regulator_dev *rdev)
{
	u32 pulse = readl(rdev_get_drvdata(rdev)) >> 16;

	return pulse && pulse <= N_VOLTAGES ? N_VOLTAGES - pulse : -EINVAL;
}

static const struct regulator_ops hi3798cv200_reg_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.set_voltage_sel = hi3798cv200_reg_set,
	.get_voltage_sel = hi3798cv200_reg_get,
};

static const struct regulator_desc hi3798cv200_reg_desc = {
	.name = "hi3798cv200-supply",
	.ops = &hi3798cv200_reg_ops,
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.min_uV = 650000,
	.uV_step = 2500,
	.n_voltages = N_VOLTAGES,
	.ramp_delay = 100,	/* conservative, not documented */
};

static int hi3798cv200_reg_probe(struct platform_device *pdev)
{
	struct regulator_config config = { .dev = &pdev->dev, .of_node = pdev->dev.of_node };
	void __iomem *base = devm_platform_ioremap_resource(pdev, 0);

	if (IS_ERR(base))
		return PTR_ERR(base);

	config.driver_data = base;
	config.init_data = of_get_regulator_init_data(&pdev->dev, pdev->dev.of_node,
						      &hi3798cv200_reg_desc);
	return PTR_ERR_OR_ZERO(devm_regulator_register(&pdev->dev, &hi3798cv200_reg_desc,
						       &config));
}

static const struct of_device_id hi3798cv200_reg_of_match[] = {
	{ .compatible = "hisilicon,hi3798cv200-supply" },
	{ }
};
MODULE_DEVICE_TABLE(of, hi3798cv200_reg_of_match);

static struct platform_driver hi3798cv200_reg_driver = {
	.probe = hi3798cv200_reg_probe,
	.driver = {
		.name = "hi3798cv200-supply",
		.of_match_table = hi3798cv200_reg_of_match,
	},
};
module_platform_driver(hi3798cv200_reg_driver);

MODULE_DESCRIPTION("HiSilicon Hi3798CV200 PWM supplies");
MODULE_LICENSE("GPL");
