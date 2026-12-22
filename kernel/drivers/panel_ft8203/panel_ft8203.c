// SPDX-License-Identifier: GPL-2.0-only
/*
 * FocalTech FT8203 TDDI 1200x1920 DSC 1.1 video-mode MIPI-DSI panel driver
 * Samsung Galaxy Tab A9+ Wi-Fi (SM-X210 / SM-X210R / gta9pwifi)
 *
 * Supports all three stock FT8203 panel variants extracted from the stock DTBO:
 *   - focaltech,ft8203-wt       (ft8203_wt_dsi_vdo_90hz_focaltech)
 *   - focaltech,ft8203-apf-boe  (focaltech_ft8203_wt_dsi_vdo_90hz_apf_boe)
 *   - focaltech,ft8203-dsbj-inx (dsbj_ft8203_wt_dsi_vdo_90hz_inx)
 *
 * When matched via "focaltech,ft8203-wt", /chosen/bootargs is also inspected
 * so a single FT8203 DTB automatically picks apf_boe or dsbj if advertised by
 * the Samsung bootloader's msm_drm.dsi_display0= command line argument.
 *
 * UNTESTED on physical SM-X210R hardware. Use module params debug=1 or
 * force_init=1 and scripts/gta9p-diag.sh for bring-up diagnostics.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/string.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

#define DSI0_BASE_ADDR		0x05e94000
#define DSI0_MAP_SIZE		0x300
#define DSI0_REG_CTRL		0x004
#define DSI0_REG_STATUS0	0x008
#define DSI0_REG_FIFO_STATUS	0x00c
#define DSI0_REG_RESET		0x118	/* write-only; never read! */
#define DSI0_REG_CLK_CTRL	0x11c
#define DSI0_REG_VID_COMP_CTRL	0x2a0
#define DSI0_CLK_ENABLE_MASK	0x0000023f
#define DSI0_STATUS_CMD_STUCK	0x00000003
#define DSI0_FIFO_ERR_MASK	0x44440009

static bool debug;
module_param(debug, bool, 0644);
MODULE_PARM_DESC(debug, "Enable verbose panel & safe DSI0 register logging");

static bool force_init;
module_param(force_init, bool, 0444);
MODULE_PARM_DESC(force_init, "Force hardware reset + init sequence on first prepare");

struct ft8203;

struct ft8203_panel_desc {
	const char *name;
	int (*init_seq)(struct ft8203 *ctx);
};

struct ft8203 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	const struct ft8203_panel_desc *desc;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	void __iomem *dsi0_base;
	bool prepared_by_bootloader;
	bool enabled;
	u16 brightness;
};

static void ft8203_log_dsi0(struct ft8203 *ctx, const char *stage)
{
	if (!debug || !ctx->dsi0_base)
		return;

	dev_info(&ctx->dsi->dev,
		 "[%s] DSI0 CTRL=0x%08x STATUS0=0x%08x FIFO=0x%08x VID_COMP_CTRL=0x%08x\n",
		 stage,
		 readl(ctx->dsi0_base + DSI0_REG_CTRL),
		 readl(ctx->dsi0_base + DSI0_REG_STATUS0),
		 readl(ctx->dsi0_base + DSI0_REG_FIFO_STATUS),
		 readl(ctx->dsi0_base + DSI0_REG_VID_COMP_CTRL));
}

