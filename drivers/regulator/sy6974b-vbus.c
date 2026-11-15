// SPDX-License-Identifier: GPL-2.0-only
/*
 * SY6974B charger and OTG boost (realme oscar).
 *
 * The chip charges the battery on its own; this driver reports what it is
 * doing, adjusts the input current to the source it detected and drives the
 * boost that puts 5 V on the Type-C port when the phone acts as a USB host
 * (the vendor driver does the same three register writes for OTG).
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/workqueue.h>

#define SY6974B_REG00		0x00
#define SY6974B_REG00_SUSPEND	BIT(7)
#define SY6974B_REG00_IINLIM_MASK	GENMASK(4, 0)
#define SY6974B_REG00_IINLIM_SHIFT	0
#define SY6974B_REG00_IINLIM_BASE	100000	/* µA */
#define SY6974B_REG00_IINLIM_STEP	100000	/* µA */

#define SY6974B_REG01		0x01
#define SY6974B_REG01_OTG	BIT(5)
#define SY6974B_REG01_CHG	BIT(4)

#define SY6974B_REG02		0x02
#define SY6974B_REG02_BOOST_1200MA	BIT(7)

#define SY6974B_REG04		0x04
#define SY6974B_REG05		0x05
#define SY6974B_REG05_WDT_MASK	GENMASK(5, 4)

#define SY6974B_REG08		0x08
#define SY6974B_REG08_VBUS_MASK	GENMASK(7, 5)
#define SY6974B_REG08_VBUS_UNKNOWN	0
#define SY6974B_REG08_VBUS_SDP	1
#define SY6974B_REG08_VBUS_CDP	2
#define SY6974B_REG08_VBUS_DCP	3
#define SY6974B_REG08_VBUS_OCP	5
#define SY6974B_REG08_VBUS_FLOAT	6
#define SY6974B_REG08_VBUS_OTG	7
#define SY6974B_REG08_CHG_MASK	GENMASK(4, 3)
#define SY6974B_REG08_CHG_NONE	0
#define SY6974B_REG08_CHG_PRE	1
#define SY6974B_REG08_CHG_FAST	2
#define SY6974B_REG08_CHG_DONE	3
#define SY6974B_REG08_PG		BIT(2)

struct sy6974b_charger {
	struct i2c_client *client;
	struct regulator_dev *rdev;
	struct power_supply *psy;
	struct delayed_work work;
};

static int sy6974b_read(struct i2c_client *client, u8 reg)
{
	return i2c_smbus_read_byte_data(client, reg);
}

static int sy6974b_update(struct i2c_client *client, u8 reg, u8 mask, u8 val)
{
	int old = sy6974b_read(client, reg);

	if (old < 0)
		return old;

	return i2c_smbus_write_byte_data(client, reg, (old & ~mask) | val);
}

static int sy6974b_set_iinlim(struct sy6974b_charger *chg, unsigned int ua)
{
	unsigned int step;

	if (ua < SY6974B_REG00_IINLIM_BASE)
		ua = SY6974B_REG00_IINLIM_BASE;
	step = (ua - SY6974B_REG00_IINLIM_BASE) / SY6974B_REG00_IINLIM_STEP;
	if (step > SY6974B_REG00_IINLIM_MASK)
		step = SY6974B_REG00_IINLIM_MASK;

	return sy6974b_update(chg->client, SY6974B_REG00,
			      SY6974B_REG00_IINLIM_MASK,
			      step << SY6974B_REG00_IINLIM_SHIFT);
}

