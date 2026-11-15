// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

/* Board hook: the touch driver needs a panel-power-on event, like the
 * vendor LCD_CTL_TP_LOAD_FW notification.  The chain lives here because the
 * panel driver is built in and the touch driver may be a module.
 */
static BLOCKING_NOTIFIER_HEAD(oscar_touch_chain);

int oscar_touch_panel_notifier_register(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&oscar_touch_chain, nb);
}
EXPORT_SYMBOL_GPL(oscar_touch_panel_notifier_register);

void oscar_touch_panel_notifier_unregister(struct notifier_block *nb)
{
	blocking_notifier_chain_unregister(&oscar_touch_chain, nb);
}
EXPORT_SYMBOL_GPL(oscar_touch_panel_notifier_unregister);

struct panel_desc {
	const struct drm_display_mode *mode;
	const struct drm_display_mode *const *extra_modes;
	unsigned int num_extra_modes;
	unsigned int lanes;
	enum mipi_dsi_pixel_format format;
	unsigned long mode_flags;
	void (*init)(struct mipi_dsi_multi_context *dsi_ctx);
	void (*off)(struct mipi_dsi_multi_context *dsi_ctx);
	const struct drm_dsc_config *dsc;
	u16 max_brightness;
};

struct ili7807s {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	const struct panel_desc *desc;

	struct regulator_bulk_data *supplies;
	struct gpio_desc *reset_gpio;
};

static const struct regulator_bulk_data ili7807s_supplies[] = {
	{ .supply = "vddi" },
	{ .supply = "avdd" },
	{ .supply = "avee" },
};

static inline struct ili7807s *to_ili7807s(struct drm_panel *panel)
{
	return container_of(panel, struct ili7807s, panel);
}

static void ili7807s_reset(struct ili7807s *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static void dlc0697_init_sequence(struct mipi_dsi_multi_context *dsi_ctx)
{
	mipi_dsi_dcs_soft_reset_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 120);

	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x78, 0x07, 0x00);
	mipi_dsi_dcs_set_tear_on_multi(dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, MIPI_DCS_SET_CABC_MIN_BRIGHTNESS, 0x09, 0x99);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x24);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, MIPI_DCS_WRITE_POWER_SAVE, 0x01);
	mipi_dsi_dcs_set_display_brightness_multi(dsi_ctx, 0x1fff);

	mipi_dsi_dcs_exit_sleep_mode_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 120);

	mipi_dsi_dcs_set_display_on_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 20);
}

static int ili7807s_on(struct ili7807s *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	dev_dbg(ctx->panel.dev, "oscar: init start\n");
	ctx->desc->init(&dsi_ctx);
	dev_dbg(ctx->panel.dev, "oscar: init done err=%d\n", dsi_ctx.accum_err);

	if (ctx->desc->dsc) {
		struct drm_dsc_picture_parameter_set pps;

		drm_dsc_pps_payload_pack(&pps, ctx->desc->dsc);
		mipi_dsi_picture_parameter_set_multi(&dsi_ctx, &pps);
	}

	return dsi_ctx.accum_err;
}

static int ili7807s_off(struct ili7807s *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	if (ctx->desc->off) {
		ctx->desc->off(&dsi_ctx);
		return dsi_ctx.accum_err;
	}

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);

	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static int ili7807s_prepare(struct drm_panel *panel)
{
	struct ili7807s *ctx = to_ili7807s(panel);
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(ili7807s_supplies), ctx->supplies);
	if (ret < 0) {
		dev_err(ctx->panel.dev, "failed to enable regulators: %d\n", ret);
		return ret;
	}

	msleep(20);

	ili7807s_reset(ctx);

	dev_dbg(ctx->panel.dev, "oscar: prepare\n");
	ret = ili7807s_on(ctx);
	if (ret < 0) {
		dev_err(ctx->panel.dev, "failed to initialise panel: %d\n", ret);
		goto err;
	}

	/* The touch half is inside the panel; tell it the panel is up. */
	pr_info("oscar: panel on, notify touch\n");
	blocking_notifier_call_chain(&oscar_touch_chain, 1, NULL);

	return 0;

err:
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);

	regulator_bulk_disable(ARRAY_SIZE(ili7807s_supplies), ctx->supplies);
	return ret;
}

static int ili7807s_unprepare(struct drm_panel *panel)
{
	struct ili7807s *ctx = to_ili7807s(panel);
	int ret;

	ret = ili7807s_off(ctx);
	if (ret < 0)
		dev_err(ctx->panel.dev, "failed to disable panel: %d\n", ret);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);

	regulator_bulk_disable(ARRAY_SIZE(ili7807s_supplies), ctx->supplies);

	return 0;
}

static int ili7807s_get_modes(struct drm_panel *panel,
			      struct drm_connector *connector)
{
	struct ili7807s *ctx = to_ili7807s(panel);
	struct drm_display_mode *mode;
	unsigned int i;
	int count = 0;

