/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Meizu Linux mainline project
 *
 * Register level support for the MediaTek CONSYS (Wi-Fi/BT/GPS combo)
 * subsystem of the MT6735/MT6735M/MT6737M, MT6750/MT6755 and MT6797 SoCs.
 *
 * The CONSYS block is powered from the AP SPM controller, clocked through
 * topckgen and keeps its firmware in DRAM shared with the AP.  This file
 * implements the register sequences recovered from the vendor "conn_soc"
 * driver (mtk_wcn_consys_hw.c, wmt_plat_alps.c), translated to the modern
 * register-map, clock, interrupt and reserved-memory APIs.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/reset.h>

#include "connsys.h"
#include "connsys_hw.h"

/* --- offsets inside the CONN MCU / HIF windows ------------------------ */
#define CONNSYS_CHIP_ID_OFF		0x0008
#define CONNSYS_MCU_CFG_ACR_OFF		0x0110
#define CONNSYS_CPUPCR_OFF		0x0160

#define CONNSYS_MCU_CFG_ACR_MBIST_BIT	BIT(18)

#define BTIF_HANDSHAKE_OFF		0x6c
#define CONNSYS_BTIF_DMA_LAST_OFF	0x7c

/* Accepted values of the CONNSYS silicon chip id register (MCU +0x08) */
#define CONNSYS_CHIP_ID_MT6735		0x0321
#define CONNSYS_CHIP_ID_MT6735M		0x0335
#define CONNSYS_CHIP_ID_MT6735S		0x0337
#define CONNSYS_CHIP_ID_MT6755		0x0326
#define CONNSYS_CHIP_ID_MT6797		0x0279

#define CONNSYS_CHIP_ID_POLL_RETRIES	10

static bool connsys_hw_chip_id_valid(enum connsys_fw_family family, u32 val)
{
	switch (family) {
	case CONNSYS_FW_FAMILY_MT6735:
		return val == CONNSYS_CHIP_ID_MT6735 ||
		       val == CONNSYS_CHIP_ID_MT6735M ||
		       val == CONNSYS_CHIP_ID_MT6735S;
	case CONNSYS_FW_FAMILY_MT6755:
		return val == CONNSYS_CHIP_ID_MT6755;
	case CONNSYS_FW_FAMILY_MT6797:
		return val == CONNSYS_CHIP_ID_MT6797;
	default:
		return false;
	}
}

/*
 * Register accessors.  They are called with cd->lock held (or from probe
 * before the device is published), as the windows are shared by the whole
 * suite.
 */
static inline void connsys_wr(struct connsys_dev *cd, enum connsys_reg_block blk,
			      u32 off, u32 val)
{
	writel(val, cd->regs[blk] + off);
}

static inline u32 connsys_rd(struct connsys_dev *cd, enum connsys_reg_block blk,
			     u32 off)
{
	return readl(cd->regs[blk] + off);
}

static void connsys_rmw(struct connsys_dev *cd, enum connsys_reg_block blk,
			u32 off, u32 clear, u32 set)
{
	u32 val = connsys_rd(cd, blk, off);

	val &= ~clear;
	val |= set;
	connsys_wr(cd, blk, off, val);
}

/*
 * The BGF line is in fact the connection-free "BTIF bridge" interrupt: it
 * fires when the MCU raises a firmware problem that the AP has to drain.
 * Reading CPUPCR acknowledges the source and gives the dump a marker.
 */
static irqreturn_t connsys_bgf_isr(int irq, void *data)
{
	struct connsys_dev *cd = data;

	dev_warn_ratelimited(cd->dev,
			     "BGF interrupt from CONNSYS, CPUPCR=0x%08x\n",
			     connsys_rd(cd, CONNSYS_REG_MCU, CONNSYS_CPUPCR_OFF));
	return IRQ_HANDLED;
}

