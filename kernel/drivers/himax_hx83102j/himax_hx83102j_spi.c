// SPDX-License-Identifier: GPL-2.0-only
/*
 * Himax HX83102J TDDI zero-flash SPI touchscreen driver
 * Samsung Galaxy Tab A9+ Wi-Fi (SM-X210 / SM-X210R / gta9pwifi)
 *
 * Implements the stock Himax HX83102J SPI protocol (SPI_MODE_3, 0xF2 write /
 * 0xF3 read framing, AHB burst register access), 1K binary descriptor table
 * parser (TP_CONFIG_TABLE = 0x00000A00), zero-flash ISRAM/DSRAM firmware
 * loader with Castagnoli CRC32 verification, SEC_PALM_FUNC 80-byte event stack
 * parsing (56-byte checksum window), MT Protocol B reporting, automatic
 * exception recovery, and diagnostic sysfs attributes.
 *
 * UNTESTED on physical SM-X210R hardware. Use module parameters:
 *   debug=1|2        verbose touch/SPI logging (2 = raw packet hex dumps)
 *   firmware=<name>  override firmware filename under /lib/firmware/
 *   force_probe=1    stay bound even if IC ID check fails (for sysfs debug)
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define HX_DRIVER_NAME			"himax-hx83102j"

/* SPI framing & chunking (safe for mainline spi-geni-qcom) */
#define HX_SPI_RETRY_COUNT		3
#define HX_SPI_CMD_WRITE		0xF2
#define HX_SPI_CMD_READ			0xF3
#define HX_BUS_W_HLEN			2
#define HX_BUS_R_HLEN			3
#define HX_MAX_BUS_CHUNK		4096
#define HX_MAX_BUS_BUF			(HX_MAX_BUS_CHUNK + 16)

/* AHB bus-level commands */
#define HX_AHB_ADDR_BYTE0		0x00
#define HX_AHB_RDATA_BYTE0		0x08
#define HX_AHB_ACCESS_DIR		0x0C
#define HX_AHB_INC4			0x0D
#define HX_AHB_CONTINUOUS		0x13
#define HX_ADDR_EVENT_STACK		0x30
#define HX_ADDR_SENSE_ON_OFF_0		0x31

#define HX_PARA_AHB_READ		0x00
#define HX_PARA_AHB_INC4		0x10
#define HX_PARA_AHB_CONTINUOUS		0x31
#define HX_PARA_SENSE_OFF_0		0x27
#define HX_PARA_SENSE_OFF_1		0x95

/* HX83102J AHB / SRAM registers */
#define HX_REG_SYSTEM_RESET		0x90000018
#define HX_REG_RELOAD_TO_ACTIVE		0x90000048
#define HX_REG_CTRL_FW			0x9000005C
#define HX_REG_CS_CENTRAL_STATE		0x900000A8
#define HX_REG_ICID			0x900000D0
#define HX_REG_FW_STATE			0x900000F8

#define HX_REG_EN_HW_CRC		0x80010000
#define HX_REG_TCON_ON_RST		0x80020004
#define HX_REG_RELOAD_STATUS		0x80050000
#define HX_REG_RELOAD_CRC32_RESULT	0x80050018
#define HX_REG_RELOAD_ADDR_FROM		0x80050020
#define HX_REG_RELOAD_ADDR_CMD_BEAT	0x80050028

#define HX_REG_FW_VENDOR		0x10007000
#define HX_REG_FW_VER			0x10007004
#define HX_REG_FW_CFG			0x10007084
#define HX_REG_FW_MODE_STATUS		0x10007088
#define HX_REG_INFO_CHANNEL_NUM		0x100070F4
#define HX_REG_INFO_MAX_PT		0x100070F8
#define HX_REG_SET_FRAME		0x10007294
#define HX_REG_CHK_FW_RELOAD2		0x100072C0
#define HX_REG_RAWOUT_SEL		0x100072EC
#define HX_REG_CHK_FW_RELOAD		0x10007F00
#define HX_REG_SORTING_MODE_EN		0x10007F04
#define HX_REG_HAND_BLADE		0x10007F28
#define HX_REG_OVL_HANDSHAKE		0x10007FFC

#define HX_DATA_SYSTEM_RESET		0x00000055U
#define HX_DATA_FW_STOP			0x000000A5U
#define HX_DATA_RELOAD_TO_ACTIVE	0x000000ECU
#define HX_DATA_EN_HW_CRC		0x0000ECCEU
#define HX_DATA_ZF_FW_RELOAD_DIS	0x00009AA9U
#define HX_DATA_HAND_BLADE_ON		0xA55AA55AU

/* Overlay handshake codes */
#define HX_OVL_SECTION_NUM		3
#define HX_OVL_BORDER_REPLY		0x66
#define HX_OVL_ALG_REQUEST		0x11
#define HX_OVL_ALG_REPLY		0x22
#define HX_OVL_FAULT			0xFF

/* Chip / firmware constants */
#define HX83102J_ISRAM_SZ		163840
#define HX83102J_DSRAM_SZ		73728
#define HX83102J_DEFAULT_CFG_TABLE	0x10000
#define HX_BIN_DESC_MAX_SZ		1024
#define HX_BIN_DESC_PAGE_SZ		128
#define HX_BIN_DESC_TP_CONFIG_TABLE	0x00000A00U
#define HX_MAX_PARTITIONS		32
#define HX_REG_RETRY_TIMES		5
#define HX_CRC_POLY			0x82F63B78U

/* Touch event layout (SEC_PALM_FUNC enabled on SM-X210 / SM-X210R) */
#define HX_MAX_POINTS			10
#define HX_POINT_INFO_CNT_POS		52 /* 10*4 coords + 12 area/state = 52 */
#define HX_COORD_INFO_SIZE		56 /* (10 + 2 + 2) * 4 = 56 bytes (checksum window) */
#define HX_SEC_FINGER_INFO_SZ		24 /* 10 * 2 maj/min + 4 pad */
#define HX_TOUCH_READ_LEN		(HX_COORD_INFO_SIZE + HX_SEC_FINGER_INFO_SZ) /* 80 */
#define HX_STACK_ORG_LEN		128
#define HX_DRAIN_LEN			(HX_STACK_ORG_LEN - HX_TOUCH_READ_LEN) /* 48 */

#define HX_DEFAULT_X_MAX		1199
#define HX_DEFAULT_Y_MAX		1919

#define HX_FW_DIR_PREFIX		"qcom/sm6375/samsung/gta9pwifi/"
#define HX_FW_STARRY			"himax_hx83102j_fw_starry.bin"
#define HX_FW_STARRY_AGC		"himax_hx83102j_fw_starry_agc.bin"
#define HX_FW_LIDE			"himax_hx83102j_fw_lide.bin"

static unsigned int debug;
module_param(debug, uint, 0644);
MODULE_PARM_DESC(debug, "Debug level: 0=info/err, 1=touch/SPI state, 2=raw packet hex dumps");

static char *firmware;
module_param(firmware, charp, 0444);
MODULE_PARM_DESC(firmware, "Override HX83102J firmware filename under /lib/firmware/");

static bool force_probe;
module_param(force_probe, bool, 0444);
MODULE_PARM_DESC(force_probe, "Keep driver bound even if IC ID check fails");

struct hx_zf_part {
	u32 sram_addr;
	u32 write_size;
	u32 fw_addr;
};

struct hx83102j_ts {
	struct spi_device *spi;
	struct device *dev;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;

	struct mutex bus_lock;
	struct mutex reg_lock;
	spinlock_t irq_lock;
	bool irq_disabled;
	bool skip_first_irq;

	u8 *tx_buf;
	u8 *rx_buf;

	u32 max_touch;
	u32 x_max;
	u32 y_max;
	const char *dt_fw_name;

	struct workqueue_struct *wq;
	struct work_struct fw_work;
	struct work_struct recovery_work;

