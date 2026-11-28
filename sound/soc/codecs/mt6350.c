// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6323/MT6350 analogue codec and PMIC audio interface.
 *
 * Power sequences follow the MT6580 BSP and the A1260 shipping kernel.
 * The AFE owns the AP-side interface; this driver owns only PMIC registers.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/mfd/mt6323/registers.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#define MT6350_SPK_CON0		0x0052
#define MT6350_SPK_CON1		0x0054
#define MT6350_SPK_CON2		0x0056
#define MT6350_SPK_CON9		0x0064
#define MT6350_SPK_CON12		0x006a
#define MT6350_CKPDN1_SET	0x010a
#define MT6350_CKPDN1_CLR	0x010c
#define MT6350_RST_SET		0x0116
#define MT6350_RST_CLR		0x0118
#define MT6350_AUDTOP_CON0	0x0700
#define MT6350_AUDTOP_CON1	0x0702
#define MT6350_AUDTOP_CON2	0x0704
#define MT6350_AUDTOP_CON3	0x0706
#define MT6350_AUDTOP_CON4	0x0708
#define MT6350_AUDTOP_CON5	0x070a
#define MT6350_AUDTOP_CON6	0x070c
#define MT6350_AUDTOP_CON7	0x070e
#define MT6350_AUDTOP_CON8	0x0710
#define MT6350_AFE_CON0		0x4000
#define MT6350_AFE_CON1		0x4002
#define MT6350_AFE_CON3		0x4006
#define MT6350_AFE_CON4		0x4008
#define MT6350_AFE_CON10		0x4014
#define MT6350_AFE_CON11		0x4016
#define MT6350_NEWIF_CFG0	0x4024
#define MT6350_NEWIF_CFG2	0x4028
#define MT6350_GPIO_DINV1	0xc060

enum mt6350_output {
	MT6350_OUTPUT_OFF,
	MT6350_OUTPUT_SPEAKER,
	MT6350_OUTPUT_HEADPHONE,
};

enum mt6350_volume_id {
	MT6350_VOLUME_SPEAKER,
	MT6350_VOLUME_HEADPHONE,
	MT6350_VOLUME_CAPTURE,
};

struct mt6350_priv {
	struct device *dev;
	struct regmap *regmap;
	struct clk *audio_buffer;
	struct mutex lock;
	unsigned int dl_rate;
	unsigned int ul_rate;
	unsigned int spk_gain;
	unsigned int hp_gain[2];
	unsigned int mic_gain[2];
	unsigned int mic_source;
	enum mt6350_output output;
	bool clock_on;
	bool dac_on;
	bool adc_on;
	bool is_mt6323;
};

struct mt6350_step {
	u16 reg;
	u16 mask;
	u16 val;
	u16 delay_us;
};

/* SET/CLR aliases must be written directly, never read/modify/written. */
static int mt6350_update(struct mt6350_priv *priv, unsigned int reg,
			 unsigned int mask, unsigned int val)
{
	switch (reg) {
	case MT6350_CKPDN1_SET:
	case MT6350_CKPDN1_CLR:
	case MT6350_RST_SET:
	case MT6350_RST_CLR:
		return regmap_write(priv->regmap, reg, val & mask);
	default:
		return regmap_update_bits(priv->regmap, reg, mask, val);
	}
}

static int mt6350_sequence(struct mt6350_priv *priv,
			   const struct mt6350_step *steps, unsigned int count)
{
	unsigned int i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = mt6350_update(priv, steps[i].reg, steps[i].mask,
				    steps[i].val);
		if (ret)
			return ret;
		if (steps[i].delay_us)
			usleep_range(steps[i].delay_us, steps[i].delay_us + 500);
	}
	return 0;
}

/* Shutdown must attempt every write even after a failed PMIC transaction. */
static int mt6350_shutdown_sequence(struct mt6350_priv *priv,
				    const struct mt6350_step *steps,
				    unsigned int count)
{
	unsigned int i;
	int ret, first_error = 0;

	for (i = 0; i < count; i++) {
		ret = mt6350_update(priv, steps[i].reg, steps[i].mask,
				    steps[i].val);
		if (ret && !first_error)
			first_error = ret;
	}
	return first_error;
}