static irqreturn_t connsys_wdt_isr(int irq, void *data)
{
	struct connsys_dev *cd = data;
	unsigned long flags;

	spin_lock_irqsave(&cd->launch_lock, flags);
	cd->wdt_events++;
	spin_unlock_irqrestore(&cd->launch_lock, flags);

	dev_warn_ratelimited(cd->dev, "CONNSYS watchdog bite (#%u)\n",
			     cd->wdt_events);
	return IRQ_HANDLED;
}

/*
 * CONN2AP: the MCU wants the AP attention (HIF data available, MCU log
 * flushed...).  The STP RX path is polled from the BTIF interrupt, so the
 * handler only wakes the power-management path.
 */
static irqreturn_t connsys_conn2ap_isr(int irq, void *data)
{
	struct connsys_dev *cd = data;

	wake_up_interruptible_all(&cd->launcher_wq);
	return IRQ_HANDLED;
}

void connsys_activate_irqs(struct connsys_dev *cd)
{
	static const char *const names[] = { "bgf", "wdt", "conn2ap" };
	irq_handler_t const handlers[] = {
		connsys_bgf_isr, connsys_wdt_isr, connsys_conn2ap_isr,
	};
	int *const irqs[] = { &cd->bgf_irq, &cd->wdt_irq, &cd->conn2ap_irq };
	int i, ret;

	if (cd->irq_ready)
		return;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		if (*irqs[i] < 0)
			continue;
		ret = devm_request_threaded_irq(cd->dev, *irqs[i], NULL,
						handlers[i], IRQF_ONESHOT,
						dev_name(cd->dev), cd);
		if (ret) {
			dev_err(cd->dev, "cannot request the %s interrupt: %d\n",
				names[i], ret);
			*irqs[i] = -ENXIO;
		}
	}

	/* The BTIF line is the STP data path: it must never be shared. */
	if (cd->btif_irq > 0) {
		ret = devm_request_irq(cd->dev, cd->btif_irq,
				       connsys_btif_isr, 0, "btif", cd);
		if (ret) {
			dev_err(cd->dev, "cannot request the BTIF interrupt: %d\n",
				ret);
			cd->btif_irq = -ENXIO;
		}
	}

	cd->irq_ready = true;
}

void connsys_deactivate_irqs(struct connsys_dev *cd)
{
	int *const irqs[] = { &cd->bgf_irq, &cd->wdt_irq, &cd->conn2ap_irq };
	int i;

	if (!cd->irq_ready)
		return;

	if (cd->btif_irq > 0)
		devm_free_irq(cd->dev, cd->btif_irq, cd);

	for (i = 0; i < ARRAY_SIZE(irqs); i++) {
		if (*irqs[i] < 0)
			continue;
		devm_free_irq(cd->dev, *irqs[i], cd);
	}
	cd->irq_ready = false;
}

/*
 * mediatek,connsys.yaml specifies two exclusive register windows ("mcu",
 * "btif") and an optional APDMA pair ("btif_tx_dma", "btif_rx_dma").
 * Shared system blocks (SPM MTCMOS + INFRA TOPAXI bus protection, infracfg
 * EMI remap / sleep mask, and TOPRGU CPU SW reset) are obtained via
 * power-domains, mediatek,infracfg syscon, and resets instead of claiming
 * conflicting MMIO regions.
 */
