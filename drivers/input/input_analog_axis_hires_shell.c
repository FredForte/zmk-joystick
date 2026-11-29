/*
 * Copyright (c) 2026 FredForte
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Runtime USB Serial Shell interface (`js ...`) for live joystick tuning
 * from either a terminal (tio/screen) or the WebSerial visual configurator.
 */

#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>

#include <zephyr/input/input_analog_axis_hires.h>
#ifdef CONFIG_INPUT_ANALOG_AXIS_HIRES_SETTINGS
#include <zephyr/input/input_analog_axis_hires_settings.h>
#endif

static const struct device *get_hires_dev(const struct shell *sh)
{
#if DT_HAS_COMPAT_STATUS_OKAY(analog_axis_hires)
	const struct device *dev = DEVICE_DT_GET_ANY(analog_axis_hires);
	if (!device_is_ready(dev)) {
		shell_print(sh, "JS_ERR device_not_ready");
		return NULL;
	}
	return dev;
#else
	shell_print(sh, "JS_ERR no_device");
	return NULL;
#endif
}

static int cmd_js_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	const struct device *dev = get_hires_dev(sh);
	if (dev == NULL) {
		return -ENODEV;
	}

	int axes = analog_axis_hires_num_axes(dev);
	shell_fprintf(sh, SHELL_NORMAL, "JS_STATUS {\"axes\":[");
	for (int i = 0; i < axes; i++) {
		struct analog_axis_hires_calibration cal;
		struct analog_axis_hires_tuning tune;
		int32_t raw = 0;
		int32_t out = 0;

		analog_axis_hires_calibration_get(dev, i, &cal);
		analog_axis_hires_tuning_get(dev, i, &tune);
		analog_axis_hires_get_live(dev, i, &raw, &out);

		shell_fprintf(
			sh, SHELL_NORMAL,
			"%s{\"ch\":%d,\"raw\":%d,\"out\":%d,\"in_min\":%d,\"in_max\":%d,"
			"\"deadzone\":%u,\"out_max\":%d,\"curve\":%u,\"invert\":%d,"
			"\"custom_curve\":%d,\"pts\":[%u,%u,%u,%u,%u,%u]}",
			(i > 0) ? "," : "",
			i, (int)raw, (int)out, (int)cal.in_min, (int)cal.in_max,
			(unsigned int)cal.in_deadzone, (int)tune.out_max,
			(unsigned int)tune.curve_exp_pct,
			tune.invert_output ? 1 : 0,
			tune.use_custom_curve ? 1 : 0,
			(unsigned int)tune.curve_x[0], (unsigned int)tune.curve_y[0],
			(unsigned int)tune.curve_x[1], (unsigned int)tune.curve_y[1],
			(unsigned int)tune.curve_x[2], (unsigned int)tune.curve_y[2]);
	}
	shell_print(sh, "]}");
	return 0;
}

static int cmd_js_live(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	const struct device *dev = get_hires_dev(sh);
	if (dev == NULL) {
		return -ENODEV;
	}

	int32_t rx = 0, ry = 0, ox = 0, oy = 0;
	analog_axis_hires_get_live(dev, 0, &rx, &ox);
	if (analog_axis_hires_num_axes(dev) > 1) {
		analog_axis_hires_get_live(dev, 1, &ry, &oy);
	}
	shell_print(sh, "JS_LIVE {\"x\":%d,\"y\":%d,\"ox\":%d,\"oy\":%d}",
		    (int)rx, (int)ry, (int)ox, (int)oy);
	return 0;
}

