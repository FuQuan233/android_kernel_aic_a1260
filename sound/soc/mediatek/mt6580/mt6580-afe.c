// SPDX-License-Identifier: GPL-2.0-only
/* MT6572/MT6580 internal ADDA: DL1 playback and VUL capture. */
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define AUDIO_TOP_CON0		0x0000
#define AFE_DAC_CON0		0x0010
#define AFE_DAC_CON1		0x0014
#define AFE_I2S_CON		0x0018
#define AFE_CONN1		0x0024
#define AFE_CONN2		0x0028
#define AFE_CONN3		0x002c
#define AFE_CONN4		0x0030
#define AFE_I2S_CON1		0x0034
#define AFE_DL1_BASE		0x0040
#define AFE_DL1_CUR		0x0044
#define AFE_DL1_END		0x0048
#define AFE_AWB_BASE		0x0070
#define AFE_AWB_END		0x0078
#define AFE_AWB_CUR		0x007c
#define AFE_VUL_BASE		0x0080
#define AFE_VUL_END		0x0088
#define AFE_VUL_CUR		0x008c
#define ADDA_DL_SRC0		0x0108
#define ADDA_DL_SRC1		0x010c
#define ADDA_UL_SRC0		0x0114
#define ADDA_TOP_CON0		0x0120
#define ADDA_UL_DL_CON0		0x0124
#define ADDA_NEWIF_CFG0		0x0138
#define ADDA_NEWIF_CFG1		0x013c
#define AFE_SGEN_CON0		0x01f0
#define ADDA_PREDIS_CON0		0x0260
#define ADDA_PREDIS_CON1		0x0264
#define IRQ_MCU_CON		0x03a0
#define IRQ_MCU_STATUS		0x03a4
#define IRQ_MCU_CLR		0x03a8
#define IRQ_MCU_CNT1		0x03ac
#define IRQ_MCU_CNT2		0x03b0
#define FPGA_CFG1		0x04c4
#define AFE_ASRC_CON0		0x0500
#define AFE_ASRC_CON13		0x0550
#define AFE_ASRC_CON14		0x0554
#define AFE_ASRC_CON15		0x0558
#define AFE_ASRC_CON16		0x055c
#define AFE_ASRC_CON17		0x0560
#define AFE_ASRC_CON20		0x056c

#define AFE_PDN			BIT(2)
#define ADC_PDN			BIT(24)
#define DAC_PDN			BIT(25)
#define PCM_BUFFER_MAX		(256 * 1024)
#define PLAYBACK		SNDRV_PCM_STREAM_PLAYBACK
#define CAPTURE			SNDRV_PCM_STREAM_CAPTURE
#define MT6572_FM_DAI		1
#define FM_AWB_CHANNELS		(BIT(16) | BIT(22))
#define FM_I2S_CONFIG		(BIT(31) | BIT(3) | BIT(2))
#define FM_I2S_PDN		BIT(6)
#define FM_SRC_ENABLE		(BIT(6) | BIT(0))
#define FM_CAPTURE_RATE		44100

struct mt6580_stream {
	struct snd_pcm_substream *substream;
	dma_addr_t dma_addr;
	size_t dma_bytes;
	unsigned int rate;
	unsigned int channels;
	unsigned int period_frames;
	bool configured;
	bool running;
	bool fm;
};

struct mt6580_afe {
	struct device *dev;
	void __iomem *base;
	struct clk *audio_clk;
	int irq;
	/* Serializes register RMW and stream lifetime against the IRQ. */
	spinlock_t lock;
	struct mt6580_stream stream[2];
	bool powered;
};

static const unsigned int playback_rates[] = {
	8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000,
};

static const unsigned int capture_rates[] = { 8000, 16000, 32000, 48000 };
static const unsigned int fm_rates[] = { FM_CAPTURE_RATE };
static const struct snd_pcm_hw_constraint_list fm_rate_constraint = {
	.count = ARRAY_SIZE(fm_rates), .list = fm_rates,
};

static const struct snd_pcm_hw_constraint_list rate_constraints[] = {
	[PLAYBACK] = {
		.count = ARRAY_SIZE(playback_rates), .list = playback_rates,
	},
	[CAPTURE] = {
		.count = ARRAY_SIZE(capture_rates), .list = capture_rates,
	},
};

