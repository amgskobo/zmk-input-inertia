# ZMK Inertia Input Processor

[![Test](https://github.com/amgskobo/zmk-input-inertia/actions/workflows/test.yml/badge.svg)](https://github.com/amgskobo/zmk-input-inertia/actions/workflows/test.yml)

[日本語](README_JA.md)

This module adds a **mouse inertia** effect to the ZMK **input processing pipeline**. After a relative movement input (like a trackpad or trackball) stops, it continues the motion according to a configured decay factor, creating a natural inertial scroll or mouse movement.

Since it operates using only relative coordinate events (`INPUT_EV_REL`), it is compatible with a wide range of standard trackpads and trackballs.

## ✨ Features

* **Inertial Movement/Scrolling:** Continues and gradually decelerates movement after an input event (mouse movement or scroll) has finished.
* **Q8 Fixed-Point Arithmetic:** Lightweight implementation without floating-point arithmetic minimizes MCU load while achieving smooth decay.
* **Customizable Parameters:** Detailed settings for decay factor, report interval, and start/stop thresholds.

---

## 🛠️ Installation and Setup

### 1. Integrate the Module

Add this module to your project's `config/west.yml` file.

```yaml
manifest:
  remotes:
    - name: amgskobo
      url-base: https://github.com/amgskobo
  projects:
    - name: zmk-input-inertia
      remote: amgskobo
      revision: main
```

### 2. DTS Include

Add the following line to your keyboard's DTS file.

```dts
#include <zmk-input-inertia/input/processor/input_inertia.dtsi>
```

### 3. DTS Instance Configuration

```dts
#include <zephyr/dt-bindings/input/input-event-codes.h>

&zip_inertia {
    trigger-ms = <35>;                 // Default for the following four settings (ms).
    move-trigger-ms = <20>;            // Without touch events: delay from the last pointer movement until inertia starts (ms).
    scroll-trigger-ms = <35>;          // Without touch events: delay from the last scroll until inertia starts (ms).
    move-release-ms = <20>;            // With touch events: time to lift after the last pointer movement (ms).
    scroll-release-ms = <50>;          // With touch events: time to lift all fingers after the last scroll (ms).

    // --- Mouse Movement Settings ---
    move-decay-factor-int = <90>;       // Velocity retained per update (0-99%)
    move-report-interval-ms = <35>;     // Report interval (ms)
    move-threshold-start = <15>;        // Start threshold (pix/report)
    move-threshold-stop = <1>;          // Stop threshold (pix/report)

    // --- Scrolling Settings ---
    scroll-decay-factor-int = <85>;    // Scroll decay rate
    scroll-report-interval-ms = <65>;  // Scroll report interval (ms)
    scroll-threshold-start = <2>;      // Start threshold (pix/report)
    scroll-threshold-stop = <0>;       // Stop threshold (pix/report)

    // --- Touch and Cancellation ---
    touch-codes = <INPUT_BTN_TOUCH>; // Event codes treated as touch.
    cancel-codes = <INPUT_BTN_TOUCH INPUT_BTN_0 INPUT_BTN_1 INPUT_BTN_2>; // Event codes that stop inertia.

    // Optional: stop/suppress scroll inertia while Ctrl is pressed.
    cancel-modifiers = <(MOD_LCTL | MOD_RCTL)>;
};
```

### 4. Integration into the Input Processor Pipeline

Add `&zip_inertia` to the **end** of your `input-processors` list.

This inertia processor sends synthesized inertia events directly to the HID endpoint, bypassing any subsequent input processors. Therefore, it is critical to always place it at the **end** of the input processors pipeline so it operates on the final processed values (e.g., after scaling or scroll mapping) to avoid malfunctions.

```dts
&trackball_listener {
    // 1. Normal Mouse Movement (Default)
    input-processors = <&zip_xy_scaler 1 1>,
                       <&zip_inertia>; // Shared Node

    // 2. Scroll Mode (e.g., active on layer 1)
    scroll {
        layers = <1>;
        input-processors = <&zip_xy_to_scroll_mapper>, // Transform move to scroll
                           <&zip_inertia>; // Shared Node (Important: Reference the same node)
    };
};
```

> [!IMPORTANT]
> **Sharing with Scroll and Mouse Move**
> To instantly stop inertia when moving the mouse cursor during inertial scrolling (or vice versa), **Scroll and Mouse Move must reference the same Device Tree Node (`&zip_inertia`).** This allows them to share state, detect different operations, and perform a natural stop.

### 5. Touch Events

On devices that report `INPUT_BTN_TOUCH`, inertia starts as soon as you lift your finger, without waiting for the inactivity timer. Touch the same pad again to stop inertia.
Use `touch-codes` to list the `INPUT_EV_KEY` codes that indicate contact and `cancel-codes` to list those that stop inertia.
`move-release-ms` and `scroll-release-ms` set how long you have to lift all fingers after the last pointer movement or scroll, respectively. If the window has expired when you lift, inertia does not start.

---

## 🚀 Optimization Guide

### The "2x Rule" without touch events

For a smooth operation feel, the `trigger-ms` setting (or `move-trigger-ms` and `scroll-trigger-ms` if configured separately) is crucial.

* **Problem:** ZMK processes X and Y axis movements as separate events. Due to processing jitter, the next packet may be delayed by a few milliseconds.
* **Solution:** Set each delay to at least **twice your sensor's polling interval**.
  * Example: For a sensor that reports every 15ms, **30ms** or **35ms** is recommended.
* **Reason:** This prevents false "stop" detection due to variance in sensor report intervals or processing timing. Providing this buffer ensures that inertia is not accidentally triggered (causing cursor jumpiness) while operation is still ongoing.

### Tuning the scroll release window (scroll-release-ms)

When you scroll with two fingers, one finger may lift slightly later than the other. As a result, lifting both fingers after the last scroll can take longer than lifting one finger after moving the pointer.
Increase `scroll-release-ms` to give yourself more time to lift your fingers after scrolling. This setting applies only to scrolling.
Shorten `scroll-release-ms` if scrolling continues after you pause and lift.

---

## 📖 Technical Details

If velocity information below "1" is discarded during inertia processing, movement stops abruptly and unnaturally.
This module uses Q8 fixed-point arithmetic to preserve sub-count motion between updates:

1. **Expansion (Integration):**
    Input velocity is expanded to Q8 format (x256), and the "Remainder" (sub-pixel value) from the previous calculation is added.
    `Ideal Velocity (Q8) = Input Velocity * 256 + Remainder`
2. **Decay:**
    The decay factor is applied to this entire "Ideal Velocity". This ensures that not only the integer part but also the accumulated remainder is accurately decayed.
3. **Rounding:**
    The decayed value is rounded to the nearest integer, with ties away from zero. Positive and negative motion therefore follow symmetric paths.
4. **Update Remainder:**
    The difference `Decayed Value (Q8) - Output Value (Q8)` becomes the next remainder. This carries Q8 quantization error forward instead of discarding it at every update.

### ⚡ Why is it fast?

Many embedded MCUs used with ZMK have limited hardware support for floating-point arithmetic.
This module performs the hot-path calculation with 32-bit integer arithmetic. The percentage-to-Q8 conversion is resolved at build time, and one work item is scheduled per completed input frame rather than once per axis.

## Configuration Reference

| Property | Type | Default | Description |
| :--- | :--- | :--- | :--- |
| `trigger-ms` | int | 35 | Fallback for each of the following four settings when omitted. Range: 1-65535 ms. |
| `move-trigger-ms` | int | `trigger-ms` | Without touch events, delay from the last pointer movement until inertia starts (1-65535 ms). |
| `scroll-trigger-ms` | int | `trigger-ms` | Without touch events, delay from the last scroll until inertia starts (1-65535 ms). |
| `move-release-ms` | int | `trigger-ms` | With touch events, time to lift after the last pointer movement (1-65535 ms). |
| `scroll-release-ms` | int | `trigger-ms` | With touch events, time to lift all fingers after the last scroll (1-65535 ms). |
| `move-decay-factor-int` | int | 90 | Velocity retained per report interval. Range: 0-99%. Higher is slipperier. |
| `move-report-interval-ms` | int | 35 | Interval between inertia movement reports. Range: 1-65535 ms. |
| `move-threshold-start` | int | 15 | Minimum absolute delta from the last manual frame needed to start inertia. Range: 1-32767. |
| `move-threshold-stop` | int | 1 | Inertia stops when both axes are at or below this value. Range: 0 to one less than `move-threshold-start`. |
| `scroll-decay-factor-int` | int | 85 | Velocity retained per report interval while scrolling. Range: 0-99%. |
| `scroll-report-interval-ms` | int | 65 | Interval between scroll inertia updates. Range: 1-65535 ms. |
| `scroll-threshold-start` | int | 2 | Minimum absolute delta needed to start scroll inertia. Range: 1-32767. |
| `scroll-threshold-stop` | int | 0 | Scroll inertia stops when both axes are at or below this value. Range: 0 to one less than `scroll-threshold-start`. |
| `touch-codes` | array | `<INPUT_BTN_TOUCH>` | `INPUT_EV_KEY` codes indicating contact (up to 32). |
| `cancel-codes` | array | `<INPUT_BTN_TOUCH>` | An `INPUT_EV_KEY` event with a listed code and a nonzero value stops pointer and scroll inertia on the same listener. |
| `cancel-modifiers` | int | 0 | Holding any selected modifier stops active scroll inertia and suppresses new scroll inertia. Combine ZMK modifiers with `\|`, e.g. `(MOD_LSFT \| MOD_RSFT)` for either Shift. |
| `cancel-scroll-inertia-on-ctrl` | bool | false | **Deprecated.** Adds both Ctrl keys to `cancel-modifiers`. Holding either Ctrl key stops active scroll inertia and suppresses new scroll inertia. Retained for backward compatibility. Use `cancel-modifiers = <(MOD_LCTL \| MOD_RCTL)>;` instead. |

### Decay factor range

The decay factors are percentages and are checked at build time:

| Value | Effect |
| :--- | :--- |
| `0` | no inertia report is emitted when the trigger fires |
| `1`-`99` | velocity decays, faster at lower values |
| `100` or more | rejected at build time because inertia would not converge |

Invalid intervals, threshold ranges, and threshold ordering are also rejected at build time.

## Concurrency and multiple listeners

X and Y events are accumulated until the event marked `sync` closes the input frame. An axis omitted by the device is treated as zero for that frame. Each ZMK input listener has independent frame and velocity history, so two devices cannot combine their axes accidentally. An event whose listener index is outside the listeners the build defines has no history of its own: it passes through unchanged instead of joining the first listener's.

Manual pointer or scroll input cancels conflicting pending and active inertia across listeners. Each cancellation advances an atomic generation counter. A delayed callback compares the generation before emitting its report and discards stale output if manual input changed the state while it was running.

Decay callbacks and their HID reports run on ZMK's shared low-priority work
queue, not Zephyr's system work queue. Continuous inertia therefore cannot
delay system work such as Bluetooth, split and watchdog housekeeping.

## Testing

Run the dependency-free arithmetic and frame tests:

```sh
bash ./tests/run-docker.sh
```

Run the upstream ZMK build and devicetree guard suite:

```sh
bash ./tests/run-integration-docker.sh
```

The core suite runs optimized, ASan/UBSan, and 32-bit variants. The integration suite builds against current upstream ZMK and verifies that unsafe devicetree values fail for the expected reason.

## License

This project is licensed under the [MIT License](./LICENSE).
