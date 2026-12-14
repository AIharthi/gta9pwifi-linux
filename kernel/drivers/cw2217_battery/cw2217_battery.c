// SPDX-License-Identifier: GPL-2.0
/*
 * Read-only fuel gauge driver for CellWise CW2217/CW221X.
 * Never writes to profile, reset, or sleep registers so stock charging
 * and gauge calibration remain untouched.
 */

#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>

#define CW2217_REG_CHIP_ID	0x00
#define CW2217_REG_VCELL_H	0x02
#define CW2217_REG_VCELL_L	0x03
#define CW2217_REG_SOC_INT	0x04
#define CW2217_REG_SOC_DEC	0x05
#define CW2217_REG_TEMP		0x06
#define CW2217_REG_CURRENT_H	0x0E
#define CW2217_REG_CURRENT_L	0x0F

struct cw2217_data {
	struct i2c_client *client;
	struct power_supply *psy;
};

static int cw2217_read_u8(struct i2c_client *client, u8 reg, u8 *val)
{
	int ret = i2c_smbus_read_byte_data(client, reg);

	if (ret < 0)
		return ret;
	*val = (u8)ret;
	return 0;
}

static int cw2217_read_u16_be(struct i2c_client *client, u8 reg_h, u16 *val)
{
	u8 hi, lo;
	int ret;

	ret = cw2217_read_u8(client, reg_h, &hi);
	if (ret < 0)
		return ret;
	ret = cw2217_read_u8(client, reg_h + 1, &lo);
	if (ret < 0)
		return ret;

	*val = ((u16)hi << 8) | lo;
	return 0;
}

static enum power_supply_property cw2217_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
};

static int cw2217_get_property(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct cw2217_data *cw = power_supply_get_drvdata(psy);
	u16 raw16;
	u8 raw8;
	s16 raw_cur;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		ret = cw2217_read_u8(cw->client, CW2217_REG_SOC_INT, &raw8);
		if (ret < 0)
			return ret;
		val->intval = clamp_t(int, raw8, 0, 100);
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = cw2217_read_u16_be(cw->client, CW2217_REG_VCELL_H, &raw16);
		if (ret < 0)
			return ret;
		val->intval = (int)raw16 * 3125 / 10;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = cw2217_read_u16_be(cw->client, CW2217_REG_CURRENT_H, &raw16);
		if (ret < 0)
			return ret;
		raw_cur = (s16)raw16;
		val->intval = (int)raw_cur * 524 / 10;
		return 0;
	case POWER_SUPPLY_PROP_TEMP:
		ret = cw2217_read_u8(cw->client, CW2217_REG_TEMP, &raw8);
		if (ret < 0)
			return ret;
		val->intval = ((int)raw8 * 5) - 400;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		ret = cw2217_read_u8(cw->client, CW2217_REG_SOC_INT, &raw8);
		if (ret < 0)
			return ret;
		ret = cw2217_read_u16_be(cw->client, CW2217_REG_CURRENT_H, &raw16);
		if (ret < 0)
			return ret;
		raw_cur = (s16)raw16;
		if (raw8 >= 100 && raw_cur >= 0)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (raw_cur > 0)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (raw_cur < 0)
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct power_supply_desc cw2217_psy_desc = {
	.name		= "battery",
	.type		= POWER_SUPPLY_TYPE_BATTERY,
	.properties	= cw2217_props,
	.num_properties	= ARRAY_SIZE(cw2217_props),
	.get_property	= cw2217_get_property,
};

static int cw2217_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = {};
	struct cw2217_data *cw;
	u8 chip_id, soc, temp;
	u16 vcell, cur;
	int ret;

	ret = cw2217_read_u8(client, CW2217_REG_CHIP_ID, &chip_id);
	if (ret < 0)
		return dev_err_probe(&client->dev, ret,
				     "failed to read CW2217 chip id\n");

	cw = devm_kzalloc(&client->dev, sizeof(*cw), GFP_KERNEL);
	if (!cw)
		return -ENOMEM;

	cw->client = client;
	psy_cfg.drv_data = cw;
	psy_cfg.fwnode = dev_fwnode(&client->dev);

	cw->psy = devm_power_supply_register(&client->dev, &cw2217_psy_desc,
					     &psy_cfg);
	if (IS_ERR(cw->psy))
		return dev_err_probe(&client->dev, PTR_ERR(cw->psy),
				     "failed to register battery power_supply\n");

	if (!cw2217_read_u8(client, CW2217_REG_SOC_INT, &soc) &&
	    !cw2217_read_u16_be(client, CW2217_REG_VCELL_H, &vcell) &&
	    !cw2217_read_u8(client, CW2217_REG_TEMP, &temp) &&
	    !cw2217_read_u16_be(client, CW2217_REG_CURRENT_H, &cur)) {
		dev_info(&client->dev,
			 "CW2217 id=0x%02x soc=%u%% vcell=%dmV temp=%d(0.1C) raw_cur=%d\n",
			 chip_id, soc, (int)vcell * 3125 / 10000,
			 ((int)temp * 5) - 400, (s16)cur);
	}

	return 0;
}

static const struct i2c_device_id cw2217_id[] = {
	{ "cw2217" },
	{ "cw221X" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, cw2217_id);

static const struct of_device_id cw2217_of_match[] = {
	{ .compatible = "cellwise,cw2217" },
	{ .compatible = "cellwise,cw221X" },
	{ }
};
MODULE_DEVICE_TABLE(of, cw2217_of_match);

static struct i2c_driver cw2217_driver = {
	.driver = {
		.name = "cw2217-battery",
		.of_match_table = cw2217_of_match,
	},
	.probe = cw2217_probe,
	.id_table = cw2217_id,
};
module_i2c_driver(cw2217_driver);

MODULE_DESCRIPTION("Read-only CellWise CW2217/CW221X fuel gauge driver");
MODULE_LICENSE("GPL");
