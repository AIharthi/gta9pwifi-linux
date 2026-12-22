// SPDX-License-Identifier: GPL-2.0-only
/*
 * FocalTech FT8203 TDDI SPI v2 zero-flash touchscreen driver
 * Samsung Galaxy Tab A9+ Wi-Fi (SM-X210 / SM-X210R / gta9pwifi)
 *
 * Implements the FocalTech SPI v2 framing protocol (CRC16-Kermit on reads,
 * 3 dummy bytes, 150us CS-high delay), zero-flash PRAM firmware download
 * via request_firmware(), MT Protocol B reporting, automatic boot recovery,
 * and diagnostic sysfs attributes.
 *
 * UNTESTED on physical SM-X210R hardware. Use module parameters:
 *   debug=1|2        verbose touch/SPI logging (2 = full packet hex dumps)
 *   firmware=<name>  override firmware filename under /lib/firmware/
 *   force_probe=1    stay bound even if boot ID check fails (for sysfs debug)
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
#include <linux/workqueue.h>

#define FTS_DRIVER_NAME			"focaltech-ft8203"

/* FocalTech SPI v2 framing */
#define FTS_SPI_RETRY_COUNT		3
#define FTS_CS_HIGH_DELAY_US		150
#define FTS_DATA_CRC_EN			0x20
#define FTS_WRITE_CMD			0x00
#define FTS_READ_CMD			(0x80 | FTS_DATA_CRC_EN)
#define FTS_SPI_DUMMY_BYTES		3
#define FTS_MAX_BUS_BUF			(4096 + 32)
#define FTS_PRAM_CHUNK_SIZE		4080

/* Boot & ROM commands */
#define FTS_CMD_START1			0x55
#define FTS_CMD_START2			0xAA
#define FTS_CMD_START_DELAY_MS		12
#define FTS_CMD_READ_ID			0x90
#define FTS_ROMBOOT_CMD_SET_PRAM_ADDR	0xAD
#define FTS_ROMBOOT_CMD_WRITE		0xAE
#define FTS_ROMBOOT_CMD_START_APP	0x08
#define FTS_ROMBOOT_CMD_ECC		0xCC
#define FTS_ROMBOOT_CMD_ECC_FINISH	0xCE
#define FTS_ROMBOOT_CMD_ECC_READ	0xCD
#define FTS_ECC_FINISH_OK_A5		0xA5
#define FTS_ECC_FINISH_TIMEOUT		100
#define FTS_AL2_FCS_COEF		0x8408U /* (1<<15)|(1<<10)|(1<<3) */

/* FT8203 ROM / PRAM settings */
#define FT8203_ROM_IDH			0x82
#define FT8203_ROM_IDL			0x01
#define FT8203_MAX_APP_SIZE		(96 * 1024)
#define FT8203_MIN_APP_SIZE		0x120
#define FT8203_APP_INFO_OFFSET		0x100
#define FT8203_LEN_COEFF		2
#define FT8203_UPGSTS_BOOT		0x01
#define FT8203_DELAY_INIT_MS		8
#define FT8203_UPGRADE_LOOPS		30
#define FT8203_BOOT_ID_RETRIES		3

/* Registers */
#define FTS_REG_WORKMODE		0x00
#define FTS_REG_TOUCH_DATA		0x01
#define FTS_REG_INT_CNT			0x8F
#define FTS_REG_FLOW_WORK_CNT		0x91
#define FTS_REG_CHIP_ID2		0x9F
#define FTS_REG_CHIP_ID			0xA3
#define FTS_REG_POWER_MODE		0xA5
#define FTS_REG_FW_VER			0xA6
#define FTS_REG_VENDOR_ID		0xA8
#define FTS_REG_BOOT_STATE		0xD0

/* Touch event layout */
#define FTS_MAX_POINTS			10
#define FTS_ONE_TCH_LEN			6
#define FTS_ONE_TCH_LEN_V2		8
#define FTS_TOUCH_DATA_LEN_V2		(FTS_MAX_POINTS * FTS_ONE_TCH_LEN_V2 + 4) /* 84 */
#define FTS_TOUCH_E_NUM			1
#define FTS_TOUCH_DOWN			0
#define FTS_TOUCH_UP			1
#define FTS_TOUCH_CONTACT		2
#define FTS_EVENT_DOWN(f)		((f) == FTS_TOUCH_DOWN || (f) == FTS_TOUCH_CONTACT)

#define FTS_TOUCH_DEFAULT		0x00
#define FTS_TOUCH_PROTOCOL_V2		0x02

#define FTS_DEFAULT_X_MAX		1199
#define FTS_DEFAULT_Y_MAX		1919

static unsigned int debug;
module_param(debug, uint, 0644);
MODULE_PARM_DESC(debug, "Debug level: 0=info/err, 1=touch/SPI state, 2=raw packet hex dumps");

static char *firmware;
module_param(firmware, charp, 0444);
MODULE_PARM_DESC(firmware, "Override FT8203 firmware filename under /lib/firmware/");

static bool force_probe;
module_param(force_probe, bool, 0444);
MODULE_PARM_DESC(force_probe, "Keep driver bound even if boot ID check fails");

