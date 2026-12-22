// SPDX-License-Identifier: GPL-2.0-only
/*
 * Himax HX83102J TDDI 1200x1920 DSC 1.1 video-mode MIPI-DSI panel driver
 * Samsung Galaxy Tab A9+ Wi-Fi (SM-X210 / SM-X210R / gta9pwifi)
 *
 * Supports all three stock HX83102J panel variants extracted from the stock DTBO:
 *   - himax,hx83102j-starry     (starry_hx83102j_wt_dsi_vdo_90hz_mdt)
 *   - himax,hx83102j-starry-agc (starry_hx83102j_wt_dsi_vdo_90hz_mdt_agc)
 *   - himax,hx83102j-lide       (lide_hx83102j_wt_dsi_vdo_90hz_hsd)
 *
 * When matched via "himax,hx83102j-starry", /chosen/bootargs is also inspected
 * so a single HX83102J DTB automatically picks starry_agc or lide if advertised
 * by the Samsung bootloader's msm_drm.dsi_display0= command line argument.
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

struct hx83102j;

struct hx83102j_panel_desc {
	const char *name;
	const struct drm_display_mode *mode;
	int (*init_seq)(struct hx83102j *ctx);
};

struct hx83102j {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	const struct hx83102j_panel_desc *desc;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	void __iomem *dsi0_base;
	bool prepared_by_bootloader;
	bool enabled;
	u16 brightness;
};

static void hx83102j_log_dsi0(struct hx83102j *ctx, const char *stage)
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

static void hx83102j_sync_dsi0(struct hx83102j *ctx)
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

static inline struct hx83102j *to_hx83102j(struct drm_panel *panel)
{
	return container_of(panel, struct hx83102j, panel);
}

/* Stock reset-sequence: <1 10 0 5 1 20> (active-low GPIO: 0=HIGH, 1=LOW) */
static void hx83102j_reset(struct hx83102j *ctx)
{
	if (!ctx->reset_gpio)
		return;
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(10);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	msleep(5);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(20);
}

