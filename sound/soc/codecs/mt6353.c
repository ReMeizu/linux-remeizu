// SPDX-License-Identifier: GPL-2.0-only
/*
 * mt6353.c  --  MediaTek MT6353 PMIC ALSA SoC audio codec driver
 *
 * Dedicated ASoC codec driver for the MT6353 PMIC (used on MT6750 boards such
 * as Meizu M6, M6T, M3s, and U10). All PMIC page-0 register addresses and
 * bitfield layouts are verified against mt6353_hw.h, and the PMIC MTKAIF
 * digital audio registers (0x2000+) against mt_soc_audio_6750/AudDrv_Ana.h.
 *
 * MT6353 is register-incompatible with both MT6328 and MT6351:
 *   - TOP_CLKSQ lives at 0x0244 (MT6351 0x029A hits MT6353_TOP_RST_CON0)
 *   - Audio clock gates live at CLK_CKPDN_CON0 0x026E bits [6:4] and
 *     CLK_CKPDN_CON3 0x0280 bits [7:6] (0x023A/0x023C hit buck clocks)
 *   - AUDDEC_ANA_CON0..8 live at 0x0CF2..0x0D02 (MT6328 0x0CDC hits FGADC)
 *   - AUDENC_ANA_CON0..10 live at 0x0D04..0x0D18 (with UL PGA gain in CON10
 *     and both MICBIAS0/1 in CON9)
 *   - AUDNCP_CLKDIV_CON0..4 live at 0x0D1A..0x0D22
 *   - SPK_CON0..13 / SPK_ANA_CON0..3 live at 0x02E0..0x0306 (MT6328 0x0AB6
 *     hits MT6353_DLDO_ANA_CON8, the VEMC33 eMMC voltage selector)
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <sound/core.h>
#include <sound/jack.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#include "mt6353.h"

#define MT6353_REG_STRIDE		2
#define MT6353_HP_GAIN_0DB_IDX		8
#define MT6353_HP_GAIN_MAX_IDX		0x12
#define MT6353_HP_GAIN_MUTE_IDX		0x1f
#define MT6353_SPK_D_TRIM_INDEX		0x5

enum {
	MT6353_SUPPLY_SUBSEQ_SETTING,
	MT6353_SUPPLY_SUBSEQ_ENABLE,
	MT6353_SUPPLY_SUBSEQ_MICBIAS,
};

enum {
	MT6353_VOL_HSOUT,
	MT6353_VOL_HPOUTL,
	MT6353_VOL_HPOUTR,
	MT6353_VOL_MICAMP1,
	MT6353_VOL_MICAMP2,
	MT6353_VOL_MAX,
};

enum {
	MT6353_SPK_MODE_CLASS_D,
	MT6353_SPK_MODE_CLASS_AB,
};

struct mt6353_priv {
	struct device *dev;
	struct regmap *regmap;
	struct snd_soc_jack *jack;

	unsigned int dl_rate;
	unsigned int ul_rate;

	int ana_gain[MT6353_VOL_MAX];
	int hp_en_counter;

	/* HAL compatibility switch state */
	bool spk_amp_en;
	bool hp_l_en;
	bool hp_r_en;
	bool voice_amp_en;
	unsigned int mic_source;
	unsigned int spk_mode;
};

static unsigned int mt6353_get_dl_rate_val(struct snd_soc_component *cmpnt,
					   unsigned int rate)
{
	switch (rate) {
	case 8000:
		return 0;
	case 11025:
		return 1;
	case 12000:
		return 2;
	case 16000:
		return 3;
	case 22050:
		return 4;
	case 24000:
		return 5;
	case 32000:
		return 6;
	case 44100:
		return 7;
	case 48000:
	case 96000:
	case 192000:
		return 8;
	default:
		dev_warn(cmpnt->dev, "unsupported DL rate %u, defaulting to 48 kHz\n",
			 rate);
		return 8;
	}
}

static unsigned int mt6353_get_ul_rate_val(struct snd_soc_component *cmpnt,
					   unsigned int rate)
{
	switch (rate) {
	case 8000:
		return 0;
	case 16000:
		return 1;
	case 32000:
		return 2;
	case 48000:
		return 3;
	default:
		dev_warn(cmpnt->dev, "unsupported UL rate %u, defaulting to 48 kHz\n",
			 rate);
		return 3;
	}
}

static int mt6353_dai_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params,
				struct snd_soc_dai *dai)
{
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(dai->component);
	unsigned int rate = params_rate(params);

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
		priv->dl_rate = rate;
	else if (substream->stream == SNDRV_PCM_STREAM_CAPTURE)
		priv->ul_rate = rate;

	return 0;
}

static const struct snd_soc_dai_ops mt6353_dai_ops = {
	.hw_params = mt6353_dai_hw_params,
};

#define MT6353_FORMATS	(SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_U16_LE | \
			 SNDRV_PCM_FMTBIT_S24_LE | SNDRV_PCM_FMTBIT_U24_LE | \
			 SNDRV_PCM_FMTBIT_S32_LE | SNDRV_PCM_FMTBIT_U32_LE)

static struct snd_soc_dai_driver mt6353_dai_driver[] = {
	{
		.name = "mt6353-snd-codec-aif1",
		.playback = {
			.stream_name = "AIF1 Playback",
			.channels_min = 1,
			.channels_max = 2,
			.rates = SNDRV_PCM_RATE_8000_48000 |
				 SNDRV_PCM_RATE_96000 |
				 SNDRV_PCM_RATE_192000,
			.formats = MT6353_FORMATS,
		},
		.capture = {
			.stream_name = "AIF1 Capture",
			.channels_min = 1,
			.channels_max = 2,
			.rates = SNDRV_PCM_RATE_8000 |
				 SNDRV_PCM_RATE_16000 |
				 SNDRV_PCM_RATE_32000 |
				 SNDRV_PCM_RATE_48000,
			.formats = MT6353_FORMATS,
		},
		.ops = &mt6353_dai_ops,
	},
};

/* ------------------------------------------------------------------------ */
/* ZCD and speaker amplifier helpers                                        */
/* ------------------------------------------------------------------------ */

static void mt6353_hp_zcd_enable(struct snd_soc_component *cmpnt)
{
	regmap_update_bits(cmpnt->regmap, MT6353_ZCD_CON0, 0x0700, 0x0100);
	regmap_update_bits(cmpnt->regmap, MT6353_ZCD_CON0, 0x0080, 0x0000);
	/* Timeout = 5 ms */
	regmap_update_bits(cmpnt->regmap, MT6353_ZCD_CON0, 0x0040, 0x0040);
	regmap_update_bits(cmpnt->regmap, MT6353_ZCD_CON0, 0x0030, 0x0000);
	regmap_update_bits(cmpnt->regmap, MT6353_ZCD_CON0, 0x000e, 0x000a);
	regmap_update_bits(cmpnt->regmap, MT6353_ZCD_CON0, 0x0001, 0x0001);
}

static void mt6353_hp_zcd_disable(struct snd_soc_component *cmpnt)
{
	regmap_write(cmpnt->regmap, MT6353_ZCD_CON0, 0x0000);
}

static void mt6353_hp_gain_ramp(struct snd_soc_component *cmpnt,
				int start_idx, int target_idx)
{
	int cur = start_idx;
	int step;

	if (cur == MT6353_HP_GAIN_MUTE_IDX)
		cur = MT6353_HP_GAIN_MAX_IDX;
	if (target_idx == MT6353_HP_GAIN_MUTE_IDX)
		target_idx = MT6353_HP_GAIN_MAX_IDX;

	step = (target_idx > cur) ? 1 : -1;
	while (cur != target_idx) {
		cur += step;
		if (cur >= 0 && cur <= MT6353_HP_GAIN_MAX_IDX) {
			regmap_update_bits(cmpnt->regmap, MT6353_ZCD_CON2,
					   0x0f9f, (cur << 7) | cur);
			usleep_range(100, 120);
		}
	}
}

