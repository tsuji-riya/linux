// SPDX-License-Identifier: GPL-2.0
/*
 * HDMI audio of the HiSilicon Hi3798CV200: the AIAO I2S/DMA block feeding the
 * HDMI transmitter.
 *
 * There is no public documentation. The register use follows the vendor
 * kernel's AIAO driver and HDMI library.
 *
 * shortcut: the transmitter's audio registers are written from here because
 * nothing else drives it (the video mode is the boot loader's). Move
 * tt01_hdmi_setup() into the HDMI bridge driver when there is one.
 * shortcut: 48 kHz S16_LE stereo only, user space converts the rest. Other
 * formats need more MCLK dividers, N values and channel layouts.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>

/* Clock and reset generator */
#define CRG_HDMI		0x10c
#define CRG_HDMI_CLKS		0x403f
#define CRG_HDMI_RESETS		GENMASK(9, 8)
#define CRG_AIAO		0x118
#define CRG_AIAO_CLK_EN		BIT(0)
#define CRG_AIAO_RESET		BIT(4)
#define CRG_AIAO_CLK_SEL	GENMASK(21, 20)

/* Peripheral controller: what feeds the HDMI audio input */
#define PERI_HDMI_AUDIO		0x8b0
#define PERI_HDMI_AUDIO_SEL	GENMASK(4, 0)
#define PERI_HDMI_AUDIO_I2S	2

/* The I2S transmitter wired to HDMI, and its clock group */
#define HDMI_TX			3
#define HDMI_CLK		(8 + HDMI_TX)

#define AIAO_INT_ENA		0x00
#define AIAO_INT_STATUS		0x04
#define AIAO_INT_TX		BIT(16 + HDMI_TX)
#define AIAO_TX_CLK_MUX		0x2c
#define AIAO_TX_CLK_MUX_HDMI	GENMASK(4 * HDMI_TX + 3, 4 * HDMI_TX)
#define AIAO_READY		0x30
#define AIAO_OUTSTANDING	0x34
#define AIAO_MCLK		(0x140 + 8 * HDMI_TX)
#define AIAO_BCLK		(0x144 + 8 * HDMI_TX)

/*
 * 256 * 48 kHz as a 27-bit fraction of the 933.888 MHz audio PLL, which the
 * boot loader sets up.
 */
#define AIAO_MCLK_48K		0x1af286
/* clock on, frame = 64 BCLK, BCLK = MCLK / 4 */
#define AIAO_BCLK_48K		(BIT(8) | 3 << 4 | 3)

#define TX(reg)			(0x2000 + 0x100 * HDMI_TX + (reg))
#define TX_IF			TX(0x00)
/* data lanes 3..0 in order, source, 2 channels, 16 bit, I2S */
#define TX_IF_S16_STEREO	(0xe4000000 | HDMI_TX << 20 | 1 << 4 | 1 << 2)
#define TX_DSP			TX(0x04)
#define TX_DSP_STOPPED		BIT(29)
#define TX_DSP_START		BIT(28)
/* fade out rate, fade in rate, 0 dB, fade when muting */
#define TX_DSP_INIT		(3 << 20 | 4 << 16 | 0x79 << 8 | BIT(1))
#define TX_BUF_ADDR		TX(0x80)
#define TX_BUF_SIZE		TX(0x84)
#define TX_BUF_WPTR		TX(0x88)
#define TX_BUF_RPTR		TX(0x8c)
#define TX_BUF_THRESHOLD	TX(0x90)
#define TX_BUF_PERIOD		TX(0x94)
#define TX_INT_ENA		TX(0xa0)
#define TX_INT_STATUS		TX(0xa8)
#define TX_INT_CLR		TX(0xac)
#define TX_INT_PERIOD		BIT(0)

#define PTR_MASK		GENMASK(23, 0)
#define DMA_ALIGN		128

struct tt01_audio {
	struct device *dev;
	void __iomem *aiao;
	void __iomem *hdmi;
	struct regmap *crg;
	struct regmap *peri;
	struct snd_pcm_substream *substream;
	int irq;
};

/* The transmitter's 8-bit registers 0x3000-0x3fff sit at a 4-byte stride. */
static void __iomem *hdmi_reg(struct tt01_audio *a, unsigned int reg)
{
	return a->hdmi + (reg - 0x3000) * 4;
}

static void hdmi_write(struct tt01_audio *a, unsigned int reg, u8 val)
{
	writel(val, hdmi_reg(a, reg));
}

static void hdmi_update(struct tt01_audio *a, unsigned int reg, u8 mask, u8 val)
{
	writel((readl(hdmi_reg(a, reg)) & 0xff & ~mask) | val, hdmi_reg(a, reg));
}

