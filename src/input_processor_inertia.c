/*
 * Copyright (c) 2025-2026 amgskobo
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_input_processor_inertia

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <drivers/input_processor.h>
#include <dt-bindings/zmk/modifiers.h>
#include <zmk/endpoints.h>
#include <zmk/hid.h>
#include <zmk/workqueue.h>

#include <zmk-input-inertia/inertia_core.h>
#if IS_ENABLED(CONFIG_ZMK_INPUT_INERTIA_TEST)
#include <zmk-input-inertia/inertia_test.h>
#endif

LOG_MODULE_REGISTER(input_processor_inertia, CONFIG_ZMK_LOG_LEVEL);

#define INERTIA_LISTENER_COUNT DT_NUM_INST_STATUS_OKAY(zmk_input_listener)
#define INERTIA_STREAM_COUNT MAX(INERTIA_LISTENER_COUNT, 1)
#define INERTIA_FACTOR_Q8(percent) ((percent) * INERTIA_Q8_SCALE / 100)

struct inertia_config {
    uint16_t move_decay_factor_q8;
    uint16_t move_interval_ms;
    uint16_t move_threshold_start;
    uint16_t move_threshold_stop;
    uint16_t scroll_decay_factor_q8;
    uint16_t scroll_interval_ms;
    uint16_t scroll_threshold_start;
    uint16_t scroll_threshold_stop;
    uint16_t move_trigger_ms;
    uint16_t scroll_trigger_ms;
    uint16_t move_release_ms;
    uint16_t scroll_release_ms;
    const uint16_t *touch_codes;
    const uint16_t *cancel_codes;
    size_t touch_count;
    size_t cancel_count;
    uint8_t cancel_modifiers;
};

struct inertia_motion_state {
    int16_t velocity[INERTIA_AXIS_COUNT];
    int16_t ema[INERTIA_AXIS_COUNT];
    int16_t remainder_q8[INERTIA_AXIS_COUNT];
    struct inertia_frame frame;
    atomic_t generation;
    bool active;
    bool inertial;
    bool waiting_for_release;
};

struct inertia_data;

struct inertia_stream {
    struct inertia_data *owner;
    struct inertia_motion_state move;
    struct inertia_motion_state scroll;
    struct k_work_delayable move_work;
    struct k_work_delayable scroll_work;
    uint32_t last_motion_ms;
    uint32_t active_touches;
#if IS_ENABLED(CONFIG_ZMK_INPUT_INERTIA_TEST)
    atomic_t move_emit_count;
    atomic_t scroll_emit_count;
#endif
};

struct inertia_data {
    const struct device *dev;
    struct inertia_stream streams[INERTIA_STREAM_COUNT];
    struct k_mutex lock;
};

static uint16_t inertia_abs_i16(int16_t value) {
    return value < 0 ? (uint16_t)(-(int32_t)value) : (uint16_t)value;
}

static bool scroll_modifier_active(const struct inertia_config *config) {
    return config->cancel_modifiers &&
           (zmk_hid_get_keyboard_report()->body.modifiers & config->cancel_modifiers);
}

static void clear_motion_state(struct inertia_motion_state *motion) {
    motion->velocity[INERTIA_AXIS_X] = 0;
    motion->velocity[INERTIA_AXIS_Y] = 0;
    motion->ema[INERTIA_AXIS_X] = 0;
    motion->ema[INERTIA_AXIS_Y] = 0;
    motion->remainder_q8[INERTIA_AXIS_X] = 0;
    motion->remainder_q8[INERTIA_AXIS_Y] = 0;
    motion->active = false;
    motion->inertial = false;
    motion->waiting_for_release = false;
    inertia_frame_init(&motion->frame);
}

static bool motion_has_state(const struct inertia_motion_state *motion) {
    return motion->active || motion->frame.open || motion->velocity[INERTIA_AXIS_X] != 0 ||
           motion->velocity[INERTIA_AXIS_Y] != 0 || motion->ema[INERTIA_AXIS_X] != 0 ||
           motion->ema[INERTIA_AXIS_Y] != 0 || motion->remainder_q8[INERTIA_AXIS_X] != 0 ||
           motion->remainder_q8[INERTIA_AXIS_Y] != 0;
}

static void cancel_move_locked(struct inertia_stream *stream) {
    (void)k_work_cancel_delayable(&stream->move_work);
    atomic_inc(&stream->move.generation);
    clear_motion_state(&stream->move);
}

static void cancel_scroll_locked(struct inertia_stream *stream) {
    (void)k_work_cancel_delayable(&stream->scroll_work);
    atomic_inc(&stream->scroll.generation);
    clear_motion_state(&stream->scroll);
}

/*
 * A missing state is the single-stream call and uses stream zero. An index past
 * the allocated streams has no stream at all: its event passes through
 * untouched rather than landing on stream zero's motion.
 */