/* PMIC configuration is latched by inverting the corresponding status bit. */
static int mt6350_latch(struct mt6350_priv *priv, unsigned int bit)
{
	unsigned int val;
	int ret;

	ret = regmap_read(priv->regmap, MT6350_AFE_CON11, &val);
	if (ret)
		return ret;
	return mt6350_update(priv, MT6350_AFE_CON11, BIT(bit + 8),
			      (val & BIT(bit)) ? 0 : BIT(bit + 8));
}

static int mt6350_dl_codes(unsigned int rate, unsigned int *newif,
			    unsigned int *src)
{
	static const unsigned int rates[] = {
		8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000,
	};
	static const unsigned int codes[] = { 0, 1, 2, 4, 5, 6, 8, 9, 10 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rates); i++) {
		if (rate == rates[i]) {
			*newif = i;
			*src = codes[i];
			return 0;
		}
	}
	return -EINVAL;
}

static int mt6350_reference_enable(struct mt6350_priv *priv)
{
	if (priv->is_mt6323)
		return regmap_set_bits(priv->regmap, MT6323_TOP_CKPDN0, BIT(0));

	return clk_prepare_enable(priv->audio_buffer);
}

static int mt6350_reference_disable(struct mt6350_priv *priv)
{
	if (priv->is_mt6323)
		return regmap_clear_bits(priv->regmap, MT6323_TOP_CKPDN0, BIT(0));

	clk_disable_unprepare(priv->audio_buffer);
	return 0;
}

static int mt6350_clock_event(struct snd_soc_dapm_widget *w,
			      struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct mt6350_priv *priv = snd_soc_component_get_drvdata(component);
	int ret, err;

	mutex_lock(&priv->lock);
	if (event == SND_SOC_DAPM_PRE_PMU) {
		ret = mt6350_reference_enable(priv);
		if (ret)
			goto out;
		ret = mt6350_update(priv, MT6350_CKPDN1_CLR, BIT(8), BIT(8));
		if (ret)
			mt6350_reference_disable(priv);
		else
			priv->clock_on = true;
	} else if (priv->clock_on) {
		ret = mt6350_update(priv, MT6350_CKPDN1_SET, BIT(8), BIT(8));
		err = mt6350_reference_disable(priv);
		if (!ret)
			ret = err;
		priv->clock_on = false;
	} else {
		ret = 0;
	}
 out:
	mutex_unlock(&priv->lock);
	return ret;
}

static int mt6350_dac_event(struct snd_soc_dapm_widget *w,
			    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct mt6350_priv *priv = snd_soc_component_get_drvdata(component);
	unsigned int newif, src;
	int ret;

	mutex_lock(&priv->lock);
	if (event == SND_SOC_DAPM_PRE_PMU) {
		ret = mt6350_dl_codes(priv->dl_rate, &newif, &src);
		if (ret)
			goto out;
		ret = mt6350_update(priv, MT6350_NEWIF_CFG0, 0xffff,
				    (newif << 12) | 0x0330);
		if (ret)
			goto out;
		ret = mt6350_update(priv, MT6350_AFE_CON1, 0x000f, src);
		if (ret)
			goto out;
		ret = mt6350_latch(priv, 0);
		if (ret)
			goto out;
		if (!priv->is_mt6323) {
			ret = mt6350_update(priv, MT6350_GPIO_DINV1, BIT(7), BIT(7));
			if (ret)
				goto out;
		}
		ret = mt6350_update(priv, MT6350_AFE_CON0, BIT(0), BIT(0));
		if (!ret)
			priv->dac_on = true;
	} else {
		ret = mt6350_update(priv, MT6350_AFE_CON0, BIT(0), 0);
		if (!ret)
			ret = mt6350_latch(priv, 0);
		priv->dac_on = false;
	}
 out:
	mutex_unlock(&priv->lock);
	return ret;
}

