// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/soc.h>

struct a1260_audio {
	struct snd_soc_card card;
	struct snd_soc_dai_link link;
	struct snd_soc_dai_link_component cpu, platform, codec;
};

static const struct snd_kcontrol_new a1260_controls[] = {
	SOC_DAPM_PIN_SWITCH("Speaker"),
	SOC_DAPM_PIN_SWITCH("Headphone"),
};

static const struct snd_soc_dapm_widget a1260_widgets[] = {
	SND_SOC_DAPM_SPK("Speaker", NULL),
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

static int a1260_link_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dapm_context *dapm = snd_soc_card_to_dapm(rtd->card);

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
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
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
	priv->link = (struct snd_soc_dai_link) {
		.name = "MT6580 ADDA",
		.stream_name = "MT6580 PCM",
		.cpus = &priv->cpu, .num_cpus = 1,
		.platforms = &priv->platform, .num_platforms = 1,
		.codecs = &priv->codec, .num_codecs = 1,
		.init = a1260_link_init,
	};
	priv->card = (struct snd_soc_card) {
		.name = "mt6580-a1260", .owner = THIS_MODULE, .dev = dev,
		.dai_link = &priv->link, .num_links = 1,
		.controls = a1260_controls, .num_controls = ARRAY_SIZE(a1260_controls),
		.dapm_widgets = a1260_widgets, .num_dapm_widgets = ARRAY_SIZE(a1260_widgets),
		.dapm_routes = a1260_routes, .num_dapm_routes = ARRAY_SIZE(a1260_routes),
	};
	return devm_snd_soc_register_card(dev, &priv->card);
}

static const struct of_device_id a1260_audio_match[] = {
	{ .compatible = "aic,a1260-audio" },
	{}
};
MODULE_DEVICE_TABLE(of, a1260_audio_match);

static struct platform_driver a1260_audio_driver = {
	.probe = a1260_audio_probe,
	.driver = { .name = "a1260-audio", .of_match_table = a1260_audio_match },
};
module_platform_driver(a1260_audio_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("AIC A1260 MT6580/MT6350 audio card");