	bool fw_loading;
	bool fw_running;
	u8 *fw_buf;
	size_t fw_len;
	char fw_name[128];

	/* Cached IC info & diagnostics */
	u8 ic_id[4];
	u8 panel_ver;
	u16 fw_ver;
	u8 touch_cfg_ver;
	u8 display_cfg_ver;
	u16 cid_ver;
	u8 rx_num;
	u8 tx_num;
	u8 fw_max_pt;
	u8 int_is_edge;
	u8 last_buf[HX_TOUCH_READ_LEN];
	u32 last_buf_len;
	unsigned long active_slots;
	u32 zero_event_count;

	atomic64_t irq_count;
	atomic64_t spi_err_count;
	atomic64_t crc_err_count;
	atomic64_t recovery_count;
};

static void hx_irq_disable_sync(struct hx83102j_ts *ts)
{
	unsigned long flags;
	bool do_disable = false;

	if (ts->spi->irq <= 0)
		return;

	spin_lock_irqsave(&ts->irq_lock, flags);
	if (!ts->irq_disabled) {
		ts->irq_disabled = true;
		do_disable = true;
	}
	spin_unlock_irqrestore(&ts->irq_lock, flags);

	if (do_disable)
		disable_irq(ts->spi->irq);
}

static void hx_irq_enable_safe(struct hx83102j_ts *ts)
{
	unsigned long flags;

	if (ts->spi->irq <= 0)
		return;

	spin_lock_irqsave(&ts->irq_lock, flags);
	if (ts->irq_disabled) {
		ts->irq_disabled = false;
		enable_irq(ts->spi->irq);
	}
	spin_unlock_irqrestore(&ts->irq_lock, flags);
}

/* ---- Low-level SPI bus framing (0xF2 write, 0xF3 read) ---- */

static int hx_bus_read(struct hx83102j_ts *ts, u8 cmd, u8 *buf, u32 len)
{
	struct spi_transfer xfer;
	struct spi_message msg;
	int retry, ret = -EIO;

	if (!buf || !len || len > HX_MAX_BUS_CHUNK)
		return -EINVAL;

	mutex_lock(&ts->bus_lock);

	memset(ts->tx_buf, 0, HX_BUS_R_HLEN + len);
	ts->tx_buf[0] = HX_SPI_CMD_READ;
	ts->tx_buf[1] = cmd;
	ts->tx_buf[2] = 0x00;

	memset(&xfer, 0, sizeof(xfer));
	xfer.tx_buf = ts->tx_buf;
	xfer.rx_buf = ts->rx_buf;
	xfer.len = HX_BUS_R_HLEN + len;

	for (retry = 0; retry < HX_SPI_RETRY_COUNT; retry++) {
		spi_message_init(&msg);
		spi_message_add_tail(&xfer, &msg);
		ret = spi_sync(ts->spi, &msg);
		if (!ret)
			break;
		atomic64_inc(&ts->spi_err_count);
		if (debug >= 1)
			dev_warn(ts->dev, "SPI read cmd=0x%02x len=%u retry=%d err=%d\n",
				 cmd, len, retry + 1, ret);
	}

	if (!ret)
		memcpy(buf, ts->rx_buf + HX_BUS_R_HLEN, len);

	mutex_unlock(&ts->bus_lock);
	return ret;
}

static int hx_bus_write(struct hx83102j_ts *ts, u8 cmd, bool has_addr,
			u32 addr, const u8 *data, u32 len)
{
	struct spi_transfer xfer;
	struct spi_message msg;
	u32 off = HX_BUS_W_HLEN;
	u32 total;
	int retry, ret = -EIO;

	total = HX_BUS_W_HLEN + (has_addr ? 4 : 0) + len;
	if (total > HX_MAX_BUS_BUF)
		return -EINVAL;

	mutex_lock(&ts->bus_lock);

	ts->tx_buf[0] = HX_SPI_CMD_WRITE;
	ts->tx_buf[1] = cmd;
	if (has_addr) {
		put_unaligned_le32(addr, ts->tx_buf + off);
		off += 4;
	}
	if (data && len)
		memcpy(ts->tx_buf + off, data, len);

	memset(&xfer, 0, sizeof(xfer));
	xfer.tx_buf = ts->tx_buf;
	xfer.len = total;

	for (retry = 0; retry < HX_SPI_RETRY_COUNT; retry++) {
		spi_message_init(&msg);
		spi_message_add_tail(&xfer, &msg);
		ret = spi_sync(ts->spi, &msg);
		if (!ret)
			break;
		atomic64_inc(&ts->spi_err_count);
		if (debug >= 1)
			dev_warn(ts->dev, "SPI write cmd=0x%02x len=%u retry=%d err=%d\n",
				 cmd, len, retry + 1, ret);
	}

	mutex_unlock(&ts->bus_lock);
	return ret;
}

/* ---- AHB register access ---- */

static int hx_burst_enable_locked(struct hx83102j_ts *ts, u8 auto_inc4)
{
	u8 val;
	int ret;

	val = HX_PARA_AHB_CONTINUOUS;
	ret = hx_bus_write(ts, HX_AHB_CONTINUOUS, false, 0, &val, 1);
	if (ret < 0)
		return ret;

	val = HX_PARA_AHB_INC4 | (auto_inc4 ? 1 : 0);
	return hx_bus_write(ts, HX_AHB_INC4, false, 0, &val, 1);
}

static int hx_reg_write(struct hx83102j_ts *ts, u32 addr, const u8 *data, u32 len)
{
	int ret;

	if (!len || len > HX_MAX_BUS_CHUNK)
		return -EINVAL;

	mutex_lock(&ts->reg_lock);
	ret = hx_burst_enable_locked(ts, len > 4 ? 1 : 0);
	if (!ret)
		ret = hx_bus_write(ts, HX_AHB_ADDR_BYTE0, true, addr, data, len);
	mutex_unlock(&ts->reg_lock);

	return ret;
}

static int hx_reg_write_u32(struct hx83102j_ts *ts, u32 addr, u32 val)
{
	u8 buf[4];

	put_unaligned_le32(val, buf);
	return hx_reg_write(ts, addr, buf, sizeof(buf));
}

static int hx_reg_read(struct hx83102j_ts *ts, u32 addr, u8 *buf, u32 len)
{
	u8 dir = HX_PARA_AHB_READ;
	int ret;

	if (!buf || !len || len > HX_MAX_BUS_CHUNK)
		return -EINVAL;

	mutex_lock(&ts->reg_lock);
	ret = hx_burst_enable_locked(ts, len > 4 ? 1 : 0);
	if (ret < 0)
		goto out;
	ret = hx_bus_write(ts, HX_AHB_ADDR_BYTE0, true, addr, NULL, 0);
	if (ret < 0)
		goto out;
	ret = hx_bus_write(ts, HX_AHB_ACCESS_DIR, false, 0, &dir, 1);
	if (ret < 0)
		goto out;
	ret = hx_bus_read(ts, HX_AHB_RDATA_BYTE0, buf, len);
out:
	mutex_unlock(&ts->reg_lock);
	return ret;
}

/* ---- Reset & IC control ---- */

/* Active-low GPIO: 1 = physical LOW (assert reset), 0 = physical HIGH (release) */
static void hx_pin_reset(struct hx83102j_ts *ts)
{
	if (!ts->reset_gpio)
		return;

	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	usleep_range(2000, 2100);
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	usleep_range(1000, 1100);
}