static const struct snd_pcm_hardware mt6580_pcm_hardware = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_8000_48000 | SNDRV_PCM_RATE_KNOT,
	.rate_min = 8000,
	.rate_max = 48000,
	.channels_min = 1,
	.channels_max = 2,
	.buffer_bytes_max = PCM_BUFFER_MAX,
	.period_bytes_min = 256,
	.period_bytes_max = PCM_BUFFER_MAX / 2,
	.periods_min = 2,
	.periods_max = 256,
};

static void afe_update(struct mt6580_afe *afe, unsigned int reg,
		       u32 mask, u32 value)
{
	u32 old = readl(afe->base + reg);

	writel((old & ~mask) | (value & mask), afe->base + reg);
}

static int mt6580_fs(unsigned int rate)
{
	switch (rate) {
	case 8000: return 0;
	case 11025: return 1;
	case 12000: return 2;
	case 16000: return 4;
	case 22050: return 5;
	case 24000: return 6;
	case 32000: return 8;
	case 44100: return 9;
	case 48000: return 10;
	default: return -EINVAL;
	}
}

/* Caller holds lock, with the top audio clock enabled. */
static void mt6580_configure(struct mt6580_afe *afe, int direction)
{
	struct mt6580_stream *s = &afe->stream[direction];
	unsigned int fs = mt6580_fs(s->rate);
	unsigned int i, src = 0;
	u32 value;

	if (direction == PLAYBACK) {
		afe_update(afe, AUDIO_TOP_CON0, DAC_PDN, 0);
		for (i = 0; i < ARRAY_SIZE(playback_rates); i++)
			if (playback_rates[i] == s->rate)
				src = i;
		writel(0, afe->base + ADDA_PREDIS_CON0);
		writel(0, afe->base + ADDA_PREDIS_CON1);
		value = (src << 28) | (3 << 24) | (3 << 11) | BIT(1);
		if (s->rate == 8000 || s->rate == 16000)
			value |= BIT(5);
		writel(value, afe->base + ADDA_DL_SRC0);
		writel(0xf74f0000, afe->base + ADDA_DL_SRC1);
		writel((fs << 8) | BIT(3), afe->base + AFE_I2S_CON1);
		afe_update(afe, AFE_DAC_CON1, 0xf | BIT(21),
			   fs | (s->channels == 1 ? BIT(21) : 0));
		if (!afe->stream[CAPTURE].fm)
			afe_update(afe, AFE_DAC_CON1, 0xf << 8, fs << 8);
		writel(lower_32_bits(s->dma_addr), afe->base + AFE_DL1_BASE);
		writel(lower_32_bits(s->dma_addr + s->dma_bytes - 1),
		       afe->base + AFE_DL1_END);
		afe_update(afe, IRQ_MCU_CON, 0xf << 4, fs << 4);
		writel(s->period_frames, afe->base + IRQ_MCU_CNT1);
	} else if (s->fm) {
		/* MT6627 is the I2S clock master on the internal CONNSYS pins. */
		writel(FM_I2S_CONFIG, afe->base + AFE_I2S_CON);
		afe_update(afe, FPGA_CFG1, BIT(8), 0);
		afe_update(afe, AFE_SGEN_CON0, GENMASK(31, 28), GENMASK(31, 28));
		/* The stock MT6572 route converts the asynchronous 32 kHz FM clock. */
		afe_update(afe, AFE_CONN4, BIT(30), 0);
		afe_update(afe, AFE_DAC_CON1, GENMASK(15, 8) | BIT(24),
			   (fs << 12) | (fs << 8));
		afe_update(afe, AFE_ASRC_CON13, BIT(16), 0);
		writel(0xdc8000, afe->base + AFE_ASRC_CON14);
		writel(0xa00000, afe->base + AFE_ASRC_CON15);
		writel(0x075987, afe->base + AFE_ASRC_CON16);
		writel(0x001fbd, afe->base + AFE_ASRC_CON17);
		writel(0x001b00, afe->base + AFE_ASRC_CON20);
		writel(lower_32_bits(s->dma_addr), afe->base + AFE_AWB_BASE);
		writel(lower_32_bits(s->dma_addr + s->dma_bytes - 1),
		       afe->base + AFE_AWB_END);
		afe_update(afe, IRQ_MCU_CON, 0xf << 8, fs << 8);
		writel(s->period_frames, afe->base + IRQ_MCU_CNT2);
	} else {
		afe_update(afe, AUDIO_TOP_CON0, ADC_PDN, 0);
		switch (s->rate) {
		case 16000:
			src = 1;
			break;
		case 32000:
			src = 2;
			break;
		case 48000:
			src = 3;
			break;
		default:
			src = 0;
			break;
		}
		afe_update(afe, ADDA_TOP_CON0, BIT(0), 0);
		afe_update(afe, ADDA_UL_SRC0, 0x001e0000,
			   (src << 19) | (src << 17));
		writel(0x0bf87201, afe->base + ADDA_NEWIF_CFG0);
		afe_update(afe, ADDA_NEWIF_CFG1, 0xc00,
			   (src < 3 ? 1 : 3) << 10);
		afe_update(afe, AFE_DAC_CON1, (0xf << 16) | BIT(27),
			   (fs << 16) | (s->channels == 1 ? BIT(27) : 0));
		writel(lower_32_bits(s->dma_addr), afe->base + AFE_VUL_BASE);
		writel(lower_32_bits(s->dma_addr + s->dma_bytes - 1),
		       afe->base + AFE_VUL_END);
		afe_update(afe, IRQ_MCU_CON, 0xf << 8, fs << 8);
		writel(s->period_frames, afe->base + IRQ_MCU_CNT2);
	}
}

