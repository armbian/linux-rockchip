// SPDX-License-Identifier: GPL-2.0-only
/*
 * Backlight driver for the GP7101 I2C-to-PWM converter
 *
 * The GP7101 turns a value written over I2C into a PWM signal. On the
 * LCKFB 3.1 inch MIPI DSI screen (TaishanPi 1M) that signal sets the
 * brightness of the screen's own backlight driver.
 *
 * Register 0x03 takes an 8-bit duty value. On the LCKFB screen a larger
 * value is darker and 0xff switches the backlight off, so the device tree
 * marks it with lckfb,pwm-inverted and the driver writes 255 minus the
 * brightness: brightness 0 is off and 254 is the brightest step. Without
 * the property the value is written as is, and 255 is never written.
 */

#include <linux/backlight.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/property.h>

#define GP7101_REG_PWM8			0x03
#define GP7101_MAX_BRIGHTNESS		254
#define GP7101_DEFAULT_BRIGHTNESS	128

struct gp7101_bl {
	struct i2c_client *client;
	struct gpio_desc *enable_gpio;
	bool inverted;
};

static int gp7101_bl_update_status(struct backlight_device *bl)
{
	struct gp7101_bl *gp = bl_get_data(bl);
	int brightness = backlight_get_brightness(bl);
	int ret;

	brightness = clamp(brightness, 0, GP7101_MAX_BRIGHTNESS);

	ret = i2c_smbus_write_byte_data(gp->client, GP7101_REG_PWM8,
					gp->inverted ? 255 - brightness :
						       brightness);
	/*
	 * Going dark (blank, suspend): drop the enable line even if the
	 * write failed, since the backlight core ignores errors there.
	 * Only enable after a successful write.
	 */
	if (!brightness)
		gpiod_set_value_cansleep(gp->enable_gpio, 0);
	if (ret)
		return ret;
	if (brightness)
		gpiod_set_value_cansleep(gp->enable_gpio, 1);

	return 0;
}

static void gp7101_bl_disable(void *data)
{
	struct gp7101_bl *gp = data;

	/*
	 * The backlight core does not call update_status on unregister, so
	 * switch the PWM off here: without an enable GPIO it is the only
	 * way to turn the backlight off. Drop the GPIO even if this fails.
	 */
	i2c_smbus_write_byte_data(gp->client, GP7101_REG_PWM8,
				  gp->inverted ? 255 : 0);
	gpiod_set_value_cansleep(gp->enable_gpio, 0);
}

static const struct backlight_ops gp7101_bl_ops = {
	.options	= BL_CORE_SUSPENDRESUME,
	.update_status	= gp7101_bl_update_status,
};

static int gp7101_bl_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct backlight_properties props = { };
	struct backlight_device *bl;
	struct gp7101_bl *gp;
	u32 brightness = GP7101_DEFAULT_BRIGHTNESS;
	int ret;

	gp = devm_kzalloc(dev, sizeof(*gp), GFP_KERNEL);
	if (!gp)
		return -ENOMEM;

	gp->client = client;

	gp->enable_gpio = devm_gpiod_get_optional(dev, "enable",
						  GPIOD_OUT_HIGH);
	if (IS_ERR(gp->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(gp->enable_gpio),
				     "failed to get enable GPIO\n");

	gp->inverted = device_property_read_bool(dev, "lckfb,pwm-inverted");

	/* Runs on probe failure and on unbind, before the GPIO is released. */
	ret = devm_add_action_or_reset(dev, gp7101_bl_disable, gp);
	if (ret)
		return ret;

	device_property_read_u32(dev, "default-brightness", &brightness);

	props.type = BACKLIGHT_RAW;
	props.max_brightness = GP7101_MAX_BRIGHTNESS;
	props.brightness = min_t(u32, brightness, GP7101_MAX_BRIGHTNESS);

	bl = devm_backlight_device_register(dev, dev_name(dev), dev, gp,
					    &gp7101_bl_ops, &props);
	if (IS_ERR(bl))
		return dev_err_probe(dev, PTR_ERR(bl),
				     "failed to register backlight\n");

	ret = backlight_update_status(bl);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set brightness\n");

	i2c_set_clientdata(client, bl);

	return 0;
}

static const struct i2c_device_id gp7101_bl_id[] = {
	{ "gp7101-backlight" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, gp7101_bl_id);

static const struct of_device_id gp7101_bl_of_match[] = {
	{ .compatible = "lckfb,gp7101-backlight" },
	{ }
};
MODULE_DEVICE_TABLE(of, gp7101_bl_of_match);

static struct i2c_driver gp7101_bl_driver = {
	.driver = {
		.name		= "gp7101-backlight",
		.of_match_table	= gp7101_bl_of_match,
	},
	.probe_new	= gp7101_bl_probe,
	.id_table	= gp7101_bl_id,
};
module_i2c_driver(gp7101_bl_driver);

MODULE_AUTHOR("gahingwoo <gahing@gahingwoo.com>");
MODULE_DESCRIPTION("GP7101 I2C-to-PWM backlight driver");
MODULE_LICENSE("GPL");