static void mt6353_spk_hw_enable(struct snd_soc_component *cmpnt,
				 unsigned int mode)
{
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	unsigned int trim_val = 0;

	/* Disable IVBUF ZCD, set 0 dB IV buffer gain, route & enable IVBUF */
	regmap_write(cmpnt->regmap, MT6353_ZCD_CON0, 0x0400);
	regmap_write(cmpnt->regmap, MT6353_ZCD_CON4, 0x0705);
	regmap_write(cmpnt->regmap, MT6353_SPK_ANA_CON3, 0x0100);
	regmap_write(cmpnt->regmap, MT6353_SPK_ANA_CON3, 0x0110);

	/* Ungate Class-D / Class-AB speaker clocks (CLK_CKPDN_CON3[7:6]) */
	regmap_write(cmpnt->regmap, MT6353_CLK_CKPDN_CON3_CLR,
		     MT6353_CLK_SPK_PDN_MASK);

	/* Trim timing (TD1..TD3) */
	regmap_write(cmpnt->regmap, MT6353_SPK_CON7, 0x4531);

	if (mode == MT6353_SPK_MODE_CLASS_AB) {
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x1008);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON13, 0x1800);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON2, 0x02a4);
		regmap_write(cmpnt->regmap, MT6353_SPK_ANA_CON0, 0x0800);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON9, 0x2000);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x1009);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON9, 0x0100);
		usleep_range(10000, 11000);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x1001);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x1000);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x1004);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x1005);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON13, 0x0000);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x3005);
	} else {
		/* Class-D mode with trim */
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x3008);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON13, 0x3800);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON2, 0x04a4);
		regmap_write(cmpnt->regmap, MT6353_SPK_ANA_CON0,
			     MT6353_SPK_D_TRIM_INDEX << MT6353_RG_SPKPGA_GAIN_SFT);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x3009);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON9, 0x2000);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x3009);
		usleep_range(15000, 16000);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x3001);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON13, 0x2000);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON9, 0x0a00);
	}

	if (regmap_read(cmpnt->regmap, MT6353_SPK_CON1, &trim_val) == 0 &&
	    !(trim_val & BIT(MT6353_SPK_TRIM_DONE_L_BIT)))
		dev_dbg(priv->dev, "speaker trim did not assert done (SPK_CON1=%#x)\n",
			trim_val);
}

static void mt6353_spk_hw_disable(struct snd_soc_component *cmpnt,
				  unsigned int mode)
{
	if (mode == MT6353_SPK_MODE_CLASS_AB) {
		regmap_write(cmpnt->regmap, MT6353_SPK_CON9, 0x2100);
		regmap_write(cmpnt->regmap, MT6353_SPK_ANA_CON0, 0x0800);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x1005);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x1004);
	} else {
		regmap_write(cmpnt->regmap, MT6353_SPK_CON9, 0x2a00);
		regmap_write(cmpnt->regmap, MT6353_SPK_ANA_CON0,
			     MT6353_SPK_D_TRIM_INDEX << MT6353_RG_SPKPGA_GAIN_SFT);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x3001);
		regmap_write(cmpnt->regmap, MT6353_SPK_CON0, 0x3000);
	}

	/* Gate Class-D / Class-AB speaker clocks */
	regmap_write(cmpnt->regmap, MT6353_CLK_CKPDN_CON3_SET,
		     MT6353_CLK_SPK_PDN_MASK);
	/* Disable IV buffer and set minimum gain */
	regmap_write(cmpnt->regmap, MT6353_SPK_ANA_CON3, 0x0000);
	regmap_write(cmpnt->regmap, MT6353_ZCD_CON4, 0x0707);
}

/* ------------------------------------------------------------------------ */
/* Mixer controls                                                           */
/* ------------------------------------------------------------------------ */

static const DECLARE_TLV_DB_SCALE(mt6353_playback_tlv, -1000, 100, 0);
static const DECLARE_TLV_DB_SCALE(mt6353_ivbuf_tlv, -200, 100, 0);
static const DECLARE_TLV_DB_SCALE(mt6353_spk_pga_tlv, -600, 300, 0);
static const DECLARE_TLV_DB_SCALE(mt6353_ul_pga_tlv, 0, 600, 0);

static const char *const mt6353_mic_source_text[] = {
	"Main Mic", "Headset Mic",
};

static SOC_ENUM_SINGLE_EXT_DECL(mt6353_mic_source_enum,
				mt6353_mic_source_text);

static const char *const mt6353_spk_mode_text[] = {
	"Class D", "Class AB",
};

static SOC_ENUM_SINGLE_EXT_DECL(mt6353_spk_mode_enum,
				mt6353_spk_mode_text);

static int mt6353_spk_amp_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct mt6353_priv *priv =
		snd_soc_component_get_drvdata(snd_soc_kcontrol_component(kcontrol));

	ucontrol->value.integer.value[0] = priv->spk_amp_en;
	return 0;
}

static int mt6353_spk_amp_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	bool enable = !!ucontrol->value.integer.value[0];

	if (enable == priv->spk_amp_en)
		return 0;

	priv->spk_amp_en = enable;
	if (enable)
		mt6353_spk_hw_enable(cmpnt, priv->spk_mode);
	else
		mt6353_spk_hw_disable(cmpnt, priv->spk_mode);

	return 1;
}

static int mt6353_hp_l_get(struct snd_kcontrol *kcontrol,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct mt6353_priv *priv =
		snd_soc_component_get_drvdata(snd_soc_kcontrol_component(kcontrol));

	ucontrol->value.integer.value[0] = priv->hp_l_en;
	return 0;
}

static int mt6353_hp_l_put(struct snd_kcontrol *kcontrol,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	bool enable = !!ucontrol->value.integer.value[0];

	if (enable == priv->hp_l_en)
		return 0;

	priv->hp_l_en = enable;
	regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON0,
			   (MT6353_RG_AUDHPLMUXINPUTSEL_MASK <<
			    MT6353_RG_AUDHPLMUXINPUTSEL_SFT) |
			   BIT(MT6353_RG_AUDHPLPWRUP_VAUDP15_BIT),
			   enable ? ((0x2 << MT6353_RG_AUDHPLMUXINPUTSEL_SFT) |
				     BIT(MT6353_RG_AUDHPLPWRUP_VAUDP15_BIT)) : 0);
	return 1;
}

static int mt6353_hp_r_get(struct snd_kcontrol *kcontrol,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct mt6353_priv *priv =
		snd_soc_component_get_drvdata(snd_soc_kcontrol_component(kcontrol));

	ucontrol->value.integer.value[0] = priv->hp_r_en;
	return 0;
}

static int mt6353_hp_r_put(struct snd_kcontrol *kcontrol,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	bool enable = !!ucontrol->value.integer.value[0];

	if (enable == priv->hp_r_en)
		return 0;

	priv->hp_r_en = enable;
	regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON0,
			   (MT6353_RG_AUDHPRMUXINPUTSEL_MASK <<
			    MT6353_RG_AUDHPRMUXINPUTSEL_SFT) |
			   BIT(MT6353_RG_AUDHPRPWRUP_VAUDP15_BIT),
			   enable ? ((0x2 << MT6353_RG_AUDHPRMUXINPUTSEL_SFT) |
				     BIT(MT6353_RG_AUDHPRPWRUP_VAUDP15_BIT)) : 0);
	return 1;
}

static int mt6353_voice_amp_get(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct mt6353_priv *priv =
		snd_soc_component_get_drvdata(snd_soc_kcontrol_component(kcontrol));

	ucontrol->value.integer.value[0] = priv->voice_amp_en;
	return 0;
}

static int mt6353_voice_amp_put(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	bool enable = !!ucontrol->value.integer.value[0];

	if (enable == priv->voice_amp_en)
		return 0;

	priv->voice_amp_en = enable;
	regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON0,
			   (MT6353_RG_AUDHSMUXINPUTSEL_MASK <<
			    MT6353_RG_AUDHSMUXINPUTSEL_SFT) |
			   BIT(MT6353_RG_AUDHSPWRUP_VAUDP15_BIT),
			   enable ? ((0x2 << MT6353_RG_AUDHSMUXINPUTSEL_SFT) |
				     BIT(MT6353_RG_AUDHSPWRUP_VAUDP15_BIT)) : 0);
	return 1;
}