static void hdmi_write24(struct tt01_audio *a, unsigned int reg, u32 val)
{
	hdmi_write(a, reg, val);
	hdmi_write(a, reg + 1, val >> 8);
	hdmi_write(a, reg + 2, val >> 16);
}

static u32 hdmi_measured_cts(struct tt01_audio *a)
{
	return (readl(hdmi_reg(a, 0x3a09)) & 0xff) |
	       (readl(hdmi_reg(a, 0x3a0a)) & 0xff) << 8 |
	       (readl(hdmi_reg(a, 0x3a0b)) & 0x0f) << 16;
}

static int tt01_hdmi_setup(struct tt01_audio *a)
{
	/* header, checksum, 2 channels; everything else "see stream header" */
	static const u8 infoframe[31] = { 0x84, 0x01, 0x0a, 0x70, 0x01 };
	u32 val, cts, last;
	int i, ret;

	/* Its registers may hang the bus while the transmitter is off. */
	ret = regmap_read(a->crg, CRG_HDMI, &val);
	if (ret)
		return ret;
	if (!(val & CRG_HDMI_CLKS) || val & CRG_HDMI_RESETS) {
		dev_err(a->dev, "HDMI transmitter is off (0x%x)\n", val);
		return -ENODEV;
	}
	/* The vendor kernel keeps what the boot loader set, so only report it. */
	if ((val & CRG_HDMI_CLKS) != CRG_HDMI_CLKS)
		dev_info(a->dev, "HDMI clocks only partly on (0x%x)\n", val);

	ret = regmap_update_bits(a->peri, PERI_HDMI_AUDIO, PERI_HDMI_AUDIO_SEL,
				 PERI_HDMI_AUDIO_I2S);
	if (ret)
		return ret;

	/* mute, and send the CTS written below instead of the measured one */
	hdmi_update(a, 0x3a2f, BIT(7), BIT(7));
	hdmi_update(a, 0x3a01, BIT(0), BIT(0));

	/* IEC 60958 channel status: 48 kHz */
	hdmi_write(a, 0x3a1e, 0);
	hdmi_write(a, 0x3a1f, 0);
	hdmi_write(a, 0x3a20, 0);
	hdmi_write(a, 0x3a21, 2);
	hdmi_write(a, 0x3a22, 2);
	hdmi_write(a, 0x3a28, 0);
	hdmi_write(a, 0x3a29, 0);

	/* 48 kHz, 2-channel layout, I2S lane 0 */
	hdmi_update(a, 0x3a63, 0x0f, 0x02);
	hdmi_update(a, 0x3a2f, BIT(1), 0);
	hdmi_write(a, 0x3a14, 0x10);
	hdmi_update(a, 0x3a23, 0xf0, 0x10);

	/* N, and CTS for 1080p60 */
	hdmi_write24(a, 0x3a03, 6144);
	hdmi_write24(a, 0x3a06, 148500);

	hdmi_update(a, 0x36bf, 0x0f, 0x02);
	for (i = 0; i < ARRAY_SIZE(infoframe); i++)
		hdmi_write(a, 0x36c0 + i, infoframe[i]);
	hdmi_update(a, 0x36df, 0xc0, 0xc0);

	hdmi_update(a, 0x3a13, BIT(1) | BIT(0), BIT(0));
	hdmi_update(a, 0x3a01, BIT(1), BIT(1));

	/* Switch to the measured CTS once it has settled. */
	last = 0;
	for (i = 0; i < 20; i++) {
		usleep_range(1000, 2000);
		cts = hdmi_measured_cts(a);
		if (cts && abs_diff(cts, last) <= 30)
			break;
		last = cts;
	}
	if (i < 20) {
		dev_info(a->dev, "measured CTS %u (148500 expected for 1080p60)\n",
			 cts);
		hdmi_update(a, 0x3a01, BIT(0), 0);
	} else {
		dev_warn(a->dev, "measured CTS not stable (%u), using 148500\n",
			 cts);
	}
	hdmi_update(a, 0x3a2f, BIT(7), 0);
	return 0;
}

static const struct snd_pcm_hardware tt01_pcm_hw = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER |
		SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_48000,
	.rate_min = 48000,
	.rate_max = 48000,
	.channels_min = 2,
	.channels_max = 2,
	.buffer_bytes_max = SZ_512K,
	.period_bytes_min = SZ_1K,
	.period_bytes_max = SZ_64K,
	.periods_min = 2,
	.periods_max = 128,
};

