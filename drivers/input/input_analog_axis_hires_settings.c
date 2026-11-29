/*
 * Copyright 2023 Google LLC
 * Copyright 2026 badjeff
 * Copyright 2026 FredForte
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/printk.h>

LOG_MODULE_REGISTER(analog_axis_hires_settings, CONFIG_INPUT_LOG_LEVEL);

#include <zephyr/input/input_analog_axis_hires.h>
#include <zephyr/input/input_analog_axis_hires_settings.h>

#define ANALOG_AXIS_HIRES_SETTINGS_PATH_MAX 40
#define MAX_AXES CONFIG_INPUT_ANALOG_AXIS_HIRES_SETTINGS_MAX_AXES

static void analog_axis_hires_calibration_log(const struct device *dev)
{
	struct analog_axis_hires_calibration cal;
	struct analog_axis_hires_tuning tune;
	int i;

	for (i = 0; i < analog_axis_hires_num_axes(dev); i++) {
		analog_axis_hires_calibration_get(dev, i, &cal);
		analog_axis_hires_tuning_get(dev, i, &tune);

		LOG_INF("%s: ch:%d min:%d max:%d dz:%u out:%d..%d curve:%u inv:%d",
			dev->name, i, cal.in_min, cal.in_max, cal.in_deadzone,
			tune.out_min, tune.out_max, tune.curve_exp_pct, tune.invert_output);
	}
}

static int analog_axis_hires_calibration_load(const char *key, size_t len_rd,
					      settings_read_cb read_cb, void *cb_arg)
{
	const struct device *dev;
	struct analog_axis_hires_calibration cal[MAX_AXES];
	int axes;
	char dev_name[ANALOG_AXIS_HIRES_SETTINGS_PATH_MAX];
	const char *next;
	int nlen;
	ssize_t len;

	nlen = settings_name_next(key, &next);
	if (nlen + 1 > (int)sizeof(dev_name)) {
		LOG_ERR("Setting name too long: %d", nlen);
		return -EINVAL;
	}

	memcpy(dev_name, key, nlen);
	dev_name[nlen] = '\0';

	dev = device_get_binding(dev_name);
	if (dev == NULL) {
		LOG_ERR("Cannot restore cal: device %s not available", dev_name);
		return -ENODEV;
	}

	len = read_cb(cb_arg, cal, sizeof(cal));
	if (len < 0) {
		LOG_ERR("Data restore error: %d", (int)len);
		return (int)len;
	}

	axes = analog_axis_hires_num_axes(dev);
	if (len != (ssize_t)(sizeof(struct analog_axis_hires_calibration) * axes)) {
		LOG_ERR("Invalid cal length: %d", (int)len);
		return -EIO;
	}

	for (int i = 0; i < axes; i++) {
		analog_axis_hires_calibration_set(dev, i, &cal[i]);
	}

	analog_axis_hires_calibration_log(dev);
	return 0;
}

static int analog_axis_hires_tuning_load(const char *key, size_t len_rd,
					 settings_read_cb read_cb, void *cb_arg)
{
	const struct device *dev;
	struct analog_axis_hires_tuning tune[MAX_AXES];
	int axes;
	char dev_name[ANALOG_AXIS_HIRES_SETTINGS_PATH_MAX];
	const char *next;
	int nlen;
	ssize_t len;

	nlen = settings_name_next(key, &next);
	if (nlen + 1 > (int)sizeof(dev_name)) {
		return -EINVAL;
	}

	memcpy(dev_name, key, nlen);
	dev_name[nlen] = '\0';

	dev = device_get_binding(dev_name);
	if (dev == NULL) {
		return -ENODEV;
	}

	len = read_cb(cb_arg, tune, sizeof(tune));
	if (len < 0) {
		return (int)len;
	}

	axes = analog_axis_hires_num_axes(dev);
	if (len != (ssize_t)(sizeof(struct analog_axis_hires_tuning) * axes)) {
		return -EIO;
	}

	for (int i = 0; i < axes; i++) {
		analog_axis_hires_tuning_set(dev, i, &tune[i]);
	}

	analog_axis_hires_calibration_log(dev);
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(analog_axis_hires, "aa-cal-hires", NULL,
			       analog_axis_hires_calibration_load, NULL, NULL);

SETTINGS_STATIC_HANDLER_DEFINE(analog_axis_hires_tune, "aa-tune-hires", NULL,
			       analog_axis_hires_tuning_load, NULL, NULL);

int analog_axis_hires_calibration_save(const struct device *dev)
{
	struct analog_axis_hires_calibration cal[MAX_AXES];
	struct analog_axis_hires_tuning tune[MAX_AXES];
	int axes;
	char path[ANALOG_AXIS_HIRES_SETTINGS_PATH_MAX];
	int ret;

	axes = analog_axis_hires_num_axes(dev);
	if (axes <= 0 || axes > MAX_AXES) {
		return -EINVAL;
	}

	for (int i = 0; i < axes; i++) {
		analog_axis_hires_calibration_get(dev, i, &cal[i]);
		analog_axis_hires_tuning_get(dev, i, &tune[i]);
	}

	ret = snprintk(path, sizeof(path), "aa-cal-hires/%s", dev->name);
	if (ret < 0 || ret >= (int)sizeof(path)) {
		return -EINVAL;
	}
	ret = settings_save_one(path, &cal[0],
				sizeof(struct analog_axis_hires_calibration) * axes);
	if (ret < 0) {
		LOG_ERR("Calibration save error: %d", ret);
		return ret;
	}

	ret = snprintk(path, sizeof(path), "aa-tune-hires/%s", dev->name);
	if (ret < 0 || ret >= (int)sizeof(path)) {
		return -EINVAL;
	}
	ret = settings_save_one(path, &tune[0],
				sizeof(struct analog_axis_hires_tuning) * axes);
	if (ret < 0) {
		LOG_ERR("Tuning save error: %d", ret);
		return ret;
	}

	analog_axis_hires_calibration_log(dev);
	return 0;
}