static void mt6580_start(struct mt6580_afe *afe, int direction)
{
	/* ADDA and AFE are shared by the two independent memory interfaces. */
	afe_update(afe, AFE_DAC_CON0, BIT(0), BIT(0));
	afe_update(afe, ADDA_UL_DL_CON0, BIT(0), BIT(0));
	if (direction == PLAYBACK) {
		afe_update(afe, AUDIO_TOP_CON0, DAC_PDN, 0);
		afe_update(afe, AFE_CONN1, BIT(21), BIT(21));
		afe_update(afe, AFE_CONN2, BIT(6), BIT(6));
		afe_update(afe, ADDA_DL_SRC0, BIT(0), BIT(0));
		afe_update(afe, AFE_I2S_CON1, BIT(0), BIT(0));
		afe_update(afe, FPGA_CFG1, BIT(4), 0);
		writel(BIT(0), afe->base + IRQ_MCU_CLR);
		afe_update(afe, IRQ_MCU_CON, BIT(0), BIT(0));
		afe_update(afe, AFE_DAC_CON0, BIT(1), BIT(1));
	} else if (afe->stream[CAPTURE].fm) {
		/* I00/I01 (I2S input) feed O05/O06 (AWB capture). */
		afe_update(afe, AUDIO_TOP_CON0, FM_I2S_PDN, 0);
		afe_update(afe, AFE_CONN2, FM_AWB_CHANNELS, FM_AWB_CHANNELS);
		afe_update(afe, AFE_ASRC_CON0, FM_SRC_ENABLE, FM_SRC_ENABLE);
		afe_update(afe, AFE_I2S_CON, BIT(0), BIT(0));
		writel(BIT(1), afe->base + IRQ_MCU_CLR);
		afe_update(afe, IRQ_MCU_CON, BIT(1), BIT(1));
		afe_update(afe, AFE_DAC_CON0, BIT(6), BIT(6));
	} else {
		afe_update(afe, AUDIO_TOP_CON0, ADC_PDN, 0);
		afe_update(afe, AFE_CONN3, BIT(0) | BIT(3), BIT(0) | BIT(3));
		afe_update(afe, ADDA_UL_SRC0, BIT(0), BIT(0));
		writel(BIT(1), afe->base + IRQ_MCU_CLR);
		afe_update(afe, IRQ_MCU_CON, BIT(1), BIT(1));
		afe_update(afe, AFE_DAC_CON0, BIT(3), BIT(3));
	}
}