struct ft8203_ts {
	struct spi_device *spi;
	struct device *dev;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;

	struct mutex bus_lock;
	spinlock_t irq_lock;
	bool irq_disabled;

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
	u8 boot_id[2];
	u8 chip_id;
	u8 chip_id2;
	u8 fw_ver;
	u8 vendor_id;
	u8 last_spi_status;
	u8 last_buf[FTS_TOUCH_DATA_LEN_V2];
	u32 last_buf_len;
	unsigned long active_slots;

	atomic64_t irq_count;
	atomic64_t spi_err_count;
	atomic64_t crc_err_count;
	atomic64_t recovery_count;
};

static u16 fts_crckermit(const u8 *data, u32 len)
{
	u16 crc = 0xFFFF;
	u32 i, j;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (j = 0; j < 8; j++) {
			if (crc & 0x01)
				crc = (crc >> 1) ^ 0x8408;
			else
				crc >>= 1;
		}
	}
	return crc;
}

static u16 fts_ecc_cal_host(const u8 *data, u32 len)
{
	u16 ecc = 0;
	u32 i, j;

	for (i = 0; i < len; i += 2) {
		ecc ^= ((u16)data[i] << 8) | data[i + 1];
		for (j = 0; j < 16; j++) {
			if (ecc & 0x01)
				ecc = (ecc >> 1) ^ FTS_AL2_FCS_COEF;
			else
				ecc >>= 1;
		}
	}
	return ecc;
}

static void fts_irq_disable_sync(struct ft8203_ts *ts)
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

static void fts_irq_enable_safe(struct ft8203_ts *ts)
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

static int fts_spi_xfer_locked(struct ft8203_ts *ts, u32 len)
{
	struct spi_transfer xfer = {
		.tx_buf = ts->tx_buf,
		.rx_buf = ts->rx_buf,
		.len = len,
	};
	struct spi_message msg;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);
	return spi_sync(ts->spi, &msg);
}

static int fts_spi_write(struct ft8203_ts *ts, const u8 *buf, u32 len)
{
	u32 datalen;
	u32 txlen;
	int i, ret = -EIO;

	if (!buf || !len)
		return -EINVAL;

	datalen = len - 1;
	txlen = datalen ? (4 + FTS_SPI_DUMMY_BYTES + datalen) : 4;
	if (txlen > FTS_MAX_BUS_BUF)
		return -EINVAL;

	mutex_lock(&ts->bus_lock);
	ts->tx_buf[0] = buf[0];
	ts->tx_buf[1] = FTS_WRITE_CMD;
	ts->tx_buf[2] = (datalen >> 8) & 0xFF;
	ts->tx_buf[3] = datalen & 0xFF;
	if (datalen) {
		memset(&ts->tx_buf[4], 0, FTS_SPI_DUMMY_BYTES);
		memcpy(&ts->tx_buf[4 + FTS_SPI_DUMMY_BYTES], &buf[1], datalen);
	}

	for (i = 0; i < FTS_SPI_RETRY_COUNT; i++) {
		memset(ts->rx_buf, 0, 8);
		ret = fts_spi_xfer_locked(ts, txlen);
		ts->last_spi_status = ts->rx_buf[3];
		if (!ret && !(ts->rx_buf[3] & 0xA0))
			break;
		if (debug >= 1)
			dev_warn(ts->dev,
				 "SPI write addr=0x%02x status=0x%02x retry=%d ret=%d\n",
				 buf[0], ts->rx_buf[3], i, ret);
		ret = ret ? ret : -EIO;
		usleep_range(FTS_CS_HIGH_DELAY_US, FTS_CS_HIGH_DELAY_US + 50);
	}

	if (ret < 0)
		atomic64_inc(&ts->spi_err_count);

	usleep_range(FTS_CS_HIGH_DELAY_US, FTS_CS_HIGH_DELAY_US + 50);
	mutex_unlock(&ts->bus_lock);
	return ret;
}

