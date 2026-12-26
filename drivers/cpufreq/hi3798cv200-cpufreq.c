// SPDX-License-Identifier: GPL-2.0-only
/*
 * CPU frequency scaling for the HiSilicon Hi3798CV200.
 *
 * One PLL and one PWM controlled supply for all four cores. The register
 * sequence and the voltages come from the stock TT01 kernel.
 */
#include <linux/bitfield.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#define CRG_PLL0		0x00
#define  PLL0_POSTDIV1		GENMASK(26, 24)
#define  PLL0_POSTDIV2		GENMASK(30, 28)
#define CRG_PLL1		0x04
#define  PLL1_FBDIV		GENMASK(11, 0)
#define  PLL1_REFDIV		GENMASK(17, 12)
#define CRG_CPU_SEL		0x48
#define  CPU_SEL_MASK		GENMASK(2, 0)	/* 0: the PLL above */
/* glitch-free ramp of the feedback divider */
#define CRG_RAMP_FBDIV		0x1a4
#define CRG_RAMP_FRAC		0x1a8
#define CRG_RAMP_STEP		0x1ac
#define CRG_RAMP_STEP_FRAC	0x1b0
#define CRG_RAMP_CTRL		0x1b4
#define  RAMP_ENABLE		BIT(2)
#define  RAMP_START		BIT(3)
#define CRG_RAMP_STATUS		0x294
#define  RAMP_BUSY		BIT(13)

#define PWM_PERIOD		201
#define AVS_ENABLE		BIT(0)

struct hi3798cv200_cpufreq {
	struct regmap *crg;
	void __iomem *pwm;
	u32 div;
	unsigned int khz;
};

static struct hi3798cv200_cpufreq hcf;

/*
 * driver_data is the supply in mV: the top of the stock range for each rate.
 * The stock kernel lets a hardware loop lower it, but with the stock targets
 * that loop went below the stock minimum at 1.5 GHz and hung the board.
 */
static struct cpufreq_frequency_table hi3798cv200_freqs[] = {
	{ .frequency = 800000, .driver_data = 870 },
	{ .frequency = 1200000, .driver_data = 990 },
	{ .frequency = 1500000, .driver_data = 1100 },
	{ .frequency = 1600000, .driver_data = 1150 },
	/* not a stock rate: one TT01 was fine at 1.8 GHz and miscalculated at 1.85 */
	{ .frequency = 1704000, .driver_data = 1150, .flags = CPUFREQ_BOOST_FREQ },
	{ .frequency = CPUFREQ_TABLE_END },
};

static void hi3798cv200_set_voltage(unsigned int mv)
{
	/* 1150 mV at the shortest pulse, 2.5 mV less for each step */
	writel(((1150 - mv) * 2 / 5 + 1) << 16 | PWM_PERIOD, hcf.pwm);
}

static int hi3798cv200_set_rate(unsigned int khz)
{
	u32 val;

	regmap_update_bits(hcf.crg, CRG_RAMP_FBDIV, PLL1_FBDIV, khz / 1000 * hcf.div / 24);
	regmap_update_bits(hcf.crg, CRG_RAMP_FRAC, GENMASK(23, 0), 0);
	regmap_update_bits(hcf.crg, CRG_RAMP_STEP, GENMASK(11, 0), 1);
	regmap_update_bits(hcf.crg, CRG_RAMP_STEP_FRAC, GENMASK(23, 0), 0);
	regmap_set_bits(hcf.crg, CRG_RAMP_CTRL, RAMP_ENABLE);
	regmap_clear_bits(hcf.crg, CRG_RAMP_CTRL, RAMP_START);
	regmap_set_bits(hcf.crg, CRG_RAMP_CTRL, RAMP_START);
	return regmap_read_poll_timeout(hcf.crg, CRG_RAMP_STATUS, val, !(val & RAMP_BUSY),
					10, 100000);
}

static int hi3798cv200_target_index(struct cpufreq_policy *policy, unsigned int index)
{
	unsigned int khz = hi3798cv200_freqs[index].frequency;
	int ret;

	if (khz > hcf.khz) {
		hi3798cv200_set_voltage(hi3798cv200_freqs[index].driver_data);
		usleep_range(5000, 6000);
	}
	ret = hi3798cv200_set_rate(khz);
	if (ret)
		return ret;	/* keep the higher voltage */
	if (khz < hcf.khz)
		hi3798cv200_set_voltage(hi3798cv200_freqs[index].driver_data);
	hcf.khz = khz;
	return 0;
}

static unsigned int hi3798cv200_get(unsigned int cpu)
{
	return hcf.khz;
}

static int hi3798cv200_cpu_init(struct cpufreq_policy *policy)
{
	policy->freq_table = hi3798cv200_freqs;
	policy->cpuinfo.transition_latency = 6 * NSEC_PER_MSEC;
	cpumask_setall(policy->cpus);
	return 0;
}

static struct cpufreq_driver hi3798cv200_cpufreq_driver = {
	.name = "hi3798cv200",
	.flags = CPUFREQ_NEED_INITIAL_FREQ_CHECK | CPUFREQ_IS_COOLING_DEV,
	.init = hi3798cv200_cpu_init,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = hi3798cv200_target_index,
	.get = hi3798cv200_get,
	.set_boost = cpufreq_boost_set_sw,
};

static int hi3798cv200_cpufreq_probe(struct platform_device *pdev)
{
	u32 pll0, pll1, sel, ramp;
	void __iomem *avs;

	hcf.crg = syscon_regmap_lookup_by_phandle(pdev->dev.of_node, "hisilicon,crg");
	if (IS_ERR(hcf.crg))
		return PTR_ERR(hcf.crg);
	hcf.pwm = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(hcf.pwm))
		return PTR_ERR(hcf.pwm);
	avs = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(avs))
		return PTR_ERR(avs);

	regmap_read(hcf.crg, CRG_PLL0, &pll0);
	regmap_read(hcf.crg, CRG_PLL1, &pll1);
	regmap_read(hcf.crg, CRG_CPU_SEL, &sel);
	regmap_read(hcf.crg, CRG_RAMP_STATUS, &ramp);
	hcf.div = FIELD_GET(PLL1_REFDIV, pll1) * FIELD_GET(PLL0_POSTDIV1, pll0) *
		  FIELD_GET(PLL0_POSTDIV2, pll0);
	if (sel & CPU_SEL_MASK || !hcf.div)
		return dev_err_probe(&pdev->dev, -ENODEV, "unexpected clock setup %x %x %x\n",
				     sel, pll0, pll1);
	hcf.khz = (FIELD_GET(PLL1_FBDIV, ramp) ?: FIELD_GET(PLL1_FBDIV, pll1)) * 24000 / hcf.div;

	/* enough for every rate, the first change picks the right one */
	writel(readl(avs) & ~AVS_ENABLE, avs);
	hi3798cv200_set_voltage(1150);
	dev_info(&pdev->dev, "started at %u kHz\n", hcf.khz);

	return cpufreq_register_driver(&hi3798cv200_cpufreq_driver);
}

static const struct of_device_id hi3798cv200_cpufreq_of_match[] = {
	{ .compatible = "hisilicon,hi3798cv200-cpufreq" },
	{ }
};
MODULE_DEVICE_TABLE(of, hi3798cv200_cpufreq_of_match);

static struct platform_driver hi3798cv200_cpufreq_platdrv = {
	.probe = hi3798cv200_cpufreq_probe,
	.driver = {
		.name = "hi3798cv200-cpufreq",
		.of_match_table = hi3798cv200_cpufreq_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(hi3798cv200_cpufreq_platdrv);
