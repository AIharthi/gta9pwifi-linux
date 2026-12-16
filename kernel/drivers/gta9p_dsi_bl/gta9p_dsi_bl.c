// SPDX-License-Identifier: GPL-2.0-only
/*
 * Real hardware MIPI-DSI DCS backlight driver for Samsung Galaxy Tab A9+ Wi-Fi
 * (SM-X210 / gta9pwifi, Qualcomm SM6375) running on simpledrm.
 *
 * The Tab A9+ panels (Chipone ICNL9951R/9958R, Himax HX83102J, Jadard JD9366TS,
 * FocalTech FT8203) control their LED backlight via MIPI-DSI DCS 0x51 (12-bit
 * DBV, 0x000..0xFFF) rather than a discrete I2C backlight IC.
 *
 * When running under simpledrm (with ABL's DSI0 video link still active), this
 * driver sends DCS 0x51 packets during BLLP via Qualcomm DSI 6G v2.4's built-in
 * TPG DMA FIFO (zero external DMA / zero SMMU interaction) and exposes standard
 * /sys/class/backlight/gta9p-backlight.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>

#define DSI0_PHYS_BASE				0x05e94000
#define DSI0_REG_SIZE				0x400

/* Qualcomm DSI 6G v2.4 register offsets (includes +4 DSI_6G_REG_SHIFT) */
#define DSI_6G_HW_VERSION			0x000
#define DSI_CTRL				0x004
#define DSI_CTRL_ENABLE				BIT(0)
#define DSI_CTRL_VID_MODE_EN			BIT(1)
#define DSI_CTRL_CMD_MODE_EN			BIT(2)

#define DSI_COMMAND_MODE_DMA_CTRL		0x03c
#define DSI_CMD_DMA_EMBEDDED_HS			0x10000000
#define DSI_CMD_DMA_EMBEDDED_LP			0x14000000

#define DSI_DMA_CMD_LENGTH			0x04c
#define DSI_RDBK_DATA0				0x06c
#define DSI_CMD_MODE_DMA_SW_TRIGGER		0x090

#define DSI_INT_CTRL				0x110
#define DSI_INT_CMD_DMA_DONE			BIT(0)
#define DSI_INT_BTA_DONE			BIT(20)
#define DSI_INT_MASK_BITS			0xaaaaaaaaU

#define DSI_TEST_PATTERN_GEN_CTRL		0x15c
#define DSI_TPG_CMD_DMA_FIFO_EN			0x00030006

#define DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL	0x17c
#define DSI_RDBK_DATA_CTRL			0x1d4
#define DSI_TPG_DMA_FIFO_RESET			0x1ec

#define GTA9P_BL_MAX				0xfff
#define GTA9P_BL_MIN_NONZERO			0x20

struct gta9p_dsi_bl {
	void __iomem *base;
	struct backlight_device *bd;
	struct mutex lock;
	bool ft8203_format;
	u16 current_bl;
};

static struct gta9p_dsi_bl *g_bl;

static void dsi_reset_tpg_fifo(void __iomem *base)
{
	writel(0, base + DSI_TEST_PATTERN_GEN_CTRL);
	writel(1, base + DSI_TPG_DMA_FIFO_RESET);
	wmb();
	udelay(2);
	writel(0, base + DSI_TPG_DMA_FIFO_RESET);
	wmb();
}

static void dsi_clear_int(void __iomem *base, u32 bits)
{
	u32 val = readl(base + DSI_INT_CTRL);

	/* Odd bits are interrupt enable masks; even bits are W1C status bits */
	writel((val & DSI_INT_MASK_BITS) | bits, base + DSI_INT_CTRL);
}