static int fts_spi_read(struct ft8203_ts *ts, u8 cmd, u8 *data, u32 datalen)
{
	const u32 dp = 4 + FTS_SPI_DUMMY_BYTES;
	u32 txlen = dp + datalen + 2;
	u16 crc_calc, crc_read;
	int i, ret = -EIO;

	if (!data || !datalen || txlen > FTS_MAX_BUS_BUF)
		return -EINVAL;

	mutex_lock(&ts->bus_lock);
	memset(ts->tx_buf, 0, txlen);
	ts->tx_buf[0] = cmd;
	ts->tx_buf[1] = FTS_READ_CMD;
	ts->tx_buf[2] = (datalen >> 8) & 0xFF;
	ts->tx_buf[3] = datalen & 0xFF;

	for (i = 0; i < FTS_SPI_RETRY_COUNT; i++) {
		memset(ts->rx_buf, 0, txlen);
		ret = fts_spi_xfer_locked(ts, txlen);
		ts->last_spi_status = ts->rx_buf[3];
		if (!ret && !(ts->rx_buf[3] & 0xA0)) {
			crc_calc = fts_crckermit(&ts->rx_buf[dp], datalen);
			crc_read = ((u16)ts->rx_buf[dp + datalen + 1] << 8) |
				   ts->rx_buf[dp + datalen];
			if (crc_calc == crc_read) {
				memcpy(data, &ts->rx_buf[dp], datalen);
				break;
			}
			atomic64_inc(&ts->crc_err_count);
			if (debug >= 1)
				dev_warn(ts->dev,
					 "SPI read addr=0x%02x CRC mismatch (calc=0x%04x read=0x%04x) retry=%d\n",
					 cmd, crc_calc, crc_read, i);
			ret = -EIO;
		} else {
			if (debug >= 1)
				dev_warn(ts->dev,
					 "SPI read addr=0x%02x status=0x%02x retry=%d ret=%d\n",
					 cmd, ts->rx_buf[3], i, ret);
			ret = ret ? ret : -EIO;
		}
		usleep_range(FTS_CS_HIGH_DELAY_US, FTS_CS_HIGH_DELAY_US + 50);
	}

	if (ret < 0)
		atomic64_inc(&ts->spi_err_count);

	usleep_range(FTS_CS_HIGH_DELAY_US, FTS_CS_HIGH_DELAY_US + 50);
	mutex_unlock(&ts->bus_lock);
	return ret;
}

static int fts_read_reg(struct ft8203_ts *ts, u8 addr, u8 *val)
{
	return fts_spi_read(ts, addr, val, 1);
}

static void fts_hw_reset(struct ft8203_ts *ts, int delay_ms)
{
	if (!ts->reset_gpio)
		return;

	/* reset-gpio is active-low: logical 1 pulls pin LOW (assert reset) */
	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	usleep_range(1000, 1500);
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	if (delay_ms > 0)
		msleep(delay_ms);
}

static bool fts_valid_boot_id(const u8 id[2])
{
	return id[0] == FT8203_ROM_IDH &&
	       (id[1] == 0x01 || id[1] == 0x03 || id[1] == 0xA1);
}

static int fts_read_boot_id(struct ft8203_ts *ts, u8 id[2])
{
	u8 start_cmd[2] = { FTS_CMD_START1, FTS_CMD_START2 };
	int ret;

	ret = fts_spi_write(ts, start_cmd, sizeof(start_cmd));
	if (ret < 0)
		return ret;

	msleep(FTS_CMD_START_DELAY_MS);
	return fts_spi_read(ts, FTS_CMD_READ_ID, id, 2);
}

static int fts_detect_ic(struct ft8203_ts *ts)
{
	u8 id[2] = { 0, 0 };
	int cnt, ret = -ENODEV;

	for (cnt = 0; cnt < 3; cnt++) {
		fts_hw_reset(ts, 0);
		msleep(FTS_CMD_START_DELAY_MS + cnt * 8);

		ret = fts_read_boot_id(ts, id);
		if (ret < 0) {
			if (debug >= 1)
				dev_info(ts->dev, "boot ID read attempt %d failed: %d (status=0x%02x)\n",
					 cnt, ret, ts->last_spi_status);
			continue;
		}

		ts->boot_id[0] = id[0];
		ts->boot_id[1] = id[1];
		if (fts_valid_boot_id(id)) {
			dev_info(ts->dev, "Detected FocalTech FT8203 boot ID: 0x%02x%02x\n",
				 id[0], id[1]);
			return 0;
		}

		dev_warn(ts->dev, "Unexpected boot ID: 0x%02x%02x (attempt %d)\n",
			 id[0], id[1], cnt);
		ret = -ENODEV;
	}

	return ret;
}

static int fts_enter_boot(struct ft8203_ts *ts)
{
	u8 start = FTS_CMD_START1;
	u8 id[2] = { 0, 0 };
	int i, j, ret;

	for (i = 0; i < FT8203_UPGRADE_LOOPS; i++) {
		fts_hw_reset(ts, 0);
		msleep(FT8203_DELAY_INIT_MS + i);

		for (j = 0; j < FT8203_BOOT_ID_RETRIES; j++) {
			ret = fts_spi_write(ts, &start, 1);
			if (ret < 0)
				continue;
			msleep(FT8203_DELAY_INIT_MS);
			ret = fts_spi_read(ts, FTS_CMD_READ_ID, id, 2);
			if (!ret && id[0] == FT8203_ROM_IDH && id[1] == FT8203_ROM_IDL) {
				ts->boot_id[0] = id[0];
				ts->boot_id[1] = id[1];
				return 0;
			}
		}
	}

	dev_err(ts->dev, "Failed to enter FT8203 ROM boot mode (last id=0x%02x%02x status=0x%02x)\n",
		id[0], id[1], ts->last_spi_status);
	return -EIO;
}