static struct inertia_stream *stream_for_event(struct inertia_data *data,
                                               const struct zmk_input_processor_state *state) {
    if (state == NULL) {
        return &data->streams[0];
    }

    if (state->input_device_index >= INERTIA_STREAM_COUNT) {
        return NULL;
    }

    return &data->streams[state->input_device_index];
}

static void begin_move_frame_locked(struct inertia_data *data, struct inertia_stream *target) {
    if (target->move.frame.open) {
        return;
    }

    for (size_t i = 0U; i < INERTIA_STREAM_COUNT; i++) {
        struct inertia_stream *stream = &data->streams[i];

        if (motion_has_state(&stream->scroll)) {
            cancel_scroll_locked(stream);
        }
        if (stream != target && motion_has_state(&stream->move)) {
            cancel_move_locked(stream);
        }
    }

    (void)k_work_cancel_delayable(&target->move_work);
    atomic_inc(&target->move.generation);
    if (target->move.inertial) {
        clear_motion_state(&target->move);
    } else {
        target->move.velocity[INERTIA_AXIS_X] = 0;
        target->move.velocity[INERTIA_AXIS_Y] = 0;
        target->move.remainder_q8[INERTIA_AXIS_X] = 0;
        target->move.remainder_q8[INERTIA_AXIS_Y] = 0;
        target->move.active = false;
        target->move.inertial = false;
    }
}

static void begin_scroll_frame_locked(struct inertia_data *data, struct inertia_stream *target) {
    if (target->scroll.frame.open) {
        return;
    }

    for (size_t i = 0U; i < INERTIA_STREAM_COUNT; i++) {
        struct inertia_stream *stream = &data->streams[i];

        if (motion_has_state(&stream->move)) {
            cancel_move_locked(stream);
        }
        if (stream != target && motion_has_state(&stream->scroll)) {
            cancel_scroll_locked(stream);
        }
    }

    (void)k_work_cancel_delayable(&target->scroll_work);
    atomic_inc(&target->scroll.generation);
    if (target->scroll.inertial) {
        clear_motion_state(&target->scroll);
    } else if (!target->scroll.waiting_for_release) {
        target->scroll.velocity[INERTIA_AXIS_X] = 0;
        target->scroll.velocity[INERTIA_AXIS_Y] = 0;
        target->scroll.remainder_q8[INERTIA_AXIS_X] = 0;
        target->scroll.remainder_q8[INERTIA_AXIS_Y] = 0;
        target->scroll.active = false;
        target->scroll.inertial = false;
    }
}

