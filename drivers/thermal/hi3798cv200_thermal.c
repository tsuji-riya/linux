// SPDX-License-Identifier: GPL-2.0-only
/*
 * HiSilicon Hi3798CV200 on-die temperature sensor (in the power controller).
 *
 * Conversion taken from the stock TT01 kernel's mpu_get_temperature().
 */
#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>

#define SENSOR_CTRL		0x00
#define SENSOR_CTRL_RUN		0x72	/* continuous sampling, stock value */
#define SENSOR_DATA(n)		(0x08 + 4 * (n))	/* two 10-bit samples each */
#define SENSOR_DATA_REGS	4

static int hi3798cv200_get_temp(struct thermal_zone_device *tz, int *temp)
{
	void __iomem *base = thermal_zone_device_priv(tz);
	int i, sum = 0;

	for (i = 0; i < SENSOR_DATA_REGS; i++) {
		u32 v = readl(base + SENSOR_DATA(i));

		sum += FIELD_GET(GENMASK(9, 0), v) + FIELD_GET(GENMASK(25, 16), v);
	}

	/*
	 * shortcut: the per-chip OTP trim (up to +-15 C) is not applied, read
	 * it from OTP word 0x258 before adding trip points.
	 */
	*temp = (sum / (2 * SENSOR_DATA_REGS) * 165 - 20625) * 1000 / 806 - 40000;

	return 0;
}

static const struct thermal_zone_device_ops hi3798cv200_thermal_ops = {
	.get_temp = hi3798cv200_get_temp,
};

static int hi3798cv200_thermal_probe(struct platform_device *pdev)
{
	struct thermal_zone_device *tz;
	void __iomem *base;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	writel(SENSOR_CTRL_RUN, base + SENSOR_CTRL);

	tz = devm_thermal_of_zone_register(&pdev->dev, 0, base,
					   &hi3798cv200_thermal_ops);

	return PTR_ERR_OR_ZERO(tz);
}

static const struct of_device_id hi3798cv200_thermal_of_match[] = {
	{ .compatible = "hisilicon,hi3798cv200-tsensor" },
	{ }
};
MODULE_DEVICE_TABLE(of, hi3798cv200_thermal_of_match);

static struct platform_driver hi3798cv200_thermal_driver = {
	.probe = hi3798cv200_thermal_probe,
	.driver = {
		.name = "hi3798cv200-thermal",
		.of_match_table = hi3798cv200_thermal_of_match,
	},
};
module_platform_driver(hi3798cv200_thermal_driver);

MODULE_DESCRIPTION("HiSilicon Hi3798CV200 temperature sensor driver");
MODULE_LICENSE("GPL");