static int fts_pram_write_and_verify(struct ft8203_ts *ts, const u8 *fw, size_t fw_len)
{
	u16 code_len, code_len_n, ecc_host, ecc_tp;
	u32 pram_size, offset = 0;
	u8 *pkt;
	u8 cmd[7];
	u8 val[2] = { 0, 0 };
	int i, ret;

	if (!fw || fw_len < FT8203_APP_INFO_OFFSET + 4)
		return -EINVAL;

	code_len = ((u16)fw[FT8203_APP_INFO_OFFSET] << 8) | fw[FT8203_APP_INFO_OFFSET + 1];
	code_len_n = ((u16)fw[FT8203_APP_INFO_OFFSET + 2] << 8) | fw[FT8203_APP_INFO_OFFSET + 3];
	if ((u16)(code_len + code_len_n) != 0xFFFF) {
		dev_err(ts->dev, "Invalid FT8203 firmware header (len=0x%04x ~len=0x%04x)\n",
			code_len, code_len_n);
		return -EINVAL;
	}

	pram_size = (u32)code_len * FT8203_LEN_COEFF;
	if (pram_size < FT8203_MIN_APP_SIZE || pram_size > fw_len ||
	    pram_size > FT8203_MAX_APP_SIZE || (pram_size % 2)) {
		dev_err(ts->dev, "Invalid FT8203 PRAM size %u (file len %zu)\n",
			pram_size, fw_len);
		return -EINVAL;
	}

	pkt = kmalloc(FTS_PRAM_CHUNK_SIZE + 1, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;

	while (offset < pram_size) {
		u32 chunk = min_t(u32, FTS_PRAM_CHUNK_SIZE, pram_size - offset);

		cmd[0] = FTS_ROMBOOT_CMD_SET_PRAM_ADDR;
		cmd[1] = (offset >> 16) & 0xFF;
		cmd[2] = (offset >> 8) & 0xFF;
		cmd[3] = offset & 0xFF;
		ret = fts_spi_write(ts, cmd, 4);
		if (ret < 0) {
			dev_err(ts->dev, "Set PRAM addr 0x%06x failed: %d\n", offset, ret);
			goto out;
		}

		pkt[0] = FTS_ROMBOOT_CMD_WRITE;
		memcpy(&pkt[1], fw + offset, chunk);
		ret = fts_spi_write(ts, pkt, chunk + 1);
		if (ret < 0) {
			dev_err(ts->dev, "PRAM write at 0x%06x (%u bytes) failed: %d\n",
				offset, chunk, ret);
			goto out;
		}
		offset += chunk;
	}

	ecc_host = fts_ecc_cal_host(fw, pram_size);
	cmd[0] = FTS_ROMBOOT_CMD_ECC;
	cmd[1] = 0;
	cmd[2] = 0;
	cmd[3] = 0;
	cmd[4] = (pram_size >> 16) & 0xFF;
	cmd[5] = (pram_size >> 8) & 0xFF;
	cmd[6] = pram_size & 0xFF;
	ret = fts_spi_write(ts, cmd, sizeof(cmd));
	if (ret < 0)
		goto out;

	msleep(2);
	for (i = 0; i < FTS_ECC_FINISH_TIMEOUT; i++) {
		ret = fts_read_reg(ts, FTS_ROMBOOT_CMD_ECC_FINISH, &val[0]);
		if (ret < 0)
			goto out;
		if (val[0] == FTS_ECC_FINISH_OK_A5)
			break;
		msleep(1);
	}
	if (i >= FTS_ECC_FINISH_TIMEOUT) {
		dev_err(ts->dev, "PRAM ECC finish timeout (last=0x%02x)\n", val[0]);
		ret = -EIO;
		goto out;
	}

	ret = fts_spi_read(ts, FTS_ROMBOOT_CMD_ECC_READ, val, 2);
	if (ret < 0)
		goto out;

	ecc_tp = ((u16)val[0] << 8) | val[1];
	if (ecc_tp != ecc_host) {
		dev_err(ts->dev, "PRAM ECC mismatch: tp=0x%04x host=0x%04x\n",
			ecc_tp, ecc_host);
		ret = -EIO;
		goto out;
	}

	cmd[0] = FTS_ROMBOOT_CMD_START_APP;
	ret = fts_spi_write(ts, cmd, 1);
	if (ret < 0)
		goto out;

	msleep(50);
	ret = 0;
out:
	kfree(pkt);
	return ret;
}

static void fts_refresh_ic_info(struct ft8203_ts *ts)
{
	fts_read_reg(ts, FTS_REG_CHIP_ID, &ts->chip_id);
	fts_read_reg(ts, FTS_REG_CHIP_ID2, &ts->chip_id2);
	fts_read_reg(ts, FTS_REG_FW_VER, &ts->fw_ver);
	fts_read_reg(ts, FTS_REG_VENDOR_ID, &ts->vendor_id);

	dev_info(ts->dev,
		 "FT8203 running: chip_id=0x%02x chip_id2=0x%02x fw_ver=0x%02x vendor_id=0x%02x (%s)\n",
		 ts->chip_id, ts->chip_id2, ts->fw_ver, ts->vendor_id,
		 ts->vendor_id == 0xDA ? "BOE/DJN" :
		 ts->vendor_id == 0x84 ? "DSBJ" : "unknown");
}

static int fts_download_fw(struct ft8203_ts *ts, const u8 *fw, size_t len, bool need_reset)
{
	int i, ret = -EIO;

	ts->fw_loading = true;
	ts->fw_running = false;
	fts_irq_disable_sync(ts);

	for (i = 0; i < 3; i++) {
		if (need_reset) {
			ret = fts_enter_boot(ts);
			if (ret < 0)
				continue;
		}
		ret = fts_pram_write_and_verify(ts, fw, len);
		if (!ret)
			break;
		need_reset = true;
	}

	if (!ret) {
		ts->fw_running = true;
		fts_refresh_ic_info(ts);
	} else {
		dev_err(ts->dev, "FT8203 firmware download failed after 3 attempts: %d\n", ret);
	}

	ts->fw_loading = false;
	fts_irq_enable_safe(ts);
	return ret;
}

static bool fts_bootargs_contains(const char *needle)
{
	struct device_node *chosen;
	const char *bootargs = NULL;
	bool found = false;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return false;

	if (!of_property_read_string(chosen, "bootargs", &bootargs) && bootargs)
		found = strstr(bootargs, needle) != NULL;

	of_node_put(chosen);
	return found;
}

static int fts_load_firmware_file(struct ft8203_ts *ts, const char *override)
{
	const char *candidates[8];
	int n = 0, i, ret = -ENOENT;
	const struct firmware *fw = NULL;
	bool prefer_dsbj = fts_bootargs_contains("dsbj");

	if (override && override[0]) {
		candidates[n++] = override;
	} else {
		if (firmware && firmware[0])
			candidates[n++] = firmware;
		if (ts->dt_fw_name && ts->dt_fw_name[0])
			candidates[n++] = ts->dt_fw_name;

		if (prefer_dsbj) {
			candidates[n++] = "qcom/sm6375/samsung/gta9pwifi/focaltech_ft8203_fw_dsbj.bin";
			candidates[n++] = "focaltech_ft8203_fw_dsbj.bin";
			candidates[n++] = "qcom/sm6375/samsung/gta9pwifi/focaltech_ft8203_fw_boe.bin";
			candidates[n++] = "focaltech_ft8203_fw_boe.bin";
		} else {
			candidates[n++] = "qcom/sm6375/samsung/gta9pwifi/focaltech_ft8203_fw_boe.bin";
			candidates[n++] = "focaltech_ft8203_fw_boe.bin";
			candidates[n++] = "qcom/sm6375/samsung/gta9pwifi/focaltech_ft8203_fw_dsbj.bin";
			candidates[n++] = "focaltech_ft8203_fw_dsbj.bin";
		}
	}

	for (i = 0; i < n; i++) {
		ret = firmware_request_nowarn(&fw, candidates[i], ts->dev);
		if (!ret) {
			u8 *copy = kvmemdup(fw->data, fw->size, GFP_KERNEL);
			size_t sz = fw->size;

			release_firmware(fw);
			if (!copy)
				return -ENOMEM;

			kvfree(ts->fw_buf);
			ts->fw_buf = copy;
			ts->fw_len = sz;
			strscpy(ts->fw_name, candidates[i], sizeof(ts->fw_name));
			dev_info(ts->dev, "Loaded FT8203 firmware %s (%zu bytes)\n",
				 ts->fw_name, ts->fw_len);
			return 0;
		}
	}

	dev_err(ts->dev,
		"FT8203 firmware not found! Extract focaltech_ft8203_fw_boe.bin or "
		"focaltech_ft8203_fw_dsbj.bin from stock vendor.img into "
		"/lib/firmware/qcom/sm6375/samsung/gta9pwifi/ "
		"(see scripts/extract-firmware.sh and docs/DEBUGGING.md)\n");
	return ret;
}

static void fts_fw_work_fn(struct work_struct *work)
{
	struct ft8203_ts *ts = container_of(work, struct ft8203_ts, fw_work);

	if (fts_load_firmware_file(ts, NULL) < 0)
		return;

	fts_download_fw(ts, ts->fw_buf, ts->fw_len, true);
}

static void fts_release_all(struct ft8203_ts *ts)
{
	unsigned int i;

	if (!ts->active_slots)
		return;

	for (i = 0; i < ts->max_touch; i++) {
		if (test_bit(i, &ts->active_slots)) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}
	ts->active_slots = 0;
	input_report_key(ts->input, BTN_TOUCH, 0);
	input_sync(ts->input);
}

static void fts_recovery_work_fn(struct work_struct *work)
{
	struct ft8203_ts *ts = container_of(work, struct ft8203_ts, recovery_work);
	u8 id[2] = { 0, 0 };
	u8 boot_state = 0;

	if (ts->fw_loading || !ts->fw_buf)
		return;

	if (fts_spi_read(ts, FTS_CMD_READ_ID, id, 2) < 0)
		return;
	if (id[0] != FT8203_ROM_IDH || id[1] != FT8203_ROM_IDL)
		return;

	if (fts_read_reg(ts, FTS_REG_BOOT_STATE, &boot_state) < 0)
		return;
	if (boot_state != FT8203_UPGSTS_BOOT)
		return;

	dev_warn(ts->dev, "FT8203 dropped back to ROM boot (0x%02x); reloading firmware\n",
		 boot_state);
	atomic64_inc(&ts->recovery_count);
	fts_download_fw(ts, ts->fw_buf, ts->fw_len, false);
}

static void fts_report_points(struct ft8203_ts *ts, const u8 *buf)
{
	u8 etype = (buf[FTS_TOUCH_E_NUM] >> 4) & 0x0F;
	u8 finger_num = buf[FTS_TOUCH_E_NUM] & 0x0F;
	unsigned long cur_slots = 0;
	unsigned int i, base, id, flag;
	int x, y, area, minor, pressure;
	bool saw_event = false;

	if (etype == FTS_TOUCH_DEFAULT) {
		if (finger_num > ts->max_touch)
			return;
		for (i = 0; i < ts->max_touch; i++) {
			base = FTS_ONE_TCH_LEN * i + 2;
			id = buf[base + 2] >> 4;
			if (id >= FTS_MAX_POINTS)
				break;
			if (id >= ts->max_touch)
				return;
			flag = buf[base] >> 6;
			x = ((buf[base] & 0x0F) << 8) | buf[base + 1];
			y = ((buf[base + 2] & 0x0F) << 8) | buf[base + 3];
			pressure = buf[base + 4] ? buf[base + 4] : 0x3F;
			area = buf[base + 5] ? buf[base + 5] : 0x09;
			minor = area;

			saw_event = true;
			input_mt_slot(ts->input, id);
			if (FTS_EVENT_DOWN(flag)) {
				input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
				input_report_abs(ts->input, ABS_MT_POSITION_X, x);
				input_report_abs(ts->input, ABS_MT_POSITION_Y, y);
				input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, area);
				input_report_abs(ts->input, ABS_MT_TOUCH_MINOR, minor);
				input_report_abs(ts->input, ABS_MT_PRESSURE, pressure);
				set_bit(id, &cur_slots);
				if (debug >= 1)
					dev_info(ts->dev, "P%u DOWN (%d,%d) p=%d area=%d\n",
						 id, x, y, pressure, area);
			} else {
				input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
				if (debug >= 1)
					dev_info(ts->dev, "P%u UP\n", id);
			}
		}
	} else if (etype == FTS_TOUCH_PROTOCOL_V2) {
		if (!finger_num || finger_num > ts->max_touch)
			return;
		for (i = 0; i < finger_num; i++) {
			base = FTS_ONE_TCH_LEN_V2 * i + 4;
			id = buf[base + 2] >> 4;
			if (id >= ts->max_touch)
				return;
			flag = buf[base] >> 6;
			x = (((buf[base] & 0x0F) << 12) |
			     ((buf[base + 1] & 0xFF) << 4) |
			     ((buf[base + 4] >> 4) & 0x0F)) / 16;
			y = (((buf[base + 2] & 0x0F) << 12) |
			     ((buf[base + 3] & 0xFF) << 4) |
			     (buf[base + 4] & 0x0F)) / 16;
			area = buf[base + 5] ? buf[base + 5] : 0x09;
			minor = buf[base + 6] ? buf[base + 6] : 0x09;
			pressure = buf[base + 7] ? buf[base + 7] : 0x3F;

			saw_event = true;
			input_mt_slot(ts->input, id);
			if (FTS_EVENT_DOWN(flag)) {
				input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
				input_report_abs(ts->input, ABS_MT_POSITION_X, x);
				input_report_abs(ts->input, ABS_MT_POSITION_Y, y);
				input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, area);
				input_report_abs(ts->input, ABS_MT_TOUCH_MINOR, minor);
				input_report_abs(ts->input, ABS_MT_PRESSURE, pressure);
				set_bit(id, &cur_slots);
				if (debug >= 1)
					dev_info(ts->dev, "V2 P%u DOWN (%d,%d) p=%d area=%d\n",
						 id, x, y, pressure, area);
			} else {
				input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
				if (debug >= 1)
					dev_info(ts->dev, "V2 P%u UP\n", id);
			}
		}
	} else {
		if (debug >= 1)
			dev_info(ts->dev, "Ignoring touch packet etype=0x%02x num=%u\n",
				 etype, finger_num);
		return;
	}

	if (!saw_event)
		return;

	/* Release any previously active slots absent from this frame */
	for (i = 0; i < ts->max_touch; i++) {
		if (test_bit(i, &ts->active_slots) && !test_bit(i, &cur_slots)) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}

	input_report_key(ts->input, BTN_TOUCH, cur_slots ? 1 : 0);
	ts->active_slots = cur_slots;
	input_sync(ts->input);
}