/* 63 commands; shared byte-for-byte by starry and starry_agc */
static int hx83102j_starry_on(struct hx83102j *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x83, 0x10, 0x21, 0x55, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1, 0x2c, 0xab, 0xab, 0x27, 0xe7, 0x32, 0xcd, 0x43, 0x36, 0x36, 0x36, 0x36, 0x32, 0x8b, 0x11, 0x65, 0x00, 0x88, 0xfa, 0xff, 0xff, 0x8f, 0xff, 0x08, 0x9a, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x00, 0x47, 0xb0, 0x80, 0x01, 0x12, 0xca, 0x3c, 0x4c, 0x20, 0x20, 0x00, 0x00, 0x88, 0x01, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x1a, 0x58, 0x1a, 0x58, 0x01, 0x76, 0x01, 0x00, 0x03, 0x05, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb8, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xcd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x84);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbc, 0x1b, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbe, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbf, 0xfc, 0xc4, 0x80, 0x9c, 0x36, 0x00, 0x0d, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x34, 0x34, 0x22, 0x11, 0x22, 0xa0, 0x31, 0x08, 0xf5, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x43, 0xff, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc7, 0x0d, 0x83, 0x14, 0xaf, 0x24, 0x89, 0x00, 0x00, 0xbe, 0x00, 0x60, 0x80, 0x03, 0xb2, 0x04, 0x60, 0x10, 0x80, 0x22);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc8, 0x97);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc9, 0x00, 0x1e, 0x13, 0x88, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x08, 0x13, 0x07, 0x00, 0x08, 0xae);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x02, 0x03, 0x4c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd0, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x37, 0x06, 0x00, 0x02, 0x04, 0x2c, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd3, 0x06, 0x00, 0x00, 0x00, 0x00, 0x08, 0x08, 0x08, 0x08, 0x37, 0x07, 0x74, 0x37, 0x10, 0x10, 0x03, 0x03, 0x32, 0x10, 0x0c, 0x00, 0x0c, 0x32, 0x17, 0x9b, 0x07, 0x9b, 0x32, 0x10, 0x08, 0x00, 0x08, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd5, 0x25, 0x25, 0x24, 0x24, 0x19, 0x19, 0x18, 0x18, 0x18, 0x18, 0x1e, 0x1e, 0x1f, 0x1f, 0x18, 0x18, 0x00, 0x00, 0x01, 0x01, 0x02, 0x02, 0x03, 0x03, 0x04, 0x04, 0x05, 0x05, 0x06, 0x06, 0x07, 0x07, 0x21, 0x21, 0x20, 0x20, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd6, 0x20, 0x20, 0x21, 0x21, 0x18, 0x18, 0x19, 0x19, 0x18, 0x18, 0x1e, 0x1e, 0x1f, 0x1f, 0x40, 0x40, 0x07, 0x07, 0x06, 0x06, 0x05, 0x05, 0x04, 0x04, 0x03, 0x03, 0x02, 0x02, 0x01, 0x01, 0x00, 0x00, 0x24, 0x24, 0x25, 0x25, 0x40, 0x40, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe0, 0x00, 0x02, 0x0b, 0x13, 0x1a, 0x2a, 0x43, 0x47, 0x4c, 0x48, 0x5f, 0x64, 0x69, 0x76, 0x74, 0x7c, 0x85, 0x98, 0x99, 0x4c, 0x55, 0x61, 0x73, 0x00, 0x02, 0x0b, 0x13, 0x1a, 0x2a, 0x43, 0x47, 0x4c, 0x48, 0x5f, 0x64, 0x69, 0x76, 0x74, 0x7c, 0x85, 0x98, 0x99, 0x4c, 0x55, 0x61, 0x73);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x11, 0x00, 0x00, 0x89, 0x10, 0x80, 0x07, 0x80, 0x02, 0x58, 0x00, 0x28, 0x02, 0x58, 0x02, 0x58, 0x02, 0x00, 0x02, 0x2c, 0x00, 0x20, 0x04, 0x12, 0x00, 0x08, 0x00, 0x0c, 0x02, 0x77, 0x02, 0x4a, 0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00, 0x06, 0x0b, 0x0b, 0x33, 0x0e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe7, 0x26, 0x0a, 0x0a, 0x39, 0x33, 0x5d, 0x01, 0x35, 0x5d, 0x14, 0x14, 0x00, 0x00, 0x00, 0x00, 0xfa, 0x0c, 0x01, 0x02, 0x00, 0x33, 0x02, 0x04, 0x1a, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1, 0x01, 0xbf, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd3, 0x20, 0x00, 0x00, 0x80, 0x84, 0x0c, 0x81);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x40, 0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6, 0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe7, 0x01, 0x00, 0xb4, 0x01, 0xc8, 0x09, 0xb4, 0x0a, 0xa0, 0x00, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0xff, 0xfe, 0xff, 0xff, 0xfa, 0xa0, 0xff, 0xfe, 0xff, 0xff, 0xfa, 0xa0, 0xff, 0xfe, 0xff, 0xff, 0xfa, 0xa0, 0xff, 0xfe, 0xff, 0xff, 0xfa, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbf, 0xf2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0xff, 0xfe, 0xff, 0xff, 0xfa, 0xa0, 0xff, 0xfe, 0xff, 0xff, 0xfa, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe7, 0xfd, 0x03, 0xfd, 0x03, 0xfd, 0x03, 0x02, 0x02, 0x02, 0x06, 0x00, 0x06, 0x81, 0x02, 0x40, 0x00, 0x20, 0x76, 0x01, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xa0, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xa0, 0xff, 0xfe, 0xff, 0xff, 0xfa, 0xa0, 0xff, 0xfe, 0xff, 0xff, 0xfa, 0xa0, 0x55, 0x56, 0x55, 0x55, 0x5a, 0xa0, 0x55, 0x56, 0x55, 0x55, 0x5a, 0xa0, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xa0, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x96);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x4f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11);
	mipi_dsi_msleep(&dsi_ctx, 80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x2c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x00, 0x00);

	return dsi_ctx.accum_err;
}