static int hx_interface_on(struct hx83102j_ts *ts)
{
	u8 d[4], c1 = 0, c2 = 0;
	int cnt, ret;

	/* Dummy read to wake the SPI/AHB bridge */
	ret = hx_bus_read(ts, HX_AHB_RDATA_BYTE0, d, sizeof(d));
	if (ret < 0)
		return ret;

	for (cnt = 0; cnt < 10; cnt++) {
		d[0] = HX_PARA_AHB_CONTINUOUS;
		ret = hx_bus_write(ts, HX_AHB_CONTINUOUS, false, 0, d, 1);
		if (ret < 0)
			return ret;

		d[0] = HX_PARA_AHB_INC4;
		ret = hx_bus_write(ts, HX_AHB_INC4, false, 0, d, 1);
		if (ret < 0)
			return ret;

		ret = hx_bus_read(ts, HX_AHB_CONTINUOUS, &c1, 1);
		if (ret < 0)
			return ret;
		ret = hx_bus_read(ts, HX_AHB_INC4, &c2, 1);
		if (ret < 0)
			return ret;

		if (c1 == HX_PARA_AHB_CONTINUOUS && c2 == HX_PARA_AHB_INC4)
			return 0;

		usleep_range(1000, 1100);
	}

	dev_warn(ts->dev, "interface_on burst poll failed (0x13=0x%02x 0x0d=0x%02x)\n",
		 c1, c2);
	return -EIO;
}

static bool hx_sense_off(struct hx83102j_ts *ts, bool check_en)
{
	u8 data[4] = { 0 };
	u8 pw[2] = { HX_PARA_SENSE_OFF_0, HX_PARA_SENSE_OFF_1 };
	int cnt = 0;

	do {
		if (cnt == 0 || (data[0] != 0xA5 && data[0] != 0x00 && data[0] != 0x87))
			hx_reg_write_u32(ts, HX_REG_CTRL_FW, HX_DATA_FW_STOP);

		if (hx_reg_read(ts, HX_REG_CS_CENTRAL_STATE, data, 4) < 0)
			return false;

		if (data[0] != 0x05)
			break;

		usleep_range(10000, 10100);
		if (hx_reg_read(ts, HX_REG_CTRL_FW, data, 4) < 0)
			return false;
	} while (data[0] != 0x87 && ++cnt < 10 && check_en);

	for (cnt = 0; cnt < 6; cnt++) {
		if (hx_bus_write(ts, HX_ADDR_SENSE_ON_OFF_0, false, 0, pw, sizeof(pw)) < 0)
			return false;

		if (hx_reg_read(ts, HX_REG_CS_CENTRAL_STATE, data, 4) < 0)
			return false;

		if (debug >= 1)
			dev_info(ts->dev, "sense_off central_state=0x%02x (try %d)\n",
				 data[0], cnt + 1);

		if (data[0] == 0x0C) {
			hx_reg_write_u32(ts, HX_REG_TCON_ON_RST, 0);
			usleep_range(10000, 10100);
			return true;
		}

		usleep_range(10000, 10100);
		hx_pin_reset(ts);
	}

	return false;
}

static int hx_en_hw_crc(struct hx83102j_ts *ts, bool enable)
{
	u32 target = enable ? HX_DATA_EN_HW_CRC : 0;
	u8 rdata[4] = { 0 };
	int cnt;

	for (cnt = 0; cnt < HX_REG_RETRY_TIMES; cnt++) {
		hx_reg_write_u32(ts, HX_REG_EN_HW_CRC, target);
		usleep_range(1000, 1100);
		if (hx_reg_read(ts, HX_REG_EN_HW_CRC, rdata, 4) == 0 &&
		    rdata[0] == (target & 0xFF) &&
		    rdata[1] == ((target >> 8) & 0xFF))
			return 0;
	}

	dev_warn(ts->dev, "en_hw_crc(%d) failed: readback %02x %02x\n",
		 enable, rdata[0], rdata[1]);
	return -EIO;
}

static int hx_reload_to_active(struct hx83102j_ts *ts)
{
	u8 rdata[4] = { 0 };
	int cnt;

	for (cnt = 0; cnt < HX_REG_RETRY_TIMES; cnt++) {
		hx_reg_write_u32(ts, HX_REG_RELOAD_TO_ACTIVE, HX_DATA_RELOAD_TO_ACTIVE);
		usleep_range(1000, 1100);
		if (hx_reg_read(ts, HX_REG_RELOAD_TO_ACTIVE, rdata, 4) == 0 &&
		    rdata[0] == (HX_DATA_RELOAD_TO_ACTIVE & 0xFF) &&
		    rdata[1] == 0x01)
			return 0;
	}

	dev_warn(ts->dev, "reload_to_active failed: readback %02x %02x\n",
		 rdata[0], rdata[1]);
	return -EIO;
}

static void hx_sense_on(struct hx83102j_ts *ts, bool flash_mode)
{
	u8 zero2[2] = { 0, 0 };

	hx_interface_on(ts);
	hx_reg_write_u32(ts, HX_REG_CTRL_FW, 0);
	usleep_range(10000, 10100);

	if (!flash_mode) {
		hx_pin_reset(ts);
	} else {
		if (hx_bus_write(ts, HX_ADDR_SENSE_ON_OFF_0, false, 0,
				 zero2, sizeof(zero2)) < 0)
			dev_err(ts->dev, "sense_on flash_mode write failed\n");
	}

	hx_en_hw_crc(ts, true);
	hx_reload_to_active(ts);
}

static int hx_detect_ic(struct hx83102j_ts *ts)
{
	u8 dummy = 0;
	u8 id[4] = { 0 };
	int i, ret;

	ret = hx_bus_read(ts, HX_AHB_CONTINUOUS, &dummy, 1);
	if (ret < 0) {
		dev_err(ts->dev, "SPI bus probe read failed: %d\n", ret);
		return ret;
	}

	if (!hx_sense_off(ts, false)) {
		dev_err(ts->dev, "Failed to enter safe mode during IC detection\n");
		return -ENODEV;
	}

	for (i = 0; i < 5; i++) {
		ret = hx_reg_read(ts, HX_REG_ICID, id, sizeof(id));
		if (ret < 0)
			return ret;

		memcpy(ts->ic_id, id, sizeof(id));
		dev_info(ts->dev, "Read Himax IC ID: %02x %02x %02x (raw[0]=%02x)\n",
			 id[3], id[2], id[1], id[0]);

		if (id[3] == 0x83 && id[2] == 0x10 && id[1] == 0x29)
			return 0;
	}

	return -ENODEV;
}

/* ---- Firmware parsing, CRC32, and zero-flash SRAM loader ---- */

static u32 hx_calc_crc_by_ap(const u8 *buf, u32 len)
{
	u32 crc = 0xFFFFFFFFU;
	u32 i, j, word;

	for (i = 0; i + 4 <= len; i += 4) {
		word = get_unaligned_le32(buf + i);
		crc ^= word;
		for (j = 0; j < 32; j++) {
			if (crc & 1U)
				crc = (crc >> 1) ^ HX_CRC_POLY;
			else
				crc >>= 1;
		}
	}

	return crc;
}

