/*
 * Copyright 2023 Google LLC
 * Copyright 2026 badjeff
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT analog_axis_hires

#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(analog_axis_hires, CONFIG_INPUT_LOG_LEVEL);

// Headers from this module
#include <zephyr/dt-bindings/input/input_analog_axis_hires.h>
#include <zephyr/input/input_analog_axis_hires.h>

struct analog_axis_hires_channel_config {
	struct adc_dt_spec adc;
	struct gpio_dt_spec gpio_avdd;
	bool has_gpio_avdd;
	int32_t out_min;
	int32_t out_max;
	uint16_t axis_type;
	uint16_t axis;
	bool invert_input;
	bool invert_output;
	bool skip_change_comparator;
	uint16_t calib_cycle;
	uint8_t deadzone_calib_scale_pctg;
	uint16_t curve_exp_pct;
};

struct analog_axis_hires_channel_data {
	int32_t last_raw;
	int32_t last_out;
	float remainder;
	struct analog_axis_hires_calib_state calib_state;
};

struct analog_axis_hires_config {
	const uint32_t poll_period_ms;
	const uint32_t *poll_period_downshift_ms;
	const uint8_t num_downshift_levels;
	const bool has_poll_period_downshift_ms;
	const struct gpio_dt_spec gpio_poll_period_en;
	const bool has_gpio_poll_period_en;
	const struct analog_axis_hires_channel_config *channel_cfg;
	struct analog_axis_hires_channel_data *channel_data;
	struct analog_axis_hires_calibration *calibration;
	const struct analog_axis_hires_calibration *default_calibration;
	struct analog_axis_hires_tuning *tuning;
	const struct analog_axis_hires_tuning *default_tuning;
	const uint8_t num_channels;
};

struct analog_axis_hires_data {
	struct k_sem cal_lock;
	analog_axis_hires_raw_data_t raw_data_cb;
	struct k_timer timer;
	struct k_thread thread;
	struct k_work_delayable downshift_work;
	const struct device *dev;
	uint32_t poll_period_ms;
	uint8_t downshift_level;
	uint8_t resume_level;
	bool use_same_adc_ch_cfg;
	bool axis_active;

	K_KERNEL_STACK_MEMBER(thread_stack,
			      CONFIG_INPUT_ANALOG_AXIS_HIRES_THREAD_STACK_SIZE);

#ifdef CONFIG_PM_DEVICE
	atomic_t suspended;
	struct k_sem wakeup;
#endif
};

int analog_axis_hires_num_axes(const struct device *dev)
{
	const struct analog_axis_hires_config *cfg = dev->config;

	return cfg->num_channels;
}

int analog_axis_hires_calibration_get(const struct device *dev,
				int channel,
				struct analog_axis_hires_calibration *out_cal)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;
	struct analog_axis_hires_calibration *cal = &cfg->calibration[channel];

	if (channel >= cfg->num_channels) {
		return -EINVAL;
	}

	k_sem_take(&data->cal_lock, K_FOREVER);
	memcpy(out_cal, cal, sizeof(struct analog_axis_hires_calibration));
	k_sem_give(&data->cal_lock);

	return 0;
}

void analog_axis_hires_set_raw_data_cb(const struct device *dev, analog_axis_hires_raw_data_t cb)
{
	struct analog_axis_hires_data *data = dev->data;

	k_sem_take(&data->cal_lock, K_FOREVER);
	data->raw_data_cb = cb;
	k_sem_give(&data->cal_lock);
}

int analog_axis_hires_calibration_set(const struct device *dev,
				int channel,
				struct analog_axis_hires_calibration *new_cal)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;
	struct analog_axis_hires_calibration *cal = &cfg->calibration[channel];

	if (channel >= cfg->num_channels) {
		return -EINVAL;
	}

	k_sem_take(&data->cal_lock, K_FOREVER);
	memcpy(cal, new_cal, sizeof(struct analog_axis_hires_calibration));
	/* Mark calibrated so boot auto-calibration does not overwrite loaded/manual values */
	if (cfg->channel_data[channel].calib_state.history != NULL) {
		free(cfg->channel_data[channel].calib_state.history);
		cfg->channel_data[channel].calib_state.history = NULL;
	}
	cfg->channel_data[channel].calib_state.calibrated = true;
	k_sem_give(&data->cal_lock);

	return 0;
}

int analog_axis_hires_tuning_get(const struct device *dev,
				 int channel,
				 struct analog_axis_hires_tuning *out_tuning)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;

	if (channel >= cfg->num_channels || out_tuning == NULL) {
		return -EINVAL;
	}

	k_sem_take(&data->cal_lock, K_FOREVER);
	memcpy(out_tuning, &cfg->tuning[channel], sizeof(struct analog_axis_hires_tuning));
	k_sem_give(&data->cal_lock);

	return 0;
}

static float analog_axis_hires_apply_curve(float t, uint16_t exp_pct);

static void analog_axis_hires_sanitize_points(struct analog_axis_hires_tuning *tune)
{
	int x0 = CLAMP((int)tune->curve_x[0], 5, 85);
	int x1 = CLAMP((int)tune->curve_x[1], x0 + 5, 90);
	int x2 = CLAMP((int)tune->curve_x[2], x1 + 5, 95);

	tune->curve_x[0] = (uint8_t)x0;
	tune->curve_x[1] = (uint8_t)x1;
	tune->curve_x[2] = (uint8_t)x2;
	for (int k = 0; k < ANALOG_AXIS_HIRES_CURVE_POINTS; k++) {
		if (tune->curve_y[k] > 100U) {
			tune->curve_y[k] = 100U;
		}
	}
}

static void analog_axis_hires_sync_exp_points(struct analog_axis_hires_tuning *tune)
{
	static const uint8_t default_x[ANALOG_AXIS_HIRES_CURVE_POINTS] = {25U, 50U, 75U};

	for (int k = 0; k < ANALOG_AXIS_HIRES_CURVE_POINTS; k++) {
		tune->curve_x[k] = default_x[k];
		float y = analog_axis_hires_apply_curve((float)default_x[k] * 0.01f,
							tune->curve_exp_pct);
		int yi = (int)(y * 100.0f + 0.5f);
		tune->curve_y[k] = (uint8_t)CLAMP(yi, 0, 100);
	}
}