static void mt6580_stop(struct mt6580_afe *afe, int direction)
{
	if (direction == PLAYBACK) {
		afe_update(afe, IRQ_MCU_CON, BIT(0), 0);
		afe_update(afe, AFE_DAC_CON0, BIT(1), 0);
		writel(BIT(0), afe->base + IRQ_MCU_CLR);
		afe_update(afe, AFE_CONN1, BIT(21), 0);
		afe_update(afe, AFE_CONN2, BIT(6), 0);
		afe_update(afe, ADDA_DL_SRC0, BIT(0), 0);
		afe_update(afe, AFE_I2S_CON1, BIT(0), 0);
		afe_update(afe, FPGA_CFG1, BIT(4), BIT(4));
		afe_update(afe, AUDIO_TOP_CON0, DAC_PDN, DAC_PDN);
	} else if (afe->stream[CAPTURE].fm) {
		afe_update(afe, IRQ_MCU_CON, BIT(1), 0);
		afe_update(afe, AFE_DAC_CON0, BIT(6), 0);
		writel(BIT(1), afe->base + IRQ_MCU_CLR);
		afe_update(afe, AFE_I2S_CON, BIT(0), 0);
		afe_update(afe, AFE_ASRC_CON0, FM_SRC_ENABLE, 0);
		afe_update(afe, AUDIO_TOP_CON0, FM_I2S_PDN, FM_I2S_PDN);
		afe_update(afe, AFE_CONN2, FM_AWB_CHANNELS, 0);
	} else {
		afe_update(afe, IRQ_MCU_CON, BIT(1), 0);
		afe_update(afe, AFE_DAC_CON0, BIT(3), 0);
		writel(BIT(1), afe->base + IRQ_MCU_CLR);
		afe_update(afe, AFE_CONN3, BIT(0) | BIT(3), 0);
		afe_update(afe, ADDA_UL_SRC0, BIT(0), 0);
		afe_update(afe, AUDIO_TOP_CON0, ADC_PDN, ADC_PDN);
	}
	if (!afe->stream[!direction].running) {
		afe_update(afe, ADDA_UL_DL_CON0, BIT(0), 0);
		afe_update(afe, AFE_DAC_CON0, BIT(0), 0);
	}
}

static irqreturn_t mt6580_irq(int irq, void *data)
{
	struct mt6580_afe *afe = data;
	struct snd_pcm_substream *substream[2] = {};
	unsigned long flags;
	u32 status;
	int i;

	spin_lock_irqsave(&afe->lock, flags);
	if (!afe->powered) {
		spin_unlock_irqrestore(&afe->lock, flags);
		return IRQ_NONE;
	}
	status = readl(afe->base + IRQ_MCU_STATUS) & 3;
	if (status) {
		writel(status, afe->base + IRQ_MCU_CLR);
		for (i = 0; i < 2; i++)
			if ((status & BIT(i)) && afe->stream[i].running)
				substream[i] = afe->stream[i].substream;
	}
	spin_unlock_irqrestore(&afe->lock, flags);
	for (i = 0; i < 2; i++)
		if (substream[i])
			snd_pcm_period_elapsed(substream[i]);
	return status ? IRQ_HANDLED : IRQ_NONE;
}

static int mt6580_startup(struct snd_pcm_substream *substream,
			 struct snd_soc_dai *dai)
{
	struct mt6580_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt6580_stream *s = &afe->stream[substream->stream];
	bool fm = dai->driver->id == MT6572_FM_DAI;
	unsigned long flags;
	int ret;

	ret = snd_soc_set_runtime_hwparams(substream, &mt6580_pcm_hardware);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_list(substream->runtime, 0,
			SNDRV_PCM_HW_PARAM_RATE,
			fm ? &fm_rate_constraint : &rate_constraints[substream->stream]);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_step(substream->runtime, 0,
					SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 64);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_step(substream->runtime, 0,
					SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 64);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_integer(substream->runtime,
					   SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;
	if (substream->stream == CAPTURE) {
		ret = snd_pcm_hw_constraint_minmax(substream->runtime,
				SNDRV_PCM_HW_PARAM_PERIODS, 3, 256);
		if (ret < 0)
			return ret;
	}
	ret = pm_runtime_resume_and_get(afe->dev);
	if (ret < 0)
		return ret;
	spin_lock_irqsave(&afe->lock, flags);
	/* VUL and AWB share the IRQ2 period counter. */
	if (s->substream) {
		spin_unlock_irqrestore(&afe->lock, flags);
		pm_runtime_put(afe->dev);
		return -EBUSY;
	}
	s->substream = substream;
	s->fm = fm;
	spin_unlock_irqrestore(&afe->lock, flags);
	return 0;
}

static void mt6580_shutdown(struct snd_pcm_substream *substream,
			   struct snd_soc_dai *dai)
{
	struct mt6580_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt6580_stream *s = &afe->stream[substream->stream];
	unsigned long flags;