	mode = drm_mode_duplicate(connector->dev, ctx->desc->mode);
	if (!mode)
		return -ENOMEM;
	if (!mode->name[0])
		drm_mode_set_name(mode);
	mode->type |= DRM_MODE_TYPE_PREFERRED;
	drm_mode_probed_add(connector, mode);
	count++;

	for (i = 0; i < ctx->desc->num_extra_modes; i++) {
		mode = drm_mode_duplicate(connector->dev, ctx->desc->extra_modes[i]);
		if (!mode)
			return count;
		if (!mode->name[0])
			drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
		count++;
	}

	/* The DSI connector does not get these from EDID. */
	connector->display_info.width_mm = ctx->desc->mode->width_mm;
	connector->display_info.height_mm = ctx->desc->mode->height_mm;

	return count;
}

static const struct drm_panel_funcs ili7807s_panel_funcs = {
	.prepare = ili7807s_prepare,
	.unprepare = ili7807s_unprepare,
	.get_modes = ili7807s_get_modes,
};

static int ili7807s_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	int ret;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	dev_dbg(&dsi->dev, "oscar: backlight %u ret=%d\n", brightness, ret);
	return ret;
}

static const struct backlight_ops ili7807s_bl_ops = {
	.update_status = ili7807s_bl_update_status,
};

static struct backlight_device *ili7807s_create_backlight(struct mipi_dsi_device *dsi,
							   u16 max_brightness)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type           = BACKLIGHT_RAW,
		.brightness     = max_brightness,
		.max_brightness = max_brightness,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &ili7807s_bl_ops, &props);
}

static void oscar_ili7807s_init(struct mipi_dsi_multi_context *ctx)
{
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x06 }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x08, 0x20 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x3e, 0xe2 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x06 }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x48, 0x0f }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x4d, 0x80 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x4e, 0x40 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xc7, 0x05 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x03 }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x83, 0x20 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x84, 0x02 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x03 }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x86, 0x47 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x87, 0x56 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xaf, 0x18 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x8c, 0xe2 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x8d, 0xe3 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x8e, 0xe5 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x8f, 0xe6 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x90, 0xe9 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x91, 0xeb }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x92, 0xee }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x93, 0xf0 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x94, 0xf6 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x95, 0xfa }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x96, 0xbf }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x97, 0xc4 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x98, 0xc7 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x99, 0xc9 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x9a, 0xcf }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x9b, 0xd4 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x9c, 0xda }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x9d, 0xe2 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x9e, 0xeb }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x9f, 0xfa }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x00 }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x53, 0x24 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x55, 0x01 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x35, 0x00 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x11 }, 1);
	mipi_dsi_msleep(ctx, 63);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x0e }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x21, 0x2e }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x23, 0x2e }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x41, 0x17 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x43, 0x17 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x0c }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x00, 0x3f }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x01, 0xf0 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x02, 0x3f }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x03, 0xf8 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x1e }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xa4, 0x00 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xa5, 0x82 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xa6, 0x82 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xa7, 0x52 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xaa, 0x00 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x0b }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xe7, 0x4b }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xe8, 0x03 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x02 }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x1b, 0x00 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x04 }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xbd, 0x01 }, 2);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x00 }, 4);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x29 }, 1);
	mipi_dsi_msleep(ctx, 3);
}