int analog_axis_hires_tuning_set(const struct device *dev,
				 int channel,
				 const struct analog_axis_hires_tuning *new_tuning)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;

	if (channel >= cfg->num_channels || new_tuning == NULL) {
		return -EINVAL;
	}

	k_sem_take(&data->cal_lock, K_FOREVER);
	memcpy(&cfg->tuning[channel], new_tuning, sizeof(struct analog_axis_hires_tuning));
	if (cfg->tuning[channel].use_custom_curve) {
		analog_axis_hires_sanitize_points(&cfg->tuning[channel]);
	} else {
		analog_axis_hires_sync_exp_points(&cfg->tuning[channel]);
	}
	cfg->channel_data[channel].remainder = 0.0f;
	k_sem_give(&data->cal_lock);

	return 0;
}

int analog_axis_hires_get_live(const struct device *dev,
			       int channel,
			       int32_t *raw_out,
			       int32_t *val_out)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;

	if (channel >= cfg->num_channels) {
		return -EINVAL;
	}

	k_sem_take(&data->cal_lock, K_FOREVER);
	if (raw_out != NULL) {
		*raw_out = cfg->channel_data[channel].last_raw;
	}
	if (val_out != NULL) {
		*val_out = cfg->channel_data[channel].last_out;
	}
	k_sem_give(&data->cal_lock);

	return 0;
}

static void analog_axis_hires_reset_calib_state(const struct device *dev, bool force);

void analog_axis_hires_recalibrate(const struct device *dev)
{
	struct analog_axis_hires_data *data = dev->data;

	k_sem_take(&data->cal_lock, K_FOREVER);
	analog_axis_hires_reset_calib_state(dev, true);
	k_sem_give(&data->cal_lock);
}

void analog_axis_hires_reset_defaults(const struct device *dev)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;

	k_sem_take(&data->cal_lock, K_FOREVER);
	for (int i = 0; i < cfg->num_channels; i++) {
		cfg->calibration[i] = cfg->default_calibration[i];
		cfg->tuning[i] = cfg->default_tuning[i];
		if (cfg->tuning[i].use_custom_curve) {
			analog_axis_hires_sanitize_points(&cfg->tuning[i]);
		} else {
			analog_axis_hires_sync_exp_points(&cfg->tuning[i]);
		}
		cfg->channel_data[i].remainder = 0.0f;
	}
	analog_axis_hires_reset_calib_state(dev, true);
	k_sem_give(&data->cal_lock);
}

static float analog_axis_hires_apply_curve(float t, uint16_t exp_pct)
{
	if (t <= 0.0f) {
		return 0.0f;
	}
	if (t >= 1.0f) {
		return 1.0f;
	}
	if (exp_pct <= 100U) {
		return t;
	}

	float t2 = t * t;
	if (exp_pct <= 200U) {
		float alpha = (float)(exp_pct - 100U) / 100.0f;
		return t + alpha * (t2 - t);
	}

	float t3 = t2 * t;
	if (exp_pct <= 300U) {
		float alpha = (float)(exp_pct - 200U) / 100.0f;
		return t2 + alpha * (t3 - t2);
	}

	float t4 = t3 * t;
	if (exp_pct >= 400U) {
		return t4;
	}
	float alpha = (float)(exp_pct - 300U) / 100.0f;
	return t3 + alpha * (t4 - t3);
}

/*
 * Smooth monotone cubic Hermite spline (Fritsch-Carlson / PCHIP) through
 * (0, 0), (x1, y1), (x2, y2), (x3, y3), (1, 1) with zero overshoot.
 */
static float analog_axis_hires_apply_custom_curve(float t,
						  const struct analog_axis_hires_tuning *tune)
{
	if (t <= 0.0f) {
		return 0.0f;
	}
	if (t >= 1.0f) {
		return 1.0f;
	}

	float x[5] = {
		0.0f,
		(float)tune->curve_x[0] * 0.01f,
		(float)tune->curve_x[1] * 0.01f,
		(float)tune->curve_x[2] * 0.01f,
		1.0f,
	};
	float y[5] = {
		0.0f,
		(float)tune->curve_y[0] * 0.01f,
		(float)tune->curve_y[1] * 0.01f,
		(float)tune->curve_y[2] * 0.01f,
		1.0f,
	};

	float h[4];
	float d[4];
	for (int k = 0; k < 4; k++) {
		h[k] = x[k + 1] - x[k];
		if (h[k] < 1e-4f) {
			h[k] = 1e-4f;
		}
		d[k] = (y[k + 1] - y[k]) / h[k];
	}

	float m[5];
	m[0] = d[0];
	m[4] = d[3];
	for (int k = 1; k <= 3; k++) {
		if (d[k - 1] * d[k] <= 0.0f) {
			m[k] = 0.0f;
		} else {
			float w1 = 2.0f * h[k] + h[k - 1];
			float w2 = h[k] + 2.0f * h[k - 1];
			m[k] = (w1 + w2) / (w1 / d[k - 1] + w2 / d[k]);
		}
	}

	/* Monotonicity clamp (keeps alpha^2 + beta^2 <= (alpha + beta)^2 <= 9 without sqrtf) */
	for (int k = 0; k < 4; k++) {
		float abs_dk = (d[k] < 0.0f) ? -d[k] : d[k];
		if (abs_dk < 1e-6f) {
			m[k] = 0.0f;
			m[k + 1] = 0.0f;
		} else {
			float alpha = m[k] / d[k];
			float beta = m[k + 1] / d[k];
			if (alpha < 0.0f) {
				alpha = 0.0f;
				m[k] = 0.0f;
			}
			if (beta < 0.0f) {
				beta = 0.0f;
				m[k + 1] = 0.0f;
			}
			float sum = alpha + beta;
			if (sum > 3.0f) {
				float tau = 3.0f / sum;
				m[k] = tau * alpha * d[k];
				m[k + 1] = tau * beta * d[k];
			}
		}
	}

	int seg = 3;
	for (int k = 0; k < 4; k++) {
		if (t <= x[k + 1]) {
			seg = k;
			break;
		}
	}

	float s = (t - x[seg]) / h[seg];
	float s2 = s * s;
	float s3 = s2 * s;
	float val = (2.0f * s3 - 3.0f * s2 + 1.0f) * y[seg] +
		    (s3 - 2.0f * s2 + s) * h[seg] * m[seg] +
		    (-2.0f * s3 + 3.0f * s2) * y[seg + 1] +
		    (s3 - s2) * h[seg] * m[seg + 1];

	if (val < 0.0f) {
		return 0.0f;
	}
	if (val > 1.0f) {
		return 1.0f;
	}
	return val;
}