static int hx_calc_crc_by_hw(struct hx83102j_ts *ts, u32 start_addr, u32 len, u32 *out_crc)
{
	u32 words = len / 4;
	u8 cmd[4] = { words & 0xFF, (words >> 8) & 0xFF, 0x99, 0x00 };
	u8 rdata[4] = { 0 };
	int cnt, ret;

	ret = hx_reg_write_u32(ts, HX_REG_RELOAD_ADDR_FROM, start_addr);
	if (ret < 0)
		return ret;

	ret = hx_reg_write(ts, HX_REG_RELOAD_ADDR_CMD_BEAT, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;

	for (cnt = 0; cnt <= 100; cnt++) {
		ret = hx_reg_read(ts, HX_REG_RELOAD_STATUS, rdata, sizeof(rdata));
		if (ret < 0)
			return ret;

		if ((rdata[0] & 0x01) == 0) {
			ret = hx_reg_read(ts, HX_REG_RELOAD_CRC32_RESULT, rdata, sizeof(rdata));
			if (ret < 0)
				return ret;
			*out_crc = get_unaligned_le32(rdata);
			return 0;
		}
		usleep_range(1000, 1100);
	}

	dev_err(ts->dev, "HW CRC timeout (addr=0x%08x len=%u)\n", start_addr, len);
	return -ETIMEDOUT;
}

static int hx_write_sram_0f(struct hx83102j_ts *ts, u32 addr, const u8 *data, u32 len)
{
	u32 offset = 0, chunk;
	int ret;

	while (offset < len) {
		chunk = min_t(u32, len - offset, HX_MAX_BUS_CHUNK);
		ret = hx_reg_write(ts, addr + offset, data + offset, chunk);
		if (ret < 0) {
			dev_err(ts->dev, "SRAM write failed at 0x%08x (%u bytes): %d\n",
				addr + offset, chunk, ret);
			return ret;
		}
		offset += chunk;
	}

	return 0;
}

static int hx_write_sram_0f_crc(struct hx83102j_ts *ts, u32 addr,
				const u8 *data, u32 len, u32 expected_crc)
{
	u32 hw_crc = 0xFFFFFFFFU;
	int retry, ret;

	for (retry = 0; retry < 3; retry++) {
		ret = hx_write_sram_0f(ts, addr, data, len);
		if (ret < 0)
			return ret;

		ret = hx_calc_crc_by_hw(ts, addr, len, &hw_crc);
		if (ret < 0)
			return ret;

		if (hw_crc == expected_crc) {
			if (debug >= 1)
				dev_info(ts->dev, "SRAM CRC OK addr=0x%08x len=%u crc=0x%08x (try %d)\n",
					 addr, len, hw_crc, retry + 1);
			return 0;
		}

		atomic64_inc(&ts->crc_err_count);
		dev_warn(ts->dev, "SRAM CRC mismatch addr=0x%08x hw=0x%08x exp=0x%08x (try %d)\n",
			 addr, hw_crc, expected_crc, retry + 1);
	}

	return -EIO;
}

/*
 * Parse the 1 KiB Himax binary description table at offset 0.
 * Real SM-X210R HX83102J blobs store TP_CONFIG_TABLE at 0x28400 (NOT 0x10000).
 */
static u32 hx_parse_bin_desc(struct hx83102j_ts *ts, const u8 *fw, size_t fw_len)
{
	u32 cfg_table = HX83102J_DEFAULT_CFG_TABLE;
	u32 addr = 0, i, j, map_code, flash_addr;
	u8 sum, or_acc;
	size_t limit;

	if (fw_len < HX_BIN_DESC_PAGE_SZ)
		return cfg_table;

	for (i = 0; i < 8; i++) {
		if (fw[i] != 0x00)
			return cfg_table;
	}
	if (fw[0x0E] != 0x87)
		return cfg_table;

	limit = min_t(size_t, fw_len, HX_BIN_DESC_MAX_SZ);
	while (addr + HX_BIN_DESC_PAGE_SZ <= limit) {
		for (i = 0; i < HX_BIN_DESC_PAGE_SZ; i += 16) {
			or_acc = 0;
			sum = 0;
			for (j = 0; j < 16; j++) {
				or_acc |= fw[addr + i + j];
				sum += fw[addr + i + j];
			}
			if (!or_acc)
				return cfg_table;
			if (sum != 0)
				continue;

			map_code = get_unaligned_le32(fw + addr + i);
			flash_addr = get_unaligned_le32(fw + addr + i + 4);
			if (map_code == HX_BIN_DESC_TP_CONFIG_TABLE) {
				cfg_table = flash_addr;
				dev_info(ts->dev, "Descriptor table: TP_CONFIG_TABLE=0x%08x\n",
					 cfg_table);
			}
		}
		addr += HX_BIN_DESC_PAGE_SZ;
	}

	return cfg_table;
}

static int hx_assign_sorting_mode(struct hx83102j_ts *ts, u32 val)
{
	u8 rdata[4] = { 0 };
	int retry;

	for (retry = 0; retry < 3; retry++) {
		hx_reg_write_u32(ts, HX_REG_SORTING_MODE_EN, val);
		usleep_range(1000, 1100);
		if (hx_reg_read(ts, HX_REG_SORTING_MODE_EN, rdata, 4) == 0 &&
		    get_unaligned_le32(rdata) == val)
			return 0;
	}

	return -EIO;
}

static int hx_power_on_init(struct hx83102j_ts *ts)
{
	u8 rdata[4] = { 0 };
	int retry;

	hx_reg_write_u32(ts, HX_REG_RAWOUT_SEL, 0);
	hx_assign_sorting_mode(ts, 0);
	hx_reg_write_u32(ts, HX_REG_SET_FRAME, 1);
	hx_reg_write_u32(ts, HX_REG_CHK_FW_RELOAD2, 0);
	hx_reg_write_u32(ts, HX_REG_HAND_BLADE, HX_DATA_HAND_BLADE_ON);

	hx_sense_on(ts, false);

	for (retry = 0; retry < 30; retry++) {
		if (hx_reg_read(ts, HX_REG_CHK_FW_RELOAD2, rdata, 4) == 0 &&
		    rdata[0] == 0xC0 && rdata[1] == 0x72 &&
		    rdata[2] == 0x00 && rdata[3] == 0x00) {
			dev_info(ts->dev, "FW reload handshake done (try %d)\n", retry + 1);
			return 0;
		}
		usleep_range(10000, 10100);
	}

	dev_warn(ts->dev, "FW reload handshake timeout: %02x %02x %02x %02x\n",
		 rdata[0], rdata[1], rdata[2], rdata[3]);
	return -ETIMEDOUT;
}

static int hx_handle_alg_overlay(struct hx83102j_ts *ts, const u8 *fw,
				 const struct hx_zf_part *part)
{
	u8 req = HX_OVL_ALG_REQUEST;
	u8 rep = HX_OVL_ALG_REPLY;
	u8 init_hs[4] = { 0xA5, 0x5A, 0x5A, 0xA5 };
	u8 rep_hs[4] = { rep, rep, rep, rep };
	u8 rdata[4] = { 0 };
	int i;

	for (i = 0; i < HX_REG_RETRY_TIMES; i++) {
		hx_reg_write(ts, HX_REG_OVL_HANDSHAKE, init_hs, 4);
		usleep_range(1000, 1100);
		if (hx_reg_read(ts, HX_REG_OVL_HANDSHAKE, rdata, 4) == 0 &&
		    !memcmp(rdata, init_hs, 4))
			break;
	}

	hx_reg_write_u32(ts, HX_REG_CHK_FW_RELOAD, HX_DATA_ZF_FW_RELOAD_DIS);
	hx_reg_write_u32(ts, HX_REG_RAWOUT_SEL, 0);
	hx_assign_sorting_mode(ts, 0);
	hx_reg_write_u32(ts, HX_REG_SET_FRAME, 1);
	hx_reg_write_u32(ts, HX_REG_CHK_FW_RELOAD2, 0);
	hx_sense_on(ts, false);

	for (i = 0; i < 30; i++) {
		usleep_range(3000, 3100);
		if (hx_reg_read(ts, HX_REG_OVL_HANDSHAKE, rdata, 4) == 0 &&
		    rdata[0] == req && rdata[1] == req &&
		    rdata[2] == req && rdata[3] == req)
			break;
	}
	if (i >= 30) {
		dev_err(ts->dev, "alg overlay request timeout: %02x%02x%02x%02x\n",
			rdata[0], rdata[1], rdata[2], rdata[3]);
		return -ETIMEDOUT;
	}

	if (hx_write_sram_0f_crc(ts, part->sram_addr, fw + part->fw_addr,
				 part->write_size, 0) < 0)
		return -EIO;

	for (i = 0; i < HX_REG_RETRY_TIMES; i++) {
		hx_reg_write(ts, HX_REG_OVL_HANDSHAKE, rep_hs, 4);
		usleep_range(1000, 1100);
		if (hx_reg_read(ts, HX_REG_OVL_HANDSHAKE, rdata, 4) == 0 &&
		    !memcmp(rdata, rep_hs, 4))
			break;
	}

	for (i = 0; i < 30; i++) {
		if (hx_reg_read(ts, HX_REG_CHK_FW_RELOAD2, rdata, 4) == 0 &&
		    rdata[0] == 0xC0 && rdata[1] == 0x72 &&
		    rdata[2] == 0x00 && rdata[3] == 0x00)
			return 0;
		usleep_range(10000, 10100);
	}

	return -ETIMEDOUT;
}

static void hx_read_ic_info(struct hx83102j_ts *ts)
{
	u8 d[4] = { 0 };

	if (hx_reg_read(ts, HX_REG_FW_VER, d, 4) == 0) {
		ts->panel_ver = d[0];
		ts->fw_ver = ((u16)d[1] << 8) | d[2];
	}
	if (hx_reg_read(ts, HX_REG_FW_CFG, d, 4) == 0) {
		ts->touch_cfg_ver = d[2];
		ts->display_cfg_ver = d[3];
	}
	if (hx_reg_read(ts, HX_REG_FW_VENDOR, d, 4) == 0)
		ts->cid_ver = ((u16)d[2] << 8) | d[3];
	if (hx_reg_read(ts, HX_REG_INFO_CHANNEL_NUM, d, 4) == 0) {
		ts->rx_num = d[2];
		ts->tx_num = d[3];
	}
	if (hx_reg_read(ts, HX_REG_INFO_MAX_PT, d, 4) == 0)
		ts->fw_max_pt = d[0];
	if (hx_reg_read(ts, HX_REG_FW_MODE_STATUS, d, 4) == 0)
		ts->int_is_edge = d[1] & 0x01;

	dev_info(ts->dev,
		 "HX83102J info: FW=0x%04x panel=0x%02x touch_cfg=0x%02x disp_cfg=0x%02x CID=0x%04x rx=%u tx=%u max_pt=%u edge=%u\n",
		 ts->fw_ver, ts->panel_ver, ts->touch_cfg_ver, ts->display_cfg_ver,
		 ts->cid_ver, ts->rx_num, ts->tx_num, ts->fw_max_pt, ts->int_is_edge);
}

static int hx_download_fw(struct hx83102j_ts *ts, const u8 *fw, size_t fw_len)
{
	struct hx_zf_part parts[HX_MAX_PARTITIONS];
	u32 table_addr, dsram_base = 0xFFFFFFFFU, dsram_max = 0;
	u32 cfg_sz = 0, cfg_crc_sw, ovl_mask = 0;
	u8 pnum, i, j = 0, alg_idx = 0;
	u8 ovl_idx[HX_OVL_SECTION_NUM] = { 0 };
	u8 *cfg_buf = NULL;
	bool has_alg_ovl = false, has_code_ovl = false;
	int i_max = 0, ret;

	if (!fw || fw_len < 16)
		return -EINVAL;

	table_addr = hx_parse_bin_desc(ts, fw, fw_len);
	if (table_addr + 16 > fw_len) {
		dev_err(ts->dev, "Config table 0x%x out of bounds (fw_len=%zu)\n",
			table_addr, fw_len);
		return -EINVAL;
	}

	pnum = fw[table_addr + 12];
	if (pnum < 2 || pnum > HX_MAX_PARTITIONS ||
	    table_addr + (u32)pnum * 16 > fw_len) {
		dev_err(ts->dev, "Invalid partition count %u at 0x%x\n",
			pnum, table_addr);
		return -EINVAL;
	}

	memset(parts, 0, sizeof(parts));
	for (i = 0; i < pnum; i++) {
		const u8 *ent = fw + table_addr + i * 16;

		parts[i].sram_addr = get_unaligned_le32(ent);
		parts[i].write_size = get_unaligned_le32(ent + 4);
		parts[i].fw_addr = get_unaligned_le32(ent + 8);

		if ((u64)parts[i].fw_addr + parts[i].write_size > fw_len) {
			dev_err(ts->dev, "Partition %u out of bounds (off=0x%x sz=%u len=%zu)\n",
				i, parts[i].fw_addr, parts[i].write_size, fw_len);
			return -EINVAL;
		}

		if (i == 0) {
			if (parts[i].write_size > HX83102J_ISRAM_SZ ||
			    (parts[i].write_size % 4) != 0) {
				dev_err(ts->dev, "Invalid ISRAM partition size %u\n",
					parts[i].write_size);
				return -EINVAL;
			}
			continue;
		}

		if (ent[15] == 0x77 && ent[14] == 0x88) {
			ovl_mask |= BIT(i);
			alg_idx = i;
			has_alg_ovl = true;
			continue;
		}

		if ((ent[15] == 0x55 && ent[14] == 0x66) ||
		    (ent[3] == 0x20 && ent[2] == 0x00 && ent[1] == 0x8C && ent[0] == 0xE0)) {
			ovl_mask |= BIT(i);
			has_code_ovl = true;
			if (ent[15] == 0x55 && ent[14] == 0x66) {
				if (ent[13] < HX_OVL_SECTION_NUM)
					ovl_idx[ent[13]] = i;
			} else if (j < HX_OVL_SECTION_NUM) {
				ovl_idx[j++] = i;
			}
			continue;
		}

		parts[i].sram_addr &= ~3U;
		if (parts[i].sram_addr < dsram_base)
			dsram_base = parts[i].sram_addr;
		if (parts[i].sram_addr > dsram_max) {
			dsram_max = parts[i].sram_addr;
			i_max = i;
		}
	}

	if (dsram_base == 0xFFFFFFFFU || dsram_max < dsram_base) {
		dev_err(ts->dev, "No valid DSRAM config partitions found\n");
		return -EINVAL;
	}

	cfg_sz = ALIGN((dsram_max - dsram_base) + parts[i_max].write_size, 16);
	if (cfg_sz > HX83102J_DSRAM_SZ) {
		dev_err(ts->dev, "DSRAM config size %u exceeds %u\n",
			cfg_sz, HX83102J_DSRAM_SZ);
		return -EINVAL;
	}

	cfg_buf = kvzalloc(cfg_sz, GFP_KERNEL);
	if (!cfg_buf)
		return -ENOMEM;

	for (i = 1; i < pnum; i++) {
		u32 rel;

		if (ovl_mask & BIT(i))
			continue;
		rel = parts[i].sram_addr - dsram_base;
		if ((u64)rel + parts[i].write_size > cfg_sz) {
			dev_err(ts->dev, "Partition %u overflows DSRAM buffer\n", i);
			ret = -EINVAL;
			goto out_free;
		}
		memcpy(cfg_buf + rel, fw + parts[i].fw_addr, parts[i].write_size);
	}

	ts->fw_loading = true;
	ts->fw_running = false;
	ts->skip_first_irq = true;
	hx_irq_disable_sync(ts);

	hx_reg_write_u32(ts, HX_REG_SYSTEM_RESET, HX_DATA_SYSTEM_RESET);
	if (!hx_sense_off(ts, false)) {
		dev_err(ts->dev, "Failed to enter safe mode for FW download\n");
		ret = -EIO;
		goto out_irq;
	}

	hx_en_hw_crc(ts, true);

	/* Partition 0: ISRAM entity (HW CRC32 must evaluate to 0) */
	ret = hx_write_sram_0f_crc(ts, parts[0].sram_addr,
				   fw + parts[0].fw_addr,
				   parts[0].write_size, 0);
	if (ret < 0) {
		dev_err(ts->dev, "ISRAM firmware download CRC check failed\n");
		goto out_irq;
	}

	/* Partitions 1..N: packed DSRAM config buffer */
	cfg_crc_sw = hx_calc_crc_by_ap(cfg_buf, cfg_sz);
	ret = hx_write_sram_0f_crc(ts, dsram_base, cfg_buf, cfg_sz, cfg_crc_sw);
	if (ret < 0) {
		dev_err(ts->dev, "DSRAM config download CRC check failed\n");
		goto out_irq;
	}

	if (has_alg_ovl) {
		ret = hx_handle_alg_overlay(ts, fw, &parts[alg_idx]);
		if (ret < 0)
			goto out_irq;
	}

	if (has_code_ovl && ovl_idx[2] && parts[ovl_idx[2]].write_size) {
		u8 rep = HX_OVL_BORDER_REPLY;
		u8 rep_hs[4] = { 0 };

		ret = hx_write_sram_0f_crc(ts, parts[ovl_idx[2]].sram_addr,
					   fw + parts[ovl_idx[2]].fw_addr,
					   parts[ovl_idx[2]].write_size, 0);
		if (ret < 0)
			rep = HX_OVL_FAULT;
		rep_hs[0] = rep;
		hx_reg_write(ts, HX_REG_OVL_HANDSHAKE, rep_hs, 4);
		if (ret < 0)
			goto out_irq;
	}

	if (!has_alg_ovl) {
		hx_reg_write_u32(ts, HX_REG_CHK_FW_RELOAD, HX_DATA_ZF_FW_RELOAD_DIS);
		ret = hx_power_on_init(ts);
		if (ret < 0)
			goto out_irq;
	}

	ts->fw_running = true;
	ts->zero_event_count = 0;
	hx_read_ic_info(ts);
	dev_info(ts->dev, "HX83102J zero-flash FW download complete (%s, %zu bytes, cfg=%u bytes)\n",
		 ts->fw_name, fw_len, cfg_sz);
	ret = 0;

out_irq:
	ts->fw_loading = false;
	hx_irq_enable_safe(ts);
out_free:
	kvfree(cfg_buf);
	return ret;
}

static void hx_pick_fw_basename(char *buf, size_t len)
{
	struct device_node *chosen;
	const char *bootargs = NULL;
	const char *base = HX_FW_STARRY;

	chosen = of_find_node_by_path("/chosen");
	if (chosen) {
		if (!of_property_read_string(chosen, "bootargs", &bootargs) && bootargs) {
			if (strstr(bootargs, "hx83102j_lide") ||
			    strstr(bootargs, "lide_hx83102j"))
				base = HX_FW_LIDE;
			else if (strstr(bootargs, "starry_agc"))
				base = HX_FW_STARRY_AGC;
		}
		of_node_put(chosen);
	}

	strscpy(buf, base, len);
}

static int hx_load_firmware_file(struct hx83102j_ts *ts, const char *override)
{
	const struct firmware *fw = NULL;
	char candidate[128];
	char base[64];
	int ret = -ENOENT;
	u8 *buf;

	if (override && override[0]) {
		ret = request_firmware(&fw, override, ts->dev);
		if (!ret)
			strscpy(ts->fw_name, override, sizeof(ts->fw_name));
	} else if (firmware && firmware[0]) {
		ret = request_firmware(&fw, firmware, ts->dev);
		if (!ret)
			strscpy(ts->fw_name, firmware, sizeof(ts->fw_name));
	} else if (ts->dt_fw_name && ts->dt_fw_name[0]) {
		ret = request_firmware(&fw, ts->dt_fw_name, ts->dev);
		if (!ret)
			strscpy(ts->fw_name, ts->dt_fw_name, sizeof(ts->fw_name));
	} else {
		hx_pick_fw_basename(base, sizeof(base));
		snprintf(candidate, sizeof(candidate), "%s%s", HX_FW_DIR_PREFIX, base);
		ret = request_firmware(&fw, candidate, ts->dev);
		if (!ret) {
			strscpy(ts->fw_name, candidate, sizeof(ts->fw_name));
		} else if (ret == -ENOENT) {
			ret = request_firmware(&fw, base, ts->dev);
			if (!ret)
				strscpy(ts->fw_name, base, sizeof(ts->fw_name));
		}
	}

	if (ret < 0) {
		dev_err(ts->dev, "Failed to request HX83102J firmware (%d); place %s under /lib/firmware/%s\n",
			ret, HX_FW_STARRY, HX_FW_DIR_PREFIX);
		return ret;
	}

	buf = kvmemdup(fw->data, fw->size, GFP_KERNEL);
	if (!buf) {
		release_firmware(fw);
		return -ENOMEM;
	}

	kvfree(ts->fw_buf);
	ts->fw_buf = buf;
	ts->fw_len = fw->size;
	release_firmware(fw);
	return 0;
}

static void hx_release_all(struct hx83102j_ts *ts)
{
	int i;

	for (i = 0; i < ts->max_touch; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, 0);
		input_report_abs(ts->input, ABS_MT_TOUCH_MINOR, 0);
		input_report_abs(ts->input, ABS_MT_WIDTH_MAJOR, 0);
		input_report_abs(ts->input, ABS_MT_PRESSURE, 0);
	}
	input_report_key(ts->input, BTN_TOUCH, 0);
	input_sync(ts->input);
	ts->active_slots = 0;
}