static int tt01_pcm_open(struct snd_pcm_substream *substream)
{
	struct tt01_audio *a = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	int ret;

	runtime->hw = tt01_pcm_hw;
	ret = snd_pcm_hw_constraint_step(runtime, 0,
					 SNDRV_PCM_HW_PARAM_PERIOD_BYTES,
					 DMA_ALIGN);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_integer(runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;

	ret = tt01_hdmi_setup(a);
	if (ret)
		return ret;
	a->substream = substream;
	return 0;
}

static int tt01_pcm_close(struct snd_pcm_substream *substream)
{
	struct tt01_audio *a = snd_pcm_substream_chip(substream);

	a->substream = NULL;
	return 0;
}

static int tt01_pcm_prepare(struct snd_pcm_substream *substream)
{
	struct tt01_audio *a = snd_pcm_substream_chip(substream);
	u32 period = snd_pcm_lib_period_bytes(substream);

	writel(TX_IF_S16_STEREO, a->aiao + TX_IF);
	writel(TX_DSP_INIT, a->aiao + TX_DSP);
	writel(substream->runtime->dma_addr, a->aiao + TX_BUF_ADDR);
	writel(snd_pcm_lib_buffer_bytes(substream), a->aiao + TX_BUF_SIZE);
	writel(0, a->aiao + TX_BUF_WPTR);
	writel(0, a->aiao + TX_BUF_RPTR);
	writel(period, a->aiao + TX_BUF_THRESHOLD);
	writel(period, a->aiao + TX_BUF_PERIOD);
	writel(TX_INT_PERIOD, a->aiao + TX_INT_CLR);
	writel(TX_INT_PERIOD, a->aiao + TX_INT_ENA);
	return 0;
}

/*
 * The DMA stops where the write pointer is. Keep that just behind the read
 * pointer so it runs around the buffer; ALSA itself detects underruns.
 */
static void tt01_refill(struct tt01_audio *a)
{
	u32 size = readl(a->aiao + TX_BUF_SIZE) & PTR_MASK;
	u32 rptr = readl(a->aiao + TX_BUF_RPTR) & PTR_MASK;

	writel((ALIGN_DOWN(rptr, DMA_ALIGN) + size - DMA_ALIGN) % size,
	       a->aiao + TX_BUF_WPTR);
}

static int tt01_pcm_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct tt01_audio *a = snd_pcm_substream_chip(substream);
	u32 dsp = readl(a->aiao + TX_DSP);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		writel(dsp | TX_DSP_START, a->aiao + TX_DSP);
		tt01_refill(a);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
		writel(dsp & ~TX_DSP_START, a->aiao + TX_DSP);
		return 0;
	}
	return -EINVAL;
}

static int tt01_pcm_sync_stop(struct snd_pcm_substream *substream)
{
	struct tt01_audio *a = snd_pcm_substream_chip(substream);
	u32 val;

	writel(0, a->aiao + TX_INT_ENA);
	/* The vendor driver does this to have the DMA stop at once. */
	writel(1, a->aiao + TX_BUF_PERIOD);
	writel(0, a->aiao + TX_BUF_RPTR);
	if (readl_poll_timeout(a->aiao + TX_DSP, val, val & TX_DSP_STOPPED,
			       100, 10000))
		dev_warn(a->dev, "DMA did not stop\n");
	synchronize_irq(a->irq);
	return 0;
}

static snd_pcm_uframes_t tt01_pcm_pointer(struct snd_pcm_substream *substream)
{
	struct tt01_audio *a = snd_pcm_substream_chip(substream);
	u32 rptr = readl(a->aiao + TX_BUF_RPTR) & PTR_MASK;

	/* it may read as the buffer size right before it wraps */
	return bytes_to_frames(substream->runtime,
			       rptr % snd_pcm_lib_buffer_bytes(substream));
}

static const struct snd_pcm_ops tt01_pcm_ops = {
	.open = tt01_pcm_open,
	.close = tt01_pcm_close,
	.prepare = tt01_pcm_prepare,
	.trigger = tt01_pcm_trigger,
	.sync_stop = tt01_pcm_sync_stop,
	.pointer = tt01_pcm_pointer,
};

static irqreturn_t tt01_audio_irq(int irq, void *data)
{
	struct tt01_audio *a = data;

	if (!(readl(a->aiao + AIAO_INT_STATUS) & AIAO_INT_TX))
		return IRQ_NONE;

	writel(readl(a->aiao + TX_INT_STATUS), a->aiao + TX_INT_CLR);
	if (a->substream && readl(a->aiao + TX_DSP) & TX_DSP_START) {
		tt01_refill(a);
		snd_pcm_period_elapsed(a->substream);
	}
	return IRQ_HANDLED;
}