static int32_t analog_axis_hires_out_curved(const struct device *dev,
					    int channel,
					    int32_t raw_val,
					    bool *outside_deadzone)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	const struct analog_axis_hires_tuning *tune = &cfg->tuning[channel];
	struct analog_axis_hires_channel_data *axis_data = &cfg->channel_data[channel];
	struct analog_axis_hires_calibration *cal = &cfg->calibration[channel];

	float in_mid = (float)(cal->in_min + cal->in_max) * 0.5f;
	float half_in = ((float)(cal->in_max - cal->in_min) * 0.5f) - (float)cal->in_deadzone;
	float delta = (float)raw_val - in_mid;
	float abs_delta = (delta < 0.0f) ? -delta : delta;
	int32_t out_mid = DIV_ROUND_CLOSEST(tune->out_max + tune->out_min, 2);

	if (half_in <= 0.0f || abs_delta < (float)cal->in_deadzone) {
		axis_data->remainder = 0.0f;
		*outside_deadzone = false;
		return out_mid;
	}

	*outside_deadzone = true;

	float sign = (delta < 0.0f) ? -1.0f : 1.0f;
	float t = (abs_delta - (float)cal->in_deadzone) / half_in;
	float curved = tune->use_custom_curve
		? analog_axis_hires_apply_custom_curve(t, tune)
		: analog_axis_hires_apply_curve(t, tune->curve_exp_pct);
	float half_out = (float)(tune->out_max - tune->out_min) * 0.5f;

	/* Accumulate fractional sub-pixel remainder so gentle deflection stays smooth */
	float acc = (sign * curved * half_out) + axis_data->remainder;
	int32_t step = (int32_t)acc;
	axis_data->remainder = acc - (float)step;

	return out_mid + step;
}

static int32_t analog_axis_hires_out_deadzone(const struct device *dev,
					int channel,
					int32_t raw_val)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	const struct analog_axis_hires_tuning *tune = &cfg->tuning[channel];
	struct analog_axis_hires_calibration *cal = &cfg->calibration[channel];

	int32_t in_range = cal->in_max - cal->in_min;
	int32_t out_range = tune->out_max - tune->out_min;
	int32_t in_mid = DIV_ROUND_CLOSEST(cal->in_min + cal->in_max, 2);
	int32_t in_min = cal->in_min;

	if (abs(raw_val - in_mid) < cal->in_deadzone) {
		return DIV_ROUND_CLOSEST(tune->out_max + tune->out_min, 2);
	}

	in_range -= cal->in_deadzone * 2;
	in_min += cal->in_deadzone;
	if (raw_val < in_mid) {
		raw_val += cal->in_deadzone;
	} else {
		raw_val -= cal->in_deadzone;
	}

	int32_t val = raw_val - in_min;
	float in = (double)val / (double)in_range;
	int32_t out = in * out_range;
	// LOG_DBG("%d / %d >> %d / %d", val, in_range, out, out_range);
	return out + tune->out_min;
}

static int32_t analog_axis_hires_out_linear(const struct device *dev,
				      int channel,
				      int32_t raw_val)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	const struct analog_axis_hires_tuning *tune = &cfg->tuning[channel];
	struct analog_axis_hires_calibration *cal = &cfg->calibration[channel];

	int32_t in_range = cal->in_max - cal->in_min;
	int32_t out_range = tune->out_max - tune->out_min;

	int32_t val = raw_val - cal->in_min;
	float in = (double)val / (double)in_range;
	int32_t out = in * out_range;
	// LOG_DBG("%d / %d >> %d / %d", val, in_range, out, out_range);
	return out + tune->out_min;
}