static void ft8203_sync_dsi0(struct ft8203 *ctx)
{
	u32 ctrl, status0, fifo;

	if (!ctx->dsi0_base)
		return;

	status0 = readl(ctx->dsi0_base + DSI0_REG_STATUS0);
	fifo = readl(ctx->dsi0_base + DSI0_REG_FIFO_STATUS);
	if (!(status0 & DSI0_STATUS_CMD_STUCK) && !(fifo & DSI0_FIFO_ERR_MASK))
		return;

	ctrl = readl(ctx->dsi0_base + DSI0_REG_CTRL);
	writel(ctrl & ~BIT(0), ctx->dsi0_base + DSI0_REG_CTRL);
	wmb();
	msleep(5);

	writel(DSI0_CLK_ENABLE_MASK, ctx->dsi0_base + DSI0_REG_CLK_CTRL);
	wmb();
	writel(1, ctx->dsi0_base + DSI0_REG_RESET);
	wmb();
	msleep(5);
	writel(0, ctx->dsi0_base + DSI0_REG_RESET);
	wmb();
	msleep(5);

	writel(readl(ctx->dsi0_base + DSI0_REG_FIFO_STATUS),
	       ctx->dsi0_base + DSI0_REG_FIFO_STATUS);
	writel(ctrl, ctx->dsi0_base + DSI0_REG_CTRL);
	wmb();
	msleep(20);

	dev_info(&ctx->dsi->dev,
		 "Reset wedged DSI0 (status=0x%08x fifo=0x%08x -> status=0x%08x fifo=0x%08x)\n",
		 status0, fifo,
		 readl(ctx->dsi0_base + DSI0_REG_STATUS0),
		 readl(ctx->dsi0_base + DSI0_REG_FIFO_STATUS));
}

static inline struct ft8203 *to_ft8203(struct drm_panel *panel)
{
	return container_of(panel, struct ft8203, panel);
}

static void ft8203_reset(struct ft8203 *ctx)
{
	if (!ctx->reset_gpio)
		return;
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(4000, 5000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(16);
}

static int ft8203_wt_on(struct ft8203 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x82, 0x01, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x82, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x93);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x61);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x97);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x61);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xd7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xd7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x57, 0x57);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x4d, 0x4d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0xb4, 0xb4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x82);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x95);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x83);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x95);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0xfe);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x05, 0x0b, 0x1b, 0x2b, 0x35, 0x40, 0x51, 0x60, 0x62, 0x70, 0x72, 0x88, 0x7c, 0x6a, 0x6b, 0x61);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x59, 0x4e, 0x3e, 0x35, 0x2c, 0x1b, 0x06, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2, 0x05, 0x0b, 0x1b, 0x2b, 0x35, 0x40, 0x51, 0x60, 0x62, 0x70, 0x72, 0x88, 0x7c, 0x6a, 0x6b, 0x61);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2, 0x59, 0x4e, 0x3e, 0x35, 0x2c, 0x1b, 0x06, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4, 0x8c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x04, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x07, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x80, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x33, 0x33, 0x3f, 0x3f, 0x30, 0x3f, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x87);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x3f, 0x3f, 0x3f, 0x3f, 0x33, 0x30, 0x33, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x30, 0x33, 0x33, 0x33, 0x30, 0x3f, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x97);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x98);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x04, 0x04, 0xd7, 0xd4, 0x04, 0xd4, 0x04, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0xd4, 0xd4, 0xd7, 0xd4, 0x04, 0x04, 0x04, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x04, 0x04, 0x04, 0x04, 0x04, 0xd4, 0x04, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x3a, 0x3a, 0x34, 0x34, 0x35, 0x35, 0x03, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x1a, 0x1a, 0x18, 0x18, 0x16, 0x16, 0x14, 0x14);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x08, 0x08, 0x38, 0x38, 0x38, 0x38);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x3a, 0x3a, 0x34, 0x34, 0x35, 0x35, 0x03, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x19, 0x19, 0x17, 0x17, 0x15, 0x15, 0x13, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x07, 0x07, 0x38, 0x38, 0x38, 0x38);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x81);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x87, 0x05, 0x50, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x94);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x86, 0x05, 0x50, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x8b, 0x63, 0x50, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x03, 0x03, 0x50, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x84, 0x03, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x83, 0x04, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x82, 0x05, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x98);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x81, 0x06, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x80, 0x00, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x01, 0x00, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x02, 0x00, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x03, 0x00, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x5a, 0x8f, 0x8f, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x05, 0x00, 0x00, 0x05, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xfd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x82);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0x69, 0x01, 0x9a, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0x69, 0x01, 0x9a, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0xd2, 0x01, 0x9a, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0x69, 0x01, 0x9a, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x10, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x01, 0x00, 0x19, 0x01, 0x01, 0x01, 0x7d, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xe0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x05, 0x05, 0x62, 0x66);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x03, 0x03, 0xe8, 0xec);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x07, 0x07, 0x58, 0x5c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x00, 0x07, 0x08, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x92);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0xe0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x91);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x4c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x94);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x44);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x98);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x44);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xad);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x83);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x82);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x8c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x11, 0x28);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xbb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x08, 0x0d, 0x09, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5, 0x3e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x83);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5, 0xdf);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x94);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x75);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x00, 0x28, 0x02, 0x00, 0x04, 0x12, 0x00, 0x08, 0x02, 0x77, 0x02, 0x4a, 0x10, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xbe);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x92);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x01, 0x66, 0x06, 0x06, 0x06, 0x56, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x21);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xcb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x57, 0x57);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x4d, 0x4d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x91);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xc3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xc3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xcb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x55, 0x55);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x4b, 0x4b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x91);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x41);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x41);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x49);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x01, 0x01, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x21);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11);
	mipi_dsi_msleep(&dsi_ctx, 81);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x2c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x55, 0x00);

	return dsi_ctx.accum_err;
}