static int mt6350_speaker_off(struct mt6350_priv *priv)
{
	static const struct mt6350_step steps[] = {
		{ MT6350_SPK_CON0, 0xffff, 0x0004 },
		{ MT6350_SPK_CON12, 0xffff, 0x0000 },
		{ MT6350_CKPDN1_SET, 0x000e, 0x000e },
		{ MT6350_AUDTOP_CON7, 0xffff, 0x2500 },
		{ MT6350_AUDTOP_CON7, 0xffff, 0x2400 },
		{ MT6350_AUDTOP_CON4, 0xffff, 0x0000 },
		{ MT6350_AUDTOP_CON6, 0xffff, 0x37e2 },
	};
	int ret, err;

	ret = mt6350_shutdown_sequence(priv, steps, ARRAY_SIZE(steps));
	if (!priv->adc_on) {
		err = mt6350_update(priv, MT6350_AUDTOP_CON0, BIT(12), 0);
		if (!ret)
			ret = err;
	}
	priv->output = MT6350_OUTPUT_OFF;
	return ret;
}

static int mt6350_speaker_on(struct mt6350_priv *priv)
{
	static const struct mt6350_step steps[] = {
		{ MT6350_AUDTOP_CON7, 0xffff, 0x2400 },
		{ MT6350_AUDTOP_CON6, 0xffff, 0xb7f6 },
		{ MT6350_AUDTOP_CON0, 0xf000, 0x7000 },
		{ MT6350_AUDTOP_CON4, 0xffff, 0x0014, 10000 },
		{ MT6350_AUDTOP_CON7, 0xffff, 0x3550 },
		{ MT6350_CKPDN1_CLR, 0x000e, 0x000e },
		{ MT6350_SPK_CON2, 0xffff, 0x0214 },
		{ MT6350_SPK_CON9, 0xffff, 0x2418 },
		{ MT6350_SPK_CON0, 0xffff, 0x3008 },
		{ MT6350_SPK_CON0, 0xffff, 0x3009 },
	};
	unsigned int val;
	int ret;

	ret = mt6350_sequence(priv, steps, ARRAY_SIZE(steps));
	if (ret)
		goto fail;
	ret = regmap_read_poll_timeout(priv->regmap, MT6350_SPK_CON1,
				       val, val & BIT(15), 5000, 50000);
	if (ret) {
		dev_err(priv->dev, "speaker offset trim failed: %d\n", ret);
		goto fail;
	}
	ret = mt6350_update(priv, MT6350_SPK_CON9, 0x0018, 0);
	if (ret)
		goto fail;
	ret = mt6350_update(priv, MT6350_SPK_CON0, 0xffff, 0x3001);
	if (ret)
		goto fail;
	ret = mt6350_update(priv, MT6350_SPK_CON12, 0xffff, 0x0a00);
	if (ret)
		goto fail;
	for (val = 0x3560; val <= 0x35b0; val += 0x10) {
		ret = mt6350_update(priv, MT6350_AUDTOP_CON7, 0xffff, val);
		if (ret)
			goto fail;
		usleep_range(1000, 1500);
	}
	ret = mt6350_update(priv, MT6350_SPK_CON9, 0x0f00,
			    priv->spk_gain << 8);
	if (ret)
		goto fail;
	priv->output = MT6350_OUTPUT_SPEAKER;
	return 0;
 fail:
	mt6350_speaker_off(priv);
	return ret;
}

static int mt6350_headphone_off(struct mt6350_priv *priv)
{
	static const struct mt6350_step steps[] = {
		{ MT6350_AUDTOP_CON5, 0xffff, 0x0014 },
		{ MT6350_AUDTOP_CON6, 0xffff, 0xf7f2 },
		{ MT6350_AUDTOP_CON4, 0xffff, 0x0000 },
		{ MT6350_AUDTOP_CON6, 0xffff, 0x37e2 },
	};
	int ret, err;

	ret = mt6350_shutdown_sequence(priv, steps, ARRAY_SIZE(steps));
	if (!priv->adc_on) {
		err = mt6350_update(priv, MT6350_AUDTOP_CON0, BIT(12), 0);
		if (!ret)
			ret = err;
	}
	priv->output = MT6350_OUTPUT_OFF;
	return ret;
}