static void analog_axis_hires_loop(const struct device *dev)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;
	int32_t bufs[cfg->num_channels];
	memset(bufs, 0, sizeof(bufs));
	int32_t out;
	struct adc_sequence sequence = {
		.buffer = bufs,
		.buffer_size = sizeof(bufs),
	};
	const struct analog_axis_hires_channel_config *axis_cfg_0 = &cfg->channel_cfg[0];
	int err;
	int i;

	if (data->use_same_adc_ch_cfg && !axis_cfg_0->has_gpio_avdd) {
		adc_sequence_init_dt(&axis_cfg_0->adc, &sequence);

		for (i = 0; i < cfg->num_channels; i++) {
			const struct analog_axis_hires_channel_config *axis_cfg = &cfg->channel_cfg[i];
			sequence.channels |= BIT(axis_cfg->adc.channel_id);
		}

		if (axis_cfg_0->adc.resolution <= 16) {
			int16_t bufs16[cfg->num_channels];
			memset(bufs16, 0, sizeof(bufs16));
			sequence.buffer = bufs16;
			sequence.buffer_size = sizeof(bufs16);

			err = adc_read(axis_cfg_0->adc.dev, &sequence);
			if (err < 0) {
				LOG_ERR("Could not read (%d)", err);
				return;
			}
			for (i = 0; i < cfg->num_channels; i++) {
				bufs[i] = bufs16[i];
			}
		} else {
			err = adc_read(axis_cfg_0->adc.dev, &sequence);
			if (err < 0) {
				LOG_ERR("Could not read (%d)", err);
				return;
			}
		}
	}
	else { // has_gpio_avdd || !use_same_adc_ch_cfg
		for (i = 0; i < cfg->num_channels; i++) {
			const struct analog_axis_hires_channel_config *axis_cfg = &cfg->channel_cfg[i];

			// LOG_DBG("c: %d has_gpio_avdd: %s", i, axis_cfg->has_gpio_avdd ? "yes" : "no");
			if (axis_cfg->has_gpio_avdd) {
				gpio_pin_set_dt(&axis_cfg->gpio_avdd, 1);
				// k_usleep(150);
			}

			if (!data->use_same_adc_ch_cfg) {
				err = adc_channel_setup_dt(&axis_cfg->adc);
				if (err < 0) {
					LOG_ERR("Could not setup channel #%d (%d)", i, err);
					if (axis_cfg->has_gpio_avdd) {
						gpio_pin_set_dt(&axis_cfg->gpio_avdd, 0);
					}
					return;
				}
			}

			sequence.channels = BIT(axis_cfg->adc.channel_id);
			adc_sequence_init_dt(&axis_cfg->adc, &sequence);

			if (axis_cfg->adc.resolution <= 16) {
				int16_t sample16 = 0;
				sequence.buffer = &sample16;
				sequence.buffer_size = sizeof(sample16);

				err = adc_read(axis_cfg->adc.dev, &sequence);
				if (err < 0) {
					LOG_ERR("Could not read channel %d (%d)", i, err);
					if (axis_cfg->has_gpio_avdd) {
						gpio_pin_set_dt(&axis_cfg->gpio_avdd, 0);
					}
					return;
				}
				bufs[i] = sample16;
			} else {
				bufs[i] = 0;
				sequence.buffer = &bufs[i];
				sequence.buffer_size = sizeof(bufs[i]);

				err = adc_read(axis_cfg->adc.dev, &sequence);
				if (err < 0) {
					LOG_ERR("Could not read channel %d (%d)", i, err);
					if (axis_cfg->has_gpio_avdd) {
						gpio_pin_set_dt(&axis_cfg->gpio_avdd, 0);
					}
					return;
				}
			}

			if (axis_cfg->has_gpio_avdd) {
				gpio_pin_set_dt(&axis_cfg->gpio_avdd, 0);
			}
		}
	}

	k_sem_take(&data->cal_lock, K_FOREVER);

	int32_t report_cache[cfg->num_channels * 2];
	uint8_t report_count = 0;

	for (i = 0; i < cfg->num_channels; i++) {
		const struct analog_axis_hires_channel_config *axis_cfg = &cfg->channel_cfg[i];
		const struct analog_axis_hires_tuning *tune = &cfg->tuning[i];
		struct analog_axis_hires_channel_data *axis_data = &cfg->channel_data[i];
		struct analog_axis_hires_calibration *cal = &cfg->calibration[i];
		int32_t raw_val = bufs[i];

		if (axis_cfg->invert_input) {
			raw_val *= -1;
		}
		axis_data->last_raw = raw_val;

		if (data->raw_data_cb != NULL) {
			data->raw_data_cb(dev, i, raw_val);
		}

		// LOG_DBG("%s: ch %d: raw_val: %d", dev->name, i, raw_val);

		if (axis_cfg->calib_cycle > 0) {
			struct analog_axis_hires_calib_state *calib_state = &axis_data->calib_state;

			if (!calib_state->calibrated) {
				if (calib_state->history == NULL && axis_cfg->calib_cycle > 0) {
					calib_state->history = malloc(axis_cfg->calib_cycle * sizeof(int32_t));
					if (calib_state->history) {
						memset(calib_state->history, 0, axis_cfg->calib_cycle * sizeof(int32_t));
						calib_state->history_filled = 0;
						calib_state->history_idx = 0;
					} else {
						LOG_ERR("Failed to allocate calib history for ch %d", i);
					}
				}

				if (calib_state->history) {
					calib_state->history[calib_state->history_idx] = raw_val;
					calib_state->history_idx = (calib_state->history_idx + 1) % axis_cfg->calib_cycle;
					calib_state->history_filled = MIN(calib_state->history_filled + 1, axis_cfg->calib_cycle);

					calib_state->min = MIN(calib_state->min, raw_val);
					calib_state->max = MAX(calib_state->max, raw_val);

					calib_state->calib_cnt++;

					LOG_DBG("ch %d calib: %d/%d val:%d min:%d max:%d", i,
						calib_state->calib_cnt, axis_cfg->calib_cycle,
						raw_val, calib_state->min, calib_state->max);

					if (calib_state->calib_cnt >= axis_cfg->calib_cycle) {
						int64_t weighted_sum = 0;
						for (uint8_t j = 0; j < calib_state->history_filled; j++) {
							weighted_sum += (int64_t)calib_state->history[j] * (j + 1);
						}
						int64_t avg = weighted_sum /
							      ((int64_t)calib_state->history_filled *
							       (calib_state->history_filled + 1) / 2);
						int32_t dt_range = cal->in_max - cal->in_min;
						int32_t dt_half_range = dt_range / 2;

						cal->in_min = (int32_t)(avg - dt_half_range);
						cal->in_max = (int32_t)(avg + dt_half_range);

						if (axis_cfg->deadzone_calib_scale_pctg > 0) {
							int32_t calib_range = calib_state->max - calib_state->min;
							uint32_t deadzone = (calib_range * axis_cfg->deadzone_calib_scale_pctg) / 100;
							cal->in_deadzone = deadzone;
						}

						LOG_INF("ch %d calibrated: avg:%lld dt_range:%d deadzone:%d min:%d max:%d",
							i, avg, dt_range, cal->in_deadzone, cal->in_min, cal->in_max);

						free(calib_state->history);
						calib_state->history = NULL;

						calib_state->calibrated = true;
					}
				}
				continue;
			}
		}

		// /* keep for debugging */
		// struct analog_axis_hires_calib_state *calib_state = &axis_data->calib_state;
		// LOG_DBG("ch %d deadzone:%d min:%d max:%d calibrateed:%d",
		// 	i, cal->in_deadzone, cal->in_min, cal->in_max, calib_state->calib_cnt);

		bool outside_deadzone = false;
		if (tune->use_custom_curve || tune->curve_exp_pct > 100U) {
			out = analog_axis_hires_out_curved(dev, i, raw_val, &outside_deadzone);
		} else if (cal->in_deadzone > 0) {
			out = analog_axis_hires_out_deadzone(dev, i, raw_val);
		} else {
			out = analog_axis_hires_out_linear(dev, i, raw_val);
		}

		out = CLAMP(out, tune->out_min, tune->out_max);
		// LOG_DBG("%s: ch %d: out: %d clamp min: %d max: %d", dev->name, i, 
		// 	out, tune->out_min, tune->out_max);

		if (tune->invert_output) {
			out = tune->out_min + tune->out_max - out;
		}

		if (axis_cfg->skip_change_comparator) {
			if (out != 0) {
				report_cache[report_count * 2] = i;
				report_cache[report_count * 2 + 1] = out;
				report_count++;
				LOG_DBG("%s: ch %d: out: %d raw: %d", dev->name, i, out, raw_val);
			}
		}
		else {
			// LOG_DBG("%s: ch %d: out: %d %d", dev->name, i, out, axis_data->last_out);
			if (axis_data->last_out != out) {
				report_cache[report_count * 2] = i;
				report_cache[report_count * 2 + 1] = out;
				report_count++;
				LOG_DBG("%s: ch %d: out: %d (changed) raw: %d", dev->name, i, out, raw_val);
			}
		}
		if (axis_data->last_out != out || outside_deadzone) {
			data->axis_active = true;
		}
		axis_data->last_out = out;
	}

	for (i = 0; i < report_count; i++) {
		uint8_t ch = report_cache[i * 2];
		int32_t val = report_cache[i * 2 + 1];
		const struct analog_axis_hires_channel_config *axis_cfg = &cfg->channel_cfg[ch];
		bool sync = (i == report_count - 1);
		input_report(dev, axis_cfg->axis_type, axis_cfg->axis, val, sync, K_FOREVER);
	}

	k_sem_give(&data->cal_lock);
}