static irqreturn_t fts_irq_handler(int irq, void *dev_id)
{
	struct ft8203_ts *ts = dev_id;
	u8 buf[FTS_TOUCH_DATA_LEN_V2];
	int ret;

	if (ts->fw_loading)
		return IRQ_HANDLED;

	memset(buf, 0xFF, sizeof(buf));
	ret = fts_spi_read(ts, FTS_REG_TOUCH_DATA, buf, sizeof(buf));
	atomic64_inc(&ts->irq_count);

	memcpy(ts->last_buf, buf, sizeof(buf));
	ts->last_buf_len = sizeof(buf);

	if (debug >= 2)
		print_hex_dump(KERN_INFO, "ft8203 pkt: ", DUMP_PREFIX_OFFSET,
			       16, 1, buf, sizeof(buf), false);

	if ((buf[1] == 0xEF && buf[2] == 0xEF && buf[3] == 0xEF) ||
	    (ret < 0 && buf[0] == 0xEF)) {
		fts_release_all(ts);
		queue_work(ts->wq, &ts->recovery_work);
		return IRQ_HANDLED;
	}

	if (ret < 0)
		return IRQ_HANDLED;

	if (buf[1] == 0xFF && buf[2] == 0xFF && buf[3] == 0xFF && buf[4] == 0xFF)
		return IRQ_HANDLED;

	fts_report_points(ts, buf);
	return IRQ_HANDLED;
}

