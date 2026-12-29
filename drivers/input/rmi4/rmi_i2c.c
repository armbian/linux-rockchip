// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2011-2016 Synaptics Incorporated
 * Copyright (c) 2011 Unixphere
 */

#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/workqueue.h>
#include <drm/drm_panel.h>
#include <linux/rmi.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/regulator/consumer.h>
#include "rmi_driver.h"

#define BUFFER_SIZE_INCREMENT 32

/**
 * struct rmi_i2c_xport - stores information for i2c communication
 *
 * @xport: The transport interface structure
 * @client: The I2C client device structure
 *
 * @page_mutex: Locks current page to avoid changing pages in unexpected ways.
 * @page: Keeps track of the current virtual page
 *
 * @tx_buf: Buffer used for transmitting data to the sensor over i2c.
 * @tx_buf_size: Size of the buffer
 *
 * @supplies: Array of voltage regulators
 * @startup_delay: Milliseconds to pause after powering up the regulators
 * @reset_gpio: Dedicated touch reset line
 * @ops: Transport operations
 * @follower: Panel power callbacks
 * @prepare_work: Deferred touch startup
 * @pm_mutex: Power state lock
 * @following_panel: Panel controls touch power
 * @panel_ready: Panel accepts touch traffic
 * @system_suspended: System suspend blocks touch startup
 * @registered: RMI transport exists
 * @powered: Supply references are held
 * @sleeping: RMI interrupts are disabled
 */
struct rmi_i2c_xport {
	struct rmi_transport_dev xport;
	struct i2c_client *client;

	struct mutex page_mutex;
	int page;

	u8 *tx_buf;
	size_t tx_buf_size;

	struct regulator_bulk_data supplies[2];
	u32 startup_delay;
	struct gpio_desc *reset_gpio;
	struct rmi_transport_ops ops;
	struct drm_panel_follower follower;
	struct work_struct prepare_work;
	/* Serialize panel events and system power transitions. */
	struct mutex pm_mutex;
	bool following_panel;
	bool panel_ready;
	bool system_suspended;
	bool registered;
	bool powered;
	bool sleeping;
};

#define RMI_PAGE_SELECT_REGISTER 0xff
#define RMI_I2C_PAGE(addr) (((addr) >> 8) & 0xff)

/*
 * rmi_set_page - Set RMI page
 * @xport: The pointer to the rmi_transport_dev struct
 * @page: The new page address.
 *
 * RMI devices have 16-bit addressing, but some of the transport
 * implementations (like SMBus) only have 8-bit addressing. So RMI implements
 * a page address at 0xff of every page so we can reliable page addresses
 * every 256 registers.
 *
 * The page_mutex lock must be held when this function is entered.
 *
 * Returns zero on success, non-zero on failure.
 */
static int rmi_set_page(struct rmi_i2c_xport *rmi_i2c, u8 page)
{
	struct i2c_client *client = rmi_i2c->client;
	u8 txbuf[2] = {RMI_PAGE_SELECT_REGISTER, page};
	int retval;

	retval = i2c_master_send(client, txbuf, sizeof(txbuf));
	if (retval != sizeof(txbuf)) {
		dev_err(&client->dev,
			"%s: set page failed: %d.", __func__, retval);
		return (retval < 0) ? retval : -EIO;
	}

	rmi_i2c->page = page;
	return 0;
}