void analog_axis_hires_suspend(const struct device *dev)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;

#ifdef CONFIG_PM_DEVICE
	atomic_set(&data->suspended, 1);
#endif

	k_timer_stop(&data->timer);
	k_work_cancel_delayable(&data->downshift_work);

	if (cfg->has_gpio_poll_period_en) {
		gpio_pin_set_dt(&cfg->gpio_poll_period_en, 0);
	}
}

static void analog_axis_hires_set_poll_level(const struct device *dev, uint8_t lvl)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;

	data->poll_period_ms = cfg->has_poll_period_downshift_ms ?
		cfg->poll_period_downshift_ms[lvl * 2] : cfg->poll_period_ms;
	data->downshift_level = lvl;
	k_timer_start(&data->timer,
					K_MSEC(data->poll_period_ms), K_MSEC(data->poll_period_ms));

#ifdef CONFIG_PM_DEVICE
	if (atomic_get(&data->suspended) == 1) {
		atomic_set(&data->suspended, 0);
		k_sem_give(&data->wakeup);
	}
#endif
}

void analog_axis_hires_resume(const struct device *dev)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;
	if (data->downshift_level > data->resume_level) {
		analog_axis_hires_set_poll_level(dev, data->resume_level);
		LOG_INF("Resume to level %d, poll per %d ms",
			data->downshift_level, data->poll_period_ms);
	}

	if (cfg->has_gpio_poll_period_en) {
		gpio_pin_set_dt(&cfg->gpio_poll_period_en, 1);
	}
}

