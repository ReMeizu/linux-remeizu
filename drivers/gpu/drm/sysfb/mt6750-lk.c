// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6750 Meizu LK handoff. Use only a bootloader-excluded scanout.
 * No fixed framebuffer address, early memory edits or display MMIO.
 */
#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/platform_data/simplefb.h>
#include <linux/platform_device.h>
#include <linux/unaligned.h>

/*
 * Both LK builds use layer 0 at fb_base, DP_COLOR_BGRA8888 and a pitch
 * of ALIGN(width, 32) * 4. Layer 3 starts one buffer later. Leave it alone.
 * The tag has no geometry. Limit it to the observed 720p panel variants.
 */
#define LK_VRAM_SIZE	0xc90000U
#define LK_LCM_OFFSET	20

static int __init mt6750_lk_framebuffer_init(void)
{
	const struct simplefb_platform_data mode = {
		.width = 720,
		.height = 1280,
		.stride = ALIGN(720, 32) * 4,
		.format = "a8r8g8b8",
	};
	struct platform_device *pdev;
	struct device_node *other;
	struct resource res;
	const char *panel;
	const u8 *tag;
	u64 base;
	int len;

	if (!of_chosen || !of_machine_is_compatible("mediatek,mt6750"))
		return 0;
	if (of_machine_is_compatible("meizu,m3s"))
		panel = "otm1285a_boe_dsi_vdo_by";
	else if (of_machine_is_compatible("meizu,u10"))
		panel = "otm1285a_dsi_vdo_yj";
	else
		return 0;

	for_each_compatible_node(other, NULL, "simple-framebuffer") {
		if (of_device_is_available(other)) {
			of_node_put(other);
			return 0;
		}
	}

	/*
	 * Raw little-endian LK tag, not FDT cells. Offsets 0/8/12/16/20:
	 * fb_base (u64), panel found, fps, VRAM bytes, NUL-terminated LCM.
	 * The split atag,videolfb-* properties in vendor DTBs are defaults.
	 */
	tag = of_get_property(of_chosen, "atag,videolfb", &len);
	if (!tag || len < 0 || (size_t)len < LK_LCM_OFFSET + strlen(panel) + 1 ||
	    get_unaligned_le32(tag + 8) != 1 ||
	    get_unaligned_le32(tag + 16) != LK_VRAM_SIZE ||
	    memcmp(tag + LK_LCM_OFFSET, panel, strlen(panel) + 1)) {
		pr_info("mt6750-lk: missing or unsupported videolfb tag\n");
		return 0;
	}

	/*
	 * The LK output engine is 32-bit. Refuse holes and addresses within
	 * RAM, including no-map memory. The entire carveout must start at the
	 * first byte past RAM and be clear of other reservations/resources.
	 */
	base = get_unaligned_le64(tag);
	if (!base || !IS_ALIGNED(base, PAGE_SIZE) ||
	    base > BIT_ULL(32) - LK_VRAM_SIZE ||
	    base != memblock_end_of_DRAM() ||
	    memblock_is_region_reserved(base, LK_VRAM_SIZE) ||
	    region_intersects(base, LK_VRAM_SIZE, IORESOURCE_MEM,
			      IORES_DESC_NONE) != REGION_DISJOINT) {
		pr_warn("mt6750-lk: rejecting unsafe framebuffer layout\n");
		return 0;
	}

	res = (struct resource)DEFINE_RES_MEM(base, mode.height * mode.stride);
	pdev = platform_device_register_resndata(NULL, "simple-framebuffer",
						PLATFORM_DEVID_AUTO, &res, 1,
						&mode, sizeof(mode));
	if (IS_ERR(pdev)) {
		pr_warn("mt6750-lk: registration failed: %pe\n", pdev);
		return PTR_ERR(pdev);
	}

	pr_info("mt6750-lk: registered %s %ux%u stride %u %pR\n",
		panel, mode.width, mode.height, mode.stride, &res);
	return 0;
}
subsys_initcall(mt6750_lk_framebuffer_init);