static int mt6353_mic_source_get(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct mt6353_priv *priv =
		snd_soc_component_get_drvdata(snd_soc_kcontrol_component(kcontrol));

	ucontrol->value.enumerated.item[0] = priv->mic_source;
	return 0;
}

static int mt6353_mic_source_put(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	unsigned int sel = ucontrol->value.enumerated.item[0];

	if (sel > 1)
		sel = 1;
	if (sel == priv->mic_source)
		return 0;

	priv->mic_source = sel;
	/* AIN0 (0x1) for main mic, AIN1 (0x2) for headset mic */
	regmap_update_bits(cmpnt->regmap, MT6353_AUDENC_ANA_CON0,
			   MT6353_RG_AUDPREAMPLINPUTSEL_MASK <<
			   MT6353_RG_AUDPREAMPLINPUTSEL_SFT,
			   (sel ? 0x2 : 0x1) << MT6353_RG_AUDPREAMPLINPUTSEL_SFT);
	return 1;
}

static int mt6353_spk_mode_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct mt6353_priv *priv =
		snd_soc_component_get_drvdata(snd_soc_kcontrol_component(kcontrol));

	ucontrol->value.enumerated.item[0] = priv->spk_mode;
	return 0;
}

static int mt6353_spk_mode_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct mt6353_priv *priv =
		snd_soc_component_get_drvdata(snd_soc_kcontrol_component(kcontrol));
	unsigned int mode = ucontrol->value.enumerated.item[0];

	if (mode > MT6353_SPK_MODE_CLASS_AB)
		mode = MT6353_SPK_MODE_CLASS_AB;
	if (mode == priv->spk_mode)
		return 0;

	priv->spk_mode = mode;
	return 1;
}

static const struct snd_kcontrol_new mt6353_snd_controls[] = {
	/* DL analog ZCD gains */
	SOC_DOUBLE_TLV("Headphone Volume",
		       MT6353_ZCD_CON2, 0, 7, MT6353_HP_GAIN_MAX_IDX, 1,
		       mt6353_playback_tlv),
	SOC_DOUBLE_TLV("Lineout Volume",
		       MT6353_ZCD_CON1, 0, 7, MT6353_HP_GAIN_MAX_IDX, 1,
		       mt6353_playback_tlv),
	SOC_SINGLE_TLV("Handset Volume",
		       MT6353_ZCD_CON3, 0, MT6353_HP_GAIN_MAX_IDX, 1,
		       mt6353_playback_tlv),
	SOC_DOUBLE_TLV("IV Buffer Volume",
		       MT6353_ZCD_CON4, 0, 8, 7, 1,
		       mt6353_ivbuf_tlv),
	SOC_SINGLE_TLV("Speaker PGA Volume",
		       MT6353_SPK_ANA_CON0, MT6353_RG_SPKPGA_GAIN_SFT, 0xf, 0,
		       mt6353_spk_pga_tlv),

	/* UL analog PGA gains (AUDENC_ANA_CON10[2:0] and [6:4]) */
	SOC_DOUBLE_TLV("PGA Volume",
		       MT6353_AUDENC_ANA_CON10,
		       MT6353_RG_AUDPREAMPLGAIN_SFT,
		       MT6353_RG_AUDPREAMPRGAIN_SFT, 4, 0,
		       mt6353_ul_pga_tlv),

	/* ReMeizu / MediaTek HAL compatibility switches */
	SOC_SINGLE_EXT("Audio_Speaker_Amp_Switch", SND_SOC_NOPM, 0, 1, 0,
		       mt6353_spk_amp_get, mt6353_spk_amp_put),
	SOC_SINGLE_EXT("Speaker_Amp_Switch", SND_SOC_NOPM, 0, 1, 0,
		       mt6353_spk_amp_get, mt6353_spk_amp_put),
	SOC_SINGLE_EXT("Audio_Amp_L_Switch", SND_SOC_NOPM, 0, 1, 0,
		       mt6353_hp_l_get, mt6353_hp_l_put),
	SOC_SINGLE_EXT("Audio_Amp_R_Switch", SND_SOC_NOPM, 0, 1, 0,
		       mt6353_hp_r_get, mt6353_hp_r_put),
	SOC_SINGLE_EXT("Voice_Amp_Switch", SND_SOC_NOPM, 0, 1, 0,
		       mt6353_voice_amp_get, mt6353_voice_amp_put),
	SOC_ENUM_EXT("Audio_MicSource1_Setting", mt6353_mic_source_enum,
		     mt6353_mic_source_get, mt6353_mic_source_put),
	SOC_ENUM_EXT("Speaker_Mode_Select", mt6353_spk_mode_enum,
		     mt6353_spk_mode_get, mt6353_spk_mode_put),
};

/* ------------------------------------------------------------------------ */
/* DAPM MUX controls                                                        */
/* ------------------------------------------------------------------------ */

static const char *const mt6353_hp_in_mux_map[] = {
	"Open", "LoudSPK Playback", "Audio Playback", "Test Mode",
};

static int mt6353_hp_in_mux_values[] = {
	0x0, 0x1, 0x2, 0x3,
};

static SOC_VALUE_ENUM_SINGLE_DECL(mt6353_hpl_mux_enum,
				  MT6353_AUDDEC_ANA_CON0,
				  MT6353_RG_AUDHPLMUXINPUTSEL_SFT,
				  MT6353_RG_AUDHPLMUXINPUTSEL_MASK,
				  mt6353_hp_in_mux_map,
				  mt6353_hp_in_mux_values);

static const struct snd_kcontrol_new mt6353_hpl_mux_control =
	SOC_DAPM_ENUM("HPL Select", mt6353_hpl_mux_enum);

static SOC_VALUE_ENUM_SINGLE_DECL(mt6353_hpr_mux_enum,
				  MT6353_AUDDEC_ANA_CON0,
				  MT6353_RG_AUDHPRMUXINPUTSEL_SFT,
				  MT6353_RG_AUDHPRMUXINPUTSEL_MASK,
				  mt6353_hp_in_mux_map,
				  mt6353_hp_in_mux_values);

static const struct snd_kcontrol_new mt6353_hpr_mux_control =
	SOC_DAPM_ENUM("HPR Select", mt6353_hpr_mux_enum);

static const char *const mt6353_rcv_in_mux_map[] = {
	"Open", "Mute", "Voice Playback", "Test Mode",
};

static int mt6353_rcv_in_mux_values[] = {
	0x0, 0x1, 0x2, 0x3,
};

static SOC_VALUE_ENUM_SINGLE_DECL(mt6353_rcv_mux_enum,
				  MT6353_AUDDEC_ANA_CON0,
				  MT6353_RG_AUDHSMUXINPUTSEL_SFT,
				  MT6353_RG_AUDHSMUXINPUTSEL_MASK,
				  mt6353_rcv_in_mux_map,
				  mt6353_rcv_in_mux_values);

static const struct snd_kcontrol_new mt6353_rcv_mux_control =
	SOC_DAPM_ENUM("RCV Select", mt6353_rcv_mux_enum);

static const char *const mt6353_spk_iv_mux_map[] = {
	"Open", "Playback",
};

static int mt6353_spk_iv_mux_values[] = {
	0x0, 0x4,
};

static SOC_VALUE_ENUM_SINGLE_DECL(mt6353_spk_iv_mux_enum,
				  MT6353_SPK_ANA_CON3,
				  MT6353_RG_AUDIVLMUXSEL_VAUDP12_SFT,
				  MT6353_RG_AUDIVLMUXSEL_VAUDP12_MASK,
				  mt6353_spk_iv_mux_map,
				  mt6353_spk_iv_mux_values);

static const struct snd_kcontrol_new mt6353_spk_iv_mux_control =
	SOC_DAPM_ENUM("SPK IV Select", mt6353_spk_iv_mux_enum);

static const char *const mt6353_dac_in_mux_map[] = {
	"Normal Path", "Sgen",
};

static int mt6353_dac_in_mux_values[] = {
	0x0, 0x1,
};