/* 67 commands */
static int hx83102j_lide_on(struct hx83102j *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x83, 0x10, 0x21, 0x55, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1, 0x2c, 0xad, 0xad, 0x29, 0xe9, 0x42, 0xeb, 0x43, 0x36, 0x36, 0x36, 0x36, 0x1a, 0x8b, 0x11, 0x65, 0x00, 0x88, 0xfa, 0xff, 0xff, 0x8f, 0xff, 0x08, 0xb8, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x00, 0x47, 0xb0, 0x80, 0x01, 0x12, 0x8e, 0x3c, 0x4f, 0x03, 0x03, 0x02, 0x00, 0x88, 0xf5, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x40, 0x45, 0x40, 0x45, 0x40, 0x45, 0x4a, 0x4f, 0x7c, 0x70, 0x01, 0x58);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xcd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x84);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbc, 0x1b, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbe, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbf, 0xfc, 0xc4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x36, 0x36, 0x22, 0x11, 0xa2, 0xa0, 0x61, 0x08, 0xf5, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc7, 0x89);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xcc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc7, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc8, 0x97);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc9, 0x00, 0x1e, 0x13, 0x88, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x08, 0x13, 0x07, 0x00, 0x09, 0x62);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcc, 0x02, 0x03, 0x4c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd0, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x37, 0x06, 0x00, 0x02, 0x04, 0x0c, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2, 0x1f, 0x11, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd3, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x08, 0x37, 0x47, 0x34, 0x3b, 0x13, 0x13, 0x03, 0x03, 0x32, 0x10, 0x11, 0x00, 0x11, 0x32, 0x10, 0x08, 0x00, 0x08, 0x32, 0x17, 0x95, 0x07, 0x95, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd5, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x19, 0x19, 0x18, 0x18, 0x1a, 0x1a, 0x1b, 0x1b, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x20, 0x21, 0x28, 0x29, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd6, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x19, 0x19, 0x1a, 0x1a, 0x1b, 0x1b, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0x29, 0x28, 0x21, 0x20, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0xaa, 0xba, 0xea, 0xaa, 0xaa, 0xa0, 0xaa, 0xba, 0xea, 0xaa, 0xaa, 0xa0, 0xaa, 0xba, 0xea, 0xaa, 0xaa, 0xa0, 0xaa, 0xba, 0xea, 0xaa, 0xaa, 0xa0, 0xaa, 0xba, 0xea, 0xaa, 0xaa, 0xa0, 0xaa, 0xba, 0xea, 0xaa, 0xaa, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe0, 0x00, 0x03, 0x0f, 0x22, 0x2b, 0x4c, 0x66, 0x6f, 0x77, 0x72, 0x8b, 0x8e, 0x90, 0x9d, 0x98, 0x9e, 0xa5, 0xb6, 0xb3, 0x57, 0x5e, 0x68, 0x73, 0x00, 0x03, 0x0f, 0x22, 0x2b, 0x4c, 0x66, 0x6f, 0x77, 0x72, 0x8b, 0x8e, 0x90, 0x9d, 0x98, 0x9e, 0xa5, 0xb6, 0xb3, 0x57, 0x5e, 0x68, 0x73);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x11, 0x00, 0x00, 0x89, 0x10, 0x80, 0x07, 0x80, 0x02, 0x58, 0x00, 0x28, 0x02, 0x58, 0x02, 0x58, 0x02, 0x00, 0x02, 0x2c, 0x00, 0x20, 0x04, 0x12, 0x00, 0x08, 0x00, 0x0c, 0x02, 0x77, 0x02, 0x4a, 0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00, 0x06, 0x0b, 0x0b, 0x33, 0x0e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe7, 0x10, 0x0e, 0x0e, 0x23, 0x2b, 0x5a, 0x02, 0x8b, 0x5a, 0x14, 0x14, 0x00, 0x00, 0x00, 0x00, 0x60, 0x07, 0x01, 0x02, 0x00, 0x33, 0x03, 0x84, 0x18, 0x01, 0x69, 0x77);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1, 0x01, 0xbf, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2, 0x5a, 0xfa);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd3, 0x20, 0x00, 0x00, 0x00, 0x80, 0x0c, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x40, 0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6, 0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe7, 0x01, 0x00, 0x84, 0x01, 0x8a, 0x0d, 0x84, 0x0e, 0xa0, 0x00, 0x00, 0x20, 0x40, 0x50, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcb, 0x02, 0x00, 0x00, 0x01, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0xff, 0xff, 0xbf, 0xfe, 0xaa, 0xa0, 0xff, 0xff, 0xbf, 0xfe, 0xaa, 0xa0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe7, 0xfe, 0x04, 0xfe, 0x04, 0xfe, 0x04, 0x03, 0x03, 0x03, 0x26, 0x00, 0x26, 0x81, 0x02, 0x40, 0x00, 0x20, 0x58, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x03, 0xff, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xa0, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xa0, 0x55, 0x55, 0x55, 0x55, 0x55, 0x50, 0x55, 0x55, 0x55, 0x55, 0x55, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x96);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x4f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11);
	mipi_dsi_msleep(&dsi_ctx, 80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x2c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x00, 0x00);

	return dsi_ctx.accum_err;
}