static void tt01_aiao_init(struct tt01_audio *a)
{
	u32 val;

	/* The vendor code reads AIAO first, trusting the clock to be on. */
	regmap_set_bits(a->crg, CRG_AIAO, CRG_AIAO_CLK_EN);
	regmap_set_bits(a->crg, CRG_AIAO, CRG_AIAO_RESET);
	if (readl_poll_timeout(a->aiao + AIAO_READY, val, !(val & 1), 100, 10000))
		dev_warn(a->dev, "reset did not start\n");
	regmap_clear_bits(a->crg, CRG_AIAO, CRG_AIAO_CLK_SEL);
	usleep_range(100, 200);
	regmap_clear_bits(a->crg, CRG_AIAO, CRG_AIAO_RESET);
	if (readl_poll_timeout(a->aiao + AIAO_READY, val, val & 1, 100, 10000))
		dev_warn(a->dev, "not ready after reset\n");

	/* a second divider in the CRG, meaning unknown: latch it as 0 */
	regmap_set_bits(a->crg, CRG_AIAO, BIT(22));
	regmap_clear_bits(a->crg, CRG_AIAO, BIT(17));
	regmap_clear_bits(a->crg, CRG_AIAO, GENMASK(16, 12));
	regmap_set_bits(a->crg, CRG_AIAO, BIT(17));

	val = readl(a->aiao + AIAO_OUTSTANDING) & ~GENMASK(2, 0);
	writel(val | 2, a->aiao + AIAO_OUTSTANDING);

	writel(TX_IF_S16_STEREO, a->aiao + TX_IF);
	writel(AIAO_MCLK_48K, a->aiao + AIAO_MCLK);
	writel(AIAO_BCLK_48K, a->aiao + AIAO_BCLK);
	val = readl(a->aiao + AIAO_TX_CLK_MUX) & ~AIAO_TX_CLK_MUX_HDMI;
	writel(val | FIELD_PREP(AIAO_TX_CLK_MUX_HDMI, HDMI_CLK),
	       a->aiao + AIAO_TX_CLK_MUX);

	writel(0, a->aiao + TX_INT_ENA);
	writel(AIAO_INT_TX, a->aiao + AIAO_INT_ENA);
}

static int tt01_audio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct snd_card *card;
	struct tt01_audio *a;
	struct snd_pcm *pcm;
	int ret;

	ret = snd_devm_card_new(dev, SNDRV_DEFAULT_IDX1, "HDMI", THIS_MODULE,
				sizeof(*a), &card);
	if (ret)
		return ret;
	a = card->private_data;
	a->dev = dev;
	platform_set_drvdata(pdev, a);

	a->aiao = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(a->aiao))
		return PTR_ERR(a->aiao);
	a->hdmi = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(a->hdmi))
		return PTR_ERR(a->hdmi);
	a->crg = syscon_regmap_lookup_by_phandle(dev->of_node, "hisilicon,crg");
	if (IS_ERR(a->crg))
		return PTR_ERR(a->crg);
	a->peri = syscon_regmap_lookup_by_phandle(dev->of_node,
						  "hisilicon,perictrl");
	if (IS_ERR(a->peri))
		return PTR_ERR(a->peri);
	a->irq = platform_get_irq(pdev, 0);
	if (a->irq < 0)
		return a->irq;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	tt01_aiao_init(a);
	ret = devm_request_irq(dev, a->irq, tt01_audio_irq, 0, dev_name(dev), a);
	if (ret)
		return ret;

	ret = snd_pcm_new(card, "HDMI", 0, 1, 0, &pcm);
	if (ret)
		return ret;
	pcm->private_data = a;
	strscpy(pcm->name, "HDMI", sizeof(pcm->name));
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &tt01_pcm_ops);
	ret = snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_DEV, dev,
					     SZ_512K, SZ_512K);
	if (ret)
		return ret;

	strscpy(card->driver, "hi3798cv200", sizeof(card->driver));
	strscpy(card->shortname, "HDMI", sizeof(card->shortname));
	strscpy(card->longname, "Hi3798CV200 HDMI audio", sizeof(card->longname));
	return snd_card_register(card);
}

static void tt01_audio_remove(struct platform_device *pdev)
{
	struct tt01_audio *a = platform_get_drvdata(pdev);

	writel(0, a->aiao + AIAO_INT_ENA);
}

static const struct of_device_id tt01_audio_of_match[] = {
	{ .compatible = "hisilicon,hi3798cv200-hdmi-audio" },
	{ }
};
MODULE_DEVICE_TABLE(of, tt01_audio_of_match);

static struct platform_driver tt01_audio_driver = {
	.driver = {
		.name = "hi3798cv200-hdmi-audio",
		.of_match_table = tt01_audio_of_match,
	},
	.probe = tt01_audio_probe,
	.remove = tt01_audio_remove,
};
module_platform_driver(tt01_audio_driver);

MODULE_DESCRIPTION("HiSilicon Hi3798CV200 HDMI audio");
MODULE_LICENSE("GPL");