static void finish_motion_frame_locked(struct inertia_motion_state *motion,
                                       struct k_work_delayable *work, uint16_t threshold_start,
                                       const struct inertia_config *config,
                                       struct inertia_stream *stream) {
    int16_t value[INERTIA_AXIS_COUNT];

    if (!inertia_frame_finish(&motion->frame, value)) {
        return;
    }

    bool is_scroll = motion == &stream->scroll;
    if (stream->active_touches) {
        uint32_t now = k_uptime_get_32();
        if (is_scroll && value[INERTIA_AXIS_X] == 0 && value[INERTIA_AXIS_Y] == 0) {
            return;
        }
        uint16_t window = is_scroll ? config->scroll_release_ms : config->move_release_ms;
        if (now - stream->last_motion_ms >= window) {
            motion->ema[INERTIA_AXIS_X] = 0;
            motion->ema[INERTIA_AXIS_Y] = 0;
        }
        stream->last_motion_ms = now;
    }

    for (size_t axis = 0U; axis < INERTIA_AXIS_COUNT; axis++) {
        motion->velocity[axis] = value[axis];
        motion->ema[axis] = inertia_half((int32_t)value[axis] + motion->ema[axis]);
    }

    if (inertia_abs_i16(value[INERTIA_AXIS_X]) >= threshold_start ||
        inertia_abs_i16(value[INERTIA_AXIS_Y]) >= threshold_start) {
        motion->active = true;
        motion->inertial = false;
        motion->waiting_for_release = stream->active_touches != 0;
        if (motion->waiting_for_release) {
            return;
        }
        uint16_t delay = is_scroll ? config->scroll_trigger_ms : config->move_trigger_ms;
        (void)k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), work, K_MSEC(delay));
        return;
    }

    (void)k_work_cancel_delayable(work);
    clear_motion_state(motion);
}

static void release_touch_locked(struct inertia_stream *stream, uint32_t mask,
                                 const struct inertia_config *config) {
    if (!(stream->active_touches & mask)) {
        return;
    }
    stream->active_touches &= ~mask;
    if (stream->active_touches) {
        return;
    }

    // Only motion recorded during this contact belongs to the release.
    bool is_scroll = stream->scroll.waiting_for_release;
    struct inertia_motion_state *motion = is_scroll ? &stream->scroll : &stream->move;
    if (!motion->waiting_for_release) {
        return;
    }
    motion->waiting_for_release = false;
    uint16_t window = is_scroll ? config->scroll_release_ms : config->move_release_ms;
    if (k_uptime_get_32() - stream->last_motion_ms >= window) {
        clear_motion_state(motion);
    } else {
        k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(),
                                    is_scroll ? &stream->scroll_work : &stream->move_work, K_NO_WAIT);
    }
}

static bool decay_motion_locked(struct inertia_motion_state *motion, uint16_t factor_q8,
                                uint16_t threshold_stop, int16_t output[INERTIA_AXIS_COUNT]) {
    inertia_decay_axis(motion->ema[INERTIA_AXIS_X], factor_q8, &output[INERTIA_AXIS_X],
                       &motion->remainder_q8[INERTIA_AXIS_X]);
    inertia_decay_axis(motion->ema[INERTIA_AXIS_Y], factor_q8, &output[INERTIA_AXIS_Y],
                       &motion->remainder_q8[INERTIA_AXIS_Y]);

    if (inertia_abs_i16(output[INERTIA_AXIS_X]) <= threshold_stop &&
        inertia_abs_i16(output[INERTIA_AXIS_Y]) <= threshold_stop) {
        clear_motion_state(motion);
        return false;
    }

    for (size_t axis = 0U; axis < INERTIA_AXIS_COUNT; axis++) {
        motion->velocity[axis] = output[axis];
        motion->ema[axis] = output[axis];
    }
    motion->inertial = true;
    return true;
}

static void move_decay_callback(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct inertia_stream *stream = CONTAINER_OF(dwork, struct inertia_stream, move_work);
    struct inertia_data *data = stream->owner;
    const struct inertia_config *config = data->dev->config;
    int16_t output[INERTIA_AXIS_COUNT];
    atomic_val_t generation;

    k_mutex_lock(&data->lock, K_FOREVER);
    if (stream->move.waiting_for_release || !stream->move.active ||
        !decay_motion_locked(&stream->move, config->move_decay_factor_q8,
                             config->move_threshold_stop, output)) {
        k_mutex_unlock(&data->lock);
        return;
    }

    generation = atomic_get(&stream->move.generation);
    (void)k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &stream->move_work,
                                      K_MSEC(config->move_interval_ms));
    k_mutex_unlock(&data->lock);

#if IS_ENABLED(CONFIG_ZMK_INPUT_INERTIA_TEST)
    inertia_test_before_emit(data->dev, (size_t)(stream - data->streams), false);