/* ---- Diagnostic sysfs attributes ---- */

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ft8203_ts *ts = dev_get_drvdata(dev);

	return sysfs_emit(buf,
		"boot_id=0x%02x%02x\n"
		"chip_id=0x%02x\n"
		"chip_id2=0x%02x\n"
		"fw_ver=0x%02x\n"
		"vendor_id=0x%02x\n"
		"fw_running=%d\n"
		"fw_loading=%d\n"
		"fw_name=%s\n"
		"irq_count=%lld\n"
		"spi_err_count=%lld\n"
		"crc_err_count=%lld\n"
		"recovery_count=%lld\n"
		"last_spi_status=0x%02x\n"
		"max_touch=%u\n"
		"max_x=%u\n"
		"max_y=%u\n",
		ts->boot_id[0], ts->boot_id[1],
		ts->chip_id, ts->chip_id2, ts->fw_ver, ts->vendor_id,
		ts->fw_running, ts->fw_loading,
		ts->fw_name[0] ? ts->fw_name : "(none)",
		(long long)atomic64_read(&ts->irq_count),
		(long long)atomic64_read(&ts->spi_err_count),
		(long long)atomic64_read(&ts->crc_err_count),
		(long long)atomic64_read(&ts->recovery_count),
		ts->last_spi_status,
		ts->max_touch, ts->x_max, ts->y_max);
}
static DEVICE_ATTR_RO(status);