int connsys_map_resources(struct connsys_dev *cd)
{
	struct platform_device *pdev = to_platform_device(cd->dev);
	struct device_node *np = cd->dev->of_node;
	const u32 last[ARRAY_SIZE(connsys_window_names)] = {
		[CONNSYS_REG_MCU] = CONNSYS_CPUPCR_OFF,
		[CONNSYS_REG_BTIF] = BTIF_HANDSHAKE_OFF,
		[CONNSYS_REG_MAX] = CONNSYS_BTIF_DMA_LAST_OFF,
		[CONNSYS_REG_MAX + 1] = CONNSYS_BTIF_DMA_LAST_OFF,
	};
	struct connsys_window windows[ARRAY_SIZE(connsys_window_names)];
	struct resource *res[ARRAY_SIZE(windows)];
	int i, count, ret;

	count = of_property_count_strings(np, "reg-names");
	if (!connsys_valid_window_count(count) ||
	    platform_get_resource(pdev, IORESOURCE_MEM, count))
		return dev_err_probe(cd->dev, -EINVAL, "invalid reg/reg-names count\n");

	for (i = 0; i < count; i++) {
		const char *error;

		res[i] = platform_get_resource(pdev, IORESOURCE_MEM, i);
		if (!res[i] || (res[i]->flags & IORESOURCE_UNSET))
			return dev_err_probe(cd->dev, -EINVAL, "missing %s resource\n",
					     connsys_window_names[i]);
		windows[i].name = res[i]->name;
		windows[i].start = res[i]->start;
		windows[i].end = res[i]->end;
		error = connsys_check_window(windows, i, last[i]);
		if (error)
			return dev_err_probe(cd->dev, -EINVAL, "%s %pR: %s\n",
					     connsys_window_names[i], res[i], error);
	}

	if (!of_property_present(np, "power-domains"))
		return dev_err_probe(cd->dev, -EINVAL, "missing power-domains property\n");

	cd->infracfg = syscon_regmap_lookup_by_phandle(np, "mediatek,infracfg");
	if (IS_ERR(cd->infracfg))
		return dev_err_probe(cd->dev, PTR_ERR(cd->infracfg),
				     "failed to get mediatek,infracfg regmap\n");

	cd->rst_cpu = devm_reset_control_get_exclusive(cd->dev, "connsys_cpu");
	if (IS_ERR(cd->rst_cpu))
		return dev_err_probe(cd->dev, PTR_ERR(cd->rst_cpu),
				     "failed to get connsys_cpu reset\n");

	for (i = 0; i < CONNSYS_REG_MAX; i++) {
		cd->regs[i] = devm_ioremap_resource(cd->dev, res[i]);
		if (IS_ERR(cd->regs[i]))
			return PTR_ERR(cd->regs[i]);
		cd->reg_phys[i] = res[i]->start;
	}

	cd->btif = cd->regs[CONNSYS_REG_BTIF];
	cd->btif_phys = cd->reg_phys[CONNSYS_REG_BTIF];
	ret = platform_get_irq_byname_optional(pdev, "btif");
	if (ret == -EPROBE_DEFER)
		return ret;
	cd->btif_irq = ret > 0 ? ret : -ENXIO;

	cd->clk_cfg = devm_clk_get_optional(cd->dev, "connsys_cfg");
	if (IS_ERR(cd->clk_cfg))
		return PTR_ERR(cd->clk_cfg);
	cd->clk_emi = devm_clk_get_optional(cd->dev, "connsys_emi");
	if (IS_ERR(cd->clk_emi))
		return PTR_ERR(cd->clk_emi);
	cd->clk_btif = devm_clk_get_optional(cd->dev, "btif");
	if (IS_ERR(cd->clk_btif))
		return PTR_ERR(cd->clk_btif);
	cd->clk_btif_dma = devm_clk_get_optional(cd->dev, "btif_dma");
	if (IS_ERR(cd->clk_btif_dma))
		return PTR_ERR(cd->clk_btif_dma);

	if (cd->clk_emi) {
		ret = clk_prepare_enable(cd->clk_emi);
		if (ret)
			return ret;
	}
	if (cd->clk_btif) {
		ret = clk_prepare_enable(cd->clk_btif);
		if (ret)
			goto err_emi;
	}
	if (cd->clk_btif_dma) {
		ret = clk_prepare_enable(cd->clk_btif_dma);
		if (ret)
			goto err_btif;
	}

	pm_runtime_enable(cd->dev);
	cd->pm_runtime_enabled = true;
	cd->timeout_ms = 100;

	return 0;

err_btif:
	clk_disable_unprepare(cd->clk_btif);
err_emi:
	clk_disable_unprepare(cd->clk_emi);
	return ret;
}