#endif

    k_mutex_lock(&data->lock, K_FOREVER);
    if (generation != atomic_get(&stream->move.generation) || !stream->move.active ||
        !stream->move.inertial) {
        k_mutex_unlock(&data->lock);
        return;
    }

    zmk_hid_mouse_movement_set(output[INERTIA_AXIS_X], output[INERTIA_AXIS_Y]);
#if IS_ENABLED(CONFIG_ZMK_INPUT_INERTIA_TEST)
    atomic_inc(&stream->move_emit_count);
#endif
    (void)zmk_endpoint_send_mouse_report();
    zmk_hid_mouse_movement_set(0, 0);
    k_mutex_unlock(&data->lock);
}

static void scroll_decay_callback(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct inertia_stream *stream = CONTAINER_OF(dwork, struct inertia_stream, scroll_work);
    struct inertia_data *data = stream->owner;
    const struct inertia_config *config = data->dev->config;
    int16_t output[INERTIA_AXIS_COUNT];
    atomic_val_t generation;

    k_mutex_lock(&data->lock, K_FOREVER);
    if (stream->scroll.waiting_for_release || !stream->scroll.active) {
        k_mutex_unlock(&data->lock);
        return;
    }
    if (scroll_modifier_active(config)) {
        atomic_inc(&stream->scroll.generation);
        clear_motion_state(&stream->scroll);
        k_mutex_unlock(&data->lock);
        return;
    }
    if (!decay_motion_locked(&stream->scroll, config->scroll_decay_factor_q8,
                             config->scroll_threshold_stop, output)) {
        k_mutex_unlock(&data->lock);
        return;
    }

    generation = atomic_get(&stream->scroll.generation);
    (void)k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &stream->scroll_work,
                                      K_MSEC(config->scroll_interval_ms));
    k_mutex_unlock(&data->lock);

#if IS_ENABLED(CONFIG_ZMK_INPUT_INERTIA_TEST)
    inertia_test_before_emit(data->dev, (size_t)(stream - data->streams), true);
#endif

    k_mutex_lock(&data->lock, K_FOREVER);
    if (generation != atomic_get(&stream->scroll.generation) || !stream->scroll.active ||
        !stream->scroll.inertial) {
        k_mutex_unlock(&data->lock);
        return;
    }

    zmk_hid_mouse_scroll_set(output[INERTIA_AXIS_X], output[INERTIA_AXIS_Y]);
#if IS_ENABLED(CONFIG_ZMK_INPUT_INERTIA_TEST)
    atomic_inc(&stream->scroll_emit_count);
#endif
    (void)zmk_endpoint_send_mouse_report();
    zmk_hid_mouse_scroll_set(0, 0);
    k_mutex_unlock(&data->lock);
}

static void cancel_stream_locked(struct inertia_stream *stream) {
    if (motion_has_state(&stream->move)) {
        cancel_move_locked(stream);
    }
    if (motion_has_state(&stream->scroll)) {
        cancel_scroll_locked(stream);
    }
}

static int code_index(const uint16_t *codes, size_t count, uint16_t code) {
    for (size_t i = 0; i < count; i++) {
        if (codes[i] == code) {
            return (int)i;
        }
    }
    return -1;
}

static uint32_t get_touch_mask(const struct inertia_config *config, uint16_t code) {
    int index = code_index(config->touch_codes, config->touch_count, code);
    return index >= 0 ? BIT(index) : 0;
}

static bool is_cancel_code(const struct inertia_config *config, uint16_t code) {
    return code_index(config->cancel_codes, config->cancel_count, code) >= 0;
}