	spin_lock_irqsave(&afe->lock, flags);
	if (afe->powered)
		mt6580_stop(afe, substream->stream);
	s->running = false;
	s->configured = false;
	s->substream = NULL;
	s->fm = false;
	spin_unlock_irqrestore(&afe->lock, flags);
	synchronize_irq(afe->irq);
	pm_runtime_put(afe->dev);
}

static int mt6580_hw_params(struct snd_pcm_substream *substream,
			    struct snd_pcm_hw_params *params,
			    struct snd_soc_dai *dai)
{
	struct mt6580_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt6580_stream *s = &afe->stream[substream->stream];
	unsigned long flags;

	if (params_format(params) != SNDRV_PCM_FORMAT_S16_LE ||
	    mt6580_fs(params_rate(params)) < 0 ||
	    params_channels(params) < 1 || params_channels(params) > 2 ||
	    params_buffer_bytes(params) > PCM_BUFFER_MAX ||
	    params_buffer_bytes(params) % 64 || params_period_bytes(params) % 64 ||
	    upper_32_bits(substream->runtime->dma_addr + params_buffer_bytes(params) - 1))
		return -EINVAL;
	if (dai->driver->id == MT6572_FM_DAI) {
		if (params_rate(params) != FM_CAPTURE_RATE || params_channels(params) != 2)
			return -EINVAL;
	} else if (substream->stream == CAPTURE &&
	    params_rate(params) != 8000 && params_rate(params) != 16000 &&
	    params_rate(params) != 32000 && params_rate(params) != 48000) {
		return -EINVAL;
	}

	spin_lock_irqsave(&afe->lock, flags);
	if (s->running) {
		spin_unlock_irqrestore(&afe->lock, flags);
		return -EBUSY;
	}
	s->dma_addr = substream->runtime->dma_addr;
	s->dma_bytes = params_buffer_bytes(params);
	s->rate = params_rate(params);
	s->channels = params_channels(params);
	s->period_frames = params_period_size(params);
	s->configured = true;
	mt6580_configure(afe, substream->stream);
	spin_unlock_irqrestore(&afe->lock, flags);
	return 0;
}

static int mt6580_hw_free(struct snd_pcm_substream *substream,
			 struct snd_soc_dai *dai)
{
	struct mt6580_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt6580_stream *s = &afe->stream[substream->stream];
	unsigned long flags;

	spin_lock_irqsave(&afe->lock, flags);
	if (afe->powered)
		mt6580_stop(afe, substream->stream);
	s->running = false;
	s->configured = false;
	spin_unlock_irqrestore(&afe->lock, flags);
	synchronize_irq(afe->irq);
	return 0;
}

static int mt6580_prepare(struct snd_pcm_substream *substream,
			 struct snd_soc_dai *dai)
{
	struct mt6580_afe *afe = snd_soc_dai_get_drvdata(dai);
	unsigned long flags;

	spin_lock_irqsave(&afe->lock, flags);
	if (!afe->powered || !afe->stream[substream->stream].configured) {
		spin_unlock_irqrestore(&afe->lock, flags);
		return -EINVAL;
	}
	mt6580_configure(afe, substream->stream);
	spin_unlock_irqrestore(&afe->lock, flags);
	return 0;
}

static int mt6580_trigger(struct snd_pcm_substream *substream, int cmd,
			 struct snd_soc_dai *dai)
{
	struct mt6580_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt6580_stream *s = &afe->stream[substream->stream];
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&afe->lock, flags);
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		if (!afe->powered || !s->configured) {
			ret = -EINVAL;
			break;
		}
		if (!s->running) {
			mt6580_start(afe, substream->stream);
			s->running = true;
		}
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		if (afe->powered)
			mt6580_stop(afe, substream->stream);
		s->running = false;
		break;
	default:
		ret = -EINVAL;
	}
	spin_unlock_irqrestore(&afe->lock, flags);
	return ret;
}