static int rmi_i2c_write_block(struct rmi_transport_dev *xport, u16 addr,
			       const void *buf, size_t len)
{
	struct rmi_i2c_xport *rmi_i2c =
		container_of(xport, struct rmi_i2c_xport, xport);
	struct i2c_client *client = rmi_i2c->client;
	size_t tx_size = len + 1;
	int retval;

	mutex_lock(&rmi_i2c->page_mutex);

	if (!rmi_i2c->tx_buf || rmi_i2c->tx_buf_size < tx_size) {
		kfree(rmi_i2c->tx_buf);
		rmi_i2c->tx_buf_size = tx_size + BUFFER_SIZE_INCREMENT;
		rmi_i2c->tx_buf = kzalloc(rmi_i2c->tx_buf_size, GFP_KERNEL);
		if (!rmi_i2c->tx_buf) {
			rmi_i2c->tx_buf_size = 0;
			retval = -ENOMEM;
			goto exit;
		}
	}

	rmi_i2c->tx_buf[0] = addr & 0xff;
	memcpy(rmi_i2c->tx_buf + 1, buf, len);

	if (RMI_I2C_PAGE(addr) != rmi_i2c->page) {
		retval = rmi_set_page(rmi_i2c, RMI_I2C_PAGE(addr));
		if (retval)
			goto exit;
	}

	retval = i2c_master_send(client, rmi_i2c->tx_buf, tx_size);
	if (retval == tx_size)
		retval = 0;
	else if (retval >= 0)
		retval = -EIO;

exit:
	rmi_dbg(RMI_DEBUG_XPORT, &client->dev,
		"write %zd bytes at %#06x: %d (%*ph)\n",
		len, addr, retval, (int)len, buf);

	mutex_unlock(&rmi_i2c->page_mutex);
	return retval;
}

static int rmi_i2c_read_block(struct rmi_transport_dev *xport, u16 addr,
			      void *buf, size_t len)
{
	struct rmi_i2c_xport *rmi_i2c =
		container_of(xport, struct rmi_i2c_xport, xport);
	struct i2c_client *client = rmi_i2c->client;
	u8 addr_offset = addr & 0xff;
	int retval;
	struct i2c_msg msgs[] = {
		{
			.addr	= client->addr,
			.len	= sizeof(addr_offset),
			.buf	= &addr_offset,
		},
		{
			.addr	= client->addr,
			.flags	= I2C_M_RD,
			.len	= len,
			.buf	= buf,
		},
	};

	mutex_lock(&rmi_i2c->page_mutex);

	if (RMI_I2C_PAGE(addr) != rmi_i2c->page) {
		retval = rmi_set_page(rmi_i2c, RMI_I2C_PAGE(addr));
		if (retval)
			goto exit;
	}

	retval = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (retval == ARRAY_SIZE(msgs))
		retval = 0; /* success */
	else if (retval >= 0)
		retval = -EIO;

exit:
	rmi_dbg(RMI_DEBUG_XPORT, &client->dev,
		"read %zd bytes at %#06x: %d (%*ph)\n",
		len, addr, retval, (int)len, buf);

	mutex_unlock(&rmi_i2c->page_mutex);
	return retval;
}

static const struct rmi_transport_ops rmi_i2c_ops = {
	.write_block	= rmi_i2c_write_block,
	.read_block	= rmi_i2c_read_block,
};

#ifdef CONFIG_OF
static const struct of_device_id rmi_i2c_of_match[] = {
	{ .compatible = "syna,rmi4-i2c" },
	{},
};
MODULE_DEVICE_TABLE(of, rmi_i2c_of_match);
#endif

static void rmi_i2c_reset(struct rmi_i2c_xport *rmi_i2c)
{
	if (rmi_i2c->reset_gpio) {
		gpiod_set_value_cansleep(rmi_i2c->reset_gpio, 1);
		msleep(20);
		gpiod_set_value_cansleep(rmi_i2c->reset_gpio, 0);
		msleep(rmi_i2c->xport.pdata.reset_delay_ms ?: 100);
	}
	rmi_i2c->page = -1;
}

static int rmi_i2c_reset_op(struct rmi_transport_dev *xport, u16 reset_addr)
{
	struct rmi_i2c_xport *rmi_i2c =
		container_of(xport, struct rmi_i2c_xport, xport);

	rmi_i2c_reset(rmi_i2c);
	return 0;
}

static int rmi_i2c_power_off(struct rmi_i2c_xport *rmi_i2c)
{
	int ret;

	if (!rmi_i2c->powered)
		return 0;

	ret = regulator_bulk_disable(ARRAY_SIZE(rmi_i2c->supplies), rmi_i2c->supplies);
	if (!ret)
		rmi_i2c->powered = false;
	return ret;
}