static int mt6350_headphone_on(struct mt6350_priv *priv)
{
	static const struct mt6350_step dc_steps[] = {
		{ MT6350_AFE_CON3, 0xffff, 0 },
		{ MT6350_AFE_CON4, 0xffff, 0 },
		{ MT6350_AFE_CON10, BIT(0), BIT(0) },
	};
	static const struct mt6350_step steps[] = {
		{ MT6350_AUDTOP_CON6, 0xffff, 0xf7f2 },
		{ MT6350_AUDTOP_CON0, 0xf000, 0x7000 },
		{ MT6350_AUDTOP_CON5, 0xffff, 0x0014 },
		{ MT6350_AUDTOP_CON4, 0xffff, 0x007c, 10000 },
		{ MT6350_AUDTOP_CON6, 0xffff, 0xf5ba },
		{ MT6350_AUDTOP_CON5, 0xffff, 0x2214 },
	};
	int ret;

	ret = mt6350_sequence(priv, dc_steps, ARRAY_SIZE(dc_steps));
	if (ret)
		goto fail;
	ret = mt6350_latch(priv, 1);
	if (ret)
		goto fail;
	ret = mt6350_sequence(priv, steps, ARRAY_SIZE(steps));
	if (ret)
		goto fail;
	ret = mt6350_update(priv, MT6350_AUDTOP_CON5, 0x7700,
			    (priv->hp_gain[0] << 12) | (priv->hp_gain[1] << 8));
	if (ret)
		goto fail;
	priv->output = MT6350_OUTPUT_HEADPHONE;
	return 0;
 fail:
	mt6350_headphone_off(priv);
	return ret;
}

static int mt6350_output_event(struct snd_soc_dapm_widget *w,
			       struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct mt6350_priv *priv = snd_soc_component_get_drvdata(component);
	enum mt6350_output output = w->shift;
	int ret = 0;

	mutex_lock(&priv->lock);
	if (event == SND_SOC_DAPM_POST_PMU) {
		/* The board must select one endpoint: their bias registers overlap. */
		if (priv->output != MT6350_OUTPUT_OFF && priv->output != output) {
			ret = -EBUSY;
			dev_err(priv->dev, "speaker and headphone routes overlap\n");
		} else if (!priv->dac_on) {
			ret = -EIO;
		} else if (output == MT6350_OUTPUT_SPEAKER) {
			ret = mt6350_speaker_on(priv);
		} else {
			ret = mt6350_headphone_on(priv);
		}
	} else if (priv->output == output) {
		if (output == MT6350_OUTPUT_SPEAKER)
			ret = mt6350_speaker_off(priv);
		else
			ret = mt6350_headphone_off(priv);
	}
	mutex_unlock(&priv->lock);
	return ret;
}

static int mt6350_mic_route(struct mt6350_priv *priv, unsigned int source)
{
	struct mt6350_step steps[] = {
		{ MT6350_AUDTOP_CON3, 0x0300, source ? 0 : 0x0200 },
		{ MT6350_AUDTOP_CON0, 0x000f, source ? 1 : 0 },
		{ MT6350_AUDTOP_CON1, 0x00f0, source ? 0x0010 : 0x0040 },
	};

	return mt6350_sequence(priv, steps, ARRAY_SIZE(steps));
}

static int mt6350_adc_off(struct mt6350_priv *priv)
{
	struct mt6350_step steps[] = {
		{ MT6350_AUDTOP_CON0, 0x0180, 0 },
		{ MT6350_AUDTOP_CON2, 0x0003, 0 },
		{ MT6350_AUDTOP_CON0, 0x7f80, priv->dac_on ? 0x7000 : 0x6000 },
		{ MT6350_AUDTOP_CON2, 0x00ff, 0x00c0 },
		{ MT6350_AUDTOP_CON3, 0x0300, 0 },
		{ MT6350_AUDTOP_CON0, 0x000f, 0x0003 },
		{ MT6350_AUDTOP_CON1, 0x00f0, 0x0020 },
		{ MT6350_AUDTOP_CON8, BIT(3), 0 },
		{ MT6350_AFE_CON0, BIT(1), 0 },
	};

	priv->adc_on = false;
	return mt6350_shutdown_sequence(priv, steps, ARRAY_SIZE(steps));
}

