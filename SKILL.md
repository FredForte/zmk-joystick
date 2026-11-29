---
name: zmk-joystick
description: Inspect, install, and validate 2-axis analog joystick support (unibody, split-central, split-peripheral, or split-dual) in any ZMK Firmware nice!nano v2 user-config repository with automatic pin-collision detection and the zero-fork 1-minute SAADC battery fix.
---

# ZMK Joystick Installer Skill

Use this skill whenever a user wants to add a 2-axis analog joystick (thumbstick) to an existing ZMK Firmware configuration repository (unibody or split keyboard) using [`FredForte/zmk-joystick`](https://github.com/FredForte/zmk-joystick).

## Choosing a Driver (`--driver hires` vs `--driver analog-input`)

Always present both driver options to the user before running `apply` (they are also returned in `inspect --json` under `driver_options`):

| Driver (`--driver`) | Best For | Key Differences |
| :--- | :--- | :--- |
| **`hires`** *(recommended for wireless)* | Wireless / battery builds & easiest first setup | Bundled right inside `FredForte/zmk-joystick` (patched for 16-bit nRF52840 SAADC + signed `invert-output`). Adds **boot auto-calibration** (`in-calib-cycle`), **dynamic poll downshift** (`10 ms -> 30 ms -> 100 ms`), optional GPIO power gating, and **no external `badjeff` remote** in `west.yml`. |
| **`analog-input`** | Wired/USB builds or explicit millivolt tuning | Uses external `badjeff/zmk-analog-input-driver`. Simple millivolt parameters (`mv-mid`, `mv-min-max`, `mv-deadzone`, `scale-divisor`) with minimal DTS, but polls at a constant rate (`100 Hz`) and requires manual center calibration. |

## What This Module Provides

- **Composable Add-On Shields** (no `kscan` or `keymap` conflicts):
  - **Unibody / Split Central:** `zmk_joystick_hires_addon` (`--driver hires`) or `zmk_joystick_addon` (`--driver analog-input`) → `&joystick_listener`.
  - **Split Peripheral:** `zmk_joystick_hires_peripheral` or `zmk_joystick_peripheral` on peripheral + shared `zmk_joystick_central` on central (`zmk,input-split` → `&joystick_split_listener`).
  - **Dual-joystick split (`--mode split-dual`):** stack the central add-on + `zmk_joystick_central` on central and the peripheral shield on peripheral for 1 stick per half (`--second-role scroll|precision|cursor`).
  - **Standalone shields:** `zmk_joystick` (`analog-input`) and `zmk_joystick_hires` (`hires`), both with `SW` tap-click / hold-scroll behavior.
- **Zero-Fork 1-Minute SAADC Fix (`zmk,battery-nrf-vddh-no-os`)**: Replaces ZMK's stock `nice!nano v2` `vbatt` sensor (`oversampling = 4`) with an oversampling-free VDDH driver on SAADC slot 1 (`AIN1`) so the joystick never freezes at 60 seconds and Bluetooth battery % reporting stays enabled.
- **Optional Layer-Based Scroll Mode**: Uses ZMK Input Processors (`&zip_xy_to_scroll_mapper`, `&zip_scroll_scaler 1 128`, `&zip_scroll_transform INPUT_TRANSFORM_Y_INVERT`) on any chosen layer.
- **Dual-Mode Zero-Dependency CLI** (`scripts/zmk_joystick.py`): Python 3 stdlib only.

## Standard Agent Workflow

Always follow this 4-step sequence against the user's target ZMK config directory (`TARGET_DIR`):

### 1. Inspect the Target Repository (Read-Only)

Run `inspect --json` first to discover the ZMK version, board/shield topology, and **3-tier pin collisions** (local overlays, upstream ZMK shield files, and built-in offline pin maps):

```bash
python3 scripts/zmk_joystick.py inspect --target "$TARGET_DIR" --json
```

*(Add `--offline` if running without network access.)*

Check the JSON output carefully:
- `zmk.west_yml.zmk_revision` & `zmk.workflow_ref`: Both **`v0.3`** (`nice_nano_v2`, Zephyr 3.5) and **`main`** (`nice_nano//zmk`, Zephyr 4.1 HWMv2) are hardware-verified. Ask the user which ZMK version they want if there is a mismatch, and pass `--zmk-version v0.3` or `--zmk-version main` so `config/west.yml`, `.github/workflows/build.yml`, and `build.yaml` stay aligned.
- `topology.is_split`: If `true`, confirm with the user whether they are wiring 1 joystick on the **central** half (`--mode split-central`), 1 joystick on the **peripheral** half (`--mode split-peripheral`), or **2 joysticks (1 per half)** (`--mode split-dual`, plus `--second-role scroll|precision|cursor`).
- `targets[*].available_adc_pins` & `colliding_adc_pins`:
  - Only 3 SAADC channels are broken out on `nice!nano v2`: **`AIN5` (`P0.29` / `029`)**, **`AIN7` (`P0.31` / `031`)**, and **`AIN0` (`P0.02` / `002`)**.
  - If `can_wire_2_axis_directly` is `false` on a joystick-bearing half (for example, a stock Corne claims all three for matrix columns), **stop and report the exact `colliding_adc_pins`** to the user before editing anything.
  - If `AIN5` or `AIN7` is busy but `AIN0` is free (leaving 2 free channels), pick the 2 free channels via `--x-adc` / `--y-adc` (and `--p-x-adc` / `--p-y-adc` if the peripheral half in `split-dual` mode uses different pins).

### 2. Preview Changes (`--dry-run --json`)

Before writing files, preview the exact unified diffs:

```bash
python3 scripts/zmk_joystick.py apply \
  --target "$TARGET_DIR" \
  --mode unibody \
  --x-adc 5 \
  --y-adc 7 \
  --scroll-layer 1 \
  --pin-zmk v0.3 \
  --dry-run \
  --json
```

For a split keyboard with the joystick on the **peripheral** half (e.g. `lily58_right`):

```bash
python3 scripts/zmk_joystick.py apply \
  --target "$TARGET_DIR" \
  --mode split-peripheral \
  --central-shield lily58_left \
  --peripheral-shield lily58_right \
  --x-adc 5 \
  --y-adc 7 \
  --scroll-layer 3 \
  --dry-run \
  --json
```

For a **dual-joystick split** (1 stick per half: cursor on central, dedicated scroll on peripheral):

```bash
python3 scripts/zmk_joystick.py apply \
  --target "$TARGET_DIR" \
  --mode split-dual \
  --second-role scroll \
  --central-shield lily58_left \
  --peripheral-shield lily58_right \
  --x-adc 5 --y-adc 7 \
  --p-x-adc 5 --p-y-adc 7 \
  --dry-run \
  --json
```

#### Key `apply` Flags

| Flag | Default | Description |
| :--- | :--- | :--- |
| `--driver` | `analog-input` | `hires` (bundled, auto-calib + poll downshift, single `west.yml` module) or `analog-input` (`badjeff/zmk-analog-input-driver`) |
| `--mode` | auto | `unibody`, `split-central`, `split-peripheral`, or `split-dual` |
| `--second-role` | `scroll` | 2nd (peripheral) stick role in `split-dual`: `scroll`, `precision` (1/3 speed), or `cursor` |
| `--x-adc`, `--y-adc` | `5`, `7` | SAADC channels for primary joystick (`5`=P0.29, `7`=P0.31, `0`=P0.02) |
| `--p-x-adc`, `--p-y-adc` | `--x-adc`, `--y-adc` | Independent peripheral SAADC channels in `split-dual` mode |
| `--hires-deadzone`, `--hires-out-max`, `--hires-calib-cycle`, `--hires-curve` | `75`, `15`, `50`, `300` | Tuning flags for `--driver hires` (`--hires-curve`: `100`=linear, `200`=quadratic, `250`=blend, `300`=cubic) |
| `--central-shield`, `--peripheral-shield` | auto | Explicit shield names from `build.yaml` |
| `--scroll-layer` / `--scroll-divisor` | none / `128` | Optional layer-triggered scroll mode on primary listener |
| `--zmk-version` | auto | Target ZMK version: `v0.3` (`nice_nano_v2`, Zephyr 3.5) or `main` (`nice_nano//zmk`, Zephyr 4.1). Updates `west.yml`, `build.yml`, and `build.yaml` board name. |
| `--pin-zmk` | none | Alias for `--zmk-version` (backwards-compatible) |
| `--dry-run`, `--force`, `--offline`, `--json` | off | Preview diffs, override conflict checks, skip GitHub fetch, emit JSON |

*(Note: A single `nice!nano v2` only exposes 3 SAADC channels (`AIN0`, `AIN5`, `AIN7`), so wiring two 2-axis sticks to one board requires either a split keyboard with 1 stick per half or a board with 4+ ADC pins such as `xiao_ble` — planned once hardware-tested.)*

### 3. Apply Changes

Re-run the same `apply` command without `--dry-run`. The command is **idempotent** — running it again produces zero changes.

### 4. Validate the Result

Always run `validate --json` after applying:

```bash
python3 scripts/zmk_joystick.py validate --target "$TARGET_DIR" --json
```

Confirm `"ok": true` and `"errors": []`. If `--scroll-layer <N>` was enabled, remind the user (or offer) to ensure their `.keymap` has a binding such as `&mo <N>` to activate scroll mode.

## Hardware & Calibration Guardrails

- **Never** set `mv-mid = <512>` on a 3.3V `nice!nano v2`: `zmk-analog-input-driver` operates in **millivolts** (`0`–`3300 mV`), so centered sticks rest around `1650 mV` with `mv-min-max = <1600>`, `mv-deadzone = <60>`, and `scale-divisor = <80>`.
- **Never** wire an analog axis to Pro Micro `A0` (`115` / `P1.15`) or `A6`–`A10` on `nice!nano v2`: those pins are digital-only on nRF52840.
- **Do not** import *unpatched* upstream `badjeff/analog-axis-hires-input-zephyr-module` for nRF52840's 12-bit internal SAADC (upstream allocates 32-bit `int32_t` buffers for 24-bit external ADCs). Always use `--driver hires`, which uses the 16-bit-patched version bundled in this repo.
- When flashing `--driver hires`, remind the user to leave the thumbstick untouched for ~0.5 s right after boot so `in-calib-cycle` auto-calibrates the center.
- For scroll mode on macOS/Windows/Linux, start at `&zip_scroll_scaler 1 128` (smaller divisors like `1 16` scroll far too fast at `100 Hz`).