static snd_pcm_uframes_t mt6580_pointer(struct snd_soc_component *component,
				       struct snd_pcm_substream *substream)
{
	struct mt6580_afe *afe = snd_soc_component_get_drvdata(component);
	struct mt6580_stream *s = &afe->stream[substream->stream];
	unsigned long flags;
	u32 hwptr, offset = 0;
	unsigned int reg;

	spin_lock_irqsave(&afe->lock, flags);
	if (afe->powered && s->configured) {
		reg = substream->stream == PLAYBACK ? AFE_DL1_CUR :
			s->fm ? AFE_AWB_CUR : AFE_VUL_CUR;
		hwptr = readl(afe->base + reg);
		if (hwptr >= s->dma_addr && hwptr - s->dma_addr < s->dma_bytes)
			offset = hwptr - s->dma_addr;
	}
	spin_unlock_irqrestore(&afe->lock, flags);
	return bytes_to_frames(substream->runtime, offset);
}

static int mt6580_sync_stop(struct snd_soc_component *component,
			    struct snd_pcm_substream *substream)
{
	struct mt6580_afe *afe = snd_soc_component_get_drvdata(component);

	synchronize_irq(afe->irq);
	return 0;
}

static int mt6580_pcm_construct(struct snd_soc_component *component,
				struct snd_soc_pcm_runtime *rtd)
{
	struct mt6580_afe *afe = snd_soc_component_get_drvdata(component);

	return snd_pcm_set_managed_buffer_all(rtd->pcm, SNDRV_DMA_TYPE_DEV,
					      afe->dev, 0, PCM_BUFFER_MAX);
}

static const struct snd_soc_component_driver mt6580_component = {
	.name = "mt6580-afe",
	.pointer = mt6580_pointer,
	.pcm_construct = mt6580_pcm_construct,
	.sync_stop = mt6580_sync_stop,
};

static const struct snd_soc_dai_ops mt6580_dai_ops = {
	.startup = mt6580_startup,
	.shutdown = mt6580_shutdown,
	.hw_params = mt6580_hw_params,
	.hw_free = mt6580_hw_free,
	.prepare = mt6580_prepare,
	.trigger = mt6580_trigger,
};