static int gta9p_dsi_send_bl(struct gta9p_dsi_bl *bl, u16 level)
{
	u8 hi, lo;
	u32 ctrl, status, w0, w1;
	int ret;

	if (bl->ft8203_format) {
		hi = (level >> 4) & 0xff;
		lo = level & 0x0f;
	} else {
		hi = (level >> 8) & 0x0f;
		lo = level & 0xff;
	}

	/*
	 * Qualcomm DSI embedded-mode DCS Long Write (0x39), WC=3: { 0x51, hi, lo }
	 * Word 0: [WC_LSB=0x03, WC_MSB=0x00, DT=0x39, FLAGS=0xC0 (LAST|LONG)]
	 * Word 1: [0x51, hi, lo, 0xFF (pad)]
	 */
	w0 = 0xc0390003U;
	w1 = 0xff000051U | ((u32)hi << 8) | ((u32)lo << 16);

	mutex_lock(&bl->lock);

	ctrl = readl(bl->base + DSI_CTRL);
	if (!(ctrl & DSI_CTRL_ENABLE)) {
		mutex_unlock(&bl->lock);
		return -ENODEV;
	}
	if (!(ctrl & DSI_CTRL_CMD_MODE_EN))
		writel(ctrl | DSI_CTRL_CMD_MODE_EN, bl->base + DSI_CTRL);

	dsi_clear_int(bl->base, DSI_INT_CMD_DMA_DONE);
	dsi_reset_tpg_fifo(bl->base);

	writel(DSI_TPG_CMD_DMA_FIFO_EN, bl->base + DSI_TEST_PATTERN_GEN_CTRL);
	writel(w0, bl->base + DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL);
	writel(w1, bl->base + DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL);

	writel(DSI_CMD_DMA_EMBEDDED_HS, bl->base + DSI_COMMAND_MODE_DMA_CTRL);
	writel(8, bl->base + DSI_DMA_CMD_LENGTH);
	wmb();
	writel(1, bl->base + DSI_CMD_MODE_DMA_SW_TRIGGER);

	ret = readl_poll_timeout(bl->base + DSI_INT_CTRL, status,
				 status & DSI_INT_CMD_DMA_DONE, 200, 100000);

	dsi_clear_int(bl->base, DSI_INT_CMD_DMA_DONE);
	dsi_reset_tpg_fifo(bl->base);

	if (!ret)
		bl->current_bl = level;

	mutex_unlock(&bl->lock);
	return ret;
}

static int gta9p_dsi_read_dcs1(struct gta9p_dsi_bl *bl, u8 reg, u8 *out)
{
	u32 status, data0;
	u32 w0 = 0xa0060000U | reg; /* DCS Read 0-param (0x06), LAST | BTA */
	int ret;

	mutex_lock(&bl->lock);

	writel(1, bl->base + DSI_RDBK_DATA_CTRL);
	writel(0, bl->base + DSI_RDBK_DATA_CTRL);
	dsi_clear_int(bl->base, DSI_INT_CMD_DMA_DONE | DSI_INT_BTA_DONE);
	dsi_reset_tpg_fifo(bl->base);

	writel(DSI_TPG_CMD_DMA_FIFO_EN, bl->base + DSI_TEST_PATTERN_GEN_CTRL);
	writel(w0, bl->base + DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL);
	writel(0, bl->base + DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL);

	writel(DSI_CMD_DMA_EMBEDDED_LP, bl->base + DSI_COMMAND_MODE_DMA_CTRL);
	writel(4, bl->base + DSI_DMA_CMD_LENGTH);
	wmb();
	writel(1, bl->base + DSI_CMD_MODE_DMA_SW_TRIGGER);

	ret = readl_poll_timeout(bl->base + DSI_INT_CTRL, status,
				 status & DSI_INT_BTA_DONE, 200, 100000);
	if (!ret) {
		data0 = readl(bl->base + DSI_RDBK_DATA0);
		if ((data0 >> 24) == 0x21)
			*out = (data0 >> 16) & 0xff;
		else
			ret = -EIO;
	}

	dsi_clear_int(bl->base, DSI_INT_CMD_DMA_DONE | DSI_INT_BTA_DONE);
	dsi_reset_tpg_fifo(bl->base);

	mutex_unlock(&bl->lock);
	return ret;
}