static void analog_axis_hires_thread(void *arg1, void *arg2, void *arg3)
{
	const struct device *dev = arg1;
	const struct analog_axis_hires_config *cfg = dev->config;
	struct analog_axis_hires_data *data = dev->data;
	int err;
	int i;

	LOG_INF("Analog-axis-hires thread started");

	LOG_INF("Checking if all channels use same ADC");
	struct adc_dt_spec first_adc_spec = cfg->channel_cfg[0].adc;
	struct adc_channel_cfg first_adc_ch_cfg = first_adc_spec.channel_cfg;
	const struct device *first_adc_dev = cfg->channel_cfg[0].adc.dev;
	bool same_adc = true;
	for (i = 1; i < cfg->num_channels; i++) {
		const struct analog_axis_hires_channel_config *axis_cfg = &cfg->channel_cfg[i];
		if (axis_cfg->adc.dev != first_adc_dev) {
			same_adc = false;
			break;
		} else {
			struct adc_dt_spec adc_spec = axis_cfg->adc;
			struct adc_channel_cfg adc_ch_cfg = adc_spec.channel_cfg;
			same_adc &= same_adc && adc_ch_cfg.gain == first_adc_ch_cfg.gain;
			same_adc &= same_adc && adc_ch_cfg.reference == first_adc_ch_cfg.reference;
			same_adc &= same_adc && adc_ch_cfg.acquisition_time == first_adc_ch_cfg.acquisition_time;
			same_adc &= same_adc && adc_ch_cfg.differential == first_adc_ch_cfg.differential;
			#ifdef CONFIG_ADC_CONFIGURABLE_INPUTS
			same_adc &= same_adc && adc_ch_cfg.input_positive == first_adc_ch_cfg.input_positive;
			same_adc &= same_adc && adc_ch_cfg.input_negative == first_adc_ch_cfg.input_negative;
			#endif
			#ifdef CONFIG_ADC_CONFIGURABLE_EXCITATION_CURRENT_SOURCE_PIN
			same_adc &= same_adc && adc_ch_cfg.current_source_pin_set == first_adc_ch_cfg.current_source_pin_set;
			same_adc &= same_adc && adc_ch_cfg.current_source_pin[0] == first_adc_ch_cfg.current_source_pin[0];
			same_adc &= same_adc && adc_ch_cfg.current_source_pin[1] == first_adc_ch_cfg.current_source_pin[1];
			#endif
			#ifdef CONFIG_ADC_CONFIGURABLE_VBIAS_PIN
			same_adc &= same_adc && adc_ch_cfg.vbias_pins == first_adc_ch_cfg.vbias_pins;
			#endif
			if (!same_adc) break;
		}
	}
	LOG_INF("All channels use same ADC: %s", same_adc ? "yes" : "no");
	data->use_same_adc_ch_cfg = same_adc;

	for (i = 0; i < cfg->num_channels; i++) {
		const struct analog_axis_hires_channel_config *axis_cfg = &cfg->channel_cfg[i];
		LOG_INF("Setting up channel %d, ADC channel %d", i, axis_cfg->adc.channel_id);

		// LOG_INF("avdd-gpios: port=%p pin=%u dt_flags=%u",
		// 	axis_cfg->gpio_avdd.port,
		// 	axis_cfg->gpio_avdd.pin,
		// 	axis_cfg->gpio_avdd.dt_flags);

		if (axis_cfg->has_gpio_avdd) {
			/* Check if AVDD GPIO is defined in device tree */
			if (!device_is_ready(axis_cfg->gpio_avdd.port)) {
				LOG_ERR("AVDD GPIO not ready on channel %d", i);
				return;
			}

			err = gpio_pin_configure_dt(&axis_cfg->gpio_avdd, GPIO_OUTPUT_INACTIVE);
			if (err != 0) {
				LOG_ERR("Setup AVDD GPIO config failed on channel %d (%d)", i, err);
				return;
			}
		}

		if (!adc_is_ready_dt(&axis_cfg->adc)) {
			LOG_ERR("ADC controller device not ready on channel #%d", i);
			return;
		}

		err = adc_channel_setup_dt(&axis_cfg->adc);
		if (err < 0) {
			LOG_ERR("Could not setup channel #%d (%d)", i, err);
			return;
		}
		LOG_INF("Channel %d setup done", i);
	}

	LOG_INF("All channels setup complete, entering poll loop");

	if (cfg->has_gpio_poll_period_en) {
		gpio_pin_set_dt(&cfg->gpio_poll_period_en, 1);
		LOG_INF("poll-period-en-gpios enabled");
	}

	while (true) {
#ifdef CONFIG_PM_DEVICE
		if (atomic_get(&data->suspended) == 1) {
			k_sem_take(&data->wakeup, K_FOREVER);
		}
#endif

		analog_axis_hires_loop(dev);

		if (cfg->has_poll_period_downshift_ms && data->poll_period_ms > 0) {
			bool calibrating = false;
			for (i = 0; i < cfg->num_channels; i++) {
				struct analog_axis_hires_channel_data *axis_data = &cfg->channel_data[i];
				if (!axis_data->calib_state.calibrated) {
					calibrating = true;
					break;
				}
			}

			if (data->axis_active || calibrating) {
				data->axis_active = false;
				k_work_cancel_delayable(&data->downshift_work);
				if (data->downshift_level > 0) {
					analog_axis_hires_set_poll_level(dev, 0);
					LOG_INF("Upshift to level %d, poll per %d ms", data->downshift_level, data->poll_period_ms);
				}
			} else if (data->downshift_level < cfg->num_downshift_levels) {
				uint8_t level = data->downshift_level;
				uint32_t downshift_time = cfg->poll_period_downshift_ms[level * 2 + 1];
				// LOG_DBG("Schedule downshift: level=%d time=%dms", level, downshift_time);
				k_work_schedule_for_queue(&k_sys_work_q, &data->downshift_work, K_MSEC(downshift_time));
			}
		}

		k_timer_status_sync(&data->timer);
	}
}

static void analog_axis_hires_downshift_work(struct k_work *work)
{
	struct analog_axis_hires_data *data = CONTAINER_OF(work, struct analog_axis_hires_data, downshift_work.work);
	const struct analog_axis_hires_config *cfg = data->dev->config;

	if (!cfg->has_poll_period_downshift_ms) {
		return;
	}

#ifdef CONFIG_PM_DEVICE
	if (atomic_get(&data->suspended) == 1) {
		return;
	}
#endif

	if (data->downshift_level >= cfg->num_downshift_levels) {
		LOG_DBG("Already at max level %d", data->downshift_level);
		return;
	}

	uint8_t next_level = data->downshift_level + 1;

	uint32_t new_period = data->poll_period_ms;
	const uint32_t *downshift = cfg->poll_period_downshift_ms;
	
	// LOG_DBG("Downshift work: downshift_level=%d next_level=%d num_levels=%d",
	// 	data->downshift_level, next_level, cfg->num_downshift_levels);
	for (uint8_t i = 0; i < next_level && i < cfg->num_downshift_levels; i++) {
		new_period = downshift[i * 2 + 2];
		// LOG_DBG("  i=%d idx=%d period=%d", i, i*2+2, new_period);
	}

	data->poll_period_ms = new_period;
	data->downshift_level = next_level;

	if (new_period < 1) {
		LOG_INF("Downshift to level %d, polling suspended", next_level);
		analog_axis_hires_suspend(data->dev);
	} else {
		LOG_INF("Downshift to level %d, poll per %d ms", next_level, new_period);
		k_timer_start(&data->timer, K_MSEC(new_period), K_MSEC(new_period));
	}
}

static void analog_axis_hires_reset_calib_state(const struct device *dev, bool force)
{
	const struct analog_axis_hires_config *cfg = dev->config;
	int i;

	for (i = 0; i < cfg->num_channels; i++) {
		struct analog_axis_hires_channel_data *axis_data = &cfg->channel_data[i];
		struct analog_axis_hires_calib_state *calib_state = &axis_data->calib_state;

		if (calib_state->calibrated || force) {
			if (calib_state->history != NULL) {
				free(calib_state->history);
			}
			calib_state->calibrated = false;
			calib_state->calib_cnt = 0;
			calib_state->min = INT32_MAX;
			calib_state->max = INT32_MIN;
			calib_state->history = NULL;
			calib_state->history_idx = 0;
			calib_state->history_filled = 0;
			// LOG_INF("ch %d reset calib state", i);
		}
	}
}