static void hx_fw_work_fn(struct work_struct *work)
{
	struct hx83102j_ts *ts = container_of(work, struct hx83102j_ts, fw_work);
	int ret;

	ret = hx_load_firmware_file(ts, NULL);
	if (ret < 0)
		return;

	ret = hx_download_fw(ts, ts->fw_buf, ts->fw_len);
	if (ret < 0)
		dev_err(ts->dev, "Initial HX83102J FW download failed: %d\n", ret);
}

static void hx_recovery_work_fn(struct work_struct *work)
{
	struct hx83102j_ts *ts = container_of(work, struct hx83102j_ts, recovery_work);
	int ret;

	if (ts->fw_loading)
		return;

	atomic64_inc(&ts->recovery_count);
	dev_warn(ts->dev, "Triggering HX83102J exception recovery\n");

	if (!ts->fw_buf) {
		ret = hx_load_firmware_file(ts, NULL);
		if (ret < 0)
			return;
	}

	ret = hx_download_fw(ts, ts->fw_buf, ts->fw_len);
	if (ret < 0)
		dev_err(ts->dev, "HX83102J recovery FW download failed: %d\n", ret);
}

/* ---- Touch event handling ---- */

static bool hx_all_byte(const u8 *buf, u32 len, u8 val)
{
	u32 i;

	for (i = 0; i < len; i++) {
		if (buf[i] != val)
			return false;
	}
	return true;
}