void connsys_unmap_resources(struct connsys_dev *cd)
{
	if (cd->pm_runtime_enabled) {
		pm_runtime_disable(cd->dev);
		cd->pm_runtime_enabled = false;
	}
	if (cd->clk_cfg_enabled) {
		clk_disable_unprepare(cd->clk_cfg);
		cd->clk_cfg_enabled = false;
	}
	if (cd->clk_btif_dma)
		clk_disable_unprepare(cd->clk_btif_dma);
	if (cd->clk_btif)
		clk_disable_unprepare(cd->clk_btif);
	if (cd->clk_emi)
		clk_disable_unprepare(cd->clk_emi);
}

/**
 * connsys_power_on - power on CONNSYS MTCMOS and release MCU from reset
 * @cd: CONNSYS device state (caller holds cd->lock)
 *
 * Follows the verified stock 3.18 sequence (mtk_wcn_consys_hw.c): mask
 * CONN2AP sleep where required (MT6797), assert TOPRGU CPU SW reset, power
 * on the CONN MTCMOS domain and release INFRA TOPAXI protection via genpd,
 * enable the AP bus clock (MT6735), verify the MCU silicon chip id, enable
 * high-speed MBIST in MCU_CFG_ACR, and finally deassert CPU SW reset.
 */
int connsys_power_on(struct connsys_dev *cd)
{
	const struct connsys_soc_data *soc = cd->soc;
	u32 hw_id = 0;
	int retry, ret;

	lockdep_assert_held(&cd->lock);

	if (cd->state > CONNSYS_POWER_OFF)
		return 0;

	/* 1. Mask CONN2AP sleep wakeup on SoCs that require it (MT6797). */
	if (soc->conn2ap_mask_off) {
		ret = regmap_set_bits(cd->infracfg, soc->conn2ap_mask_off,
				      soc->conn2ap_mask_bit);
		if (ret)
			return ret;
	}

	/* 2. Hold the CONNSYS MCU in SW reset while powering on MTCMOS. */
	ret = reset_control_assert(cd->rst_cpu);
	if (ret)
		return ret;

	/* 3. Power on CONN MTCMOS and release INFRA TOPAXI bus protection. */
	ret = pm_runtime_resume_and_get(cd->dev);
	if (ret < 0) {
		dev_err(cd->dev, "failed to power on CONN domain: %d\n", ret);
		return ret;
	}

	/* 4. Wait for 26 MHz clock and memory PD de-assertion. */
	usleep_range(10, 20);

	/* 5. Enable AP-side CONNMCU bus clock where present (MT6735). */
	if (cd->clk_cfg) {
		ret = clk_prepare_enable(cd->clk_cfg);
		if (ret)
			goto err_pm;
		cd->clk_cfg_enabled = true;
	}

	/* 6. Poll the MCU silicon chip id register until the bus responds. */
	for (retry = CONNSYS_CHIP_ID_POLL_RETRIES; retry > 0; retry--) {
		hw_id = connsys_rd(cd, CONNSYS_REG_MCU, CONNSYS_CHIP_ID_OFF);
		if (connsys_hw_chip_id_valid(soc->family, hw_id))
			break;
		msleep(20);
	}
	if (!retry) {
		dev_err(cd->dev, "%s CONNSYS chip id mismatch: 0x%08x\n",
			soc->name, hw_id);
		ret = -ENODEV;
		goto err_clk;
	}

	/* 7. Enable high-speed MBIST (MCU_CFG_ACR bit 18) before reset release. */
	connsys_rmw(cd, CONNSYS_REG_MCU, CONNSYS_MCU_CFG_ACR_OFF,
		    0, CONNSYS_MCU_CFG_ACR_MBIST_BIT);

	/* 8. Release the CONNSYS MCU from SW reset. */
	ret = reset_control_deassert(cd->rst_cpu);
	if (ret)
		goto err_clk;

	msleep(20);

	cd->state = CONNSYS_POWER_ON;
	dev_dbg(cd->dev, "%s powered on (hw id 0x%04x)\n", soc->name, hw_id);
	return 0;

err_clk:
	if (cd->clk_cfg_enabled) {
		clk_disable_unprepare(cd->clk_cfg);
		cd->clk_cfg_enabled = false;
	}
err_pm:
	pm_runtime_put_sync(cd->dev);
	return ret;
}