/* One look at the source, and the current limit that goes with it. */
static void sy6974b_poll(struct work_struct *work)
{
	struct sy6974b_charger *chg = container_of(to_delayed_work(work),
						   struct sy6974b_charger, work);
	int stat = sy6974b_read(chg->client, SY6974B_REG08);
	unsigned int ua = 500000;

	if (stat >= 0) {
		switch ((stat & SY6974B_REG08_VBUS_MASK) >> 5) {
		case SY6974B_REG08_VBUS_SDP:
			ua = 500000;
			break;
		case SY6974B_REG08_VBUS_CDP:
			ua = 1500000;
			break;
		case SY6974B_REG08_VBUS_DCP:
		/*
		 * OCP means the load exceeded the 500 mA default before the
		 * source was classified.  The vendor driver treats OCP and
		 * FLOAT as a dedicated charger, otherwise the poll keeps
		 * re-arming 500 mA and the phone slowly discharges even while
		 * the charger reports "charging".
		 */
		case SY6974B_REG08_VBUS_OCP:
		case SY6974B_REG08_VBUS_FLOAT:
			ua = 2000000;
			break;
		default:
			ua = 500000;
			break;
		}
		sy6974b_set_iinlim(chg, ua);
	}

	schedule_delayed_work(&chg->work, msecs_to_jiffies(5000));
}

static enum power_supply_property sy6974b_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
};

static int sy6974b_get_prop(struct power_supply *psy,
			    enum power_supply_property prop,
			    union power_supply_propval *val)
{
	struct sy6974b_charger *chg = power_supply_get_drvdata(psy);
	int stat, vbus, state;

	stat = sy6974b_read(chg->client, SY6974B_REG08);
	if (stat < 0)
		return stat;

	vbus = (stat & SY6974B_REG08_VBUS_MASK) >> 5;
	state = (stat & SY6974B_REG08_CHG_MASK) >> 3;

	switch (prop) {
	case POWER_SUPPLY_PROP_STATUS:
		if (vbus == SY6974B_REG08_VBUS_OTG ||
		    !(stat & SY6974B_REG08_PG)) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		} else if (state == SY6974B_REG08_CHG_DONE) {
			val->intval = POWER_SUPPLY_STATUS_FULL;
		} else if (state != SY6974B_REG08_CHG_NONE) {
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		} else {
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		}
		break;
	case POWER_SUPPLY_PROP_ONLINE:
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = vbus != SY6974B_REG08_VBUS_UNKNOWN &&
			      vbus != SY6974B_REG08_VBUS_OTG;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		{
			int reg = sy6974b_read(chg->client, SY6974B_REG00);

			if (reg < 0)
				return reg;
			val->intval = SY6974B_REG00_IINLIM_BASE +
				      (reg & SY6974B_REG00_IINLIM_MASK) *
				      SY6974B_REG00_IINLIM_STEP;
		}
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int sy6974b_set_prop(struct power_supply *psy,
			    enum power_supply_property prop,
			    const union power_supply_propval *val)
{
	struct sy6974b_charger *chg = power_supply_get_drvdata(psy);

	if (prop != POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT)
		return -EINVAL;

	return sy6974b_set_iinlim(chg, val->intval);
}

static int sy6974b_prop_is_writeable(struct power_supply *psy,
				     enum power_supply_property prop)
{
	return prop == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT;
}

static const struct power_supply_desc sy6974b_psy_desc = {
	.name = "sy6974b",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = sy6974b_props,
	.num_properties = ARRAY_SIZE(sy6974b_props),
	.get_property = sy6974b_get_prop,
	.set_property = sy6974b_set_prop,
	.property_is_writeable = sy6974b_prop_is_writeable,
};

/* ---- the OTG boost ------------------------------------------------------------------------------ */

static int sy6974b_vbus_enable(struct regulator_dev *rdev)
{
	struct sy6974b_charger *chg = rdev_get_drvdata(rdev);
	struct i2c_client *client = chg->client;
	int ret;

	ret = sy6974b_update(client, SY6974B_REG00, SY6974B_REG00_SUSPEND, 0);
	if (ret)
		return ret;

	ret = sy6974b_update(client, SY6974B_REG05, SY6974B_REG05_WDT_MASK, 0);
	if (ret)
		return ret;

	ret = sy6974b_update(client, SY6974B_REG02, SY6974B_REG02_BOOST_1200MA,
			     SY6974B_REG02_BOOST_1200MA);
	if (ret)
		return ret;

	ret = sy6974b_update(client, SY6974B_REG01, SY6974B_REG01_OTG,
			     SY6974B_REG01_OTG);
	if (ret)
		dev_err(&client->dev, "cannot switch OTG on: %d\n", ret);
	else
		dev_info(&client->dev, "otg on: reg01=%#x reg08=%#x\n",
			 sy6974b_read(client, SY6974B_REG01),
			 sy6974b_read(client, SY6974B_REG08));
	return ret;
}

static int sy6974b_vbus_disable(struct regulator_dev *rdev)
{
	struct sy6974b_charger *chg = rdev_get_drvdata(rdev);
	int ret;

	ret = sy6974b_update(chg->client, SY6974B_REG01, SY6974B_REG01_OTG, 0);
	dev_info(&chg->client->dev, "otg off: ret=%d\n", ret);
	return ret;
}

static int sy6974b_vbus_is_enabled(struct regulator_dev *rdev)
{
	struct sy6974b_charger *chg = rdev_get_drvdata(rdev);
	int val = sy6974b_read(chg->client, SY6974B_REG01);

	if (val < 0)
		return val;

	return !!(val & SY6974B_REG01_OTG);
}

static const struct regulator_ops sy6974b_vbus_ops = {
	.enable = sy6974b_vbus_enable,
	.disable = sy6974b_vbus_disable,
	.is_enabled = sy6974b_vbus_is_enabled,
};

static const struct regulator_init_data sy6974b_vbus_init_data = {
	.constraints = {
		.valid_ops_mask = REGULATOR_CHANGE_STATUS,
	},
};

static const struct regulator_desc sy6974b_vbus_desc = {
	.name = "usb_otg_vbus",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &sy6974b_vbus_ops,
};

static int sy6974b_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = { };
	struct regulator_config config = { };
	struct sy6974b_charger *chg;