static int rmi_i2c_power_on(struct rmi_i2c_xport *rmi_i2c)
{
	int ret;

	if (!rmi_i2c->powered) {
		ret = regulator_bulk_enable(ARRAY_SIZE(rmi_i2c->supplies), rmi_i2c->supplies);
		if (ret)
			return ret;
		rmi_i2c->powered = true;
	}
	msleep(rmi_i2c->startup_delay);
	rmi_i2c_reset(rmi_i2c);
	ret = rmi_set_page(rmi_i2c, 0);
	if (ret)
		rmi_i2c_power_off(rmi_i2c);

	return ret;
}

static int rmi_i2c_start(struct rmi_i2c_xport *rmi_i2c, bool clear_wake)
{
	bool power_cycle = !rmi_i2c->powered;
	int ret;

	if (rmi_i2c->registered && rmi_i2c->powered && !rmi_i2c->sleeping)
		return 0;

	ret = rmi_i2c_power_on(rmi_i2c);
	if (ret)
		return ret;

	if (!rmi_i2c->registered) {
		ret = rmi_register_transport_device(&rmi_i2c->xport);
		if (ret)
			goto power_off;
		if (!rmi_i2c->xport.rmi_dev->dev.driver) {
			rmi_unregister_transport_device(&rmi_i2c->xport);
			rmi_i2c->xport.rmi_dev = NULL;
			ret = -ENODEV;
			goto power_off;
		}
		rmi_i2c->registered = true;
	} else {
		if (rmi_i2c->following_panel || (power_cycle && rmi_i2c->reset_gpio)) {
			struct rmi_device *rmi_dev = rmi_i2c->xport.rmi_dev;

			if (!rmi_dev->driver || !rmi_dev->driver->reset_handler) {
				ret = -ENODEV;
				goto power_off;
			}
			ret = rmi_dev->driver->reset_handler(rmi_dev);
			if (ret)
				goto power_off;
		}
		ret = rmi_driver_resume(rmi_i2c->xport.rmi_dev, clear_wake);
		if (ret) {
			rmi_driver_suspend(rmi_i2c->xport.rmi_dev, false);
			goto power_off;
		}
	}
	rmi_i2c->sleeping = false;
	return 0;

power_off:
	rmi_i2c_power_off(rmi_i2c);
	return ret;
}

static int rmi_i2c_sleep(struct rmi_i2c_xport *rmi_i2c, bool enable_wake,
			 bool force)
{
	int ret;

	if (!rmi_i2c->registered || !rmi_i2c->powered || rmi_i2c->sleeping)
		return 0;

	ret = rmi_driver_suspend(rmi_i2c->xport.rmi_dev, enable_wake);
	if (ret && !force) {
		rmi_driver_resume(rmi_i2c->xport.rmi_dev, enable_wake);
		return ret;
	}
	rmi_i2c->sleeping = true;
	return ret;
}

static void rmi_i2c_panel_prepare_work(struct work_struct *work)
{
	struct rmi_i2c_xport *rmi_i2c =
		container_of(work, struct rmi_i2c_xport, prepare_work);
	int ret = 0;

	mutex_lock(&rmi_i2c->pm_mutex);
	if (rmi_i2c->panel_ready && !rmi_i2c->system_suspended)
		ret = rmi_i2c_start(rmi_i2c, false);
	mutex_unlock(&rmi_i2c->pm_mutex);
	if (ret)
		dev_err(&rmi_i2c->client->dev, "Panel follower start failed: %d\n", ret);
}

static int rmi_i2c_panel_prepared(struct drm_panel_follower *follower)
{
	struct rmi_i2c_xport *rmi_i2c =
		container_of(follower, struct rmi_i2c_xport, follower);

	mutex_lock(&rmi_i2c->pm_mutex);
	rmi_i2c->panel_ready = true;
	if (!rmi_i2c->system_suspended)
		schedule_work(&rmi_i2c->prepare_work);
	mutex_unlock(&rmi_i2c->pm_mutex);
	return 0;
}

