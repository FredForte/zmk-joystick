/*
 * Copyright 2023 Google LLC
 * Copyright 2026 badjeff
 * Copyright 2026 FredForte
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_INPUT_ANALOG_AXIS_HIRES_H_
#define ZEPHYR_INCLUDE_INPUT_ANALOG_AXIS_HIRES_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>

/**
 * @brief Analog axis hi-res API
 * @defgroup input_analog_axis_hires Analog axis hi-res API
 * @ingroup io_interfaces
 * @{
 */

struct analog_axis_hires_calibration {
	int32_t in_min;
	int32_t in_max;
	uint32_t in_deadzone;
};

#define ANALOG_AXIS_HIRES_CURVE_POINTS 3

struct analog_axis_hires_tuning {
	int32_t out_min;
	int32_t out_max;
	uint16_t curve_exp_pct;
	bool invert_output;
	bool use_custom_curve;
	uint8_t curve_x[ANALOG_AXIS_HIRES_CURVE_POINTS];
	uint8_t curve_y[ANALOG_AXIS_HIRES_CURVE_POINTS];
};

struct analog_axis_hires_calib_state {
	bool calibrated;
	uint32_t calib_cnt;
	int32_t min;
	int32_t max;
	int32_t *history;
	uint8_t history_idx;
	uint8_t history_filled;
};

typedef void (*analog_axis_hires_raw_data_t)(const struct device *dev,
					     int channel, int32_t raw_val);

void analog_axis_hires_set_raw_data_cb(const struct device *dev, analog_axis_hires_raw_data_t cb);

int analog_axis_hires_num_axes(const struct device *dev);

int analog_axis_hires_calibration_get(const struct device *dev,
				      int channel,
				      struct analog_axis_hires_calibration *cal);

int analog_axis_hires_calibration_set(const struct device *dev,
				      int channel,
				      struct analog_axis_hires_calibration *cal);

int analog_axis_hires_tuning_get(const struct device *dev,
				 int channel,
				 struct analog_axis_hires_tuning *tuning);

int analog_axis_hires_tuning_set(const struct device *dev,
				 int channel,
				 const struct analog_axis_hires_tuning *tuning);

int analog_axis_hires_get_live(const struct device *dev,
			       int channel,
			       int32_t *raw_out,
			       int32_t *val_out);

void analog_axis_hires_recalibrate(const struct device *dev);

void analog_axis_hires_reset_defaults(const struct device *dev);

void analog_axis_hires_suspend(const struct device *dev);

void analog_axis_hires_resume(const struct device *dev);

/** @} */

#endif /* ZEPHYR_INCLUDE_INPUT_ANALOG_AXIS_HIRES_H_ */