static int analog_axis_hires_init(const struct device *dev)
{
	struct analog_axis_hires_data *data = dev->data;
	const struct analog_axis_hires_config *cfg = dev->config;

	LOG_INF("analog_axis_hires_init: START");

	k_sem_init(&data->cal_lock, 1, 1);
	k_timer_init(&data->timer, NULL, NULL);
	k_work_init_delayable(&data->downshift_work, analog_axis_hires_downshift_work);
	data->dev = dev;

	data->poll_period_ms = cfg->has_poll_period_downshift_ms ?
		cfg->poll_period_downshift_ms[0] : cfg->poll_period_ms;
	data->downshift_level = 0;
	data->axis_active = false;

	if (cfg->has_poll_period_downshift_ms) {
		for (int i = cfg->num_downshift_levels; i > 0; i--) {
			if (cfg->poll_period_downshift_ms[i * 2] > 0) {
				data->resume_level = i;
				break;
			}
		}
	} else {
		data->resume_level = 0;
	}

	if (cfg->has_gpio_poll_period_en) {
		if (!cfg->has_poll_period_downshift_ms) {
			LOG_ERR("poll-period-en-gpios requires poll-period-downshift-ms");
			return -1;
		}

		// LOG_INF("poll-period-en-gpios: has_gpio=%d port=%p pin=%u dt_flags=%u",
		// 		cfg->has_gpio_poll_period_en, 
		// 		cfg->gpio_poll_period_en.port,
		// 		cfg->gpio_poll_period_en.pin,
		// 		cfg->gpio_poll_period_en.dt_flags);

		if (!device_is_ready(cfg->gpio_poll_period_en.port)) {
			LOG_ERR("poll-period-en-gpios GPIO not ready");
			return -EIO;
		}

		int err = gpio_pin_configure_dt(&cfg->gpio_poll_period_en, GPIO_OUTPUT_INACTIVE);
		if (err != 0) {
			LOG_ERR("Setup poll-period-en-gpios GPIO failed (%d)", err);
			return err;
		}
	}

	for (int i = 0; i < cfg->num_channels; i++) {
		if (cfg->tuning[i].use_custom_curve) {
			analog_axis_hires_sanitize_points(&cfg->tuning[i]);
		} else {
			analog_axis_hires_sync_exp_points(&cfg->tuning[i]);
		}
	}

	analog_axis_hires_reset_calib_state(dev, true);

#ifdef CONFIG_PM_DEVICE
	k_sem_init(&data->wakeup, 0, 1);
#endif

	k_tid_t tid = k_thread_create(&data->thread, data->thread_stack,
			      K_KERNEL_STACK_SIZEOF(data->thread_stack),
			      analog_axis_hires_thread, (void *)dev, NULL, NULL,
			      CONFIG_INPUT_ANALOG_AXIS_HIRES_THREAD_PRIORITY,
			      0, K_NO_WAIT);
	if (!tid) {
		LOG_ERR("thread creation failed");
		return -ENODEV;
	}

	LOG_INF("Thread created successfully, name=%s", dev->name);
	k_thread_name_set(&data->thread, dev->name);

#ifndef CONFIG_PM_DEVICE_RUNTIME
	LOG_INF("Starting timer with period %d ms", data->poll_period_ms);
	k_timer_start(&data->timer,
		      K_MSEC(data->poll_period_ms), K_MSEC(data->poll_period_ms));
#else
	int ret;

	atomic_set(&data->suspended, 1);

	pm_device_init_suspended(dev);
	ret = pm_device_runtime_enable(dev);
	if (ret < 0) {
		LOG_ERR("Failed to enable runtime power management");
		return ret;
	}
#endif

	LOG_INF("Analog-axis-hires Initialised");

	return 0;
}

static int analog_axis_hires_attr_set(const struct device *dev, enum sensor_channel chan,
                            					enum sensor_attribute attr, 
																			const struct sensor_value *val) {
    int err = 0;

    if (unlikely(chan != SENSOR_CHAN_ALL)) {
        return -ENOTSUP;
    }

    switch ((uint32_t)attr) {
		case ANALOG_AXIS_HIRES_ATTR_RESUME:
        analog_axis_hires_resume(dev);
        break;

    default:
        LOG_ERR("Unknown attribute");
        err = -ENOTSUP;
    }

    return err;
}

static const struct sensor_driver_api analog_axis_hires_driver_api = {
    .attr_set = analog_axis_hires_attr_set,
};

#ifdef CONFIG_PM_DEVICE

static int analog_axis_hires_pm_action(const struct device *dev,
				 enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		analog_axis_hires_suspend(dev);
		break;
	case PM_DEVICE_ACTION_RESUME:
		analog_axis_hires_resume(dev);
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

#define ANALOG_AXIS_CHANNEL_CFG_DEF(node_id) \
	{ \
		.adc = ADC_DT_SPEC_GET(node_id), \
		.gpio_avdd = GPIO_DT_SPEC_GET_OR(node_id, avdd_gpios, {0}), \
		.has_gpio_avdd = DT_PROP_HAS_IDX(node_id, avdd_gpios, 0), \
		.out_min = (int32_t)DT_PROP(node_id, out_min), \
		.out_max = (int32_t)DT_PROP(node_id, out_max), \
		.axis_type = DT_PROP(node_id, zephyr_axis_type), \
		.axis = DT_PROP(node_id, zephyr_axis), \
		.invert_input = DT_PROP(node_id, invert_input), \
		.invert_output = DT_PROP(node_id, invert_output), \
		.skip_change_comparator = DT_PROP(node_id, skip_change_comparator), \
		.calib_cycle = DT_PROP_OR(node_id, in_calib_cycle, 0), \
		.deadzone_calib_scale_pctg = DT_PROP_OR(node_id, in_deadzone_calib_scale_pctg, 0), \
		.curve_exp_pct = DT_PROP_OR(node_id, curve_exp_pct, 100), \
	}

#define ANALOG_AXIS_CHANNEL_CAL_DEF(node_id) \
	{ \
		.in_min = (int32_t)DT_PROP(node_id, in_min), \
		.in_max = (int32_t)DT_PROP(node_id, in_max), \
		.in_deadzone = (int32_t)DT_PROP(node_id, in_deadzone), \
	}

#define ANALOG_AXIS_CURVE_X_DEF(node_id) \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, curve_points), \
		({ (uint8_t)DT_PROP_BY_IDX(node_id, curve_points, 0), \
		   (uint8_t)DT_PROP_BY_IDX(node_id, curve_points, 2), \
		   (uint8_t)DT_PROP_BY_IDX(node_id, curve_points, 4) }), \
		({ 25U, 50U, 75U }))