static int rmi_i2c_panel_unpreparing(struct drm_panel_follower *follower)
{
	struct rmi_i2c_xport *rmi_i2c =
		container_of(follower, struct rmi_i2c_xport, follower);
	int ret;

	mutex_lock(&rmi_i2c->pm_mutex);
	rmi_i2c->panel_ready = false;
	mutex_unlock(&rmi_i2c->pm_mutex);
	cancel_work_sync(&rmi_i2c->prepare_work);
	mutex_lock(&rmi_i2c->pm_mutex);
	ret = rmi_i2c_sleep(rmi_i2c, false, true);
	ret = rmi_i2c_power_off(rmi_i2c) ?: ret;
	mutex_unlock(&rmi_i2c->pm_mutex);
	return ret;
}

static const struct drm_panel_follower_funcs rmi_i2c_follower_funcs = {
	.panel_prepared = rmi_i2c_panel_prepared,
	.panel_unpreparing = rmi_i2c_panel_unpreparing,
};

static void rmi_i2c_release(void *data)
{
	struct rmi_i2c_xport *rmi_i2c = data;

	cancel_work_sync(&rmi_i2c->prepare_work);
	if (rmi_i2c->registered)
		rmi_unregister_transport_device(&rmi_i2c->xport);
	rmi_i2c_power_off(rmi_i2c);
	/* The panel follower writes to the device until its removal. */
	kfree(rmi_i2c->tx_buf);
}

static int rmi_i2c_probe(struct i2c_client *client,
			 const struct i2c_device_id *id)
{
	struct rmi_device_platform_data *client_pdata = dev_get_platdata(&client->dev);
	struct rmi_i2c_xport *rmi_i2c;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;

	rmi_i2c = devm_kzalloc(&client->dev, sizeof(*rmi_i2c), GFP_KERNEL);
	if (!rmi_i2c)
		return -ENOMEM;

	if (!client->dev.of_node && client_pdata)
		rmi_i2c->xport.pdata = *client_pdata;
	rmi_i2c->xport.pdata.irq = client->irq;
	rmi_i2c->client = client;
	mutex_init(&rmi_i2c->page_mutex);
	mutex_init(&rmi_i2c->pm_mutex);
	INIT_WORK(&rmi_i2c->prepare_work, rmi_i2c_panel_prepare_work);
	i2c_set_clientdata(client, rmi_i2c);

	rmi_i2c->supplies[0].supply = "vdd";
	rmi_i2c->supplies[1].supply = "vio";
	ret = devm_regulator_bulk_get(&client->dev, ARRAY_SIZE(rmi_i2c->supplies),
				      rmi_i2c->supplies);
	if (ret)
		return ret;

	of_property_read_u32(client->dev.of_node, "syna,startup-delay-ms",
			     &rmi_i2c->startup_delay);
	of_property_read_u32(client->dev.of_node, "syna,reset-delay-ms",
			     &rmi_i2c->xport.pdata.reset_delay_ms);
	rmi_i2c->reset_gpio = devm_gpiod_get_optional(&client->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(rmi_i2c->reset_gpio))
		return PTR_ERR(rmi_i2c->reset_gpio);

	rmi_i2c->ops = rmi_i2c_ops;
	if (rmi_i2c->reset_gpio)
		rmi_i2c->ops.reset = rmi_i2c_reset_op;
	rmi_i2c->xport.dev = &client->dev;
	rmi_i2c->xport.proto_name = "i2c";
	rmi_i2c->xport.ops = &rmi_i2c->ops;
	rmi_i2c->following_panel = drm_is_panel_follower(&client->dev);

	ret = devm_add_action_or_reset(&client->dev, rmi_i2c_release, rmi_i2c);
	if (ret)
		return ret;

	if (rmi_i2c->following_panel) {
		device_set_wakeup_capable(&client->dev, false);
		rmi_i2c->follower.funcs = &rmi_i2c_follower_funcs;
		return devm_drm_panel_add_follower(&client->dev, &rmi_i2c->follower);
	}

	return rmi_i2c_start(rmi_i2c, false);
}