/**
 * connsys_power_off - assert MCU reset and power down the CONN domain
 * @cd: CONNSYS device state (caller holds cd->lock)
 */
void connsys_power_off(struct connsys_dev *cd)
{
	const struct connsys_soc_data *soc = cd->soc;

	lockdep_assert_held(&cd->lock);

	if (cd->state == CONNSYS_POWER_OFF)
		return;

	reset_control_assert(cd->rst_cpu);

	if (cd->clk_cfg_enabled) {
		clk_disable_unprepare(cd->clk_cfg);
		cd->clk_cfg_enabled = false;
	}

	pm_runtime_put_sync(cd->dev);

	cd->state = CONNSYS_POWER_OFF;
	dev_dbg(cd->dev, "%s powered off\n", soc->name);
}

/**
 * connsys_read_chip_id - read (and sanity check) the CONNSYS chip id
 * @cd: CONNSYS device state (caller holds cd->lock)
 * @chip_id: output silicon chip id read from MCU +0x08
 *
 * The MCU configuration block exposes a silicon id at +0x08.  With the
 * domain collapsed the bus floats, so zeros and all-ones are rejected.
 * The silicon id is *not* the same as the SoC id reported to userspace;
 * the DT tells which SoC the kernel runs on.
 */
int connsys_read_chip_id(struct connsys_dev *cd, u32 *chip_id)
{
	u32 val;

	lockdep_assert_held(&cd->lock);

	val = connsys_rd(cd, CONNSYS_REG_MCU, CONNSYS_CHIP_ID_OFF);
	if (!val || val == 0xffffffffU) {
		dev_err(cd->dev, "invalid CONNSYS chip id 0x%08x\n", val);
		return -ENODEV;
	}

	*chip_id = val;
	return 0;
}

/**
 * connsys_emi_setup - wire the reserved DRAM window to CONNSYS
 * @cd: CONNSYS device state (caller holds cd->lock)
 *
 * CONNSYS and the AP share a DRAM window: firmware, HIF rings and the MCU
 * log buffer live there.  An optional "memory-region" phandle selects the
 * reserved region published by the boot loader; the 1 MiB aligned base and
 * enable bit (BIT(12)) are programmed into the infracfg EMI remap register.
 */
int connsys_emi_setup(struct connsys_dev *cd)
{
	const struct connsys_soc_data *soc = cd->soc;
	struct device_node *rmem_np;
	struct reserved_mem *rmem;
	u32 base = 0, val;
	int ret;

	lockdep_assert_held(&cd->lock);

	rmem_np = of_parse_phandle(cd->dev->of_node, "memory-region", 0);
	if (rmem_np) {
		rmem = of_reserved_mem_lookup(rmem_np);
		of_node_put(rmem_np);
		if (!rmem)
			return -EPROBE_DEFER;
		base = lower_32_bits(rmem->base);
	}

	ret = of_reserved_mem_device_init(cd->dev);
	if (ret && ret != -ENODEV)
		return ret;

	if (base) {
		val = ((base >> soc->emi_map_shift) & soc->emi_map_mask) |
		      soc->emi_map_en_bit;
		ret = regmap_update_bits(cd->infracfg, soc->emi_map_off,
					 soc->emi_map_mask | soc->emi_map_en_bit,
					 val);
		if (ret)
			return ret;
	}

	dev_dbg(cd->dev, "CONNSYS EMI window at 0x%08x\n", base);
	return 0;
}