static int ft8203_apf_boe_on(struct ft8203 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x82, 0x01, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x82, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x93);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x61);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x97);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x61);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xd7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xd7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x57, 0x57);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x4d, 0x4d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0x50, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x82);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x95);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x83);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x95);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0xfe);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x05, 0x08, 0x10, 0x19, 0x20, 0x28, 0x33, 0x40, 0x41, 0x4d, 0x50, 0x67, 0x9a, 0x85, 0x83, 0x76);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x6c, 0x5e, 0x4b, 0x3f, 0x35, 0x22, 0x09, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2, 0x05, 0x08, 0x10, 0x19, 0x20, 0x28, 0x33, 0x40, 0x41, 0x4d, 0x50, 0x67, 0x9a, 0x85, 0x83, 0x76);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2, 0x6c, 0x5e, 0x4b, 0x3f, 0x35, 0x22, 0x09, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0x00, 0x04, 0x08, 0x0c, 0x00, 0x10, 0x14, 0x18, 0x1c, 0x54, 0x20, 0x28, 0x30, 0x38, 0x55);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0x40, 0x48, 0x50, 0x58, 0x55, 0x60, 0x68, 0x70, 0x78, 0x55, 0x80, 0x88, 0x90, 0x98, 0x55);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0xa0, 0xa8, 0xb0, 0xb8, 0x15, 0xc0, 0xc8, 0xcf, 0xd7, 0xf0, 0xdf, 0xe7, 0xf0, 0xf8, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0xfc, 0xfe, 0xff, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0x00, 0x04, 0x07, 0x0b, 0xf0, 0x0f, 0x13, 0x17, 0x1b, 0xab, 0x1f, 0x27, 0x2f, 0x36, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0x3e, 0x46, 0x4e, 0x56, 0x6b, 0x5e, 0x66, 0x6d, 0x75, 0xb0, 0x7d, 0x85, 0x8d, 0x95, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x60);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0x9c, 0xa4, 0xac, 0xb4, 0x6b, 0xbc, 0xc4, 0xcb, 0xd3, 0xf1, 0xdb, 0xe3, 0xeb, 0xf2, 0xc6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x70);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0xf6, 0xf8, 0xf9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0x00, 0x03, 0x07, 0x0a, 0xd8, 0x0e, 0x12, 0x15, 0x19, 0x62, 0x1c, 0x24, 0x2c, 0x33, 0x4b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0x3a, 0x42, 0x49, 0x50, 0xe3, 0x58, 0x5f, 0x67, 0x6e, 0x8d, 0x75, 0x7d, 0x84, 0x8c, 0x77);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0x93, 0x9b, 0xa2, 0xaa, 0x22, 0xb1, 0xb9, 0xc0, 0xc8, 0x72, 0xcf, 0xd7, 0xdf, 0xe6, 0x8b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xec, 0xea, 0xec, 0xed, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4, 0x8c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x04, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x07, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x80, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x33, 0x33, 0x3f, 0x3f, 0x30, 0x3f, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x87);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x3f, 0x3f, 0x3f, 0x3f, 0x33, 0x30, 0x33, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x30, 0x33, 0x33, 0x33, 0x30, 0x3f, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x97);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x98);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x04, 0x04, 0xd7, 0xd4, 0x04, 0xd4, 0x04, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0xd4, 0xd4, 0xd7, 0xd4, 0x04, 0x04, 0x04, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x04, 0x04, 0x04, 0x04, 0x04, 0xd4, 0x04, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x3a, 0x3a, 0x34, 0x34, 0x35, 0x35, 0x03, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x1a, 0x1a, 0x18, 0x18, 0x16, 0x16, 0x14, 0x14);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x08, 0x08, 0x38, 0x38, 0x38, 0x38);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x3a, 0x3a, 0x34, 0x34, 0x35, 0x35, 0x03, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x19, 0x19, 0x17, 0x17, 0x15, 0x15, 0x13, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x07, 0x07, 0x38, 0x38, 0x38, 0x38);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x81);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x87, 0x05, 0x50, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x94);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x86, 0x05, 0x50, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x8b, 0x63, 0x50, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x03, 0x03, 0x50, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x84, 0x03, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x83, 0x04, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x82, 0x05, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x98);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x81, 0x06, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x80, 0x00, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x01, 0x00, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x02, 0x00, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x03, 0x00, 0x14, 0x61, 0x9e, 0x00, 0x00, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x5a, 0x8f, 0x8f, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x05, 0x00, 0x00, 0x05, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xfd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x82);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0x69, 0x01, 0x9a, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0x69, 0x01, 0x9a, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0xd2, 0x01, 0x9a, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0x69, 0x01, 0x9a, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x10, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x01, 0x00, 0x19, 0x01, 0x01, 0x01, 0x7d, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xe0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x05, 0x05, 0x62, 0x66);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x03, 0x03, 0xe8, 0xec);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x07, 0x07, 0x58, 0x5c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x00, 0x07, 0x08, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x92);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0xe0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x91);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x4c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x94);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x44);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x98);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x44);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xad);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x83);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x82);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x8c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x11, 0x28);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xbb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x08, 0x0d, 0x09, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5, 0x3e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x83);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5, 0xdf);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x94);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x75);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x00, 0x28, 0x02, 0x00, 0x04, 0x12, 0x00, 0x08, 0x02, 0x77, 0x02, 0x4a, 0x10, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xbe);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x92);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x01, 0x66, 0x06, 0x06, 0x06, 0x56, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x21);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xcb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x57, 0x57);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x4d, 0x4d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x91);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xc3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xc3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xcb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x55, 0x55);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x4b, 0x4b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x91);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x41);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x41);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x49);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x01, 0x01, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x21);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11);
	mipi_dsi_msleep(&dsi_ctx, 81);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x2c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x55, 0x00);

	return dsi_ctx.accum_err;
}