static struct snd_soc_dai_driver mt6580_dai[] = { {
	.name = "mt6580-adda",
	.playback = {
		.stream_name = "Playback", .channels_min = 1, .channels_max = 2,
		.rates = SNDRV_PCM_RATE_8000_48000 | SNDRV_PCM_RATE_KNOT,
		.rate_min = 8000, .rate_max = 48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.capture = {
		.stream_name = "Capture", .channels_min = 1, .channels_max = 2,
		.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 |
			 SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_48000,
		.rate_min = 8000, .rate_max = 48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops = &mt6580_dai_ops,
}, {
	.id = MT6572_FM_DAI,
	.name = "mt6572-fm",
	.capture = {
		.stream_name = "FM Capture", .channels_min = 2, .channels_max = 2,
		.rates = SNDRV_PCM_RATE_44100,
		.rate_min = FM_CAPTURE_RATE, .rate_max = FM_CAPTURE_RATE,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops = &mt6580_dai_ops,
} };

static int mt6580_runtime_suspend(struct device *dev)
{
	struct mt6580_afe *afe = dev_get_drvdata(dev);
	unsigned long flags;

	spin_lock_irqsave(&afe->lock, flags);
	afe_update(afe, IRQ_MCU_CON, 3, 0);
	afe_update(afe, AFE_DAC_CON0, BIT(0) | BIT(1) | BIT(3), 0);
	if (of_machine_is_compatible("jiabo,z1")) {
		afe_update(afe, AFE_DAC_CON0, BIT(6), 0);
		afe_update(afe, AFE_I2S_CON, BIT(0), 0);
		afe_update(afe, AFE_ASRC_CON0, FM_SRC_ENABLE, 0);
		afe_update(afe, AUDIO_TOP_CON0, FM_I2S_PDN, FM_I2S_PDN);
	}
	afe_update(afe, ADDA_DL_SRC0, BIT(0), 0);
	afe_update(afe, AFE_I2S_CON1, BIT(0), 0);
	afe_update(afe, ADDA_UL_SRC0, BIT(0), 0);
	afe_update(afe, ADDA_UL_DL_CON0, BIT(0), 0);
	writel(3, afe->base + IRQ_MCU_CLR);
	afe_update(afe, AUDIO_TOP_CON0, AFE_PDN | ADC_PDN | DAC_PDN,
		   AFE_PDN | ADC_PDN | DAC_PDN);
	afe->powered = false;
	spin_unlock_irqrestore(&afe->lock, flags);
	synchronize_irq(afe->irq);
	clk_disable_unprepare(afe->audio_clk);
	return 0;
}

static int mt6580_runtime_resume(struct device *dev)
{
	struct mt6580_afe *afe = dev_get_drvdata(dev);
	unsigned long flags;
	int i, ret;

	ret = clk_prepare_enable(afe->audio_clk);
	if (ret)
		return ret;
	spin_lock_irqsave(&afe->lock, flags);
	afe_update(afe, AUDIO_TOP_CON0, AFE_PDN | ADC_PDN | DAC_PDN, 0);
	afe_update(afe, AUDIO_TOP_CON0, 0x60004000, 0x60004000);
	afe_update(afe, ADDA_NEWIF_CFG0, BIT(27), BIT(27));
	afe_update(afe, IRQ_MCU_CON, 3, 0);
	writel(3, afe->base + IRQ_MCU_CLR);
	for (i = 0; i < 2; i++)
		if (afe->stream[i].configured)
			mt6580_configure(afe, i);
	for (i = 0; i < 2; i++)
		if (afe->stream[i].running)
			mt6580_start(afe, i);
	afe->powered = true;
	spin_unlock_irqrestore(&afe->lock, flags);
	return 0;
}

static void mt6580_pm_disable(void *data)
{
	struct device *dev = data;

	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		mt6580_runtime_suspend(dev);
}

static int mt6580_afe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6580_afe *afe;
	int ret;

	afe = devm_kzalloc(dev, sizeof(*afe), GFP_KERNEL);
	if (!afe)
		return -ENOMEM;
	afe->dev = dev;
	spin_lock_init(&afe->lock);
	platform_set_drvdata(pdev, afe);
	afe->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(afe->base))
		return PTR_ERR(afe->base);
	afe->audio_clk = devm_clk_get(dev, "audio");
	if (IS_ERR(afe->audio_clk))
		return dev_err_probe(dev, PTR_ERR(afe->audio_clk), "audio clock\n");
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	afe->irq = platform_get_irq(pdev, 0);
	if (afe->irq < 0)
		return afe->irq;
	ret = devm_request_irq(dev, afe->irq, mt6580_irq, 0, dev_name(dev), afe);
	if (ret)
		return dev_err_probe(dev, ret, "audio IRQ\n");

	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	ret = devm_add_action_or_reset(dev, mt6580_pm_disable, dev);
	if (ret)
		return ret;
	/* Reset inherited DMA/IRQ enables while the source clock is accessible. */
	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return ret;
	pm_runtime_put_sync_suspend(dev);
	return devm_snd_soc_register_component(dev, &mt6580_component,
					       mt6580_dai,
					       of_machine_is_compatible("jiabo,z1") ?
					       ARRAY_SIZE(mt6580_dai) : 1);
}

static const struct dev_pm_ops mt6580_pm_ops = {
	RUNTIME_PM_OPS(mt6580_runtime_suspend, mt6580_runtime_resume, NULL)
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
};

static const struct of_device_id mt6580_afe_of_match[] = {
	{ .compatible = "mediatek,mt6572-afe" },
	{ .compatible = "mediatek,mt6580-afe" },
	{}
};
MODULE_DEVICE_TABLE(of, mt6580_afe_of_match);

static struct platform_driver mt6580_afe_driver = {
	.probe = mt6580_afe_probe,
	.driver = {
		.name = "mt6580-afe",
		.of_match_table = mt6580_afe_of_match,
		.pm = &mt6580_pm_ops,
	},
};
module_platform_driver(mt6580_afe_driver);

MODULE_DESCRIPTION("MediaTek MT6572/MT6580 internal ADDA AFE");
MODULE_AUTHOR("A1260 kernel contributors");
MODULE_LICENSE("GPL");