	chg = devm_kzalloc(&client->dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;

	chg->client = client;
	i2c_set_clientdata(client, chg);

	dev_info(&client->dev, "reg00=%#x reg01=%#x reg08=%#x\n",
		 sy6974b_read(client, SY6974B_REG00),
		 sy6974b_read(client, SY6974B_REG01),
		 sy6974b_read(client, SY6974B_REG08));

	config.dev = &client->dev;
	config.driver_data = chg;
	config.of_node = client->dev.of_node;
	/* Without this the core refuses every enable with -EPERM. */
	config.init_data = &sy6974b_vbus_init_data;

	chg->rdev = devm_regulator_register(&client->dev, &sy6974b_vbus_desc,
					    &config);
	if (IS_ERR(chg->rdev))
		return PTR_ERR(chg->rdev);

	psy_cfg.drv_data = chg;
	psy_cfg.fwnode = dev_fwnode(&client->dev);
	chg->psy = devm_power_supply_register(&client->dev, &sy6974b_psy_desc,
					       &psy_cfg);
	if (IS_ERR(chg->psy))
		return PTR_ERR(chg->psy);

	INIT_DELAYED_WORK(&chg->work, sy6974b_poll);
	schedule_delayed_work(&chg->work, msecs_to_jiffies(1000));

	return 0;
}

static void sy6974b_remove(struct i2c_client *client)
{
	struct sy6974b_charger *chg = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&chg->work);
}

static const struct of_device_id sy6974b_vbus_of_match[] = {
	{ .compatible = "oplus,sy6974b-vbus" },
	{ }
};
MODULE_DEVICE_TABLE(of, sy6974b_vbus_of_match);

static struct i2c_driver sy6974b_vbus_driver = {
	.driver = {
		.name = "sy6974b",
		.of_match_table = sy6974b_vbus_of_match,
	},
	.probe = sy6974b_probe,
	.remove = sy6974b_remove,
};
module_i2c_driver(sy6974b_vbus_driver);

MODULE_AUTHOR("Andrey Klimets <duhenduhenduhen@gmail.com>");
MODULE_DESCRIPTION("SY6974B charger and OTG boost");
MODULE_LICENSE("GPL");