static int hx83102j_off(struct hx83102j *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x28);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x10);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static const struct drm_display_mode hx83102j_starry_mode = {
	.clock = (1200 + 60 + 20 + 40) * (1920 + 1636 + 8 + 12) * 60 / 1000,
	.hdisplay = 1200,
	.hsync_start = 1200 + 60,
	.hsync_end = 1200 + 60 + 20,
	.htotal = 1200 + 60 + 20 + 40,
	.vdisplay = 1920,
	.vsync_start = 1920 + 1636,
	.vsync_end = 1920 + 1636 + 8,
	.vtotal = 1920 + 1636 + 8 + 12,
	.width_mm = 147,
	.height_mm = 236,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static const struct drm_display_mode hx83102j_lide_mode = {
	.clock = (1200 + 60 + 20 + 40) * (1920 + 1576 + 8 + 12) * 60 / 1000,
	.hdisplay = 1200,
	.hsync_start = 1200 + 60,
	.hsync_end = 1200 + 60 + 20,
	.htotal = 1200 + 60 + 20 + 40,
	.vdisplay = 1920,
	.vsync_start = 1920 + 1576,
	.vsync_end = 1920 + 1576 + 8,
	.vtotal = 1920 + 1576 + 8 + 12,
	.width_mm = 147,
	.height_mm = 236,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static const struct hx83102j_panel_desc hx83102j_starry_desc = {
	.name = "starry_hx83102j_wt_dsi_vdo_90hz_mdt",
	.mode = &hx83102j_starry_mode,
	.init_seq = hx83102j_starry_on,
};

static const struct hx83102j_panel_desc hx83102j_starry_agc_desc = {
	.name = "starry_hx83102j_wt_dsi_vdo_90hz_mdt_agc",
	.mode = &hx83102j_starry_mode,
	.init_seq = hx83102j_starry_on,
};

static const struct hx83102j_panel_desc hx83102j_lide_desc = {
	.name = "lide_hx83102j_wt_dsi_vdo_90hz_hsd",
	.mode = &hx83102j_lide_mode,
	.init_seq = hx83102j_lide_on,
};

static const struct hx83102j_panel_desc *hx83102j_select_desc(struct device *dev)
{
	const struct hx83102j_panel_desc *desc;
	struct device_node *chosen;
	const char *bootargs = NULL;

	desc = device_get_match_data(dev);
	if (!desc)
		desc = &hx83102j_starry_desc;

	if (desc == &hx83102j_starry_desc) {
		chosen = of_find_node_by_path("/chosen");
		if (chosen) {
			if (!of_property_read_string(chosen, "bootargs", &bootargs) && bootargs) {
				if (strstr(bootargs, "hx83102j_lide") ||
				    strstr(bootargs, "lide_hx83102j"))
					desc = &hx83102j_lide_desc;
				else if (strstr(bootargs, "starry_agc"))
					desc = &hx83102j_starry_agc_desc;
			}
			of_node_put(chosen);
		}
	}

	return desc;
}

static int hx83102j_prepare(struct drm_panel *panel)
{
	struct hx83102j *ctx = to_hx83102j(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	hx83102j_log_dsi0(ctx, "prepare-enter");

	if (ctx->prepared_by_bootloader) {
		ctx->prepared_by_bootloader = false;
		dev_info(dev, "Using bootloader-initialized panel state (%s)\n",
			 ctx->desc->name);
		return 0;
	}

	hx83102j_reset(ctx);

	ret = ctx->desc->init_seq(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel %s: %d\n",
			ctx->desc->name, ret);
		if (ctx->reset_gpio)
			gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		return ret;
	}

	hx83102j_log_dsi0(ctx, "prepare-exit");
	return 0;
}

static int hx83102j_unprepare(struct drm_panel *panel)
{
	struct hx83102j *ctx = to_hx83102j(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	hx83102j_log_dsi0(ctx, "unprepare");

	ret = hx83102j_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	if (ctx->reset_gpio)
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);

	return 0;
}

static int hx83102j_get_modes(struct drm_panel *panel,
			      struct drm_connector *connector)
{
	struct hx83102j *ctx = to_hx83102j(panel);
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, ctx->desc->mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);

	connector->display_info.width_mm = ctx->desc->mode->width_mm;
	connector->display_info.height_mm = ctx->desc->mode->height_mm;

	return 1;
}

/* Stock dsi_panel.c: HX83102J uses standard MSB-first 12-bit DCS 0x51 DBV */
static int hx83102j_write_bl(struct hx83102j *ctx, u16 brightness)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	u8 payload[2] = { (brightness >> 8) & 0x0f, brightness & 0xff };
	int ret;

	if (debug)
		dev_info(&dsi->dev, "backlight write: %u (0x%03x)\n",
			 brightness, brightness);

	hx83102j_sync_dsi0(ctx);

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_write(dsi, 0x51, payload, sizeof(payload));
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	if (ret == -ETIMEDOUT) {
		hx83102j_sync_dsi0(ctx);
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		ret = mipi_dsi_dcs_write(dsi, 0x51, payload, sizeof(payload));
		dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	}

	return ret < 0 ? ret : 0;
}