static int ft8203_dsbj_on(struct ft8203 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x82, 0x01, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x82, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x93);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x52);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x97);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x52);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xe1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xe1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x43, 0x43);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x57, 0x57);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0xc8, 0xc8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x82);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x95);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x83);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x95);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0xfe);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xe0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x3c, 0x3c, 0xfb, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xe8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xc1, 0x00, 0x01, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xec);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x00, 0x01, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x01, 0x01, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x3c, 0x3c, 0xfb, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x3c, 0x3c, 0xfb, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x05, 0x0a, 0x18, 0x27, 0x31, 0x3b, 0x4d, 0x5b, 0x5e, 0x6c, 0x70, 0x88, 0x7a, 0x65, 0x64, 0x59);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x50, 0x45, 0x36, 0x2d, 0x24, 0x15, 0x04, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2, 0x05, 0x0a, 0x18, 0x27, 0x31, 0x3b, 0x4d, 0x5b, 0x5e, 0x6c, 0x70, 0x88, 0x7a, 0x65, 0x64, 0x59);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2, 0x50, 0x45, 0x36, 0x2d, 0x24, 0x15, 0x04, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4, 0x8c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x04, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x07, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x80, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x87);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x97);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x98);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0xc4, 0xc4, 0xc4, 0xc4, 0xc4, 0xc4, 0xc4, 0xc4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0xc4, 0xc4, 0xcb, 0xc8, 0xc4, 0xc4, 0xc4, 0xc4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0xc4, 0xc4, 0xc4, 0xc4, 0xc4, 0xc4, 0xc4, 0xc4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x38, 0x38, 0x38, 0x2b, 0x2b, 0x2b, 0x22, 0x35);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x34, 0x1c, 0x1e, 0x20, 0x22, 0x10, 0x12, 0x14);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x16, 0x18, 0x1a, 0x08, 0x38, 0x38);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x38, 0x38, 0x38, 0x2b, 0x2b, 0x2b, 0x21, 0x35);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x34, 0x1b, 0x1d, 0x1f, 0x21, 0x0f, 0x11, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x15, 0x17, 0x19, 0x07, 0x38, 0x38);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x81);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x8a, 0x09, 0x4b, 0x35);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x94);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x89, 0x09, 0x4b, 0x35);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x04, 0x43, 0x49, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x03, 0x43, 0x49, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x02, 0x43, 0x49, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xac);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x01, 0x43, 0x49, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x00, 0x43, 0x49, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x01, 0x03, 0x49, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x04, 0x03, 0x49, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xbc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x05, 0x03, 0x49, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xe0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x84, 0x84, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xe8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x83, 0x83, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x82, 0x82, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x81, 0x81, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x00, 0x00, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x01, 0x00, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x02, 0x00, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x98);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x03, 0x00, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x04, 0x00, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x05, 0x00, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x06, 0x00, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x07, 0x00, 0x04, 0x50, 0xa5, 0x00, 0x00, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x5a, 0x8f, 0x8f, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x05, 0x00, 0x00, 0x05, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xfd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x82);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0x69, 0x01, 0x9a, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0x69, 0x01, 0x9a, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0xd2, 0x01, 0x9a, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0x69, 0x01, 0x9a, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x10, 0x10, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x01, 0x00, 0x19, 0x01, 0x01, 0x01, 0x7d, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xe0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x05, 0x05, 0x62, 0x66);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x03, 0x03, 0xe8, 0xec);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x07, 0x07, 0x58, 0x5c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x00, 0x07, 0x08, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x92);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xc9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0xe0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x91);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x4c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x94);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x44);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x98);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x44);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xad);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x83);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x82);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x8c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x11, 0x28);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xbb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x08, 0x0d, 0x09, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5, 0x3e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x83);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5, 0xdf);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x90);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x94);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x75);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x00, 0x28, 0x02, 0x00, 0x04, 0x12, 0x00, 0x08, 0x02, 0x77, 0x02, 0x4a, 0x10, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xbe);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xd5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x92);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x01, 0x66, 0x06, 0x06, 0x06, 0x56, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xcb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x43, 0x43);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x57, 0x57);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x91);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xc3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0xc3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xcb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x41, 0x41);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x55, 0x55);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x91);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa5, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x41);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x41);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x9d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x49);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfa, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x01, 0x01, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xb4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11);
	mipi_dsi_msleep(&dsi_ctx, 81);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x21);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x2c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x55, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 10);

	return dsi_ctx.accum_err;
}