static int mt6350_adc_on(struct mt6350_priv *priv)
{
	struct mt6350_step steps[] = {
		{ MT6350_AUDTOP_CON0, 0x0070, priv->mic_gain[0] << 4 },
		{ MT6350_AUDTOP_CON1, 0x0700, priv->mic_gain[1] << 8 },
		{ MT6350_AUDTOP_CON0, 0x7f80, 0x7800 },
		{ MT6350_AUDTOP_CON2, 0x00ff, 0x00f0 },
	};
	static const struct mt6350_step enable_steps[] = {
		{ MT6350_AUDTOP_CON8, BIT(3), BIT(3) },
		{ MT6350_AUDTOP_CON0, 0x0180, 0x0180 },
		{ MT6350_AUDTOP_CON2, 0x0003, 0x0003 },
	};
	unsigned int code = priv->ul_rate == 48000 ? 3 : 1;
	int ret;

	ret = mt6350_update(priv, MT6350_NEWIF_CFG2, 0xffff, (code << 10) | 0x302f);
	if (ret)
		goto fail;
	ret = mt6350_update(priv, MT6350_AFE_CON1, BIT(4),
			    priv->ul_rate == 48000 ? BIT(4) : 0);
	if (ret)
		goto fail;
	ret = mt6350_latch(priv, 0);
	if (ret)
		goto fail;
	ret = mt6350_update(priv, MT6350_AFE_CON0, BIT(1), BIT(1));
	if (ret)
		goto fail;
	ret = mt6350_sequence(priv, steps, ARRAY_SIZE(steps));
	if (ret)
		goto fail;
	ret = mt6350_mic_route(priv, priv->mic_source);
	if (ret)
		goto fail;
	ret = mt6350_sequence(priv, enable_steps, ARRAY_SIZE(enable_steps));
	if (ret)
		goto fail;
	priv->adc_on = true;
	return 0;
 fail:
	mt6350_adc_off(priv);
	return ret;
}

static int mt6350_adc_event(struct snd_soc_dapm_widget *w,
			    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct mt6350_priv *priv = snd_soc_component_get_drvdata(component);
	int ret;

	mutex_lock(&priv->lock);
	if (event == SND_SOC_DAPM_PRE_PMU)
		ret = mt6350_adc_on(priv);
	else
		ret = mt6350_adc_off(priv);
	mutex_unlock(&priv->lock);
	return ret;
}

static int mt6350_volume_get(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_soc_kcontrol_component(kcontrol);
	struct mt6350_priv *priv = snd_soc_component_get_drvdata(component);
	struct soc_mixer_control *mc = (void *)kcontrol->private_value;

	mutex_lock(&priv->lock);
	switch (mc->reg) {
	case MT6350_VOLUME_SPEAKER:
		ucontrol->value.integer.value[0] = priv->spk_gain;
		break;
	case MT6350_VOLUME_HEADPHONE:
		ucontrol->value.integer.value[0] = priv->hp_gain[0];
		ucontrol->value.integer.value[1] = priv->hp_gain[1];
		break;
	case MT6350_VOLUME_CAPTURE:
		ucontrol->value.integer.value[0] = priv->mic_gain[0];
		ucontrol->value.integer.value[1] = priv->mic_gain[1];
		break;
	}
	mutex_unlock(&priv->lock);
	return 0;
}

static int mt6350_volume_put(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_soc_kcontrol_component(kcontrol);
	struct mt6350_priv *priv = snd_soc_component_get_drvdata(component);
	struct soc_mixer_control *mc = (void *)kcontrol->private_value;
	long left = ucontrol->value.integer.value[0];
	long right = ucontrol->value.integer.value[1];
	int ret = 0, change;

	if (left < 0 || left > mc->max ||
	    (mc->reg != MT6350_VOLUME_SPEAKER && (right < 0 || right > mc->max)))
		return -EINVAL;
	mutex_lock(&priv->lock);
	switch (mc->reg) {
	case MT6350_VOLUME_SPEAKER:
		change = priv->spk_gain != left;
		if (change && priv->output == MT6350_OUTPUT_SPEAKER)
			ret = mt6350_update(priv, MT6350_SPK_CON9, 0x0f00, left << 8);
		if (!ret)
			priv->spk_gain = left;
		break;
	case MT6350_VOLUME_HEADPHONE:
		change = priv->hp_gain[0] != left || priv->hp_gain[1] != right;
		if (change && priv->output == MT6350_OUTPUT_HEADPHONE)
			ret = mt6350_update(priv, MT6350_AUDTOP_CON5, 0x7700,
					    (left << 12) | (right << 8));
		if (!ret) {
			priv->hp_gain[0] = left;
			priv->hp_gain[1] = right;
		}
		break;
	case MT6350_VOLUME_CAPTURE:
		change = priv->mic_gain[0] != left || priv->mic_gain[1] != right;
		if (change && priv->adc_on) {
			ret = mt6350_update(priv, MT6350_AUDTOP_CON0, 0x0070, left << 4);
			if (!ret)
				ret = mt6350_update(priv, MT6350_AUDTOP_CON1, 0x0700, right << 8);
		}
		if (!ret) {
			priv->mic_gain[0] = left;
			priv->mic_gain[1] = right;
		}
		break;
	default:
		change = 0;
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&priv->lock);
	return ret ? ret : change;
}