static SOC_VALUE_ENUM_SINGLE_DECL(mt6353_dac_in_mux_enum,
				  MT6353_AFE_TOP_CON0,
				  MT6353_RG_DL_SINE_ON_SFT,
				  MT6353_RG_DL_SINE_ON_MASK,
				  mt6353_dac_in_mux_map,
				  mt6353_dac_in_mux_values);

static const struct snd_kcontrol_new mt6353_dac_in_mux_control =
	SOC_DAPM_ENUM("DAC Select", mt6353_dac_in_mux_enum);

static SOC_VALUE_ENUM_SINGLE_DECL(mt6353_aif_out_mux_enum,
				  MT6353_AFE_TOP_CON0,
				  MT6353_RG_UL_SINE_ON_SFT,
				  MT6353_RG_UL_SINE_ON_MASK,
				  mt6353_dac_in_mux_map,
				  mt6353_dac_in_mux_values);

static const struct snd_kcontrol_new mt6353_aif_out_mux_control =
	SOC_DAPM_ENUM("AIF Out Select", mt6353_aif_out_mux_enum);

static const char *const mt6353_adc_l_mux_map[] = {
	"Idle", "AIN0", "Left Preamplifier", "Idle_1",
};

static const char *const mt6353_adc_r_mux_map[] = {
	"Idle", "AIN0", "Right Preamplifier", "Idle_1",
};

static int mt6353_adc_mux_values[] = {
	0x0, 0x1, 0x2, 0x3,
};

static SOC_VALUE_ENUM_SINGLE_DECL(mt6353_adc_l_mux_enum,
				  MT6353_AUDENC_ANA_CON0,
				  MT6353_RG_AUDADCLINPUTSEL_SFT,
				  MT6353_RG_AUDADCLINPUTSEL_MASK,
				  mt6353_adc_l_mux_map,
				  mt6353_adc_mux_values);

static const struct snd_kcontrol_new mt6353_adc_l_mux_control =
	SOC_DAPM_ENUM("ADC L Select", mt6353_adc_l_mux_enum);

static SOC_VALUE_ENUM_SINGLE_DECL(mt6353_adc_r_mux_enum,
				  MT6353_AUDENC_ANA_CON1,
				  MT6353_RG_AUDADCRINPUTSEL_SFT,
				  MT6353_RG_AUDADCRINPUTSEL_MASK,
				  mt6353_adc_r_mux_map,
				  mt6353_adc_mux_values);

static const struct snd_kcontrol_new mt6353_adc_r_mux_control =
	SOC_DAPM_ENUM("ADC R Select", mt6353_adc_r_mux_enum);

static const char *const mt6353_pga_mux_map[] = {
	"None", "AIN0", "AIN1", "AIN2",
};

static int mt6353_pga_mux_values[] = {
	0x0, 0x1, 0x2, 0x3,
};

static SOC_VALUE_ENUM_SINGLE_DECL(mt6353_pga_l_mux_enum,
				  MT6353_AUDENC_ANA_CON0,
				  MT6353_RG_AUDPREAMPLINPUTSEL_SFT,
				  MT6353_RG_AUDPREAMPLINPUTSEL_MASK,
				  mt6353_pga_mux_map,
				  mt6353_pga_mux_values);

static const struct snd_kcontrol_new mt6353_pga_l_mux_control =
	SOC_DAPM_ENUM("PGA L Select", mt6353_pga_l_mux_enum);

static SOC_VALUE_ENUM_SINGLE_DECL(mt6353_pga_r_mux_enum,
				  MT6353_AUDENC_ANA_CON1,
				  MT6353_RG_AUDPREAMPRINPUTSEL_SFT,
				  MT6353_RG_AUDPREAMPRINPUTSEL_MASK,
				  mt6353_pga_mux_map,
				  mt6353_pga_mux_values);

static const struct snd_kcontrol_new mt6353_pga_r_mux_control =
	SOC_DAPM_ENUM("PGA R Select", mt6353_pga_r_mux_enum);

/* ------------------------------------------------------------------------ */
/* DAPM event handlers                                                      */
/* ------------------------------------------------------------------------ */

static int mt6353_reg_set_clr_event(struct snd_soc_dapm_widget *w,
				    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);
	unsigned int target_val;

	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		target_val = w->on_val;
		break;
	case SND_SOC_DAPM_PRE_PMD:
		target_val = w->off_val;
		break;
	default:
		return 0;
	}

	/*
	 * Write a single-bit mask to the PMIC atomic _SET (+2) or _CLR (+4)
	 * register so sibling clock bits (e.g. AUXADC/ACCDET/ISINK/SPI) are
	 * never disturbed.
	 */
	if (target_val)
		regmap_write(cmpnt->regmap, w->reg + MT6353_REG_STRIDE,
			     BIT(w->shift));
	else
		regmap_write(cmpnt->regmap, w->reg + MT6353_REG_STRIDE * 2,
			     BIT(w->shift));

	return 0;
}