static irqreturn_t hx_irq_handler(int irq, void *dev_id)
{
	struct hx83102j_ts *ts = dev_id;
	u8 buf[HX_TOUCH_READ_LEN];
	u8 drain[HX_DRAIN_LEN];
	u8 checksum = 0;
	u32 zero_cnt = 0, i;
	u8 raw_sel, point_num;
	unsigned long cur_slots = 0;
	int ret;

	if (ts->fw_loading)
		return IRQ_HANDLED;

	if (ts->skip_first_irq) {
		ts->skip_first_irq = false;
		return IRQ_HANDLED;
	}

	memset(buf, 0, sizeof(buf));
	ret = hx_bus_read(ts, HX_ADDR_EVENT_STACK, buf, sizeof(buf));
	atomic64_inc(&ts->irq_count);

	memcpy(ts->last_buf, buf, sizeof(buf));
	ts->last_buf_len = sizeof(buf);

	if (debug >= 2)
		print_hex_dump(KERN_INFO, "hx83102j pkt: ", DUMP_PREFIX_OFFSET,
			       16, 1, buf, sizeof(buf), false);

	if (ret < 0)
		return IRQ_HANDLED;

	/* Stock checksum covers only HX_COORD_INFO_SIZE (56), NOT SEC_PALM_FUNC tail */
	for (i = 0; i < HX_COORD_INFO_SIZE; i++) {
		checksum += buf[i];
		if (buf[i] == 0x00)
			zero_cnt++;
	}

	if (checksum != 0 || zero_cnt == HX_COORD_INFO_SIZE) {
		if (hx_all_byte(buf, HX_COORD_INFO_SIZE, 0xEB) ||
		    hx_all_byte(buf, HX_COORD_INFO_SIZE, 0xEC) ||
		    hx_all_byte(buf, HX_COORD_INFO_SIZE, 0xED) ||
		    hx_all_byte(buf, 32, 0xEB) ||
		    hx_all_byte(buf, 32, 0xEC) ||
		    hx_all_byte(buf, 32, 0xED)) {
			ts->zero_event_count = 0;
			hx_release_all(ts);
			queue_work(ts->wq, &ts->recovery_work);
		} else if (zero_cnt == HX_COORD_INFO_SIZE) {
			if (++ts->zero_event_count > 5) {
				ts->zero_event_count = 0;
				hx_release_all(ts);
				queue_work(ts->wq, &ts->recovery_work);
			}
		} else if (debug >= 1) {
			dev_warn(ts->dev, "Touch checksum fail sum=0x%02x\n", checksum);
		}
		return IRQ_HANDLED;
	}

	ts->zero_event_count = 0;

	raw_sel = (buf[HX_POINT_INFO_CNT_POS] >> 4) & 0x0F;
	if (raw_sel != 0x0F && raw_sel != 0x00) {
		hx_bus_read(ts, HX_ADDR_EVENT_STACK, drain, sizeof(drain));
		return IRQ_HANDLED;
	}

	if (buf[HX_POINT_INFO_CNT_POS] == 0xFF)
		point_num = 0;
	else
		point_num = buf[HX_POINT_INFO_CNT_POS] & 0x0F;

	if (point_num == 0) {
		if (ts->active_slots)
			hx_release_all(ts);
		return IRQ_HANDLED;
	}

	for (i = 0; i < ts->max_touch; i++) {
		u16 x = get_unaligned_be16(buf + i * 4);
		u16 y = get_unaligned_be16(buf + i * 4 + 2);
		u8 w = buf[HX_MAX_POINTS * 4 + i];
		u8 maj = buf[HX_COORD_INFO_SIZE + i * 2];
		u8 min = buf[HX_COORD_INFO_SIZE + i * 2 + 1];

		input_mt_slot(ts->input, i);
		if (x <= ts->x_max && y <= ts->y_max) {
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
			input_report_abs(ts->input, ABS_MT_POSITION_X, x);
			input_report_abs(ts->input, ABS_MT_POSITION_Y, y);
			input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, maj ? maj : w);
			input_report_abs(ts->input, ABS_MT_TOUCH_MINOR, min ? min : w);
			input_report_abs(ts->input, ABS_MT_WIDTH_MAJOR, w);
			input_report_abs(ts->input, ABS_MT_PRESSURE, w);
			set_bit(i, &cur_slots);
			if (debug >= 1)
				dev_info(ts->dev, "P%u DOWN (%u,%u) w=%u maj=%u min=%u\n",
					 i, x, y, w, maj, min);
		} else {
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
			input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, 0);
			input_report_abs(ts->input, ABS_MT_TOUCH_MINOR, 0);
			input_report_abs(ts->input, ABS_MT_WIDTH_MAJOR, 0);
			input_report_abs(ts->input, ABS_MT_PRESSURE, 0);
		}
	}

	input_report_key(ts->input, BTN_TOUCH, cur_slots ? 1 : 0);
	ts->active_slots = cur_slots;
	input_sync(ts->input);
	return IRQ_HANDLED;
}