static int cmd_js_set(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = get_hires_dev(sh);
	if (dev == NULL) {
		return -ENODEV;
	}

	if (argc < 3) {
		shell_print(sh, "JS_ERR usage: js set <out_max|curve|points|deadzone|invert> <val...>");
		return -EINVAL;
	}

	int axes = analog_axis_hires_num_axes(dev);
	const char *param = argv[1];

	if (strcmp(param, "out_max") == 0) {
		int32_t val = CLAMP((int32_t)strtol(argv[2], NULL, 10), 1, 60);
		for (int i = 0; i < axes; i++) {
			struct analog_axis_hires_tuning tune;
			analog_axis_hires_tuning_get(dev, i, &tune);
			tune.out_min = -val;
			tune.out_max = val;
			analog_axis_hires_tuning_set(dev, i, &tune);
		}
		shell_print(sh, "JS_OK out_max=%d", (int)val);
		return 0;
	}

	if (strcmp(param, "curve") == 0) {
		uint16_t val = (uint16_t)CLAMP((int32_t)strtol(argv[2], NULL, 10), 100, 400);
		for (int i = 0; i < axes; i++) {
			struct analog_axis_hires_tuning tune;
			analog_axis_hires_tuning_get(dev, i, &tune);
			tune.curve_exp_pct = val;
			tune.use_custom_curve = false;
			analog_axis_hires_tuning_set(dev, i, &tune);
		}
		shell_print(sh, "JS_OK curve=%u", (unsigned int)val);
		return 0;
	}

	if (strcmp(param, "points") == 0) {
		if (argc < 8) {
			shell_print(sh, "JS_ERR usage: js set points <x1> <y1> <x2> <y2> <x3> <y3>");
			return -EINVAL;
		}
		int x0 = CLAMP((int)strtol(argv[2], NULL, 10), 5, 85);
		int y0 = CLAMP((int)strtol(argv[3], NULL, 10), 0, 100);
		int x1 = CLAMP((int)strtol(argv[4], NULL, 10), x0 + 5, 90);
		int y1 = CLAMP((int)strtol(argv[5], NULL, 10), 0, 100);
		int x2 = CLAMP((int)strtol(argv[6], NULL, 10), x1 + 5, 95);
		int y2 = CLAMP((int)strtol(argv[7], NULL, 10), 0, 100);

		for (int i = 0; i < axes; i++) {
			struct analog_axis_hires_tuning tune;
			analog_axis_hires_tuning_get(dev, i, &tune);
			tune.use_custom_curve = true;
			tune.curve_x[0] = (uint8_t)x0;
			tune.curve_y[0] = (uint8_t)y0;
			tune.curve_x[1] = (uint8_t)x1;
			tune.curve_y[1] = (uint8_t)y1;
			tune.curve_x[2] = (uint8_t)x2;
			tune.curve_y[2] = (uint8_t)y2;
			analog_axis_hires_tuning_set(dev, i, &tune);
		}
		shell_print(sh, "JS_OK points=%d,%d,%d,%d,%d,%d", x0, y0, x1, y1, x2, y2);
		return 0;
	}

	if (strcmp(param, "deadzone") == 0) {
		uint32_t val = (uint32_t)CLAMP((int32_t)strtol(argv[2], NULL, 10), 0, 500);
		for (int i = 0; i < axes; i++) {
			struct analog_axis_hires_calibration cal;
			analog_axis_hires_calibration_get(dev, i, &cal);
			cal.in_deadzone = val;
			analog_axis_hires_calibration_set(dev, i, &cal);
		}
		shell_print(sh, "JS_OK deadzone=%u", (unsigned int)val);
		return 0;
	}

	if (strcmp(param, "invert") == 0) {
		bool inv_x = (strtol(argv[2], NULL, 10) != 0);
		bool inv_y = (argc >= 4) ? (strtol(argv[3], NULL, 10) != 0) : inv_x;
		for (int i = 0; i < axes; i++) {
			struct analog_axis_hires_tuning tune;
			analog_axis_hires_tuning_get(dev, i, &tune);
			tune.invert_output = (i == 0) ? inv_x : inv_y;
			analog_axis_hires_tuning_set(dev, i, &tune);
		}
		shell_print(sh, "JS_OK invert=%d,%d", inv_x ? 1 : 0, inv_y ? 1 : 0);
		return 0;
	}

	shell_print(sh, "JS_ERR unknown_param %s", param);
	return -EINVAL;
}

static int cmd_js_recalib(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	const struct device *dev = get_hires_dev(sh);
	if (dev == NULL) {
		return -ENODEV;
	}

	analog_axis_hires_recalibrate(dev);
	shell_print(sh, "JS_OK recalib_started");
	return 0;
}

static int cmd_js_reset(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	const struct device *dev = get_hires_dev(sh);
	if (dev == NULL) {
		return -ENODEV;
	}

	analog_axis_hires_reset_defaults(dev);
	shell_print(sh, "JS_OK reset_defaults");
	return 0;
}

static int cmd_js_save(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	const struct device *dev = get_hires_dev(sh);
	if (dev == NULL) {
		return -ENODEV;
	}

#ifdef CONFIG_INPUT_ANALOG_AXIS_HIRES_SETTINGS
	int ret = analog_axis_hires_calibration_save(dev);
	if (ret < 0) {
		shell_print(sh, "JS_ERR save_failed %d", ret);
		return ret;
	}
	shell_print(sh, "JS_OK saved");
	return 0;
#else
	shell_print(sh, "JS_ERR settings_disabled");
	return -ENOTSUP;
#endif
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_js,
	SHELL_CMD(status, NULL, "Print current joystick calibration & tuning as JSON", cmd_js_status),
	SHELL_CMD(live, NULL, "Print current raw ADC & output delta as JSON", cmd_js_live),
	SHELL_CMD_ARG(set, NULL, "Set parameter: out_max|curve|points|deadzone|invert <val...>", cmd_js_set, 3, 5),
	SHELL_CMD(recalib, NULL, "Re-run boot center auto-calibration", cmd_js_recalib),
	SHELL_CMD(reset, NULL, "Reset tuning & calibration to Devicetree defaults", cmd_js_reset),
	SHELL_CMD(save, NULL, "Persist current calibration & tuning to NVS flash", cmd_js_save),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(js, &sub_js, "Analog joystick runtime tuner", NULL);