static int mt6353_ncp_event(struct snd_soc_dapm_widget *w,
			    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		/* Enable DA_600K_NCP_VA18, divide 26 MHz / 43 = 604 kHz */
		regmap_write(cmpnt->regmap, MT6353_AUDNCP_CLKDIV_CON1, 0x0001);
		regmap_write(cmpnt->regmap, MT6353_AUDNCP_CLKDIV_CON2,
			     MT6353_AUDNCP_DIV_604KHZ);
		regmap_write(cmpnt->regmap, MT6353_AUDNCP_CLKDIV_CON0, 0x0001);
		regmap_write(cmpnt->regmap, MT6353_AUDNCP_CLKDIV_CON4,
			     MT6353_AUDNCP_SOFTSTART_DEFAULT);
		break;
	case SND_SOC_DAPM_POST_PMU:
		usleep_range(250, 270);
		break;
	case SND_SOC_DAPM_POST_PMD:
		regmap_write(cmpnt->regmap, MT6353_AUDNCP_CLKDIV_CON0, 0x0000);
		regmap_write(cmpnt->regmap, MT6353_AUDNCP_CLKDIV_CON1, 0x0000);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6353_dl_ldo_event(struct snd_soc_dapm_widget *w,
			       struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		/* Enable cap-less HC LDO (1.5 V) + VA33REFGEN */
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON6,
				   MT6353_AUDDEC_ANA_CON6_DL_MASK, 0x0a41);
		/* Enable cap-less LC LDO (1.5 V) with remote sense */
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON6,
				   MT6353_AUDDEC_ANA_CON6_DL_MASK, 0x2ac1);
		/* Enable NV regulator (-1.5 V) */
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON7,
				   BIT(MT6353_RG_NVREG_EN_VAUDP15_BIT),
				   BIT(MT6353_RG_NVREG_EN_VAUDP15_BIT));
		break;
	case SND_SOC_DAPM_POST_PMD:
		/* Disable NV regulator (-1.5 V) */
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON7,
				   BIT(MT6353_RG_NVREG_EN_VAUDP15_BIT), 0);
		/* Disable HC/LC LDOs & IBIST while preserving ADC bits */
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON6,
				   MT6353_AUDDEC_ANA_CON6_DL_MASK, 0x0001);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6353_aif_in_event(struct snd_soc_dapm_widget *w,
			       struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	unsigned int rate_val = mt6353_get_dl_rate_val(cmpnt, priv->dl_rate);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		/* SDM FIFO clock, scrambler, SDM power-on */
		regmap_write(cmpnt->regmap, MT6353_AFUNC_AUD_CON2, 0x0006);
		regmap_write(cmpnt->regmap, MT6353_AFUNC_AUD_CON0, 0xc3a1);
		regmap_write(cmpnt->regmap, MT6353_AFUNC_AUD_CON2, 0x0003);
		regmap_write(cmpnt->regmap, MT6353_AFUNC_AUD_CON2, 0x000b);
		regmap_write(cmpnt->regmap, MT6353_AFE_DL_SDM_CON1, 0x001e);

		/* Configure MTKAIF downlink sample rate */
		regmap_write(cmpnt->regmap, MT6353_AFE_PMIC_NEWIF_CFG0,
			     (rate_val << 12) | 0x0330);
		regmap_write(cmpnt->regmap, MT6353_AFE_DL_SRC2_CON0_H,
			     (rate_val << 12) | 0x0300);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6353_hp_event(struct snd_soc_dapm_widget *w,
			   struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	unsigned int reg = 0;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		priv->hp_en_counter++;
		if (priv->hp_en_counter > 1)
			break;

		/* Save target gain to restore after pop-free startup */
		regmap_read(cmpnt->regmap, MT6353_ZCD_CON2, &reg);
		priv->ana_gain[MT6353_VOL_HPOUTL] = reg & 0x1f;
		priv->ana_gain[MT6353_VOL_HPOUTR] = (reg >> 7) & 0x1f;

		mt6353_hp_zcd_disable(cmpnt);
		regmap_write(cmpnt->regmap, MT6353_ZCD_CON2, 0x0f9f);
		regmap_write(cmpnt->regmap, MT6353_ZCD_CON3, 0x001f);

		/* HP & HS driver bias circuit */
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON4, 0x0700);
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON5, 0x5490);
		usleep_range(50, 60);

		/* De-OSC and pre-charge buffer sequence */
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON1, 0x0480);
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON1, 0x1480);
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON0,
				   BIT(MT6353_RG_AUDHSPWRUP_VAUDP15_BIT),
				   BIT(MT6353_RG_AUDHSPWRUP_VAUDP15_BIT));
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON1, 0x14a0);
		usleep_range(50, 60);
		break;
	case SND_SOC_DAPM_POST_PMU:
		if (priv->hp_en_counter > 1)
			break;

		/* Release pre-charge buffer and temporary HS driver */
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON1, 0x1480);
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON1, 0x0480);
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON0,
				   0x0190, 0x0000);
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON4, 0x0300);

		mt6353_hp_zcd_enable(cmpnt);
		mt6353_hp_gain_ramp(cmpnt, MT6353_HP_GAIN_0DB_IDX,
				    priv->ana_gain[MT6353_VOL_HPOUTL]);
		break;
	case SND_SOC_DAPM_PRE_PMD:
		priv->hp_en_counter--;
		if (priv->hp_en_counter > 0)
			break;
		if (priv->hp_en_counter < 0)
			priv->hp_en_counter = 0;

		mt6353_hp_zcd_disable(cmpnt);
		mt6353_hp_gain_ramp(cmpnt, priv->ana_gain[MT6353_VOL_HPOUTL],
				    MT6353_HP_GAIN_MAX_IDX);
		break;
	case SND_SOC_DAPM_POST_PMD:
		if (priv->hp_en_counter > 0)
			break;

		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON4, 0x0000);
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON1, 0x0000);
		regmap_update_bits(cmpnt->regmap, MT6353_ZCD_CON2, 0x0f9f,
				   (priv->ana_gain[MT6353_VOL_HPOUTR] << 7) |
				   priv->ana_gain[MT6353_VOL_HPOUTL]);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6353_rcv_event(struct snd_soc_dapm_widget *w,
			    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	unsigned int reg = 0;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		regmap_read(cmpnt->regmap, MT6353_ZCD_CON3, &reg);
		priv->ana_gain[MT6353_VOL_HSOUT] = reg & 0x1f;
		mt6353_hp_zcd_disable(cmpnt);
		regmap_write(cmpnt->regmap, MT6353_ZCD_CON3, 0x001f);
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON4, 0x0400);
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON5, 0x5490);
		usleep_range(50, 60);
		break;
	case SND_SOC_DAPM_POST_PMU:
		usleep_range(50, 60);
		regmap_update_bits(cmpnt->regmap, MT6353_ZCD_CON3, 0x001f,
				   priv->ana_gain[MT6353_VOL_HSOUT]);
		break;
	case SND_SOC_DAPM_POST_PMD:
		regmap_write(cmpnt->regmap, MT6353_AUDDEC_ANA_CON4, 0x0000);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6353_spk_event(struct snd_soc_dapm_widget *w,
			    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);

	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		mt6353_spk_hw_enable(cmpnt, priv->spk_mode);
		break;
	case SND_SOC_DAPM_PRE_PMD:
		mt6353_spk_hw_disable(cmpnt, priv->spk_mode);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6353_aif_out_event(struct snd_soc_dapm_widget *w,
				struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);
	unsigned int ul_val = mt6353_get_ul_rate_val(cmpnt, priv->ul_rate);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		/* Configure 50 kHz DCC clock generator */
		regmap_write(cmpnt->regmap, MT6353_AFE_DCCLK_CFG0, 0x2062);
		regmap_write(cmpnt->regmap, MT6353_AFE_DCCLK_CFG0, 0x2060);
		regmap_write(cmpnt->regmap, MT6353_AFE_DCCLK_CFG0, 0x2061);
		regmap_update_bits(cmpnt->regmap, MT6353_AFE_DCCLK_CFG1,
				   0x0100, 0x0100);

		/* Configure UL sample rate */
		regmap_update_bits(cmpnt->regmap, MT6353_AFE_UL_SRC0_CON0_H,
				   0x001f, (ul_val << 3) | (ul_val << 1));
		break;
	case SND_SOC_DAPM_POST_PMD:
		regmap_update_bits(cmpnt->regmap, MT6353_AFE_DCCLK_CFG0,
				   BIT(MT6353_RG_DCCLK_GEN_ON_BIT), 0);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6353_adc_clkgen_event(struct snd_soc_dapm_widget *w,
				   struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		/* ADC CLK from 13 MHz CLKGEN, enable LCLDO_ENC 1.8 V */
		regmap_write(cmpnt->regmap, MT6353_AUDENC_ANA_CON3, 0x0000);
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON6,
				   BIT(MT6353_RG_LCLDO_ENC_EN_VA28_BIT),
				   BIT(MT6353_RG_LCLDO_ENC_EN_VA28_BIT));
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON7,
				   BIT(MT6353_RG_LCLDO_ENC_REMOTE_SENSE_BIT) |
				   BIT(MT6353_RG_VA28REFGEN_EN_VA28_BIT),
				   BIT(MT6353_RG_LCLDO_ENC_REMOTE_SENSE_BIT) |
				   BIT(MT6353_RG_VA28REFGEN_EN_VA28_BIT));
		regmap_write(cmpnt->regmap, MT6353_AUDENC_ANA_CON6, 0x0555);
		regmap_write(cmpnt->regmap, MT6353_AUDENC_ANA_CON4, 0x0800);
		break;
	case SND_SOC_DAPM_POST_PMU:
		/* PGA stability enhance */
		regmap_update_bits(cmpnt->regmap, MT6353_AUDENC_ANA_CON3,
				   BIT(MT6353_RG_AUDSPAREPGA_BIT),
				   BIT(MT6353_RG_AUDSPAREPGA_BIT));
		break;
	case SND_SOC_DAPM_POST_PMD:
		regmap_write(cmpnt->regmap, MT6353_AUDENC_ANA_CON3, 0x0000);
		regmap_write(cmpnt->regmap, MT6353_AUDENC_ANA_CON4, 0x0000);
		regmap_write(cmpnt->regmap, MT6353_AUDENC_ANA_CON6, 0x2020);
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON7,
				   BIT(MT6353_RG_LCLDO_ENC_REMOTE_SENSE_BIT) |
				   BIT(MT6353_RG_VA28REFGEN_EN_VA28_BIT), 0);
		regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON6,
				   BIT(MT6353_RG_LCLDO_ENC_EN_VA28_BIT), 0);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6353_pga_left_event(struct snd_soc_dapm_widget *w,
				 struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		regmap_update_bits(cmpnt->regmap, MT6353_AUDENC_ANA_CON0,
				   BIT(MT6353_RG_AUDPREAMPLDCPRECHARGE_BIT) |
				   BIT(MT6353_RG_AUDPREAMPLDCCEN_BIT),
				   BIT(MT6353_RG_AUDPREAMPLDCPRECHARGE_BIT) |
				   BIT(MT6353_RG_AUDPREAMPLDCCEN_BIT));
		break;
	case SND_SOC_DAPM_POST_PMU:
		usleep_range(100, 120);
		regmap_update_bits(cmpnt->regmap, MT6353_AUDENC_ANA_CON0,
				   BIT(MT6353_RG_AUDPREAMPLDCPRECHARGE_BIT), 0);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6353_pga_right_event(struct snd_soc_dapm_widget *w,
				  struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		regmap_update_bits(cmpnt->regmap, MT6353_AUDENC_ANA_CON1,
				   BIT(MT6353_RG_AUDPREAMPRDCPRECHARGE_BIT) |
				   BIT(MT6353_RG_AUDPREAMPRDCCEN_BIT),
				   BIT(MT6353_RG_AUDPREAMPRDCPRECHARGE_BIT) |
				   BIT(MT6353_RG_AUDPREAMPRDCCEN_BIT));
		break;
	case SND_SOC_DAPM_POST_PMU:
		usleep_range(100, 120);
		regmap_update_bits(cmpnt->regmap, MT6353_AUDENC_ANA_CON1,
				   BIT(MT6353_RG_AUDPREAMPRDCPRECHARGE_BIT), 0);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6353_micbias_event(struct snd_soc_dapm_widget *w,
				struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *cmpnt = snd_soc_dapm_to_component(w->dapm);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		/* Normal power mode, VREF = 0x7 (2.5 V / 2.7 V) */
		regmap_update_bits(cmpnt->regmap, MT6353_AUDENC_ANA_CON9,
				   BIT(MT6353_RG_AUDMICBIASLOWPEN_BIT) |
				   (MT6353_RG_AUDMICBIASVREF_MASK <<
				    MT6353_RG_AUDMICBIASVREF_SFT),
				   0x7 << MT6353_RG_AUDMICBIASVREF_SFT);
		break;
	default:
		break;
	}

	return 0;
}

/* ------------------------------------------------------------------------ */
/* DAPM widgets & routes                                                    */
/* ------------------------------------------------------------------------ */

static const struct snd_soc_dapm_widget mt6353_dapm_widgets[] = {
	/* Digital audio clocks (AFE_AUDIO_TOP_CON0: 1 = powered down) */
	SND_SOC_DAPM_SUPPLY("AUDIO_TOP_AFE_CTL", MT6353_AFE_AUDIO_TOP_CON0,
			    MT6353_AUD_TOP_PDN_AFE_CTL_BIT, 1, NULL, 0),
	SND_SOC_DAPM_SUPPLY("AUDIO_TOP_DAC_CTL", MT6353_AFE_AUDIO_TOP_CON0,
			    MT6353_AUD_TOP_PDN_DAC_CTL_BIT, 1, NULL, 0),
	SND_SOC_DAPM_SUPPLY("AUDIO_TOP_ADC_CTL", MT6353_AFE_AUDIO_TOP_CON0,
			    MT6353_AUD_TOP_PDN_ADC_CTL_BIT, 1, NULL, 0),
	SND_SOC_DAPM_SUPPLY("AUDIO_TOP_PWR_CLK", MT6353_AFE_AUDIO_TOP_CON0,
			    MT6353_AUD_TOP_PWR_CLK_DIS_CTL_BIT, 1, NULL, 0),
	SND_SOC_DAPM_SUPPLY("AUDIO_TOP_PDN_RESERVED", MT6353_AFE_AUDIO_TOP_CON0,
			    MT6353_AUD_TOP_PDN_RESERVED_BIT, 1, NULL, 0),
	SND_SOC_DAPM_SUPPLY("AFE_ON", MT6353_AFE_UL_DL_CON0,
			    MT6353_RG_AFE_ON_BIT, 0, NULL, 0),

	/* PMIC global audio clocks & bias (verified mt6353_hw.h offsets) */
	SND_SOC_DAPM_SUPPLY("AUDGLB", MT6353_AUDDEC_ANA_CON8,
			    MT6353_RG_AUDGLB_PWRDN_VA28_BIT, 1, NULL, 0),
	SND_SOC_DAPM_SUPPLY("CLKSQ Audio", MT6353_TOP_CLKSQ,
			    MT6353_RG_CLKSQ_EN_AUD_BIT, 0,
			    mt6353_reg_set_clr_event,
			    SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_SUPPLY("AUDIF_CK", MT6353_CLK_CKPDN_CON0,
			    MT6353_CLK_AUDIF_CK_PDN_BIT, 1,
			    mt6353_reg_set_clr_event,
			    SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_SUPPLY("AUD_CK", MT6353_CLK_CKPDN_CON0,
			    MT6353_CLK_AUD_CK_PDN_BIT, 1,
			    mt6353_reg_set_clr_event,
			    SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_SUPPLY("AUDNCP_CK", MT6353_CLK_CKPDN_CON0,
			    MT6353_CLK_AUDNCP_CK_PDN_BIT, 1,
			    mt6353_reg_set_clr_event,
			    SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),

	/* Negative charge pump & DL LDO supplies */
	SND_SOC_DAPM_SUPPLY("NCP", MT6353_AUDNCP_CLKDIV_CON3,
			    MT6353_RG_DIVCKS_PWD_NCP_BIT, 1,
			    mt6353_ncp_event,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("DL LDO", SND_SOC_NOPM, 0, 0,
			    mt6353_dl_ldo_event,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("IBIST", MT6353_AUDDEC_ANA_CON6,
			    MT6353_RG_AUDIBIASPWRDN_VAUDP15_BIT, 1, NULL, 0),
	SND_SOC_DAPM_SUPPLY("AUD_CLK", MT6353_AUDDEC_ANA_CON6,
			    MT6353_RG_RSTB_DECODER_VA28_BIT, 0, NULL, 0),

	SND_SOC_DAPM_SUPPLY("DL Digital Clock", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("DL Power Supply", SND_SOC_NOPM, 0, 0, NULL, 0),

	/* AIF RX (downlink from SoC AFE ADDA) */
	SND_SOC_DAPM_AIF_IN_E("AIF_RX", "AIF1 Playback", 0,
			      MT6353_AFE_DL_SRC2_CON0_L,
			      MT6353_RG_DL_2_SRC_ON_TMP_CTL_PRE_BIT, 0,
			      mt6353_aif_in_event, SND_SOC_DAPM_PRE_PMU),

	/* Sine generator */
	SND_SOC_DAPM_SUPPLY("SGEN DL Enable", MT6353_AFE_SGEN_CFG0,
			    MT6353_SGEN_C_DAC_EN_CTL_BIT, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("SGEN MUTE", MT6353_AFE_SGEN_CFG0,
			    MT6353_SGEN_C_MUTE_SW_CTL_BIT, 1, NULL, 0),
	SND_SOC_DAPM_SUPPLY("SGEN DL SRC", MT6353_AFE_DL_SRC2_CON0_L,
			    MT6353_RG_DL_2_SRC_ON_TMP_CTL_PRE_BIT, 0, NULL, 0),
	SND_SOC_DAPM_INPUT("SGEN DL"),

	/* DACs */
	SND_SOC_DAPM_MUX("DAC In Mux", SND_SOC_NOPM, 0, 0,
			 &mt6353_dac_in_mux_control),
	SND_SOC_DAPM_DAC("DACL", NULL, MT6353_AUDDEC_ANA_CON0,
			 MT6353_RG_AUDDACLPWRUP_VAUDP15_BIT, 0),
	SND_SOC_DAPM_SUPPLY("DACL_BIASGEN", MT6353_AUDDEC_ANA_CON0,
			    MT6353_RG_AUD_DAC_PWL_UP_VA28_BIT, 0, NULL, 0),
	SND_SOC_DAPM_DAC("DACR", NULL, MT6353_AUDDEC_ANA_CON0,
			 MT6353_RG_AUDDACRPWRUP_VAUDP15_BIT, 0),
	SND_SOC_DAPM_SUPPLY("DACR_BIASGEN", MT6353_AUDDEC_ANA_CON0,
			    MT6353_RG_AUD_DAC_PWR_UP_VA28_BIT, 0, NULL, 0),

	/* Headphone outputs */
	SND_SOC_DAPM_MUX("HPL Mux", SND_SOC_NOPM, 0, 0,
			 &mt6353_hpl_mux_control),
	SND_SOC_DAPM_MUX("HPR Mux", SND_SOC_NOPM, 0, 0,
			 &mt6353_hpr_mux_control),
	SND_SOC_DAPM_OUT_DRV_E("HPL Power", MT6353_AUDDEC_ANA_CON0,
			       MT6353_RG_AUDHPLPWRUP_VAUDP15_BIT, 0, NULL, 0,
			       mt6353_hp_event,
			       SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			       SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_OUT_DRV_E("HPR Power", MT6353_AUDDEC_ANA_CON0,
			       MT6353_RG_AUDHPRPWRUP_VAUDP15_BIT, 0, NULL, 0,
			       mt6353_hp_event,
			       SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			       SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_POST_PMD),

	/* Receiver (handset earpiece) */
	SND_SOC_DAPM_MUX("RCV Mux", SND_SOC_NOPM, 0, 0,
			 &mt6353_rcv_mux_control),
	SND_SOC_DAPM_SUPPLY("RCV Stability Enh", MT6353_AUDDEC_ANA_CON1,
			    MT6353_RG_HSOUTPUTSTBENH_VAUDP15_BIT, 0, NULL, 0),
	SND_SOC_DAPM_OUT_DRV_E("RCV Buffer", MT6353_AUDDEC_ANA_CON0,
			       MT6353_RG_AUDHSPWRUP_VAUDP15_BIT, 0, NULL, 0,
			       mt6353_rcv_event,
			       SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			       SND_SOC_DAPM_POST_PMD),

	/* Speaker (Class-D / Class-AB via IV buffer) */
	SND_SOC_DAPM_MUX("SPK IV Mux", SND_SOC_NOPM, 0, 0,
			 &mt6353_spk_iv_mux_control),
	SND_SOC_DAPM_OUT_DRV("SPK IV Buffer", MT6353_SPK_ANA_CON3,
			     MT6353_RG_AUDIVLPWRUP_VAUDP12_BIT, 0, NULL, 0),
	SND_SOC_DAPM_OUT_DRV_E("Speaker Amp", SND_SOC_NOPM, 0, 0, NULL, 0,
			       mt6353_spk_event,
			       SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),

	SND_SOC_DAPM_OUTPUT("Receiver"),
	SND_SOC_DAPM_OUTPUT("Headphone L"),
	SND_SOC_DAPM_OUTPUT("Headphone R"),
	SND_SOC_DAPM_OUTPUT("Speaker Out"),

	/* Uplink (capture) */
	SND_SOC_DAPM_AIF_OUT_E("AIF1TX", "AIF1 Capture", 0,
			       MT6353_AFE_UL_SRC0_CON0_L,
			       MT6353_RG_UL_SRC_ON_TMP_CTL_BIT, 0,
			       mt6353_aif_out_event,
			       SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),

	SND_SOC_DAPM_SUPPLY_S("ADC CLKGEN", MT6353_SUPPLY_SUBSEQ_ENABLE,
			      MT6353_AUDDEC_ANA_CON6,
			      MT6353_RG_RSTB_ENCODER_VA28_BIT, 0,
			      mt6353_adc_clkgen_event,
			      SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			      SND_SOC_DAPM_POST_PMD),

	SND_SOC_DAPM_MUX("AIF Out Mux", SND_SOC_NOPM, 0, 0,
			 &mt6353_aif_out_mux_control),
	SND_SOC_DAPM_MUX("ADC L Mux", SND_SOC_NOPM, 0, 0,
			 &mt6353_adc_l_mux_control),
	SND_SOC_DAPM_MUX("ADC R Mux", SND_SOC_NOPM, 0, 0,
			 &mt6353_adc_r_mux_control),

	SND_SOC_DAPM_ADC("ADC L", NULL, MT6353_AUDENC_ANA_CON0,
			 MT6353_RG_AUDADCLPWRUP_BIT, 0),
	SND_SOC_DAPM_ADC("ADC R", NULL, MT6353_AUDENC_ANA_CON1,
			 MT6353_RG_AUDADCRPWRUP_BIT, 0),

	SND_SOC_DAPM_MUX("PGA L Mux", SND_SOC_NOPM, 0, 0,
			 &mt6353_pga_l_mux_control),
	SND_SOC_DAPM_MUX("PGA R Mux", SND_SOC_NOPM, 0, 0,
			 &mt6353_pga_r_mux_control),

	SND_SOC_DAPM_PGA_E("PGA L", MT6353_AUDENC_ANA_CON0,
			   MT6353_RG_AUDPREAMPLON_BIT, 0, NULL, 0,
			   mt6353_pga_left_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU),
	SND_SOC_DAPM_PGA_E("PGA R", MT6353_AUDENC_ANA_CON1,
			   MT6353_RG_AUDPREAMPRON_BIT, 0, NULL, 0,
			   mt6353_pga_right_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU),

	/* Mic biases (both live in MT6353_AUDENC_ANA_CON9) */
	SND_SOC_DAPM_SUPPLY_S("Mic Bias 0", MT6353_SUPPLY_SUBSEQ_MICBIAS,
			      MT6353_AUDENC_ANA_CON9,
			      MT6353_RG_AUDPWDBMICBIAS0_BIT, 0,
			      mt6353_micbias_event, SND_SOC_DAPM_PRE_PMU),
	SND_SOC_DAPM_SUPPLY_S("Mic Bias 1", MT6353_SUPPLY_SUBSEQ_MICBIAS,
			      MT6353_AUDENC_ANA_CON9,
			      MT6353_RG_AUDPWDBMICBIAS1_BIT, 0,
			      mt6353_micbias_event, SND_SOC_DAPM_PRE_PMU),

	SND_SOC_DAPM_INPUT("AIN0"),
	SND_SOC_DAPM_INPUT("AIN1"),
	SND_SOC_DAPM_INPUT("AIN2"),
};

static const struct snd_soc_dapm_route mt6353_dapm_routes[] = {
	/* Capture */
	{"AIF1TX", NULL, "AIF Out Mux"},
	{"AIF1TX", NULL, "AUDGLB"},
	{"AIF1TX", NULL, "CLKSQ Audio"},
	{"AIF1TX", NULL, "AFE_ON"},
	{"AIF1TX", NULL, "AUDIO_TOP_AFE_CTL"},
	{"AIF1TX", NULL, "AUDIO_TOP_ADC_CTL"},
	{"AIF1TX", NULL, "AUDIO_TOP_PWR_CLK"},
	{"AIF1TX", NULL, "AUDIO_TOP_PDN_RESERVED"},

	{"AIF Out Mux", "Normal Path", "ADC L"},
	{"AIF Out Mux", "Normal Path", "ADC R"},

	{"ADC L", NULL, "ADC L Mux"},
	{"ADC L", NULL, "AUD_CK"},
	{"ADC L", NULL, "AUDIF_CK"},
	{"ADC L", NULL, "ADC CLKGEN"},
	{"ADC R", NULL, "ADC R Mux"},
	{"ADC R", NULL, "AUD_CK"},
	{"ADC R", NULL, "AUDIF_CK"},
	{"ADC R", NULL, "ADC CLKGEN"},

	{"ADC L Mux", "AIN0", "AIN0"},
	{"ADC L Mux", "Left Preamplifier", "PGA L"},
	{"ADC R Mux", "AIN0", "AIN0"},
	{"ADC R Mux", "Right Preamplifier", "PGA R"},

	{"PGA L", NULL, "PGA L Mux"},
	{"PGA R", NULL, "PGA R Mux"},
	{"PGA L Mux", "AIN0", "AIN0"},
	{"PGA L Mux", "AIN1", "AIN1"},
	{"PGA L Mux", "AIN2", "AIN2"},
	{"PGA R Mux", "AIN0", "AIN0"},
	{"PGA R Mux", "AIN1", "AIN1"},
	{"PGA R Mux", "AIN2", "AIN2"},

	{"AIN0", NULL, "Mic Bias 0"},
	{"AIN1", NULL, "Mic Bias 1"},
	{"AIN2", NULL, "Mic Bias 0"},

	/* Downlink supplies */
	{"DL Power Supply", NULL, "AUDGLB"},
	{"DL Power Supply", NULL, "CLKSQ Audio"},
	{"DL Power Supply", NULL, "AUD_CK"},
	{"DL Power Supply", NULL, "AUDIF_CK"},
	{"DL Power Supply", NULL, "AUDNCP_CK"},
	{"DL Power Supply", NULL, "NCP"},
	{"DL Power Supply", NULL, "DL LDO"},
	{"DL Power Supply", NULL, "IBIST"},
	{"DL Power Supply", NULL, "AUD_CLK"},

	{"DL Digital Clock", NULL, "AUDIO_TOP_AFE_CTL"},
	{"DL Digital Clock", NULL, "AUDIO_TOP_DAC_CTL"},
	{"DL Digital Clock", NULL, "AUDIO_TOP_PWR_CLK"},
	{"DL Digital Clock", NULL, "AUDIO_TOP_PDN_RESERVED"},
	{"DL Digital Clock", NULL, "AFE_ON"},

	{"AIF_RX", NULL, "DL Digital Clock"},

	/* Downlink path */
	{"DAC In Mux", "Normal Path", "AIF_RX"},
	{"DAC In Mux", "Sgen", "SGEN DL"},
	{"SGEN DL", NULL, "SGEN DL SRC"},
	{"SGEN DL", NULL, "SGEN MUTE"},
	{"SGEN DL", NULL, "SGEN DL Enable"},
	{"SGEN DL", NULL, "DL Digital Clock"},

	{"DACL", NULL, "DAC In Mux"},
	{"DACL", NULL, "DL Power Supply"},
	{"DACL", NULL, "DACL_BIASGEN"},
	{"DACR", NULL, "DAC In Mux"},
	{"DACR", NULL, "DL Power Supply"},
	{"DACR", NULL, "DACR_BIASGEN"},

	/* Headphone path */
	{"HPL Mux", "Audio Playback", "DACL"},
	{"HPR Mux", "Audio Playback", "DACR"},
	{"HPL Mux", "LoudSPK Playback", "DACL"},
	{"HPR Mux", "LoudSPK Playback", "DACR"},
	{"HPL Power", NULL, "HPL Mux"},
	{"HPR Power", NULL, "HPR Mux"},
	{"Headphone L", NULL, "HPL Power"},
	{"Headphone R", NULL, "HPR Power"},

	/* Receiver path */
	{"RCV Mux", "Voice Playback", "DACL"},
	{"RCV Buffer", NULL, "RCV Mux"},
	{"RCV Buffer", NULL, "RCV Stability Enh"},
	{"Receiver", NULL, "RCV Buffer"},

	/* Speaker path */
	{"SPK IV Mux", "Playback", "DACL"},
	{"SPK IV Buffer", NULL, "SPK IV Mux"},
	{"Speaker Amp", NULL, "SPK IV Buffer"},
	{"Speaker Out", NULL, "Speaker Amp"},
};

/* ------------------------------------------------------------------------ */
/* Component & platform driver                                              */
/* ------------------------------------------------------------------------ */

static int mt6353_component_set_jack(struct snd_soc_component *cmpnt,
				     struct snd_soc_jack *jack, void *data)
{
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);

	priv->jack = jack;
	return 0;
}

static int mt6353_codec_init_reg(struct snd_soc_component *cmpnt)
{
	/* Disable audio 26 MHz CLKSQ */
	regmap_write(cmpnt->regmap, MT6353_TOP_CLKSQ_CLR,
		     BIT(MT6353_RG_CLKSQ_EN_AUD_BIT));
	regmap_update_bits(cmpnt->regmap, MT6353_TOP_CLKSQ,
			   BIT(MT6353_RG_CLKSQ_EN_AUD_BIT), 0);

	/* Power down AUDGLB (AUDDEC_ANA_CON8 bit 1 = 1) */
	regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON8,
			   BIT(MT6353_RG_AUDGLB_PWRDN_VA28_BIT),
			   BIT(MT6353_RG_AUDGLB_PWRDN_VA28_BIT));

	/* Gate audio digital and speaker clocks (atomic _SET registers) */
	regmap_write(cmpnt->regmap, MT6353_CLK_CKPDN_CON0_SET,
		     MT6353_CLK_AUD_PDN_MASK);
	regmap_write(cmpnt->regmap, MT6353_CLK_CKPDN_CON3_SET,
		     MT6353_CLK_SPK_PDN_MASK);

	/* Disable HP L/R and HS short-circuit protection */
	regmap_update_bits(cmpnt->regmap, MT6353_AUDDEC_ANA_CON0,
			   BIT(MT6353_RG_AUDHSSCDISABLE_VAUDP15_BIT) |
			   BIT(MT6353_RG_AUDHPLSCDISABLE_VAUDP15_BIT) |
			   BIT(MT6353_RG_AUDHPRSCDISABLE_VAUDP15_BIT),
			   BIT(MT6353_RG_AUDHSSCDISABLE_VAUDP15_BIT) |
			   BIT(MT6353_RG_AUDHPLSCDISABLE_VAUDP15_BIT) |
			   BIT(MT6353_RG_AUDHPRSCDISABLE_VAUDP15_BIT));

	/* Power off MICBIAS1 by default */
	regmap_update_bits(cmpnt->regmap, MT6353_AUDENC_ANA_CON9,
			   BIT(MT6353_RG_AUDPWDBMICBIAS1_BIT), 0);

	/* Reverse PMIC MTKAIF clock polarity */
	regmap_update_bits(cmpnt->regmap, MT6353_AFE_PMIC_NEWIF_CFG2,
			   0x8000, 0x8000);

	return 0;
}

static int mt6353_codec_probe(struct snd_soc_component *cmpnt)
{
	struct mt6353_priv *priv = snd_soc_component_get_drvdata(cmpnt);

	snd_soc_component_init_regmap(cmpnt, priv->regmap);

	priv->ana_gain[MT6353_VOL_HSOUT] = MT6353_HP_GAIN_0DB_IDX;
	priv->ana_gain[MT6353_VOL_HPOUTL] = MT6353_HP_GAIN_0DB_IDX;
	priv->ana_gain[MT6353_VOL_HPOUTR] = MT6353_HP_GAIN_0DB_IDX;
	priv->ana_gain[MT6353_VOL_MICAMP1] = 3;
	priv->ana_gain[MT6353_VOL_MICAMP2] = 3;
	priv->dl_rate = 48000;
	priv->ul_rate = 48000;

	return mt6353_codec_init_reg(cmpnt);
}

static const struct snd_soc_component_driver mt6353_soc_component_driver = {
	.probe			= mt6353_codec_probe,
	.set_jack		= mt6353_component_set_jack,
	.controls		= mt6353_snd_controls,
	.num_controls		= ARRAY_SIZE(mt6353_snd_controls),
	.dapm_widgets		= mt6353_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(mt6353_dapm_widgets),
	.dapm_routes		= mt6353_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(mt6353_dapm_routes),
	.endianness		= 1,
};

static int mt6353_codec_driver_probe(struct platform_device *pdev)
{
	struct mt6353_priv *priv;
	unsigned int clksq_val = 0;
	int ret;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!priv->regmap)
		return -ENODEV;

	priv->dev = &pdev->dev;
	priv->spk_mode = MT6353_SPK_MODE_CLASS_D;
	dev_set_drvdata(&pdev->dev, priv);

	/* Verify PMIC wrapper accessibility via true MT6353_TOP_CLKSQ (0x0244) */
	ret = regmap_read(priv->regmap, MT6353_TOP_CLKSQ, &clksq_val);
	if (ret)
		return ret;

	return devm_snd_soc_register_component(&pdev->dev,
					       &mt6353_soc_component_driver,
					       mt6353_dai_driver,
					       ARRAY_SIZE(mt6353_dai_driver));
}

static const struct of_device_id mt6353_of_match[] = {
	{ .compatible = "mediatek,mt6353-sound", },
	{}
};
MODULE_DEVICE_TABLE(of, mt6353_of_match);

static struct platform_driver mt6353_codec_driver = {
	.driver = {
		.name = "mt6353-sound",
		.of_match_table = mt6353_of_match,
	},
	.probe = mt6353_codec_driver_probe,
};
module_platform_driver(mt6353_codec_driver);

MODULE_DESCRIPTION("MediaTek MT6353 PMIC ALSA SoC codec driver");
MODULE_LICENSE("GPL");