static ssize_t last_packet_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ft8203_ts *ts = dev_get_drvdata(dev);
	u8 etype = (ts->last_buf[FTS_TOUCH_E_NUM] >> 4) & 0x0F;
	u8 finger_num = ts->last_buf[FTS_TOUCH_E_NUM] & 0x0F;
	int len, i;

	len = sysfs_emit(buf, "etype=0x%02x finger_num=%u len=%u\n",
			 etype, finger_num, ts->last_buf_len);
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
	static const u8 regs[] = { 0x00, 0x01, 0x02, 0x8F, 0x91, 0x9F, 0xA3, 0xA5, 0xA6, 0xA8, 0xD0 };
	struct ft8203_ts *ts = dev_get_drvdata(dev);
	int len = 0, i, ret;
	u8 val;

	if (ts->fw_loading)
		return sysfs_emit(buf, "busy (fw_loading=1)\n");

	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		val = 0;
		ret = fts_read_reg(ts, regs[i], &val);
		if (ret < 0)
			len += sysfs_emit_at(buf, len, "0x%02x: ERR(%d)\n", regs[i], ret);
		else
			len += sysfs_emit_at(buf, len, "0x%02x: 0x%02x\n", regs[i], val);
	}
	return len;
}
static DEVICE_ATTR_RO(reg_dump);

static ssize_t fw_reload_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct ft8203_ts *ts = dev_get_drvdata(dev);
	char name[128];
	const char *override = NULL;
	int ret;

	if (ts->fw_loading)
		return -EBUSY;

	strscpy(name, buf, sizeof(name));
	strim(name);
	if (name[0] && strcmp(name, "1") != 0)
		override = name;

	ret = fts_load_firmware_file(ts, override);
	if (ret < 0)
		return ret;

	ret = fts_download_fw(ts, ts->fw_buf, ts->fw_len, true);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_WO(fw_reload);

static struct attribute *ft8203_attrs[] = {
	&dev_attr_status.attr,
	&dev_attr_last_packet.attr,
	&dev_attr_reg_dump.attr,
	&dev_attr_fw_reload.attr,
	NULL,
};

static const struct attribute_group ft8203_attr_group = {
	.attrs = ft8203_attrs,
};

static void ft8203_parse_dt(struct ft8203_ts *ts)
{
	struct device_node *np = ts->dev->of_node;
	u32 coords[4] = { 0, 0, 1200, 1920 };
	u32 val;

	ts->max_touch = FTS_MAX_POINTS;
	ts->x_max = FTS_DEFAULT_X_MAX;
	ts->y_max = FTS_DEFAULT_Y_MAX;

	if (!np)
		return;

	if (!of_property_read_u32(np, "focaltech,max-touch-number", &val) && val >= 1)
		ts->max_touch = min_t(u32, val, FTS_MAX_POINTS);

	if (!of_property_read_u32_array(np, "focaltech,display-coords", coords, 4)) {
		ts->x_max = coords[2] > 0 ? coords[2] - 1 : FTS_DEFAULT_X_MAX;
		ts->y_max = coords[3] > 0 ? coords[3] - 1 : FTS_DEFAULT_Y_MAX;
	}

	of_property_read_string(np, "firmware-name", &ts->dt_fw_name);
}

