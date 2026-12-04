// SPDX-License-Identifier: GPL-2.0
/*
 * Willsemi WL2868C camera PMIC regulator driver.
 *
 * The WL2868C provides seven LDOs for camera sensors.  LDO1/LDO2 use
 * Vout = 0.496 V + sel * 8 mV, LDO3..LDO7 use 1.504 V + sel * 8 mV.
 * All outputs are enabled through register 0x0e; bit 7 is the chip
 * enable and must be set together with the per-LDO bits.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>

#define WL2868C_REG_CHIP_ID	0x00
#define WL2868C_CHIP_ID		0x82
#define WL2868C_REG_LDO1	0x03
#define WL2868C_REG_ENABLE	0x0e
#define WL2868C_ENABLE_CHIP	BIT(7)

struct wl2868c {
	struct device *dev;
	struct regmap *regmap;
};

static int wl2868c_enable(struct regulator_dev *rdev)
{
	struct wl2868c *chip = rdev_get_drvdata(rdev);
	unsigned int mask = rdev->desc->enable_mask | WL2868C_ENABLE_CHIP;

	return regmap_update_bits(chip->regmap, WL2868C_REG_ENABLE, mask, mask);
}

static int wl2868c_disable(struct regulator_dev *rdev)
{
	struct wl2868c *chip = rdev_get_drvdata(rdev);

	return regmap_update_bits(chip->regmap, WL2868C_REG_ENABLE,
				  rdev->desc->enable_mask, 0);
}

static int wl2868c_is_enabled(struct regulator_dev *rdev)
{
	struct wl2868c *chip = rdev_get_drvdata(rdev);
	unsigned int val;
	int ret;

	ret = regmap_read(chip->regmap, WL2868C_REG_ENABLE, &val);
	if (ret)
		return ret;

	return !!(val & rdev->desc->enable_mask);
}

static int wl2868c_set_voltage_sel(struct regulator_dev *rdev,
				   unsigned int sel)
{
	struct wl2868c *chip = rdev_get_drvdata(rdev);
	const struct regulator_desc *desc = rdev->desc;

	return regmap_update_bits(chip->regmap, desc->vsel_reg,
				  desc->vsel_mask, sel);
}

static int wl2868c_get_voltage_sel(struct regulator_dev *rdev)
{
	struct wl2868c *chip = rdev_get_drvdata(rdev);
	const struct regulator_desc *desc = rdev->desc;
	unsigned int val;
	int ret;

	ret = regmap_read(chip->regmap, desc->vsel_reg, &val);
	if (ret)
		return ret;

	return val & desc->vsel_mask;
}

static const struct regulator_ops wl2868c_ops = {
	.enable		= wl2868c_enable,
	.disable	= wl2868c_disable,
	.is_enabled	= wl2868c_is_enabled,
	.set_voltage_sel = wl2868c_set_voltage_sel,
	.get_voltage_sel = wl2868c_get_voltage_sel,
	.list_voltage	= regulator_list_voltage_linear,
	.map_voltage	= regulator_map_voltage_linear,
};

#define WL2868C_LDO(_n, _reg, _bit, _min, _step, _nvolt, _match)	\
	{								\
		.name		= "wl2868c-ldo" #_n,			\
		.of_match	= _match,				\
		.regulators_node = "regulators",			\
		.ops		= &wl2868c_ops,				\
		.type		= REGULATOR_VOLTAGE,			\
		.owner		= THIS_MODULE,				\
		.min_uV		= _min,					\
		.uV_step	= _step,				\
		.n_voltages	= _nvolt,				\
		.vsel_reg	= _reg,					\
		.vsel_mask	= (_nvolt > 128) ? 0xff : 0x7f,		\
		.enable_reg	= WL2868C_REG_ENABLE,			\
		.enable_mask	= BIT(_bit),				\
	}

static const struct regulator_desc wl2868c_regulators[] = {
	WL2868C_LDO(1, WL2868C_REG_LDO1 + 0, 0,  496000, 8000, 128, "ldo1"),
	WL2868C_LDO(2, WL2868C_REG_LDO1 + 1, 1,  496000, 8000, 128, "ldo2"),
	WL2868C_LDO(3, WL2868C_REG_LDO1 + 2, 2, 1504000, 8000, 256, "ldo3"),
	WL2868C_LDO(4, WL2868C_REG_LDO1 + 3, 3, 1504000, 8000, 256, "ldo4"),
	WL2868C_LDO(5, WL2868C_REG_LDO1 + 4, 4, 1504000, 8000, 256, "ldo5"),
	WL2868C_LDO(6, WL2868C_REG_LDO1 + 5, 5, 1504000, 8000, 256, "ldo6"),
	WL2868C_LDO(7, WL2868C_REG_LDO1 + 6, 6, 1504000, 8000, 256, "ldo7"),
};

static const struct regmap_config wl2868c_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x0f,
};

static int wl2868c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct regulator_config config = {};
	struct wl2868c *chip;
	struct gpio_desc *enable;
	unsigned int id;
	int i, ret;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = dev;
	chip->regmap = devm_regmap_init_i2c(client, &wl2868c_regmap_config);
	if (IS_ERR(chip->regmap))
		return dev_err_probe(dev, PTR_ERR(chip->regmap),
				     "failed to allocate regmap\n");

	enable = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(enable))
		return dev_err_probe(dev, PTR_ERR(enable),
				     "failed to get enable GPIO\n");
	if (enable)
		usleep_range(1000, 2000);

	ret = regmap_read(chip->regmap, WL2868C_REG_CHIP_ID, &id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read chip ID\n");
	if (id != WL2868C_CHIP_ID)
		return dev_err_probe(dev, -ENODEV,
				     "unexpected chip ID 0x%02x\n", id);

	config.dev = dev;
	config.regmap = chip->regmap;
	config.driver_data = chip;

	for (i = 0; i < ARRAY_SIZE(wl2868c_regulators); i++) {
		struct regulator_dev *rdev;

		rdev = devm_regulator_register(dev, &wl2868c_regulators[i],
					       &config);
		if (IS_ERR(rdev))
			return dev_err_probe(dev, PTR_ERR(rdev),
					     "failed to register LDO%d\n", i + 1);
	}

	return 0;
}

static const struct of_device_id wl2868c_of_match[] = {
	{ .compatible = "willsemi,wl2868c" },
	{ }
};
MODULE_DEVICE_TABLE(of, wl2868c_of_match);

static const struct i2c_device_id wl2868c_id[] = {
	{ "wl2868c" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, wl2868c_id);

static struct i2c_driver wl2868c_driver = {
	.driver = {
		.name = "wl2868c",
		.of_match_table = wl2868c_of_match,
	},
	.probe = wl2868c_probe,
	.id_table = wl2868c_id,
};
module_i2c_driver(wl2868c_driver);

MODULE_DESCRIPTION("Willsemi WL2868C camera PMIC regulators");
MODULE_LICENSE("GPL");
