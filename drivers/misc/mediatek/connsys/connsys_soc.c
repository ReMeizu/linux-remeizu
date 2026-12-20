/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Meizu Linux mainline project
 *
 * SoC descriptions for the MediaTek CONSYS controller.
 *
 * Verified against the stock 3.18 drivers:
 *   MT6735/37M/53 : mt6735/include/mtk_wcn_consys_hw.h & mtk_wcn_consys_hw.c
 *   MT6750/MT6755 : mt6755/include/mtk_wcn_consys_hw.h & mtk_wcn_consys_hw.c
 *   MT6797        : mt6797/include/mtk_wcn_consys_hw.h & mtk_wcn_consys_hw.c
 *
 * Note that stock 3.18 mapped an 8 KiB window starting at 0x10000000
 * covering both topckgen (0x10000000) and infracfg/infrasys (0x10001000)
 * on MT6755/MT6797, whereas MT6735 places infracfg at 0x10000000.  The
 * offsets below are relative to the SoC's infracfg/infrasys syscon node.
 * SPM MTCMOS and INFRA TOPAXI bus protection are delegated to the MediaTek
 * power-domain driver (drivers/pmdomain/mediatek/).
 */

#include <linux/sizes.h>

#include "connsys.h"
#include "connsys_hw.h"

/*
 * MT6735 / MT6735M / MT6737M / MT6753 (M5c, M5s, M2 Note)
 *
 *   infracfg@10000000 +0x0320  EMI base remap: ((base >> 20) & 0xfff) | BIT(12)
 */
const struct connsys_soc_data connsys_soc_mt6735 = {
	.name		= "MT6735",
	.chip_id	= CONNSYS_CHIP_MT6735,
	.family		= CONNSYS_FW_FAMILY_MT6735,
	.emi_map_off	= 0x0320,
	.emi_map_shift	= 20,
	.emi_map_mask	= GENMASK(11, 0),
	.emi_map_en_bit	= BIT(12),
	.rom_patch	= "ROMv2_lm_patch_001.bin",
	.firmware	= "WIFI_RAM_CODE_6735",
};

/*
 * MT6750 / MT6755 / MT6755M (U10, M3 Note, M3s, M6, M6T, L681, M681)
 *
 *   infrasys@10001000 +0x0340  EMI base remap (stock 0x10000000 + 0x1340)
 */
const struct connsys_soc_data connsys_soc_mt6755 = {
	.name		= "MT6755",
	.chip_id	= CONNSYS_CHIP_MT6755,
	.family		= CONNSYS_FW_FAMILY_MT6755,
	.emi_map_off	= 0x0340,
	.emi_map_shift	= 20,
	.emi_map_mask	= GENMASK(11, 0),
	.emi_map_en_bit	= BIT(12),
	.rom_patch	= "ROMv2_lm_patch_001.bin",
	.firmware	= "WIFI_RAM_CODE_6755",
};

/*
 * MT6797 / MT6797X (MX6)
 *
 *   infrasys@10001000 +0x0340  EMI base remap (stock 0x10000000 + 0x1340)
 *   infrasys@10001000 +0x0350  CONN2AP sleep mask bit 8 (stock +0x1350)
 */
const struct connsys_soc_data connsys_soc_mt6797 = {
	.name		= "MT6797",
	.chip_id	= CONNSYS_CHIP_MT6797,
	.family		= CONNSYS_FW_FAMILY_MT6797,
	.emi_map_off	= 0x0340,
	.emi_map_shift	= 20,
	.emi_map_mask	= GENMASK(11, 0),
	.emi_map_en_bit	= BIT(12),
	.conn2ap_mask_off = 0x0350,
	.conn2ap_mask_bit = BIT(8),
	.rom_patch	= "ROMv3_patch_0000_0001.bin",
	.firmware	= "WIFI_RAM_CODE_6797",
};

const struct connsys_soc_data *connsys_soc_by_chip_id(u32 chip_id)
{
	switch (chip_id) {
	case CONNSYS_CHIP_MT6735:
	case CONNSYS_CHIP_MT6735M:
	case CONNSYS_CHIP_MT6735S:
		return &connsys_soc_mt6735;
	case CONNSYS_CHIP_MT6755:
	case CONNSYS_CHIP_MT6755M:
	case CONNSYS_CHIP_MT6750:
		return &connsys_soc_mt6755;
	case CONNSYS_CHIP_MT6797:
		return &connsys_soc_mt6797;
	default:
		return NULL;
	}
}