static int ft8203_spi_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct ft8203_ts *ts;
	int ret;

	spi->mode = SPI_MODE_0;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret < 0)
		return dev_err_probe(dev, ret, "spi_setup failed\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->tx_buf = devm_kzalloc(dev, FTS_MAX_BUS_BUF, GFP_KERNEL);
	ts->rx_buf = devm_kzalloc(dev, FTS_MAX_BUS_BUF, GFP_KERNEL);
	if (!ts->tx_buf || !ts->rx_buf)
		return -ENOMEM;

	ts->spi = spi;
	ts->dev = dev;
	mutex_init(&ts->bus_lock);
	spin_lock_init(&ts->irq_lock);
	spi_set_drvdata(spi, ts);

	ft8203_parse_dt(ts);

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio),
				     "Failed to get reset-gpios\n");
	if (!ts->reset_gpio) {
		ts->reset_gpio = devm_gpiod_get_optional(dev, "focaltech,reset", GPIOD_OUT_LOW);
		if (IS_ERR(ts->reset_gpio))
			return dev_err_probe(dev, PTR_ERR(ts->reset_gpio),
					     "Failed to get focaltech,reset-gpio\n");
	}

	ret = fts_detect_ic(ts);
	if (ret < 0) {
		if (!force_probe)
			return dev_err_probe(dev, ret,
					     "FT8203 boot ID detection failed (boot_id=0x%02x%02x status=0x%02x); pass force_probe=1 for diagnostics\n",
					     ts->boot_id[0], ts->boot_id[1], ts->last_spi_status);
		dev_warn(dev, "force_probe=1: continuing despite boot ID error (%d)\n", ret);
	}

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "FocalTech FT8203 Touchscreen";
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
	input_set_abs_params(ts->input, ABS_MT_PRESSURE, 0, 0xFF, 0, 0);

	ret = input_register_device(ts->input);
	if (ret < 0)
		return dev_err_probe(dev, ret, "input_register_device failed\n");

	ret = devm_device_add_group(dev, &ft8203_attr_group);
	if (ret < 0)
		dev_warn(dev, "Failed to register diagnostic sysfs group: %d\n", ret);

	ts->wq = alloc_workqueue("ft8203_wq", WQ_UNBOUND, 1);
	if (!ts->wq)
		return -ENOMEM;

	INIT_WORK(&ts->fw_work, fts_fw_work_fn);
	INIT_WORK(&ts->recovery_work, fts_recovery_work_fn);

	if (spi->irq > 0) {
		ret = devm_request_threaded_irq(dev, spi->irq, NULL, fts_irq_handler,
						IRQF_ONESHOT | IRQF_TRIGGER_FALLING,
						FTS_DRIVER_NAME, ts);
		if (ret < 0) {
			destroy_workqueue(ts->wq);
			return dev_err_probe(dev, ret, "Failed to request IRQ %d\n", spi->irq);
		}
	} else {
		dev_warn(dev, "No IRQ assigned to FT8203 SPI device\n");
	}

	queue_work(ts->wq, &ts->fw_work);

	dev_info(dev, "Probed FT8203 SPI touchscreen (%ux%u, max_touch=%u, irq=%d, speed=%u Hz)\n",
		 ts->x_max + 1, ts->y_max + 1, ts->max_touch, spi->irq, spi->max_speed_hz);
	return 0;
}

static void ft8203_spi_remove(struct spi_device *spi)
{
	struct ft8203_ts *ts = spi_get_drvdata(spi);

	if (!ts)
		return;

	cancel_work_sync(&ts->fw_work);
	cancel_work_sync(&ts->recovery_work);
	if (ts->wq)
		destroy_workqueue(ts->wq);
	kvfree(ts->fw_buf);
}

static const struct spi_device_id ft8203_spi_id[] = {
	{ "ft8203-spi", 0 },
	{ "fts_ts", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, ft8203_spi_id);

static const struct of_device_id ft8203_of_match[] = {
	{ .compatible = "focaltech,ft8203-spi" },
	{ .compatible = "focaltech,fts" },
	{ }
};
MODULE_DEVICE_TABLE(of, ft8203_of_match);

static struct spi_driver ft8203_spi_driver = {
	.driver = {
		.name = FTS_DRIVER_NAME,
		.of_match_table = ft8203_of_match,
	},
	.id_table = ft8203_spi_id,
	.probe = ft8203_spi_probe,
	.remove = ft8203_spi_remove,
};
module_spi_driver(ft8203_spi_driver);

MODULE_AUTHOR("gta9pwifi-linux");
MODULE_DESCRIPTION("FocalTech FT8203 TDDI SPI v2 zero-flash touchscreen driver");
MODULE_LICENSE("GPL");