static int gta9p_bl_update_status(struct backlight_device *bd)
{
	struct gta9p_dsi_bl *bl = bl_get_data(bd);
	int level = backlight_get_brightness(bd);

	if (level > GTA9P_BL_MAX)
		level = GTA9P_BL_MAX;
	else if (level > 0 && level < GTA9P_BL_MIN_NONZERO)
		level = GTA9P_BL_MIN_NONZERO;

	return gta9p_dsi_send_bl(bl, (u16)level);
}

static int gta9p_bl_get_brightness(struct backlight_device *bd)
{
	struct gta9p_dsi_bl *bl = bl_get_data(bd);

	return bl->current_bl;
}

static const struct backlight_ops gta9p_bl_ops = {
	.update_status = gta9p_bl_update_status,
	.get_brightness = gta9p_bl_get_brightness,
};

static int __init gta9p_dsi_bl_init(void)
{
	struct backlight_properties props = {};
	struct gta9p_dsi_bl *bl;
	const char *bootargs = NULL;
	u32 hw_ver, ctrl;
	u8 dcs_hi = 0;
	int ret;

	bl = kzalloc(sizeof(*bl), GFP_KERNEL);
	if (!bl)
		return -ENOMEM;

	mutex_init(&bl->lock);
	bl->base = ioremap(DSI0_PHYS_BASE, DSI0_REG_SIZE);
	if (!bl->base) {
		ret = -ENOMEM;
		goto err_free;
	}

	hw_ver = readl(bl->base + DSI_6G_HW_VERSION);
	ctrl = readl(bl->base + DSI_CTRL);
	if ((hw_ver >> 28) != 2 || !(ctrl & DSI_CTRL_ENABLE)) {
		pr_err("gta9p_dsi_bl: DSI0 not active (ver=0x%08x ctrl=0x%08x)\n",
		       hw_ver, ctrl);
		ret = -ENODEV;
		goto err_unmap;
	}

	if (of_chosen &&
	    of_property_read_string(of_chosen, "bootargs", &bootargs) == 0 &&
	    bootargs && strstr(bootargs, "ft8203"))
		bl->ft8203_format = true;

	/* Query current panel brightness (high byte of 12-bit DBV) */
	if (gta9p_dsi_read_dcs1(bl, 0x52, &dcs_hi) == 0) {
		if (bl->ft8203_format)
			bl->current_bl = ((u16)dcs_hi << 4) | 0x0f;
		else
			bl->current_bl = (((u16)(dcs_hi & 0x0f)) << 8) | 0x80;
		if (bl->current_bl > GTA9P_BL_MAX)
			bl->current_bl = GTA9P_BL_MAX;
	} else {
		bl->current_bl = 0x0c00;
	}

	props.type = BACKLIGHT_RAW;
	props.max_brightness = GTA9P_BL_MAX;
	props.brightness = bl->current_bl;
	props.power = BACKLIGHT_POWER_ON;

	bl->bd = backlight_device_register("gta9p-backlight", NULL, bl,
					   &gta9p_bl_ops, &props);
	if (IS_ERR(bl->bd)) {
		ret = PTR_ERR(bl->bd);
		goto err_unmap;
	}

	g_bl = bl;
	pr_info("gta9p_dsi_bl: registered hardware MIPI-DSI backlight (hw=0x%08x, initial=%u/%u)\n",
		hw_ver, bl->current_bl, GTA9P_BL_MAX);
	return 0;

err_unmap:
	iounmap(bl->base);
err_free:
	kfree(bl);
	return ret;
}

static void __exit gta9p_dsi_bl_exit(void)
{
	if (!g_bl)
		return;
	backlight_device_unregister(g_bl->bd);
	iounmap(g_bl->base);
	kfree(g_bl);
	g_bl = NULL;
}

module_init(gta9p_dsi_bl_init);
module_exit(gta9p_dsi_bl_exit);

MODULE_DESCRIPTION("Hardware MIPI-DSI DCS backlight driver for Samsung Galaxy Tab A9+ (SM-X210)");
MODULE_AUTHOR("AIharthi / gta9pwifi-linux");
MODULE_LICENSE("GPL");