#define ANALOG_AXIS_CURVE_Y_DEF(node_id) \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, curve_points), \
		({ (uint8_t)DT_PROP_BY_IDX(node_id, curve_points, 1), \
		   (uint8_t)DT_PROP_BY_IDX(node_id, curve_points, 3), \
		   (uint8_t)DT_PROP_BY_IDX(node_id, curve_points, 5) }), \
		({ 25U, 50U, 75U }))

#define ANALOG_AXIS_CHANNEL_TUNE_DEF(node_id) \
	{ \
		.out_min = (int32_t)DT_PROP(node_id, out_min), \
		.out_max = (int32_t)DT_PROP(node_id, out_max), \
		.curve_exp_pct = DT_PROP_OR(node_id, curve_exp_pct, 100), \
		.invert_output = DT_PROP(node_id, invert_output), \
		.use_custom_curve = DT_NODE_HAS_PROP(node_id, curve_points), \
		.curve_x = ANALOG_AXIS_CURVE_X_DEF(node_id), \
		.curve_y = ANALOG_AXIS_CURVE_Y_DEF(node_id), \
	}

#define ANALOG_AXIS_INIT(inst)									\
	static const struct analog_axis_hires_channel_config analog_axis_hires_channel_cfg_##inst[] = {	\
		DT_INST_FOREACH_CHILD_STATUS_OKAY_SEP(inst, ANALOG_AXIS_CHANNEL_CFG_DEF, (,))	\
	};											\
												\
	static struct analog_axis_hires_channel_data							\
		analog_axis_hires_channel_data_##inst[ARRAY_SIZE(analog_axis_hires_channel_cfg_##inst)];	\
												\
	static const struct analog_axis_hires_calibration						\
		analog_axis_hires_default_cal_##inst[ARRAY_SIZE(analog_axis_hires_channel_cfg_##inst)] = {	\
			DT_INST_FOREACH_CHILD_STATUS_OKAY_SEP(					\
				inst, ANALOG_AXIS_CHANNEL_CAL_DEF, (,))				\
		};										\
												\
	static struct analog_axis_hires_calibration							\
		analog_axis_hires_calibration_##inst[ARRAY_SIZE(analog_axis_hires_channel_cfg_##inst)] = {	\
			DT_INST_FOREACH_CHILD_STATUS_OKAY_SEP(					\
				inst, ANALOG_AXIS_CHANNEL_CAL_DEF, (,))				\
		};										\
												\
	static const struct analog_axis_hires_tuning							\
		analog_axis_hires_default_tuning_##inst[ARRAY_SIZE(analog_axis_hires_channel_cfg_##inst)] = { \
			DT_INST_FOREACH_CHILD_STATUS_OKAY_SEP(					\
				inst, ANALOG_AXIS_CHANNEL_TUNE_DEF, (,))			\
		};										\
												\
	static struct analog_axis_hires_tuning								\
		analog_axis_hires_tuning_##inst[ARRAY_SIZE(analog_axis_hires_channel_cfg_##inst)] = {	\
			DT_INST_FOREACH_CHILD_STATUS_OKAY_SEP(					\
				inst, ANALOG_AXIS_CHANNEL_TUNE_DEF, (,))			\
		};										\
												\
	static const uint32_t analog_axis_hires_downshift_##inst[] =			\
		DT_INST_PROP_OR(inst, poll_period_downshift_ms, {});				\
												\
	static const struct analog_axis_hires_config analog_axis_hires_cfg_##inst = {			\
		.poll_period_ms = DT_INST_PROP(inst, poll_period_ms),				\
		.poll_period_downshift_ms = analog_axis_hires_downshift_##inst,			\
		.num_downshift_levels = (ARRAY_SIZE(analog_axis_hires_downshift_##inst) > 1) ?		\
			(ARRAY_SIZE(analog_axis_hires_downshift_##inst) - 1) / 2 : 0,			\
		.has_poll_period_downshift_ms = (ARRAY_SIZE(analog_axis_hires_downshift_##inst) > 0),	\
		.gpio_poll_period_en = GPIO_DT_SPEC_INST_GET_OR(inst, poll_period_en_gpios, {0}),		\
		.has_gpio_poll_period_en = DT_INST_PROP_HAS_IDX(inst, poll_period_en_gpios, 0),		\
		.channel_cfg = analog_axis_hires_channel_cfg_##inst,					\
		.channel_data = analog_axis_hires_channel_data_##inst,					\
		.calibration = analog_axis_hires_calibration_##inst,					\
		.default_calibration = analog_axis_hires_default_cal_##inst,				\
		.tuning = analog_axis_hires_tuning_##inst,						\
		.default_tuning = analog_axis_hires_default_tuning_##inst,				\
		.num_channels = ARRAY_SIZE(analog_axis_hires_channel_cfg_##inst),			\
	};											\
												\
	static struct analog_axis_hires_data analog_axis_hires_data_##inst;					\
												\
	PM_DEVICE_DT_INST_DEFINE(inst, analog_axis_hires_pm_action);					\
												\
	DEVICE_DT_INST_DEFINE(inst, analog_axis_hires_init, PM_DEVICE_DT_INST_GET(inst),		\
			      &analog_axis_hires_data_##inst, &analog_axis_hires_cfg_##inst,		\
			      POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY, &analog_axis_hires_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ANALOG_AXIS_INIT)