static void oscar_ili7807s_off(struct mipi_dsi_multi_context *ctx)
{
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0xff, 0x78, 0x07, 0x00 }, 4);
	mipi_dsi_msleep(ctx, 1);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x28 }, 1);
	mipi_dsi_msleep(ctx, 20);
	mipi_dsi_dcs_write_buffer_multi(ctx, (const u8[]){ 0x10 }, 1);
	mipi_dsi_msleep(ctx, 83);
}
static const struct drm_display_mode oscar_ili7807s_mode = {
	.clock = (1080 + 120 + 20 + 117) * (2412 + 40 + 4 + 36) * 120 / 1000,
	.hdisplay    = 1080,
	.hsync_start = 1080 + 120,
	.hsync_end   = 1080 + 120 + 20,
	.htotal      = 1080 + 120 + 20 + 117,
	.vdisplay    = 2412,
	.vsync_start = 2412 + 40,
	.vsync_end   = 2412 + 40 + 4,
	.vtotal      = 2412 + 40 + 4 + 36,
	.width_mm    = 68,
	.height_mm   = 153,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

/* Other refresh rates come from the frame rate the panel is driven with.  The
 * vendor uses dfps_immediate_porch_mode_vfp: the pixel clock stays the same
 * and the extra blanking goes into the vertical *front* porch (VFP), not the
 * back porch.  Growing VBP instead shifts the image and produces artifacts at
 * 90 and 60 Hz.
 */
static const struct drm_display_mode oscar_ili7807s_mode_90 = {
	.clock = (1080 + 120 + 20 + 117) * (2412 + 40 + 4 + 36) * 120 / 1000,
	.hdisplay    = 1080,
	.hsync_start = 1080 + 120,
	.hsync_end   = 1080 + 120 + 20,
	.htotal      = 1080 + 120 + 20 + 117,
	.vdisplay    = 2412,
	.vsync_start = 2412 + 40 + 831,
	.vsync_end   = 2412 + 40 + 831 + 4,
	.vtotal      = 2412 + 40 + 831 + 4 + 36,
	.width_mm    = 68,
	.height_mm   = 153,
	.type = DRM_MODE_TYPE_DRIVER,
};

static const struct drm_display_mode oscar_ili7807s_mode_60 = {
	.clock = (1080 + 120 + 20 + 117) * (2412 + 40 + 4 + 36) * 120 / 1000,
	.hdisplay    = 1080,
	.hsync_start = 1080 + 120,
	.hsync_end   = 1080 + 120 + 20,
	.htotal      = 1080 + 120 + 20 + 117,
	.vdisplay    = 2412,
	.vsync_start = 2412 + 40 + 2492,
	.vsync_end   = 2412 + 40 + 2492 + 4,
	.vtotal      = 2412 + 40 + 2492 + 4 + 36,
	.width_mm    = 68,
	.height_mm   = 153,
	.type = DRM_MODE_TYPE_DRIVER,
};

static const struct drm_display_mode *const oscar_ili7807s_extra_modes[] = {
	&oscar_ili7807s_mode_90,
	&oscar_ili7807s_mode_60,
};

/* DSC 1.1, 8 bpc / 8 bpp, 2 slices of 540x12 (as used by the vendor). */
static struct drm_dsc_config oscar_ili7807s_dsc = {
	.dsc_version_major = 1,
	.dsc_version_minor = 1,
	.slice_height = 12,
	.slice_width = 540,
	.slice_count = 2,
	.bits_per_component = 8,
	.bits_per_pixel = 8 << 4,
	.block_pred_enable = true,
};

static const struct panel_desc oscar_ili7807s_desc = {
	.mode       = &oscar_ili7807s_mode,
	.lanes      = 4,
	.format     = MIPI_DSI_FMT_RGB888,
	.mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST,
	.init       = oscar_ili7807s_init,
	.off        = oscar_ili7807s_off,
	.dsc        = &oscar_ili7807s_dsc,
	.max_brightness = 0xfff,
	.extra_modes = oscar_ili7807s_extra_modes,
	.num_extra_modes = ARRAY_SIZE(oscar_ili7807s_extra_modes),
};

static const struct drm_display_mode dlc0697_mode = {
	.clock = (1080 + 18 + 2 + 16) * (1920 + 26 + 4 + 20) * 60 / 1000,

	.hdisplay    = 1080,
	.hsync_start = 1080 + 18,
	.hsync_end   = 1080 + 18 + 2,
	.htotal      = 1080 + 18 + 2 + 16,

	.vdisplay    = 1920,
	.vsync_start = 1920 + 26,
	.vsync_end   = 1920 + 26 + 4,
	.vtotal      = 1920 + 26 + 4 + 20,

	.width_mm  = 87,
	.height_mm = 154,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static const struct panel_desc dlc0697_desc = {
	.mode       = &dlc0697_mode,
	.lanes      = 4,
	.format     = MIPI_DSI_FMT_RGB888,
	.mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST,
	.init       = dlc0697_init_sequence,
};

static int ili7807s_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct panel_desc *desc;
	struct ili7807s *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct ili7807s, panel,
				   &ili7807s_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	desc = of_device_get_match_data(dev);
	ctx->desc = desc;

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(ili7807s_supplies),
					    ili7807s_supplies, &ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "failed to get reset gpio\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes      = desc->lanes;
	dsi->format     = desc->format;
	dsi->mode_flags = desc->mode_flags | MIPI_DSI_MODE_LPM;

	if (desc->dsc)
		dsi->dsc = (struct drm_dsc_config *)desc->dsc;

	ctx->panel.prepare_prev_first = true;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return ret;

	if (!ctx->panel.backlight) {
		ctx->panel.backlight = ili7807s_create_backlight(dsi,
				desc->max_brightness ?: 0x3fff);
		if (IS_ERR(ctx->panel.backlight))
			return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
					     "failed to create backlight\n");
	}

	ret = devm_drm_panel_add(dev, &ctx->panel);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to add panel\n");

	return devm_mipi_dsi_attach(dev, dsi);
}

static const struct of_device_id ili7807s_of_match[] = {
	{ .compatible = "dlc,dlc0697", .data = &dlc0697_desc },
	{ .compatible = "oplus,ili7807s-oscar", .data = &oscar_ili7807s_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, ili7807s_of_match);

static struct mipi_dsi_driver ili7807s_dsi_driver = {
	.probe  = ili7807s_probe,
	.driver = {
		.name           = "panel-ilitek-ili7807s",
		.of_match_table = ili7807s_of_match,
	},
};
module_mipi_dsi_driver(ili7807s_dsi_driver);

MODULE_AUTHOR("Arpit Saini <arpit.saini@oss.qualcomm.com>");
MODULE_DESCRIPTION("Panel driver for Ilitek ILI7807S LCD DSI panel");
MODULE_LICENSE("GPL");