int connsys_request_firmware(struct connsys_dev *cd, const char *name,
			     const struct firmware **fw)
{
	int ret;

	ret = request_firmware(fw, name, cd->dev);
	if (ret) {
		dev_err(cd->dev, "firmware %s not available: %d\n", name, ret);
		return ret;
	}
	dev_dbg(cd->dev, "firmware %s loaded (%zu bytes)\n", name, (*fw)->size);
	return 0;
}

void connsys_release_firmware(const struct firmware *fw)
{
	if (fw)
		release_firmware(fw);
}

/* ------------------------------------------------------------------ */
/* BTIF: the UART-shaped AP<->CONNSYS transport used for STP           */
/* ------------------------------------------------------------------ */

#define CONNSYS_BTIF_BASE_MASK		GENMASK_ULL(39, 12)
#define CONNSYS_BTIF_DMA_LEN		0x10
#define CONNSYS_BTIF_REG_LEN		0x100

#define BTIF_RBR_OFF			0x00	/* rx		*/
#define BTIF_THR_OFF			0x00	/* tx		*/
#define BTIF_IER_OFF			0x04
#define BTIF_IIR_OFF			0x08	/* read		*/
#define BTIF_FIFOCTRL_OFF		0x08	/* write	*/
#define BTIF_FAKELCR_OFF		0x0c
#define BTIF_LSR_OFF			0x14
#define BTIF_SLEEP_EN_OFF		0x48
#define BTIF_DMA_EN_OFF			0x4c
#define BTIF_RTOCNT_OFF			0x54
#define BTIF_TRI_LVL_OFF		0x60
#define BTIF_WAK_OFF			0x64
#define BTIF_WAT_TIME_OFF		0x68

#define BTIF_IER_TXEEN			BIT(1)
#define BTIF_IER_RXFEN			BIT(0)

#define BTIF_FIFOCTRL_CLR_RX		BIT(1)
#define BTIF_FIFOCTRL_CLR_TX		BIT(2)

#define BTIF_LSR_DR			BIT(0)
#define BTIF_LSR_THRE			BIT(5)

#define BTIF_TRI_LVL_TX(x)		(((x) & 0xf) << 0)
#define BTIF_TRI_LVL_RX(x)		(((x) & 0x7) << 4)

#define BTIF_WAK_WAKE			BIT(0)

#define BTIF_RX_TIMEOUT_COUNT		0x10	/* chars before a rx timeout irq */

static inline u32 btif_rd(struct connsys_dev *cd, u32 off)
{
	return readl(cd->btif + off);
}

static inline void btif_wr(struct connsys_dev *cd, u32 off, u32 val)
{
	writel(val, cd->btif + off);
}

/**
 * connsys_btif_chip_reset - keep the CONNSYS side of BTIF in reset
 *
 * On the integrated parts the BTIF/STP engine belongs to CONNSYS: it is
 * placed in the "fake LCR" reset mode and its FIFOs are cleared.  The MCU
 * comes out of reset later when the launcher runs the boot script.
 *
 * @cd: CONSYS device
 */
int connsys_btif_chip_reset(struct connsys_dev *cd)
{
	lockdep_assert_held(&cd->lock);

	if (!cd->btif)
		return 0;

	btif_wr(cd, BTIF_FAKELCR_OFF, 0);
	btif_wr(cd, BTIF_FIFOCTRL_OFF,
		BTIF_FIFOCTRL_CLR_RX | BTIF_FIFOCTRL_CLR_TX);
	btif_wr(cd, BTIF_IER_OFF, 0);
	btif_wr(cd, BTIF_SLEEP_EN_OFF, 0);

	return 0;
}

/**
 * connsys_btif_open - program BTIF for 8-bit STP transfers
 *
 * RX interrupts are enabled with a one-character FIFO threshold; TX is
 * polled so that a full-size STP fragment never needs a TX interrupt.
 *
 * @cd: CONSYS device
 */