/* ---- Diagnostic sysfs attributes ---- */

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hx83102j_ts *ts = dev_get_drvdata(dev);

	return sysfs_emit(buf,
		"ic_id=0x%02x%02x%02x\n"
		"panel_ver=0x%02x\n"
		"fw_ver=0x%04x\n"
		"touch_cfg_ver=0x%02x\n"
		"display_cfg_ver=0x%02x\n"
		"cid_ver=0x%04x\n"
		"rx_num=%u\n"
		"tx_num=%u\n"
		"fw_max_pt=%u\n"
		"int_is_edge=%u\n"
		"fw_running=%d\n"
		"fw_loading=%d\n"
		"fw_name=%s\n"
		"irq_count=%lld\n"
		"spi_err_count=%lld\n"
		"crc_err_count=%lld\n"
		"recovery_count=%lld\n"
		"max_touch=%u\n"
		"max_x=%u\n"
		"max_y=%u\n",
		ts->ic_id[3], ts->ic_id[2], ts->ic_id[1],
		ts->panel_ver, ts->fw_ver, ts->touch_cfg_ver, ts->display_cfg_ver,
		ts->cid_ver, ts->rx_num, ts->tx_num, ts->fw_max_pt, ts->int_is_edge,
		ts->fw_running, ts->fw_loading,
		ts->fw_name[0] ? ts->fw_name : "(none)",
		(long long)atomic64_read(&ts->irq_count),
		(long long)atomic64_read(&ts->spi_err_count),
		(long long)atomic64_read(&ts->crc_err_count),
		(long long)atomic64_read(&ts->recovery_count),
		ts->max_touch, ts->x_max, ts->y_max);
}
static DEVICE_ATTR_RO(status);

static ssize_t last_packet_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hx83102j_ts *ts = dev_get_drvdata(dev);
	u8 pcnt = ts->last_buf[HX_POINT_INFO_CNT_POS];
	int len, i;

	len = sysfs_emit(buf, "point_cnt=0x%02x len=%u\n", pcnt, ts->last_buf_len);
	for (i = 0; i < ts->last_buf_len && len < PAGE_SIZE - 4; i++) {
		len += sysfs_emit_at(buf, len, "%02x%s",
				     ts->last_buf[i],
				     ((i + 1) % 16 == 0 || i + 1 == ts->last_buf_len) ? "\n" : " ");
	}
	return len;
}
static DEVICE_ATTR_RO(last_packet);

static ssize_t reg_dump_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const struct {
		const char *name;
		u32 addr;
	} regs[] = {
		{ "ICID", HX_REG_ICID },
		{ "CENTRAL_STATE", HX_REG_CS_CENTRAL_STATE },
		{ "CTRL_FW", HX_REG_CTRL_FW },
		{ "FW_STATE", HX_REG_FW_STATE },
		{ "FW_VENDOR", HX_REG_FW_VENDOR },
		{ "FW_VER", HX_REG_FW_VER },
		{ "FW_CFG", HX_REG_FW_CFG },
		{ "FW_MODE_STATUS", HX_REG_FW_MODE_STATUS },
		{ "CHANNEL_NUM", HX_REG_INFO_CHANNEL_NUM },
		{ "MAX_PT", HX_REG_INFO_MAX_PT },
		{ "CHK_FW_RELOAD", HX_REG_CHK_FW_RELOAD },
		{ "CHK_FW_RELOAD2", HX_REG_CHK_FW_RELOAD2 },
	};
	struct hx83102j_ts *ts = dev_get_drvdata(dev);
	int len = 0, i, ret;
	u8 val[4];

	if (ts->fw_loading)
		return sysfs_emit(buf, "busy (fw_loading=1)\n");

	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		memset(val, 0, sizeof(val));
		ret = hx_reg_read(ts, regs[i].addr, val, sizeof(val));
		if (ret < 0)
			len += sysfs_emit_at(buf, len, "%-14s (0x%08x): ERR(%d)\n",
					     regs[i].name, regs[i].addr, ret);
		else
			len += sysfs_emit_at(buf, len, "%-14s (0x%08x): %02x %02x %02x %02x\n",
					     regs[i].name, regs[i].addr,
					     val[0], val[1], val[2], val[3]);
	}
	return len;
}
static DEVICE_ATTR_RO(reg_dump);