static int ft8203_off(struct ft8203 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x28);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x10);
	mipi_dsi_msleep(&dsi_ctx, 120);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x5a, 0xa5, 0x95, 0x27);

	return dsi_ctx.accum_err;
}

static const struct ft8203_panel_desc ft8203_wt_desc = {
	.name = "ft8203_wt_dsi_vdo_90hz_focaltech",
	.init_seq = ft8203_wt_on,
};

static const struct ft8203_panel_desc ft8203_apf_boe_desc = {
	.name = "focaltech_ft8203_wt_dsi_vdo_90hz_apf_boe",
	.init_seq = ft8203_apf_boe_on,
};

static const struct ft8203_panel_desc ft8203_dsbj_desc = {
	.name = "dsbj_ft8203_wt_dsi_vdo_90hz_inx",
	.init_seq = ft8203_dsbj_on,
};

static const struct ft8203_panel_desc *ft8203_select_desc(struct device *dev)
{
	const struct ft8203_panel_desc *desc;
	struct device_node *chosen;
	const char *bootargs = NULL;

	desc = device_get_match_data(dev);
	if (!desc)
		desc = &ft8203_wt_desc;

	if (desc == &ft8203_wt_desc) {
		chosen = of_find_node_by_path("/chosen");
		if (chosen) {
			if (!of_property_read_string(chosen, "bootargs", &bootargs) && bootargs) {
				if (strstr(bootargs, "apf_boe"))
					desc = &ft8203_apf_boe_desc;
				else if (strstr(bootargs, "dsbj"))
					desc = &ft8203_dsbj_desc;
			}
			of_node_put(chosen);
		}
	}

	return desc;
}