static int hx83102j_enable(struct drm_panel *panel)
{
	struct hx83102j *ctx = to_hx83102j(panel);

	msleep(30);
	hx83102j_sync_dsi0(ctx);
	ctx->enabled = true;
	if (ctx->brightness > 0)
		hx83102j_write_bl(ctx, ctx->brightness);
	hx83102j_log_dsi0(ctx, "enable");

	return 0;
}

static int hx83102j_disable(struct drm_panel *panel)
{
	struct hx83102j *ctx = to_hx83102j(panel);

	hx83102j_log_dsi0(ctx, "disable");
	ctx->enabled = false;
	return 0;
}

static const struct drm_panel_funcs hx83102j_panel_funcs = {
	.prepare = hx83102j_prepare,
	.enable = hx83102j_enable,
	.disable = hx83102j_disable,
	.unprepare = hx83102j_unprepare,
	.get_modes = hx83102j_get_modes,
};

static int hx83102j_bl_update_status(struct backlight_device *bl)
{
	struct hx83102j *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);

	ctx->brightness = brightness;
	if (!ctx->enabled)
		return 0;

	return hx83102j_write_bl(ctx, brightness);
}

static int hx83102j_bl_get_brightness(struct backlight_device *bl)
{
	struct hx83102j *ctx = bl_get_data(bl);

	return ctx->brightness;
}

static const struct backlight_ops hx83102j_bl_ops = {
	.update_status = hx83102j_bl_update_status,
	.get_brightness = hx83102j_bl_get_brightness,
};

static struct backlight_device *
hx83102j_create_backlight(struct hx83102j *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 2048,
		.max_brightness = 4095,
	};

	ctx->brightness = props.brightness;
	return devm_backlight_device_register(dev, "gta9p-backlight", dev, ctx,
					      &hx83102j_bl_ops, &props);
}

static int hx83102j_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct hx83102j *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct hx83102j, panel,
				   &hx83102j_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->desc = hx83102j_select_desc(dev);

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
	ctx->panel.backlight = hx83102j_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	dev_info(dev, "Probed HX83102J panel variant: %s (force_init=%d, debug=%d)\n",
		 ctx->desc->name, force_init, debug);
	hx83102j_log_dsi0(ctx, "probe");

	return 0;
}

static void hx83102j_remove(struct mipi_dsi_device *dsi)
{
	struct hx83102j *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id hx83102j_of_match[] = {
	{ .compatible = "himax,hx83102j-starry", .data = &hx83102j_starry_desc },
	{ .compatible = "himax,hx83102j-starry-agc", .data = &hx83102j_starry_agc_desc },
	{ .compatible = "himax,hx83102j-lide", .data = &hx83102j_lide_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, hx83102j_of_match);

static struct mipi_dsi_driver hx83102j_driver = {
	.probe = hx83102j_probe,
	.remove = hx83102j_remove,
	.driver = {
		.name = "panel-himax-hx83102j",
		.of_match_table = hx83102j_of_match,
	},
};
module_mipi_dsi_driver(hx83102j_driver);

MODULE_AUTHOR("gta9pwifi-linux");
MODULE_DESCRIPTION("Himax HX83102J TDDI 1200x1920 DSC video-mode panel (starry/starry_agc/lide)");
MODULE_LICENSE("GPL");