static int inertia_handle_event(const struct device *dev, struct input_event *event,
                                uint32_t param1, uint32_t param2,
                                struct zmk_input_processor_state *state) {
    struct inertia_data *data = dev->data;
    const struct inertia_config *config = dev->config;
    struct inertia_stream *stream = stream_for_event(data, state);
    bool move_x = event->type == INPUT_EV_REL && event->code == INPUT_REL_X;
    bool move_y = event->type == INPUT_EV_REL && event->code == INPUT_REL_Y;
    bool scroll_x = event->type == INPUT_EV_REL && event->code == INPUT_REL_HWHEEL;
    bool scroll_y = event->type == INPUT_EV_REL && event->code == INPUT_REL_WHEEL;
    uint32_t touch_mask = 0;
    bool should_cancel = false;

    if (event->type == INPUT_EV_KEY) {
        touch_mask = get_touch_mask(config, event->code);
        should_cancel = event->value && is_cancel_code(config, event->code);
    }

    bool is_motion = move_x || move_y || scroll_x || scroll_y;
    if (!stream || (!touch_mask && !should_cancel && !is_motion && !event->sync)) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    k_mutex_lock(&data->lock, K_FOREVER);

    if (should_cancel && !touch_mask) {
        cancel_stream_locked(stream);
    }
    if (touch_mask && event->value) {
        if (should_cancel && !(stream->active_touches & touch_mask)) {
            // A touch may also close the current manual motion frame.
            if (!stream->move.frame.open && !stream->move.waiting_for_release &&
                motion_has_state(&stream->move)) {
                cancel_move_locked(stream);
            }
            if (!stream->scroll.frame.open && !stream->scroll.waiting_for_release &&
                motion_has_state(&stream->scroll)) {
                cancel_scroll_locked(stream);
            }
        }
        stream->active_touches |= touch_mask;
    }
    if (move_x || move_y) {
        begin_move_frame_locked(data, stream);
        inertia_frame_add(&stream->move.frame, move_x ? INERTIA_AXIS_X : INERTIA_AXIS_Y,
                          event->value);
    } else if (scroll_x || scroll_y) {
        if (scroll_modifier_active(config)) {
            for (size_t i = 0U; i < INERTIA_STREAM_COUNT; i++) {
                cancel_stream_locked(&data->streams[i]);
            }
            k_mutex_unlock(&data->lock);
            return ZMK_INPUT_PROC_CONTINUE;
        }

        begin_scroll_frame_locked(data, stream);
        inertia_frame_add(&stream->scroll.frame, scroll_x ? INERTIA_AXIS_X : INERTIA_AXIS_Y,
                          event->value);
    }

    if (event->sync) {
        finish_motion_frame_locked(&stream->move, &stream->move_work, config->move_threshold_start,
                                   config, stream);
        finish_motion_frame_locked(&stream->scroll, &stream->scroll_work,
                                   config->scroll_threshold_start, config, stream);
    }
    if (touch_mask && !event->value) {
        release_touch_locked(stream, touch_mask, config);
    }

    k_mutex_unlock(&data->lock);
    return ZMK_INPUT_PROC_CONTINUE;
}

static int inertia_init(const struct device *dev) {
    struct inertia_data *data = dev->data;

    data->dev = dev;
    k_mutex_init(&data->lock);

    for (size_t i = 0U; i < INERTIA_STREAM_COUNT; i++) {
        struct inertia_stream *stream = &data->streams[i];

        stream->owner = data;
        clear_motion_state(&stream->move);
        clear_motion_state(&stream->scroll);
        atomic_set(&stream->move.generation, 0);
        atomic_set(&stream->scroll.generation, 0);
#if IS_ENABLED(CONFIG_ZMK_INPUT_INERTIA_TEST)
        atomic_set(&stream->move_emit_count, 0);
        atomic_set(&stream->scroll_emit_count, 0);
#endif
        k_work_init_delayable(&stream->move_work, move_decay_callback);
        k_work_init_delayable(&stream->scroll_work, scroll_decay_callback);
    }

    return 0;
}

static const struct zmk_input_processor_driver_api inertia_driver_api = {
    .handle_event = inertia_handle_event,
};

#define CHECK_CODE(node, prop, idx)                                                                \
    BUILD_ASSERT(DT_PROP_BY_IDX(node, prop, idx) <= UINT16_MAX, "input code exceeds 16 bits");

#define CHECK_CODES(n, prop)                                                                       \
    COND_CODE_1(DT_INST_NODE_HAS_PROP(n, prop), (DT_INST_FOREACH_PROP_ELEM(n, prop, CHECK_CODE)), ())