static int ft8203_prepare(struct drm_panel *panel)
{
	struct ft8203 *ctx = to_ft8203(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ft8203_log_dsi0(ctx, "prepare-enter");

	if (ctx->prepared_by_bootloader) {
		ctx->prepared_by_bootloader = false;
		dev_info(dev, "Using bootloader-initialized panel state (%s)\n",
			 ctx->desc->name);
		return 0;
	}

	ft8203_reset(ctx);

	ret = ctx->desc->init_seq(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel %s: %d\n",
			ctx->desc->name, ret);
		if (ctx->reset_gpio)
			gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		return ret;
	}

	ft8203_log_dsi0(ctx, "prepare-exit");
	return 0;
}

static int ft8203_unprepare(struct drm_panel *panel)
{
	struct ft8203 *ctx = to_ft8203(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ft8203_log_dsi0(ctx, "unprepare");

	ret = ft8203_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	if (ctx->reset_gpio)
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);

	return 0;
}

static const struct drm_display_mode ft8203_mode = {
	.clock = (1200 + 50 + 20 + 36) * (1920 + 1583 + 6 + 10) * 60 / 1000,
	.hdisplay = 1200,
	.hsync_start = 1200 + 50,
	.hsync_end = 1200 + 50 + 20,
	.htotal = 1200 + 50 + 20 + 36,
	.vdisplay = 1920,
	.vsync_start = 1920 + 1583,
	.vsync_end = 1920 + 1583 + 6,
	.vtotal = 1920 + 1583 + 6 + 10,
	.width_mm = 147,
	.height_mm = 236,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int ft8203_get_modes(struct drm_panel *panel,
			    struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &ft8203_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);

	connector->display_info.width_mm = ft8203_mode.width_mm;
	connector->display_info.height_mm = ft8203_mode.height_mm;

	return 1;
}

static int ft8203_write_bl(struct ft8203 *ctx, u16 brightness)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	/* Stock dsi_panel.c: FT8203 splits 12-bit DBV as [11:4], [3:0] */
	u8 payload[2] = { (brightness >> 4) & 0xff, brightness & 0x0f };
	int ret;

	if (debug)
		dev_info(&dsi->dev, "backlight write: %u (0x%03x)\n",
			 brightness, brightness);

	ft8203_sync_dsi0(ctx);

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_write(dsi, 0x51, payload, sizeof(payload));
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	if (ret == -ETIMEDOUT) {
		ft8203_sync_dsi0(ctx);
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		ret = mipi_dsi_dcs_write(dsi, 0x51, payload, sizeof(payload));
		dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	}

	return ret < 0 ? ret : 0;
}

