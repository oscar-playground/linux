/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LENS_SENSOR_LINK_H
#define __LENS_SENSOR_LINK_H

#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/of.h>

/*
 * Tie a VCM's runtime PM to the sensor that names it in "lens-focus".  Without
 * this the lens is powered for as long as its subdev is open, which on a phone
 * means a camera manager keeps it on for the whole session.  With the link the
 * lens follows the sensor's runtime PM, and the sensor stays powered until the
 * lens has suspended (consumers suspend before suppliers).
 *
 * Based on the lens/sensor PM link helper from LuCiLuna/oneplus9pro-arch
 * (0096-media-i2c-power-VCMs-with-their-sensor-not-their-sub.patch).
 *
 * Returns NULL when there is no such sensor, so the caller can fall back to
 * powering the lens from its own open/close callbacks.
 */
static inline struct device_link *lens_link_sensor(struct device *dev)
{
	struct device_link *link = NULL;
	struct device_node *np;

	for_each_node_with_property(np, "lens-focus") {
		struct device_node *lens = of_parse_phandle(np, "lens-focus", 0);
		struct i2c_client *sensor;

		if (!lens)
			continue;

		of_node_put(lens);
		if (lens != dev->of_node)
			continue;

		sensor = of_find_i2c_device_by_node(np);
		of_node_put(np);
		if (sensor) {
			link = device_link_add(&sensor->dev, dev,
					       DL_FLAG_STATELESS |
					       DL_FLAG_PM_RUNTIME);
			put_device(&sensor->dev);
		}
		break;
	}

	return link;
}

#endif /* __LENS_SENSOR_LINK_H */