static ssize_t fw_reload_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct hx83102j_ts *ts = dev_get_drvdata(dev);
	char name[128];
	const char *override = NULL;
	int ret;

	if (ts->fw_loading)
		return -EBUSY;

	strscpy(name, buf, sizeof(name));
	strim(name);
	if (name[0] && strcmp(name, "1") != 0)
		override = name;

	ret = hx_load_firmware_file(ts, override);
	if (ret < 0)
		return ret;

	ret = hx_download_fw(ts, ts->fw_buf, ts->fw_len);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_WO(fw_reload);

static struct attribute *hx83102j_attrs[] = {
	&dev_attr_status.attr,
	&dev_attr_last_packet.attr,
	&dev_attr_reg_dump.attr,
	&dev_attr_fw_reload.attr,
	NULL,
};

static const struct attribute_group hx83102j_attr_group = {
	.attrs = hx83102j_attrs,
};

static void hx83102j_parse_dt(struct hx83102j_ts *ts)
{
	struct device_node *np = ts->dev->of_node;
	u32 coords[4] = { 0, 1200, 0, 1920 };

	ts->max_touch = HX_MAX_POINTS;
	ts->x_max = HX_DEFAULT_X_MAX;
	ts->y_max = HX_DEFAULT_Y_MAX;

	if (!np)
		return;

	if (!of_property_read_u32_array(np, "himax,panel-coords", coords, 4) ||
	    !of_property_read_u32_array(np, "himax,display-coords", coords, 4)) {
		ts->x_max = coords[1] > 0 ? coords[1] - 1 : HX_DEFAULT_X_MAX;
		ts->y_max = coords[3] > 0 ? coords[3] - 1 : HX_DEFAULT_Y_MAX;
	}

	of_property_read_string(np, "firmware-name", &ts->dt_fw_name);
}

static int hx83102j_spi_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct hx83102j_ts *ts;
	int ret;

	/* Stock himax_platform.c forces SPI_MODE_3 and CS0 */
	spi->mode = SPI_MODE_3;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret < 0)
		return dev_err_probe(dev, ret, "spi_setup failed\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->tx_buf = devm_kzalloc(dev, HX_MAX_BUS_BUF, GFP_KERNEL);
	ts->rx_buf = devm_kzalloc(dev, HX_MAX_BUS_BUF, GFP_KERNEL);
	if (!ts->tx_buf || !ts->rx_buf)
		return -ENOMEM;

	ts->spi = spi;
	ts->dev = dev;
	mutex_init(&ts->bus_lock);
	mutex_init(&ts->reg_lock);
	spin_lock_init(&ts->irq_lock);
	spi_set_drvdata(spi, ts);

	hx83102j_parse_dt(ts);

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio),
				     "Failed to get reset-gpios\n");
	if (!ts->reset_gpio) {
		ts->reset_gpio = devm_gpiod_get_optional(dev, "himax,rst", GPIOD_OUT_HIGH);
		if (IS_ERR(ts->reset_gpio))
			return dev_err_probe(dev, PTR_ERR(ts->reset_gpio),
					     "Failed to get himax,rst-gpio\n");
	}

	if (ts->reset_gpio) {
		usleep_range(2000, 2100);
		gpiod_set_value_cansleep(ts->reset_gpio, 0);
		usleep_range(2000, 2100);
	}

	ret = hx_detect_ic(ts);
	if (ret < 0) {
		if (!force_probe)
			return dev_err_probe(dev, ret,
					     "HX83102J IC detection failed (id=%02x%02x%02x); pass force_probe=1 for diagnostics\n",
					     ts->ic_id[3], ts->ic_id[2], ts->ic_id[1]);
		dev_warn(dev, "force_probe=1: continuing despite IC ID error (%d)\n", ret);
	}

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "Himax HX83102J Touchscreen";
	ts->input->id.bustype = BUS_SPI;
	ts->input->dev.parent = dev;
	input_set_drvdata(ts->input, ts);

	__set_bit(EV_SYN, ts->input->evbit);
	__set_bit(EV_ABS, ts->input->evbit);
	__set_bit(EV_KEY, ts->input->evbit);
	__set_bit(BTN_TOUCH, ts->input->keybit);
	__set_bit(INPUT_PROP_DIRECT, ts->input->propbit);

	ret = input_mt_init_slots(ts->input, ts->max_touch, INPUT_MT_DIRECT);
	if (ret < 0)
		return dev_err_probe(dev, ret, "input_mt_init_slots failed\n");

	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, ts->x_max, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, ts->y_max, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 0xFF, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MINOR, 0, 0xFF, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_WIDTH_MAJOR, 0, 0xFF, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_PRESSURE, 0, 0xFF, 0, 0);

	ret = input_register_device(ts->input);
	if (ret < 0)
		return dev_err_probe(dev, ret, "input_register_device failed\n");

	ret = devm_device_add_group(dev, &hx83102j_attr_group);
	if (ret < 0)
		dev_warn(dev, "Failed to register diagnostic sysfs group: %d\n", ret);

	ts->wq = alloc_workqueue("hx83102j_wq", WQ_UNBOUND, 1);
	if (!ts->wq)
		return -ENOMEM;

	INIT_WORK(&ts->fw_work, hx_fw_work_fn);
	INIT_WORK(&ts->recovery_work, hx_recovery_work_fn);

	if (spi->irq > 0) {
		ret = devm_request_threaded_irq(dev, spi->irq, NULL, hx_irq_handler,
						IRQF_ONESHOT | IRQF_TRIGGER_FALLING,
						HX_DRIVER_NAME, ts);
		if (ret < 0) {
			destroy_workqueue(ts->wq);
			return dev_err_probe(dev, ret, "Failed to request IRQ %d\n", spi->irq);
		}
		hx_irq_disable_sync(ts);
	} else {
		dev_warn(dev, "No IRQ assigned to HX83102J SPI device\n");
	}

	queue_work(ts->wq, &ts->fw_work);

	dev_info(dev, "Probed HX83102J SPI touchscreen (%ux%u, max_touch=%u, irq=%d, speed=%u Hz, mode=%u)\n",
		 ts->x_max + 1, ts->y_max + 1, ts->max_touch, spi->irq,
		 spi->max_speed_hz, spi->mode);
	return 0;
}

static void hx83102j_spi_remove(struct spi_device *spi)
{
	struct hx83102j_ts *ts = spi_get_drvdata(spi);

	if (!ts)
		return;

	cancel_work_sync(&ts->fw_work);
	cancel_work_sync(&ts->recovery_work);
	if (ts->wq)
		destroy_workqueue(ts->wq);
	kvfree(ts->fw_buf);
}

static const struct spi_device_id hx83102j_spi_id[] = {
	{ "hx83102j-spi", 0 },
	{ "himax_tp", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, hx83102j_spi_id);

static const struct of_device_id hx83102j_of_match[] = {
	{ .compatible = "himax,hx83102j-spi" },
	{ .compatible = "himax,hxcommon" },
	{ }
};
MODULE_DEVICE_TABLE(of, hx83102j_of_match);

static struct spi_driver hx83102j_spi_driver = {
	.driver = {
		.name = HX_DRIVER_NAME,
		.of_match_table = hx83102j_of_match,
	},
	.id_table = hx83102j_spi_id,
	.probe = hx83102j_spi_probe,
	.remove = hx83102j_spi_remove,
};
module_spi_driver(hx83102j_spi_driver);

MODULE_AUTHOR("gta9pwifi-linux");
MODULE_DESCRIPTION("Himax HX83102J TDDI zero-flash SPI touchscreen driver");
MODULE_LICENSE("GPL");