#ifdef CONFIG_PM_SLEEP
static int rmi_i2c_suspend(struct device *dev)
{
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(to_i2c_client(dev));
	int ret;

	mutex_lock(&rmi_i2c->pm_mutex);
	rmi_i2c->system_suspended = true;
	mutex_unlock(&rmi_i2c->pm_mutex);
	cancel_work_sync(&rmi_i2c->prepare_work);
	mutex_lock(&rmi_i2c->pm_mutex);
	ret = rmi_i2c_sleep(rmi_i2c, !rmi_i2c->following_panel, false);
	if (!ret && !rmi_i2c->following_panel) {
		ret = rmi_i2c_power_off(rmi_i2c);
		if (ret) {
			rmi_driver_resume(rmi_i2c->xport.rmi_dev, true);
			rmi_i2c->sleeping = false;
		}
	}
	if (ret)
		rmi_i2c->system_suspended = false;
	mutex_unlock(&rmi_i2c->pm_mutex);
	return ret;
}

static int rmi_i2c_resume(struct device *dev)
{
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(to_i2c_client(dev));
	int ret = 0;

	mutex_lock(&rmi_i2c->pm_mutex);
	rmi_i2c->system_suspended = false;
	if (rmi_i2c->following_panel) {
		if (rmi_i2c->panel_ready)
			schedule_work(&rmi_i2c->prepare_work);
	} else {
		ret = rmi_i2c_start(rmi_i2c, true);
	}
	mutex_unlock(&rmi_i2c->pm_mutex);
	return ret;
}
#endif

#ifdef CONFIG_PM
static int rmi_i2c_runtime_suspend(struct device *dev)
{
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(to_i2c_client(dev));
	int ret = 0;

	mutex_lock(&rmi_i2c->pm_mutex);
	if (!rmi_i2c->following_panel) {
		ret = rmi_i2c_sleep(rmi_i2c, false, false);
		if (!ret) {
			ret = rmi_i2c_power_off(rmi_i2c);
			if (ret) {
				rmi_driver_resume(rmi_i2c->xport.rmi_dev, false);
				rmi_i2c->sleeping = false;
			}
		}
	}
	mutex_unlock(&rmi_i2c->pm_mutex);
	return ret;
}

static int rmi_i2c_runtime_resume(struct device *dev)
{
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(to_i2c_client(dev));
	int ret = 0;

	mutex_lock(&rmi_i2c->pm_mutex);
	if (!rmi_i2c->following_panel)
		ret = rmi_i2c_start(rmi_i2c, false);
	mutex_unlock(&rmi_i2c->pm_mutex);
	return ret;
}
#endif

static const struct dev_pm_ops rmi_i2c_pm = {
	SET_SYSTEM_SLEEP_PM_OPS(rmi_i2c_suspend, rmi_i2c_resume)
	SET_RUNTIME_PM_OPS(rmi_i2c_runtime_suspend, rmi_i2c_runtime_resume, NULL)
};

static const struct i2c_device_id rmi_id[] = {
	{ "rmi4_i2c", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, rmi_id);

static struct i2c_driver rmi_i2c_driver = {
	.driver = {
		.name	= "rmi4_i2c",
		.pm	= &rmi_i2c_pm,
		.of_match_table = of_match_ptr(rmi_i2c_of_match),
	},
	.id_table	= rmi_id,
	.probe		= rmi_i2c_probe,
};

module_i2c_driver(rmi_i2c_driver);

MODULE_AUTHOR("Christopher Heiny <cheiny@synaptics.com>");
MODULE_AUTHOR("Andrew Duggan <aduggan@synaptics.com>");
MODULE_DESCRIPTION("RMI I2C driver");
MODULE_LICENSE("GPL");
