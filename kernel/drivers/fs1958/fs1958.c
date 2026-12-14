// SPDX-License-Identifier: GPL-2.0
/*
 * FourSemi FS1958 Smart PA ASoC Codec Driver
 * Minimal clean-room driver for Samsung Galaxy Tab A9+ (SM-X210 / gta9pwifi)
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#define FS1958_REG_DEVID	0x03
#define FS1958_REG_ACCKEY	0x0b
#define FS1958_REG_STATUS	0x0e
#define FS1958_REG_SYSCTRL	0x10
#define FS1958_REG_AMPCTRL	0x11
#define FS1958_REG_VOLUME	0x16
#define FS1958_REG_I2SCTRL	0x17
#define FS1958_REG_DACCTRL	0x30
#define FS1958_REG_TSCTRL	0x4c
#define FS1958_REG_PLLCTRL1	0xa1
#define FS1958_REG_PLLCTRL2	0xa2
#define FS1958_REG_PLLCTRL3	0xa3

#define FS1958_DEV_ID_HI	0x29
#define FS1958_ACCKEY_ON	0xca91
#define FS1958_ACCKEY_OFF	0x0000
#define FS1958_DEFAULT_FW	"qcom/sm6375/samsung/gta9pwifi/fs1958.fsm"

struct fs1958_pll {
	unsigned int bclk;
	u16 pll1;
	u16 pll2;
	u16 pll3;
};

static const struct fs1958_pll fs1958_pll_tbl[] = {
	{   256000, 0x0260, 0x0540, 0x0001 },
	{   512000, 0x0260, 0x0540, 0x0002 },
	{  1024000, 0x0260, 0x0540, 0x0004 },
	{  1024032, 0x0160, 0x0380, 0x0004 },
	{  1411200, 0x0260, 0x0460, 0x0005 },
	{  1536000, 0x0260, 0x0540, 0x0006 },
	{  2048032, 0x0160, 0x0380, 0x0008 },
	{  2822400, 0x0260, 0x0460, 0x000a },
	{  3072000, 0x0260, 0x0540, 0x000c },
	{  6144000, 0x0260, 0x0540, 0x0018 },
	{ 12288000, 0x0260, 0x0540, 0x0030 },
};

struct fs1958_priv {
	struct device *dev;
	struct i2c_client *i2c;
	struct regmap *regmap;
	struct mutex lock;
	const char *fw_name;
	unsigned int srate;
	unsigned int bclk;
	u8 volume;
	bool inited;
};

static const struct regmap_config fs1958_regmap_cfg = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = 0xff,
	.val_format_endian = REGMAP_ENDIAN_BIG,
	.cache_type = REGCACHE_NONE,
};

static int fs1958_reg_update_bf(struct fs1958_priv *fs, u16 bf, u16 val)
{
	u8 reg = bf & 0xff;
	u8 pos = (bf >> 8) & 0x0f;
	u8 len = ((bf >> 12) & 0x0f) + 1;
	unsigned int cur = 0;
	u16 mask, next;
	int ret;

	if (len == 16 && pos == 0)
		return regmap_write(fs->regmap, reg, val);

	if (pos == 0x0f && len >= 2) {
		/* Special command (delay) */
		if (val > 0 && val <= 100)
			msleep(val);
		return 0;
	}

	mask = (u16)(((1U << len) - 1U) << pos);
	ret = regmap_read(fs->regmap, reg, &cur);
	if (ret)
		return ret;

	next = ((u16)cur & ~mask) | ((val << pos) & mask);
	return regmap_write(fs->regmap, reg, next);
}