int connsys_btif_open(struct connsys_dev *cd)
{
	lockdep_assert_held(&cd->lock);

	if (!cd->btif)
		return -ENODEV;

	btif_wr(cd, BTIF_FAKELCR_OFF, 0);
	btif_wr(cd, BTIF_FIFOCTRL_OFF,
		BTIF_FIFOCTRL_CLR_RX | BTIF_FIFOCTRL_CLR_TX);
	btif_wr(cd, BTIF_RTOCNT_OFF, BTIF_RX_TIMEOUT_COUNT);
	btif_wr(cd, BTIF_TRI_LVL_OFF,
		BTIF_TRI_LVL_TX(CONNSYS_BTIF_TX_FIFO / 2) | BTIF_TRI_LVL_RX(1));
	btif_wr(cd, BTIF_WAT_TIME_OFF, 0);
	btif_wr(cd, BTIF_HANDSHAKE_OFF, 0);
	btif_wr(cd, BTIF_SLEEP_EN_OFF, 0);
	btif_wr(cd, BTIF_IER_OFF, BTIF_IER_RXFEN);

	return 0;
}

void connsys_btif_close(struct connsys_dev *cd)
{
	lockdep_assert_held(&cd->lock);

	if (!cd->btif)
		return;

	btif_wr(cd, BTIF_IER_OFF, 0);
	btif_wr(cd, BTIF_SLEEP_EN_OFF, 0);
}

/**
 * connsys_btif_tx - push a packet into the BTIF TX FIFO
 *
 * Called with cd->tx_lock held.  The THRE bit tells when the holding
 * register has room; a short spin is used while the MCU drains the FIFO.
 *
 * @cd: CONSYS device
 * @data: bytes to push
 * @len: number of bytes
 */
int connsys_btif_tx(struct connsys_dev *cd, const u8 *data, size_t len)
{
	size_t i;
	u32 val;

	if (!cd->btif)
		return -ENODEV;

	for (i = 0; i < len; i++) {
		int spin = 1000;

		/* wake the MCU side out of deep sleep before the burst */
		if (!i)
			btif_wr(cd, BTIF_WAK_OFF, BTIF_WAK_WAKE);

		while (spin--) {
			val = btif_rd(cd, BTIF_LSR_OFF);
			if (val & BTIF_LSR_THRE)
				break;
			udelay(1);
		}
		if (spin < 0) {
			dev_err_ratelimited(cd->dev, "BTIF TX FIFO stuck\n");
			return -EAGAIN;
		}
		btif_wr(cd, BTIF_THR_OFF, data[i]);
	}

	return 0;
}

irqreturn_t connsys_btif_isr(int irq, void *data)
{
	struct connsys_dev *cd = data;

	/* mask the RX interrupt until the work item re-arms it */
	if (cd->btif)
		btif_wr(cd, BTIF_IER_OFF, 0);
	schedule_work(&cd->rx_work);

	return IRQ_HANDLED;
}

/**
 * connsys_btif_rx - drain the BTIF RX FIFO
 *
 * @cd: CONSYS device
 * @buf: destination buffer
 * @len: buffer size
 */
size_t connsys_btif_rx(struct connsys_dev *cd, u8 *buf, size_t len)
{
	size_t n = 0;
	u32 val;

	if (!cd->btif)
		return 0;

	while (n < len && (val = btif_rd(cd, BTIF_LSR_OFF)) &
			  BTIF_LSR_DR)
		buf[n++] = btif_rd(cd, BTIF_RBR_OFF);

	/* reading LSR once clears the timeout condition on the FIFO */
	if (!n)
		btif_rd(cd, BTIF_IIR_OFF);

	if (n < len)
		btif_wr(cd, BTIF_IER_OFF, BTIF_IER_RXFEN);

	return n;
}