static const DECLARE_TLV_DB_RANGE(mt6350_spk_tlv,
	0, 0, TLV_DB_SCALE_ITEM(TLV_DB_GAIN_MUTE, 0, 1),
	1, 1, TLV_DB_SCALE_ITEM(0, 0, 0),
	2, 11, TLV_DB_SCALE_ITEM(400, 100, 0)
);
static const DECLARE_TLV_DB_SCALE(mt6350_hp_tlv, -500, 200, 0);
static const DECLARE_TLV_DB_SCALE(mt6350_capture_tlv, -600, 600, 0);

static const struct snd_kcontrol_new mt6350_speaker_volume[] = {
	SOC_SINGLE_EXT_TLV("Master Playback Volume", MT6350_VOLUME_SPEAKER,
		0, 11, 0, mt6350_volume_get, mt6350_volume_put, mt6350_spk_tlv),
};

static const struct snd_kcontrol_new mt6350_controls[] = {
	SOC_DOUBLE_EXT_TLV("Headphone Playback Volume", MT6350_VOLUME_HEADPHONE,
		0, 1, 7, 0, mt6350_volume_get, mt6350_volume_put, mt6350_hp_tlv),
	SOC_DOUBLE_EXT_TLV("Capture Volume", MT6350_VOLUME_CAPTURE,
		0, 1, 5, 0, mt6350_volume_get, mt6350_volume_put, mt6350_capture_tlv),
};

static const struct snd_kcontrol_new mt6350_master_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0);
static const struct snd_kcontrol_new mt6350_capture_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0);
static const struct snd_kcontrol_new mt6323_master_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 1);
static const struct snd_kcontrol_new mt6323_capture_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 1);

static const char * const mt6350_mic_sources[] = { "Main Mic", "Headset Mic" };
static SOC_ENUM_SINGLE_DECL(mt6350_mic_enum, SND_SOC_NOPM, 0, mt6350_mic_sources);

static int mt6350_mic_source_put(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_soc_dapm_kcontrol_to_component(kcontrol);
	struct mt6350_priv *priv = snd_soc_component_get_drvdata(component);
	unsigned int source = ucontrol->value.enumerated.item[0];
	int ret = 0;

	if (source >= ARRAY_SIZE(mt6350_mic_sources))
		return -EINVAL;
	mutex_lock(&priv->lock);
	if (priv->adc_on && priv->mic_source != source)
		ret = mt6350_mic_route(priv, source);
	if (!ret)
		priv->mic_source = source;
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;
	return snd_soc_dapm_put_enum_double(kcontrol, ucontrol);
}

static const struct snd_kcontrol_new mt6350_capture_source =
	SOC_DAPM_ENUM_EXT("Capture Source", mt6350_mic_enum,
			  snd_soc_dapm_get_enum_double, mt6350_mic_source_put);