static int fs1958_apply_preset(struct fs1958_priv *fs, const u8 *data, size_t size)
{
	u16 ndev, nidx, ioff, itype, cnt;
	u32 dev_off;
	int i, j, k, ret = 0;

	if (size < 0x2c)
		return -EINVAL;

	ndev = le16_to_cpup((__le16 *)(data + 0x1a));
	if (ndev == 0 || ndev > 8 || (0x1c + ndev * 4) > size)
		return -EINVAL;

	dev_off = 0;
	for (i = 0; i < ndev; i++) {
		u32 off = le32_to_cpup((__le32 *)(data + 0x1c + i * 4));

		if (off + 0x2c > size)
			continue;
		if (data[off + 0x1e] == fs->i2c->addr) {
			dev_off = off;
			break;
		}
	}

	if (!dev_off) {
		dev_err(fs->dev, "No preset found for addr 0x%02x\n", fs->i2c->addr);
		return -ENOENT;
	}

	nidx = le16_to_cpup((__le16 *)(data + dev_off + 0x1a));
	if (dev_off + 0x28 + nidx * 4 > size)
		return -EINVAL;

	/* Pass 1: apply INIT table (type == 2) */
	for (j = 0; j < nidx; j++) {
		ioff = le16_to_cpup((__le16 *)(data + dev_off + 0x28 + j * 4));
		itype = le16_to_cpup((__le16 *)(data + dev_off + 0x28 + j * 4 + 2));
		if (itype != 2)
			continue;

		size_t base = dev_off + 0x28 + ioff;
		if (base + 2 > size)
			return -EINVAL;

		cnt = le16_to_cpup((__le16 *)(data + base));
		if (base + 2 + cnt * 4 > size)
			return -EINVAL;

		for (k = 0; k < cnt; k++) {
			u16 bf = le16_to_cpup((__le16 *)(data + base + 2 + k * 4));
			u16 val = le16_to_cpup((__le16 *)(data + base + 2 + k * 4 + 2));

			ret = fs1958_reg_update_bf(fs, bf, val);
			if (ret)
				return ret;
		}
	}

	/* Pass 2: apply SCENE 0x0001 (Music) table (type == 3) */
	for (j = 0; j < nidx; j++) {
		ioff = le16_to_cpup((__le16 *)(data + dev_off + 0x28 + j * 4));
		itype = le16_to_cpup((__le16 *)(data + dev_off + 0x28 + j * 4 + 2));
		if (itype != 3)
			continue;

		size_t base = dev_off + 0x28 + ioff;
		if (base + 2 > size)
			return -EINVAL;

		cnt = le16_to_cpup((__le16 *)(data + base));
		if (base + 2 + cnt * 6 > size)
			return -EINVAL;

		for (k = 0; k < cnt; k++) {
			u16 scene = le16_to_cpup((__le16 *)(data + base + 2 + k * 6));
			u16 bf = le16_to_cpup((__le16 *)(data + base + 2 + k * 6 + 2));
			u16 val = le16_to_cpup((__le16 *)(data + base + 2 + k * 6 + 4));

			if (!(scene & 0x0001))
				continue;

			ret = fs1958_reg_update_bf(fs, bf, val);
			if (ret)
				return ret;
		}
	}

	return 0;
}

static int fs1958_hw_init(struct fs1958_priv *fs)
{
	const struct firmware *fw = NULL;
	unsigned int st = 0;
	int retry, ret;

	/* Soft reset + wait for ready status (0x0003 or 0x0300) */
	for (retry = 0; retry < 5; retry++) {
		regmap_write(fs->regmap, FS1958_REG_SYSCTRL, 0x0002);
		regmap_read(fs->regmap, FS1958_REG_SYSCTRL, &st);
		msleep(15);
		regmap_write(fs->regmap, FS1958_REG_SYSCTRL, 0x0001);
		ret = regmap_read(fs->regmap, FS1958_REG_STATUS, &st);
		if (!ret && (st == 0x0003 || st == 0x0300))
			break;
	}

	ret = request_firmware(&fw, fs->fw_name, fs->dev);
	if (ret) {
		dev_err(fs->dev, "Failed to load firmware %s: %d\n", fs->fw_name, ret);
		return ret;
	}

	ret = fs1958_apply_preset(fs, fw->data, fw->size);
	release_firmware(fw);
	if (ret) {
		dev_err(fs->dev, "Failed to apply preset: %d\n", ret);
		return ret;
	}

	fs->inited = true;
	dev_info(fs->dev, "FS1958 initialized from %s\n", fs->fw_name);
	return 0;
}

static u16 fs1958_srate_bits(unsigned int rate)
{
	switch (rate) {
	case 8000:  return 1;
	case 16000: return 3;
	case 32000: return 7;
	case 44100: return 8;
	case 48000: return 9;
	case 88200: return 10;
	case 96000: return 11;
	default:    return 9; /* 48 kHz */
	}
}