#define TIMING_MS(n, prop) DT_INST_PROP_OR(n, prop, DT_INST_PROP(n, trigger_ms))
#define CHECK_TIMING(n, prop, name)                                                                \
    BUILD_ASSERT(TIMING_MS(n, prop) > 0 && TIMING_MS(n, prop) <= UINT16_MAX,                       \
                 name " must be between 1 and 65535");

#define INERTIA_INST(n)                                                                            \
    CHECK_TIMING(n, move_trigger_ms, "move-trigger-ms")                                             \
    CHECK_TIMING(n, scroll_trigger_ms, "scroll-trigger-ms")                                         \
    CHECK_TIMING(n, move_release_ms, "move-release-ms")                                             \
    CHECK_TIMING(n, scroll_release_ms, "scroll-release-ms")                                         \
    BUILD_ASSERT(DT_INST_PROP(n, move_decay_factor_int) >= 0 &&                                    \
                     DT_INST_PROP(n, move_decay_factor_int) <= 99,                                 \
                 "move-decay-factor-int must be between 0 and 99");                                \
    BUILD_ASSERT(DT_INST_PROP(n, scroll_decay_factor_int) >= 0 &&                                  \
                     DT_INST_PROP(n, scroll_decay_factor_int) <= 99,                               \
                 "scroll-decay-factor-int must be between 0 and 99");                              \
    BUILD_ASSERT(DT_INST_PROP(n, move_report_interval_ms) > 0 &&                                   \
                     DT_INST_PROP(n, move_report_interval_ms) <= UINT16_MAX,                       \
                 "move-report-interval-ms must be between 1 and 65535");                           \
    BUILD_ASSERT(DT_INST_PROP(n, scroll_report_interval_ms) > 0 &&                                 \
                     DT_INST_PROP(n, scroll_report_interval_ms) <= UINT16_MAX,                     \
                 "scroll-report-interval-ms must be between 1 and 65535");                         \
    BUILD_ASSERT(DT_INST_PROP(n, trigger_ms) > 0 && DT_INST_PROP(n, trigger_ms) <= UINT16_MAX,     \
                 "trigger-ms must be between 1 and 65535");                                        \
    BUILD_ASSERT(DT_INST_PROP(n, cancel_modifiers) <= UINT8_MAX,                                   \
                 "cancel-modifiers must be an 8-bit ZMK modifier mask");                          \
    CHECK_CODES(n, touch_codes)                                                                    \
    CHECK_CODES(n, cancel_codes)                                                                   \
    static const uint16_t touch_codes_##n[] = DT_INST_PROP_OR(n, touch_codes, {INPUT_BTN_TOUCH});  \
    static const uint16_t cancel_codes_##n[] = DT_INST_PROP_OR(n, cancel_codes, {INPUT_BTN_TOUCH}); \
    BUILD_ASSERT(ARRAY_SIZE(touch_codes_##n) <= 32, "touch-codes supports at most 32 codes");       \
    BUILD_ASSERT(DT_INST_PROP(n, move_threshold_start) > 0 &&                                      \
                     DT_INST_PROP(n, move_threshold_start) <= INT16_MAX,                           \
                 "move-threshold-start must be between 1 and 32767");                              \
    BUILD_ASSERT(DT_INST_PROP(n, move_threshold_stop) >= 0 &&                                      \
                     DT_INST_PROP(n, move_threshold_stop) < DT_INST_PROP(n, move_threshold_start), \
                 "move-threshold-stop must be less than move-threshold-start");                    \
    BUILD_ASSERT(DT_INST_PROP(n, scroll_threshold_start) > 0 &&                                    \
                     DT_INST_PROP(n, scroll_threshold_start) <= INT16_MAX,                         \
                 "scroll-threshold-start must be between 1 and 32767");                            \
    BUILD_ASSERT(DT_INST_PROP(n, scroll_threshold_stop) >= 0 &&                                    \
                     DT_INST_PROP(n, scroll_threshold_stop) <                                      \
                         DT_INST_PROP(n, scroll_threshold_start),                                  \
                 "scroll-threshold-stop must be less than scroll-threshold-start");                \
    static const struct inertia_config processor_inertia_config_##n = {                            \
        .move_decay_factor_q8 = INERTIA_FACTOR_Q8(DT_INST_PROP(n, move_decay_factor_int)),         \
        .move_interval_ms = DT_INST_PROP(n, move_report_interval_ms),                              \
        .move_threshold_start = DT_INST_PROP(n, move_threshold_start),                             \
        .move_threshold_stop = DT_INST_PROP(n, move_threshold_stop),                               \
        .scroll_decay_factor_q8 = INERTIA_FACTOR_Q8(DT_INST_PROP(n, scroll_decay_factor_int)),     \
        .scroll_interval_ms = DT_INST_PROP(n, scroll_report_interval_ms),                          \
        .scroll_threshold_start = DT_INST_PROP(n, scroll_threshold_start),                         \
        .scroll_threshold_stop = DT_INST_PROP(n, scroll_threshold_stop),                           \
        .touch_codes = touch_codes_##n,                                                            \
        .touch_count = ARRAY_SIZE(touch_codes_##n),                                                \
        .cancel_codes = cancel_codes_##n,                                                          \
        .cancel_count = ARRAY_SIZE(cancel_codes_##n),                                              \
        .move_trigger_ms = TIMING_MS(n, move_trigger_ms),                                          \
        .scroll_trigger_ms = TIMING_MS(n, scroll_trigger_ms),                                      \
        .move_release_ms = TIMING_MS(n, move_release_ms),                                          \
        .scroll_release_ms = TIMING_MS(n, scroll_release_ms),                                      \
        .cancel_modifiers = DT_INST_PROP(n, cancel_modifiers) |                                    \
                            (DT_INST_PROP(n, cancel_scroll_inertia_on_ctrl)                        \
                                 ? (MOD_LCTL | MOD_RCTL) : 0),                                     \
    };                                                                                             \
    static struct inertia_data processor_inertia_data_##n;                                         \
    DEVICE_DT_INST_DEFINE(n, inertia_init, NULL, &processor_inertia_data_##n,                      \
                          &processor_inertia_config_##n, POST_KERNEL,                              \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &inertia_driver_api);

DT_INST_FOREACH_STATUS_OKAY(INERTIA_INST)

#if IS_ENABLED(CONFIG_ZMK_INPUT_INERTIA_TEST)
__weak void inertia_test_before_emit(const struct device *dev, size_t stream_index, bool scroll) {
    ARG_UNUSED(dev);
    ARG_UNUSED(stream_index);
    ARG_UNUSED(scroll);
}

int inertia_test_get_snapshot(const struct device *dev, size_t stream_index, bool scroll,
                              struct inertia_test_snapshot *snapshot) {
    if (dev == NULL || snapshot == NULL || stream_index >= INERTIA_STREAM_COUNT) {
        return -EINVAL;
    }

    struct inertia_data *data = dev->data;
    struct inertia_stream *stream = &data->streams[stream_index];
    struct inertia_motion_state *motion = scroll ? &stream->scroll : &stream->move;

    k_mutex_lock(&data->lock, K_FOREVER);
    snapshot->velocity[INERTIA_AXIS_X] = motion->velocity[INERTIA_AXIS_X];
    snapshot->velocity[INERTIA_AXIS_Y] = motion->velocity[INERTIA_AXIS_Y];
    snapshot->ema[INERTIA_AXIS_X] = motion->ema[INERTIA_AXIS_X];
    snapshot->ema[INERTIA_AXIS_Y] = motion->ema[INERTIA_AXIS_Y];
    snapshot->generation = (uint32_t)atomic_get(&motion->generation);
    snapshot->emit_count =
        (uint32_t)atomic_get(scroll ? &stream->scroll_emit_count : &stream->move_emit_count);
    snapshot->active = motion->active;
    snapshot->inertial = motion->inertial;
    snapshot->frame_open = motion->frame.open;
    k_mutex_unlock(&data->lock);

    return 0;
}
#endif