static const struct snd_soc_dapm_widget mt6350_widgets[] = {
	SND_SOC_DAPM_SUPPLY("PMIC Audio Clock", SND_SOC_NOPM, 0, 0,
		mt6350_clock_event, SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_DAC_E("DAC", "Playback", SND_SOC_NOPM, 0, 0,
		mt6350_dac_event, SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SWITCH("Master Playback", SND_SOC_NOPM, 0, 0,
		&mt6350_master_switch),
	SND_SOC_DAPM_PGA_E("Speaker Driver", SND_SOC_NOPM,
		MT6350_OUTPUT_SPEAKER, 0, NULL, 0, mt6350_output_event,
		SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_PGA_E("Headphone Driver", SND_SOC_NOPM,
		MT6350_OUTPUT_HEADPHONE, 0, NULL, 0, mt6350_output_event,
		SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("SPK"),
	SND_SOC_DAPM_OUTPUT("HPL"),
	SND_SOC_DAPM_OUTPUT("HPR"),
	SND_SOC_DAPM_INPUT("AIN1"),
	SND_SOC_DAPM_INPUT("AIN2"),
	SND_SOC_DAPM_MUX("Capture Source", SND_SOC_NOPM, 0, 0,
		&mt6350_capture_source),
	SND_SOC_DAPM_SWITCH("Capture", SND_SOC_NOPM, 0, 0,
		&mt6350_capture_switch),
	SND_SOC_DAPM_ADC_E("ADC", "Capture", SND_SOC_NOPM, 0, 0,
		mt6350_adc_event, SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
};

static const struct snd_soc_dapm_route mt6350_routes[] = {
	{ "DAC", NULL, "PMIC Audio Clock" },
	{ "Master Playback", "Switch", "DAC" },
	{ "Speaker Driver", NULL, "Master Playback" },
	{ "Headphone Driver", NULL, "Master Playback" },
	{ "SPK", NULL, "Speaker Driver" },
	{ "HPL", NULL, "Headphone Driver" },
	{ "HPR", NULL, "Headphone Driver" },
	{ "Capture Source", "Main Mic", "AIN1" },
	{ "Capture Source", "Headset Mic", "AIN2" },
	{ "Capture", "Switch", "Capture Source" },
	{ "ADC", NULL, "Capture" },
	{ "ADC", NULL, "PMIC Audio Clock" },
};

static int mt6350_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	struct mt6350_priv *priv = snd_soc_component_get_drvdata(dai->component);
	unsigned int rate = params_rate(params), newif, src;
	int ret = 0;

	mutex_lock(&priv->lock);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		ret = mt6350_dl_codes(rate, &newif, &src);
		if (!ret && priv->dac_on && rate != priv->dl_rate)
			ret = -EBUSY;
		if (!ret)
			priv->dl_rate = rate;
	} else {
		if (rate != 8000 && rate != 16000 && rate != 32000 && rate != 48000)
			ret = -EINVAL;
		if (!ret && priv->adc_on && rate != priv->ul_rate)
			ret = -EBUSY;
		if (!ret)
			priv->ul_rate = rate;
	}
	mutex_unlock(&priv->lock);
	return ret;
}

static const struct snd_soc_dai_ops mt6350_dai_ops = {
	.hw_params = mt6350_hw_params,
};

static struct snd_soc_dai_driver mt6350_dai = {
	.name = "mt6350-hifi",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_8000_48000 | SNDRV_PCM_RATE_12000 |
			 SNDRV_PCM_RATE_24000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.capture = {
		.stream_name = "Capture",
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 |
			 SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops = &mt6350_dai_ops,
};

static int mt6350_component_probe(struct snd_soc_component *component)
{
	struct mt6350_priv *priv = snd_soc_component_get_drvdata(component);
	static const struct mt6350_step init[] = {
		{ MT6350_RST_SET, BIT(2), BIT(2) },
		{ MT6350_RST_CLR, BIT(2), BIT(2) },
		{ MT6350_AUDTOP_CON0, 0x000f, 0x0002 },
		{ MT6350_AUDTOP_CON1, 0x00f0, 0x0020 },
		{ MT6350_AUDTOP_CON5, 0xffff, 0x1114 },
		{ MT6350_AUDTOP_CON6, 0xffff, 0x37a2 },
		{ MT6350_AUDTOP_CON6, 0xffff, 0x37e2 },
	};
	int ret, err;

	snd_soc_component_init_regmap(component, priv->regmap);
	if (!priv->is_mt6323) {
		ret = snd_soc_add_component_controls(component, mt6350_speaker_volume,
						     ARRAY_SIZE(mt6350_speaker_volume));
		if (ret)
			return ret;
	}
	ret = mt6350_reference_enable(priv);
	if (ret)
		return ret;
	/* Like the shipping probe, retain the inherited PMIC digital gate.
	 * Stream DAPM owns its first balanced on/off transaction.
	 */
	ret = mt6350_sequence(priv, init, ARRAY_SIZE(init));
	if (!ret && !priv->is_mt6323)
		ret = mt6350_update(priv, MT6350_GPIO_DINV1, BIT(7), BIT(7));
	err = mt6350_reference_disable(priv);
	return ret ? ret : err;
}

static const struct snd_soc_component_driver mt6350_component = {
	.probe = mt6350_component_probe,
	.controls = mt6350_controls,
	.num_controls = ARRAY_SIZE(mt6350_controls),
	.dapm_widgets = mt6350_widgets,
	.num_dapm_widgets = ARRAY_SIZE(mt6350_widgets),
	.dapm_routes = mt6350_routes,
	.num_dapm_routes = ARRAY_SIZE(mt6350_routes),
	.endianness = 1,
};

static int mt6350_probe(struct platform_device *pdev)
{
	struct mt6397_chip *chip = dev_get_drvdata(pdev->dev.parent);
	const struct snd_soc_component_driver *driver = &mt6350_component;
	struct mt6350_priv *priv;

	if (!chip || !chip->regmap)
		return -ENODEV;
	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->dev = &pdev->dev;
	priv->regmap = chip->regmap;
	priv->is_mt6323 = of_device_is_compatible(pdev->dev.of_node,
						"mediatek,mt6323-codec");
	if (priv->is_mt6323) {
		struct snd_soc_component_driver *mt6323;
		struct snd_soc_dapm_widget *widgets;
		unsigned int i;

		mt6323 = devm_kmemdup(&pdev->dev, driver, sizeof(*driver), GFP_KERNEL);
		widgets = devm_kmemdup(&pdev->dev, mt6350_widgets, sizeof(mt6350_widgets), GFP_KERNEL);
		if (!mt6323 || !widgets)
			return -ENOMEM;

		/* The standard HAL expects playback and capture unmuted at boot. */
		for (i = 0; i < ARRAY_SIZE(mt6350_widgets); i++) {
			if (widgets[i].kcontrol_news == &mt6350_master_switch)
				widgets[i].kcontrol_news = &mt6323_master_switch;
			else if (widgets[i].kcontrol_news == &mt6350_capture_switch)
				widgets[i].kcontrol_news = &mt6323_capture_switch;
		}
		mt6323->dapm_widgets = widgets;
		driver = mt6323;
	} else {
		priv->audio_buffer = devm_clk_get(&pdev->dev, "audio-buffer");
		if (IS_ERR(priv->audio_buffer))
			return dev_err_probe(&pdev->dev, PTR_ERR(priv->audio_buffer),
					     "cannot get audio reference buffer\n");
	}
	mutex_init(&priv->lock);
	priv->dl_rate = 48000;
	priv->ul_rate = 48000;
	priv->spk_gain = 1; /* 0 dB, without the BSP's high gain ceiling. */
	priv->hp_gain[0] = priv->is_mt6323 ? 2 : 3;
	priv->hp_gain[1] = priv->hp_gain[0];
	priv->mic_gain[0] = priv->is_mt6323 ? 3 : 5;
	priv->mic_gain[1] = priv->mic_gain[0];
	platform_set_drvdata(pdev, priv);
	return devm_snd_soc_register_component(&pdev->dev, driver, &mt6350_dai, 1);
}

static const struct of_device_id mt6350_of_match[] = {
	{ .compatible = "mediatek,mt6323-codec" },
	{ .compatible = "mediatek,mt6350-codec" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6350_of_match);

static struct platform_driver mt6350_driver = {
	.driver = {
		.name = "mt6350-codec",
		.of_match_table = mt6350_of_match,
	},
	.probe = mt6350_probe,
};
module_platform_driver(mt6350_driver);

MODULE_DESCRIPTION("MT6323/MT6350 analogue audio codec");
MODULE_LICENSE("GPL");