static int ft8203_enable(struct drm_panel *panel)
{
	struct ft8203 *ctx = to_ft8203(panel);

	msleep(30);
	ft8203_sync_dsi0(ctx);
	ctx->enabled = true;
	if (ctx->brightness > 0)
		ft8203_write_bl(ctx, ctx->brightness);
	ft8203_log_dsi0(ctx, "enable");

	return 0;
}

static int ft8203_disable(struct drm_panel *panel)
{
	struct ft8203 *ctx = to_ft8203(panel);

	ft8203_log_dsi0(ctx, "disable");
	ctx->enabled = false;
	return 0;
}

static const struct drm_panel_funcs ft8203_panel_funcs = {
	.prepare = ft8203_prepare,
	.enable = ft8203_enable,
	.disable = ft8203_disable,
	.unprepare = ft8203_unprepare,
	.get_modes = ft8203_get_modes,
};

static int ft8203_bl_update_status(struct backlight_device *bl)
{
	struct ft8203 *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);

	ctx->brightness = brightness;
	if (!ctx->enabled)
		return 0;

	return ft8203_write_bl(ctx, brightness);
}

static int ft8203_bl_get_brightness(struct backlight_device *bl)
{
	struct ft8203 *ctx = bl_get_data(bl);

	return ctx->brightness;
}

static const struct backlight_ops ft8203_bl_ops = {
	.update_status = ft8203_bl_update_status,
	.get_brightness = ft8203_bl_get_brightness,
};

static struct backlight_device *
ft8203_create_backlight(struct ft8203 *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 2048,
		.max_brightness = 4095,
	};

	ctx->brightness = props.brightness;
	return devm_backlight_device_register(dev, "gta9p-backlight", dev, ctx,
					      &ft8203_bl_ops, &props);
}

static int ft8203_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct ft8203 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct ft8203, panel,
				   &ft8203_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->desc = ft8203_select_desc(dev);

	ctx->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi0_base = devm_ioremap(dev, DSI0_BASE_ADDR, DSI0_MAP_SIZE);
	if (!ctx->dsi0_base)
		dev_warn(dev, "Failed to map DSI0 registers for FIFO recovery\n");

	ctx->dsi = dsi;
	ctx->prepared_by_bootloader = !force_init;
	ctx->enabled = false;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT |
			  MIPI_DSI_MODE_LPM;

	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;
	ctx->dsc.slice_height = 40;
	ctx->dsc.slice_width = 600;
	ctx->dsc.slice_count = 2;
	ctx->dsc.bits_per_component = 8;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.block_pred_enable = false;
	ctx->dsc.convert_rgb = true;

	dsi->dsc = &ctx->dsc;

	ctx->panel.prepare_prev_first = true;
	ctx->panel.backlight = ft8203_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	dev_info(dev, "Probed FT8203 panel variant: %s (force_init=%d, debug=%d)\n",
		 ctx->desc->name, force_init, debug);
	ft8203_log_dsi0(ctx, "probe");

	return 0;
}

static void ft8203_remove(struct mipi_dsi_device *dsi)
{
	struct ft8203 *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id ft8203_of_match[] = {
	{ .compatible = "focaltech,ft8203-wt", .data = &ft8203_wt_desc },
	{ .compatible = "focaltech,ft8203-apf-boe", .data = &ft8203_apf_boe_desc },
	{ .compatible = "focaltech,ft8203-dsbj-inx", .data = &ft8203_dsbj_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ft8203_of_match);

static struct mipi_dsi_driver ft8203_driver = {
	.probe = ft8203_probe,
	.remove = ft8203_remove,
	.driver = {
		.name = "panel-focaltech-ft8203",
		.of_match_table = ft8203_of_match,
	},
};
module_mipi_dsi_driver(ft8203_driver);

MODULE_AUTHOR("gta9pwifi-linux");
MODULE_DESCRIPTION("FocalTech FT8203 TDDI 1200x1920 DSC video-mode panel (wt/apf_boe/dsbj)");
MODULE_LICENSE("GPL");