static int fs1958_start_up(struct fs1958_priv *fs)
{
	const struct fs1958_pll *pll = NULL;
	unsigned int val = 0;
	int i, ret;

	if (!fs->inited) {
		ret = fs1958_hw_init(fs);
		if (ret)
			return ret;
	}

	/* Configure sample rate + I2S enable in 0x17 */
	ret = regmap_read(fs->regmap, FS1958_REG_I2SCTRL, &val);
	if (ret)
		return ret;
	val = (val & ~0xf800) | (fs1958_srate_bits(fs->srate) << 12) | BIT(11);
	ret = regmap_write(fs->regmap, FS1958_REG_I2SCTRL, val);
	if (ret)
		return ret;

	/* Configure PLL for BCLK */
	for (i = 0; i < ARRAY_SIZE(fs1958_pll_tbl); i++) {
		if (fs1958_pll_tbl[i].bclk == fs->bclk) {
			pll = &fs1958_pll_tbl[i];
			break;
		}
	}
	if (!pll)
		pll = &fs1958_pll_tbl[9]; /* 6.144 MHz fallback */

	regmap_write(fs->regmap, FS1958_REG_ACCKEY, FS1958_ACCKEY_ON);
	regmap_write(fs->regmap, FS1958_REG_PLLCTRL1, pll->pll1);
	regmap_write(fs->regmap, FS1958_REG_PLLCTRL2, pll->pll2);
	regmap_write(fs->regmap, FS1958_REG_PLLCTRL3, pll->pll3);
	regmap_write(fs->regmap, FS1958_REG_ACCKEY, FS1958_ACCKEY_OFF);

	/* Enable amp, power up, set volume, unmute DAC */
	regmap_write(fs->regmap, FS1958_REG_AMPCTRL, 0x00ef);
	regmap_write(fs->regmap, FS1958_REG_SYSCTRL, 0x0000);
	regmap_write(fs->regmap, FS1958_REG_VOLUME, ((u16)fs->volume << 8) | 0x00c0);
	regmap_write(fs->regmap, FS1958_REG_DACCTRL, 0x0210);
	msleep(10);

	if (!regmap_read(fs->regmap, FS1958_REG_TSCTRL, &val)) {
		if (!(val & BIT(3)))
			regmap_write(fs->regmap, FS1958_REG_TSCTRL, val | BIT(3));
	}

	return 0;
}

static int fs1958_shut_down(struct fs1958_priv *fs)
{
	regmap_write(fs->regmap, FS1958_REG_DACCTRL, 0x0310);
	regmap_write(fs->regmap, FS1958_REG_SYSCTRL, 0x0001);
	regmap_write(fs->regmap, FS1958_REG_AMPCTRL, 0x0000);
	return 0;
}

static int fs1958_set_sysclk(struct snd_soc_dai *dai, int clk_id,
			     unsigned int freq, int dir)
{
	struct fs1958_priv *fs = snd_soc_component_get_drvdata(dai->component);

	if (freq)
		fs->bclk = freq;
	return 0;
}

static int fs1958_hw_params(struct snd_pcm_substream *substream,
			    struct snd_pcm_hw_params *params,
			    struct snd_soc_dai *dai)
{
	struct fs1958_priv *fs = snd_soc_component_get_drvdata(dai->component);

	fs->srate = params_rate(params);
	return 0;
}

static int fs1958_mute_stream(struct snd_soc_dai *dai, int mute, int direction)
{
	struct fs1958_priv *fs = snd_soc_component_get_drvdata(dai->component);
	int ret;

	if (direction != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;

	mutex_lock(&fs->lock);
	if (mute)
		ret = fs1958_shut_down(fs);
	else
		ret = fs1958_start_up(fs);
	mutex_unlock(&fs->lock);

	return ret;
}

static const struct snd_soc_dai_ops fs1958_dai_ops = {
	.set_sysclk = fs1958_set_sysclk,
	.hw_params = fs1958_hw_params,
	.mute_stream = fs1958_mute_stream,
};

static struct snd_soc_dai_driver fs1958_dai = {
	.name = "fs1958-aif",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 1,
		.channels_max = 4,
		.rates = SNDRV_PCM_RATE_8000_96000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE |
			   SNDRV_PCM_FMTBIT_S24_LE |
			   SNDRV_PCM_FMTBIT_S32_LE,
	},
	.ops = &fs1958_dai_ops,
};

static int fs1958_vol_get(struct snd_kcontrol *kcontrol,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *comp = snd_kcontrol_chip(kcontrol);
	struct fs1958_priv *fs = snd_soc_component_get_drvdata(comp);

	ucontrol->value.integer.value[0] = fs->volume;
	return 0;
}

