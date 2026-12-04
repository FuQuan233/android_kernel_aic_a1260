// SPDX-License-Identifier: GPL-2.0-only
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/soc.h>

struct a1260_audio {
	struct snd_soc_card card;
	struct snd_soc_dai_link links[2];
	struct snd_soc_dai_link_component cpu, platform, codec;
	struct snd_soc_dai_link_component fm_cpu;
	struct gpio_desc *speaker_enable;
};

static struct snd_soc_dai_link_component fm_codec = {
	.name = "snd-soc-dummy", .dai_name = "snd-soc-dummy-dai",
};

static int speaker_event(struct snd_soc_dapm_widget *w,
			 struct snd_kcontrol *control, int event)
{
	struct a1260_audio *priv = snd_soc_card_get_drvdata(snd_soc_dapm_to_card(w->dapm));
	bool on = SND_SOC_DAPM_EVENT_ON(event);
	int ret;

	if (!priv->speaker_enable)
		return 0;
	ret = gpiod_set_value_cansleep(priv->speaker_enable, on);
	if (ret)
		return ret;
	if (on)
		msleep(10);
	return 0;
}

static const struct snd_kcontrol_new a1260_controls[] = {
	SOC_DAPM_PIN_SWITCH("Speaker"),
	SOC_DAPM_PIN_SWITCH("Headphone"),
};

static const struct snd_soc_dapm_widget a1260_widgets[] = {
	SND_SOC_DAPM_SPK("Speaker", speaker_event),
	SND_SOC_DAPM_HP("Headphone", NULL),
	SND_SOC_DAPM_MIC("Main Mic", NULL),
	SND_SOC_DAPM_MIC("Headset Mic", NULL),
};

static const struct snd_soc_dapm_route a1260_routes[] = {
	{ "Speaker", NULL, "SPK" },
	{ "Headphone", NULL, "HPL" },
	{ "Headphone", NULL, "HPR" },
	{ "AIN1", NULL, "Main Mic" },
	{ "AIN2", NULL, "Headset Mic" },
};

static const struct snd_soc_dapm_route z1_routes[] = {
	{ "Speaker", NULL, "HPL" },
	{ "Speaker", NULL, "HPR" },
	{ "Headphone", NULL, "HPL" },
	{ "Headphone", NULL, "HPR" },
	{ "AIN1", NULL, "Main Mic" },
};

static int a1260_link_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dapm_context *dapm = snd_soc_card_to_dapm(rtd->card);

	/* On Z1, the jack taps HPL/HPR before the switched speaker amp. */
	if (!of_device_is_compatible(rtd->card->dev->of_node, "jiabo,z1-audio"))
		snd_soc_dapm_disable_pin(dapm, "Headphone");
	snd_soc_dapm_enable_pin(dapm, "Speaker");
	return snd_soc_dapm_sync(dapm);
}

static void a1260_node_put(void *node)
{
	of_node_put(node);
}

static int a1260_audio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct a1260_audio *priv;
	bool is_z1 = of_device_is_compatible(dev->of_node, "jiabo,z1-audio");
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	if (is_z1) {
		priv->speaker_enable = devm_gpiod_get(dev, "speaker-enable", GPIOD_OUT_LOW);
		if (IS_ERR(priv->speaker_enable))
			return dev_err_probe(dev, PTR_ERR(priv->speaker_enable), "speaker enable GPIO\n");
	}
	priv->cpu.of_node = of_parse_phandle(dev->of_node, "mediatek,platform", 0);
	if (!priv->cpu.of_node)
		return -EINVAL;
	ret = devm_add_action_or_reset(dev, a1260_node_put, priv->cpu.of_node);
	if (ret)
		return ret;
	priv->platform.of_node = priv->cpu.of_node;
	priv->cpu.dai_name = "mt6580-adda";
	priv->codec.of_node = of_parse_phandle(dev->of_node, "mediatek,audio-codec", 0);
	if (!priv->codec.of_node)
		return -EINVAL;
	ret = devm_add_action_or_reset(dev, a1260_node_put, priv->codec.of_node);
	if (ret)
		return ret;
	priv->codec.dai_name = "mt6350-hifi";
	priv->links[0] = (struct snd_soc_dai_link) {
		.name = is_z1 ? "MT6572 ADDA" : "MT6580 ADDA",
		.stream_name = is_z1 ? "MT6572 PCM" : "MT6580 PCM",
		.cpus = &priv->cpu, .num_cpus = 1,
		.platforms = &priv->platform, .num_platforms = 1,
		.codecs = &priv->codec, .num_codecs = 1,
		.init = a1260_link_init,
	};
	if (is_z1) {
		priv->fm_cpu.of_node = priv->cpu.of_node;
		priv->fm_cpu.dai_name = "mt6572-fm";
		priv->links[1] = (struct snd_soc_dai_link) {
			.name = "MT6572 FM", .stream_name = "MT6572 FM",
			.cpus = &priv->fm_cpu, .num_cpus = 1,
			.platforms = &priv->platform, .num_platforms = 1,
			.codecs = &fm_codec, .num_codecs = 1,
			.capture_only = 1,
		};
	}
	priv->card = (struct snd_soc_card) {
		.name = is_z1 ? "mt6572-z1" : "mt6580-a1260",
		.owner = THIS_MODULE, .dev = dev,
		.dai_link = priv->links, .num_links = is_z1 ? 2 : 1,
		.controls = a1260_controls, .num_controls = ARRAY_SIZE(a1260_controls),
		.dapm_widgets = a1260_widgets, .num_dapm_widgets = ARRAY_SIZE(a1260_widgets),
		.dapm_routes = is_z1 ? z1_routes : a1260_routes,
		.num_dapm_routes = is_z1 ? ARRAY_SIZE(z1_routes) : ARRAY_SIZE(a1260_routes),
		.fully_routed = is_z1,
	};
	snd_soc_card_set_drvdata(&priv->card, priv);
	return devm_snd_soc_register_card(dev, &priv->card);
}

static const struct of_device_id a1260_audio_match[] = {
	{ .compatible = "aic,a1260-audio" },
	{ .compatible = "jiabo,z1-audio" },
	{}
};
MODULE_DEVICE_TABLE(of, a1260_audio_match);

static struct platform_driver a1260_audio_driver = {
	.probe = a1260_audio_probe,
	.driver = { .name = "a1260-audio", .of_match_table = a1260_audio_match },
};
module_platform_driver(a1260_audio_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("AIC A1260 and Jiabo Z1 internal ADDA sound cards");
