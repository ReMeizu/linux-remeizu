// SPDX-License-Identifier: GPL-2.0-only
/*
 * Meizu L681 (MT6755), M2 Note (MT6753) and M5s (MT6753) LK framebuffer
 * handoff. Uses only a bootloader-excluded scanout matching verified stock
 * LK atag,videolfb tags. No fixed physical addresses, early memory edits,
 * or display MMIO writes.
 */
#include <linux/array_size.h>
#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/platform_data/simplefb.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/unaligned.h>

/*
 * Raw little-endian LK tag, not FDT cells. Offsets 0/8/12/16/20:
 *   fb_base (u64), islcmfound (u32), fps (u32), vram_size (u32),
 *   NUL-terminated LCM driver name.
 *
 * All three stock LK builds configure OVL0 layer 0 at fb_base with pitch
 * ALIGN(width, 32) * 4:
 *   - L681:   DP_COLOR_BGRA8888 (0x01002002) -> a8r8g8b8, 1080x1920, vram 0x1be0000
 *   - M5s:    DP_COLOR_BGRA8888 (0x01002002) -> a8r8g8b8, 720x1280,  vram 0xc90000
 *   - M2Note: DP_COLOR_RGBA8888 (0x01002022) -> a8b8g8r8, 1080x1920, vram 0x1be0000
 */
#define LK_LCM_OFFSET		20U
#define LK_VRAM_FHD		0x1be0000U
#define LK_VRAM_HD720		0xc90000U

struct meizu_lk_board {
	const char *soc;
	const char *board;
	const char *panel;
	u32 vram_size;
	struct simplefb_platform_data mode;
};

static const struct meizu_lk_board meizu_lk_boards[] __initconst = {
	{
		.soc = "mediatek,mt6755",
		.board = "meizu,l681",
		.panel = "hx8399_fhd_dsi_vdo_txd_auo_al1518",
		.vram_size = LK_VRAM_FHD,
		.mode = {
			.width = 1080,
			.height = 1920,
			.stride = ALIGN(1080, 32) * 4,
			.format = "a8r8g8b8",
		},
	},
	{
		.soc = "mediatek,mt6753",
		.board = "meizu,m2note",
		.panel = "nt35532_fhd_dsi_vdo_sharp",
		.vram_size = LK_VRAM_FHD,
		.mode = {
			.width = 1080,
			.height = 1920,
			.stride = ALIGN(1080, 32) * 4,
			.format = "a8b8g8r8",
		},
	},
	{
		.soc = "mediatek,mt6753",
		.board = "meizu,m5s",
		.panel = "ili9881_CA_hd720_dsi_vdo_yassy",
		.vram_size = LK_VRAM_HD720,
		.mode = {
			.width = 720,
			.height = 1280,
			.stride = ALIGN(720, 32) * 4,
			.format = "a8r8g8b8",
		},
	},
};

static const struct meizu_lk_board * __init meizu_lk_match_board(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(meizu_lk_boards); i++) {
		if (of_machine_is_compatible(meizu_lk_boards[i].soc) &&
		    of_machine_is_compatible(meizu_lk_boards[i].board))
			return &meizu_lk_boards[i];
	}

	return NULL;
}

static int __init meizu_other_lk_framebuffer_init(void)
{
	const struct meizu_lk_board *cfg;
	struct platform_device *pdev;
	struct device_node *other;
	struct resource res;
	const u8 *tag;
	size_t panel_len;
	u64 base, fb_size;
	int len;

	if (!of_chosen)
		return 0;
	cfg = meizu_lk_match_board();
	if (!cfg)
		return 0;

	for_each_compatible_node(other, NULL, "simple-framebuffer") {
		if (of_device_is_available(other)) {
			of_node_put(other);
			return 0;
		}
	}

	panel_len = strlen(cfg->panel);
	tag = of_get_property(of_chosen, "atag,videolfb", &len);
	if (!tag || len < 0 || (size_t)len < LK_LCM_OFFSET + panel_len + 1 ||
	    get_unaligned_le32(tag + 8) != 1 ||
	    get_unaligned_le32(tag + 16) != cfg->vram_size ||
	    memcmp(tag + LK_LCM_OFFSET, cfg->panel, panel_len + 1)) {
		pr_info("meizu-lk-other: missing or unsupported videolfb tag\n");
		return 0;
	}

	/*
	 * The LK OVL engine is 32-bit. Refuse holes and addresses within RAM,
	 * including no-map memory. The entire VRAM carveout must start at the
	 * first byte past RAM and be clear of other reservations/resources.
	 */
	base = get_unaligned_le64(tag);
	fb_size = (u64)cfg->mode.height * cfg->mode.stride;
	if (!base || !IS_ALIGNED(base, PAGE_SIZE) ||
	    fb_size > cfg->vram_size ||
	    base > BIT_ULL(32) - cfg->vram_size ||
	    base != memblock_end_of_DRAM() ||
	    memblock_is_region_reserved(base, cfg->vram_size) ||
	    region_intersects(base, cfg->vram_size, IORESOURCE_MEM,
			      IORES_DESC_NONE) != REGION_DISJOINT) {
		pr_warn("meizu-lk-other: rejecting unsafe framebuffer layout\n");
		return 0;
	}

	res = (struct resource)DEFINE_RES_MEM(base, fb_size);
	pdev = platform_device_register_resndata(NULL, "simple-framebuffer",
						PLATFORM_DEVID_AUTO, &res, 1,
						&cfg->mode, sizeof(cfg->mode));
	if (IS_ERR(pdev)) {
		pr_warn("meizu-lk-other: registration failed: %pe\n", pdev);
		return PTR_ERR(pdev);
	}

	pr_info("meizu-lk-other: registered %s (%s) %ux%u stride %u %s %pR\n",
		cfg->board, cfg->panel, cfg->mode.width, cfg->mode.height,
		cfg->mode.stride, cfg->mode.format, &res);
	return 0;
}
subsys_initcall(meizu_other_lk_framebuffer_init);