static int fs1958_vol_put(struct snd_kcontrol *kcontrol,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *comp = snd_kcontrol_chip(kcontrol);
	struct fs1958_priv *fs = snd_soc_component_get_drvdata(comp);
	long val = ucontrol->value.integer.value[0];

	if (val < 0 || val > 255)
		return -EINVAL;

	mutex_lock(&fs->lock);
	fs->volume = (u8)val;
	if (fs->inited)
		regmap_write(fs->regmap, FS1958_REG_VOLUME,
			     ((u16)fs->volume << 8) | 0x00c0);
	mutex_unlock(&fs->lock);
	return 1;
}

static const struct snd_kcontrol_new fs1958_controls[] = {
	SOC_SINGLE_EXT("Volume", 0, 0, 255, 0, fs1958_vol_get, fs1958_vol_put),
};

static const struct snd_soc_dapm_widget fs1958_dapm_widgets[] = {
	SND_SOC_DAPM_AIF_IN("AIF IN", "Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_OUTPUT("SPK"),
};

static const struct snd_soc_dapm_route fs1958_dapm_routes[] = {
	{ "SPK", NULL, "AIF IN" },
};

static int fs1958_component_probe(struct snd_soc_component *component)
{
	struct fs1958_priv *fs = snd_soc_component_get_drvdata(component);
	int ret;

	mutex_lock(&fs->lock);
	ret = fs1958_hw_init(fs);
	mutex_unlock(&fs->lock);
	return ret;
}

static const struct snd_soc_component_driver fs1958_component_driver = {
	.probe = fs1958_component_probe,
	.controls = fs1958_controls,
	.num_controls = ARRAY_SIZE(fs1958_controls),
	.dapm_widgets = fs1958_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(fs1958_dapm_widgets),
	.dapm_routes = fs1958_dapm_routes,
	.num_dapm_routes = ARRAY_SIZE(fs1958_dapm_routes),
	.endianness = 1,
};

static int fs1958_i2c_probe(struct i2c_client *i2c)
{
	struct fs1958_priv *fs;
	unsigned int devid = 0;
	int ret;

	fs = devm_kzalloc(&i2c->dev, sizeof(*fs), GFP_KERNEL);
	if (!fs)
		return -ENOMEM;

	fs->dev = &i2c->dev;
	fs->i2c = i2c;
	fs->srate = 48000;
	fs->bclk = 6144000;
	fs->volume = 235;
	mutex_init(&fs->lock);

	if (device_property_read_string(&i2c->dev, "firmware-name", &fs->fw_name))
		fs->fw_name = FS1958_DEFAULT_FW;

	fs->regmap = devm_regmap_init_i2c(i2c, &fs1958_regmap_cfg);
	if (IS_ERR(fs->regmap))
		return dev_err_probe(&i2c->dev, PTR_ERR(fs->regmap),
				     "Failed to init regmap\n");

	ret = regmap_read(fs->regmap, FS1958_REG_DEVID, &devid);
	if (ret)
		return dev_err_probe(&i2c->dev, ret, "Failed to read DEVID\n");

	if ((devid >> 8) != FS1958_DEV_ID_HI) {
		dev_err(&i2c->dev, "Unexpected DEVID 0x%04x\n", devid);
		return -ENODEV;
	}

	dev_info(&i2c->dev, "Detected FourSemi FS1958 (DEVID 0x%04x)\n", devid);
	i2c_set_clientdata(i2c, fs);

	return devm_snd_soc_register_component(&i2c->dev,
					       &fs1958_component_driver,
					       &fs1958_dai, 1);
}

static const struct of_device_id fs1958_of_match[] = {
	{ .compatible = "foursemi,fs1958" },
	{ }
};
MODULE_DEVICE_TABLE(of, fs1958_of_match);

static const struct i2c_device_id fs1958_i2c_id[] = {
	{ "fs1958", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fs1958_i2c_id);

static struct i2c_driver fs1958_i2c_driver = {
	.driver = {
		.name = "fs1958",
		.of_match_table = fs1958_of_match,
	},
	.probe = fs1958_i2c_probe,
	.id_table = fs1958_i2c_id,
};
module_i2c_driver(fs1958_i2c_driver);

MODULE_DESCRIPTION("FourSemi FS1958 Smart PA ASoC Codec Driver");
MODULE_LICENSE("GPL");
