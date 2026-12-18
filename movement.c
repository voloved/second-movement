/*
 * MIT License
 *
 * Copyright (c) 2022 Joey Castillo
 * Copyright (c) 2025 Alessandro Genova
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#define MOVEMENT_LONG_PRESS_TICKS 64
#define MOVEMENT_REALLY_LONG_PRESS_TICKS 192
#define MOVEMENT_DOUBLE_TAP_LATANCY 2  // If not zero, it's in units of 32/400 seconds. At 2: 160ms
#define MOVEMENT_DOUBLE_TAP_QUIET 2  // If not zero, it's in units of 4/400 seconds. At 2: 20ms
#define MOVEMENT_DOUBLE_TAP_SHOCK 2  // If not zero, it's in units of 8/400 seconds At 2: 40ms
#define MOVEMENT_LATENCY_FOR_DOUBLE_TAP_TICKS (((160 + 20 + 40) * 128) / 1000)  // Adding the LATENCY, QUIET, and SHOCK times above and converting to ticks.

#define MOVEMENT_MAX_LONG_PRESS_TICKS 1280 // get a chance to check if a button held down over 10 seconds is a glitch
#define MOVEMENT_SETTINGS_VERSION 0

#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <stdlib.h>
#include "app.h"
#include "watch.h"
#include "watch_utility.h"
#include "usb.h"
#include "watch_private.h"
#include "movement.h"
#include "filesystem.h"
#include "shell.h"
#include "utz.h"
#include "zones.h"
#include "tc.h"
#include "evsys.h"
#include "delay.h"
#include "thermistor_driver.h"
#include "count_steps.h"
#include "lis2dux12_reg.h"  // from ST's driver

#include "movement_config.h"

#include "movement_custom_signal_tunes.h"

#if __EMSCRIPTEN__
#include <emscripten.h>
void _wake_up_simulator(void);
#else
#include "watch_usb_cdc.h"
#endif

volatile movement_state_t movement_state;
void * watch_face_contexts[MOVEMENT_NUM_FACES];
watch_date_time_t scheduled_tasks[MOVEMENT_NUM_FACES];
const int32_t movement_le_inactivity_deadlines[8] = {INT_MAX, 5, 600, 3600, 21600, 43200, 86400, 604800};
const int16_t movement_timeout_inactivity_deadlines[4] = {60, 120, 300, 1800};
const uint8_t movement_step_count_disable_delay_sec = 5;

const uint64_t _movement_mode_button_events_mask = 0b111111 << EVENT_MODE_BUTTON_DOWN;
const uint64_t _movement_light_button_events_mask = 0b111111 << EVENT_LIGHT_BUTTON_DOWN;
const uint64_t _movement_alarm_button_events_mask = 0b111111 << EVENT_ALARM_BUTTON_DOWN;
const uint64_t _movement_start_button_events_mask = 0b111111 << EVENT_START_BUTTON_DOWN;
const uint64_t _movement_button_events_mask = _movement_mode_button_events_mask | _movement_light_button_events_mask | _movement_alarm_button_events_mask | _movement_start_button_events_mask;
typedef struct {
    movement_event_type_t down_event;
    watch_cb_t cb_longpress;
    movement_timeout_index_t timeout_index;
    volatile bool is_down;
    volatile rtc_counter_t down_timestamp;
#if MOVEMENT_DEBOUNCE_TICKS
    volatile rtc_counter_t up_timestamp;
#endif
} movement_button_t;

/* Pieces of state that can be modified by the various interrupt callbacks.
   The interrupt writes state changes here, and it will be acted upon on the next app_loop invokation.
*/
typedef struct {
    volatile uint64_t pending_events;
    volatile bool turn_led_off;
    volatile bool has_pending_sequence;
    volatile bool enter_sleep_mode;
    volatile bool exit_sleep_mode;
    volatile bool is_sleeping;
    volatile bool enter_deep_sleep_mode;
    volatile bool woke_for_buzzer;
    volatile uint8_t subsecond;
    volatile rtc_counter_t minute_counter;
    volatile bool minute_alarm_fired;
    volatile bool tick_fired_second;
    volatile bool step_count_needs_updating;
    volatile bool is_buzzing;
    volatile uint8_t pending_sequence_priority;
    volatile bool schedule_next_comp;
    volatile bool has_pending_accelerometer;
    volatile rtc_counter_t single_tap_timestamp;

    // button tracking for long press
    movement_button_t mode_button;
    movement_button_t light_button;
    movement_button_t alarm_button;
    movement_button_t start_button;

    // button events that will not be passed to the current face loop, but will instead passed directly to the default loop handler.
    volatile uint64_t passthrough_events;
} movement_volatile_state_t;

movement_volatile_state_t movement_volatile_state;

#ifdef I2C_SERCOM
#define PRINT_LIS2DUX_COMM false
static int32_t platform_write(void *handle, uint8_t reg, const uint8_t *bufp, uint16_t len) {
    (void)handle;
    int32_t retval = 0;
    const int16_t dev_addr = LIS2DUX12_I2C_ADD_H >> 1;
    for (uint16_t i = 0; i < len; i++) {
        retval = watch_i2c_write8(dev_addr, reg + i, bufp[i]);
        if (retval != 0) {
            return retval;
        }
#if PRINT_LIS2DUX_COMM
        printf("Write Add: %X Reg 0x%02X: 0x%02X\r\n", dev_addr, reg + i, bufp[i]);
#endif
    }
    return retval;
}

static int32_t platform_read(void *handle, uint8_t reg, uint8_t *bufp, uint16_t len) {
    (void)handle;
    int32_t retval = 0;
    const int16_t dev_addr = LIS2DUX12_I2C_ADD_H >> 1;
    retval = watch_i2c_send(dev_addr, &reg, 1);
    if (retval != 0) {
        return retval;
    }
    retval = watch_i2c_receive(dev_addr, bufp, len);
#if PRINT_LIS2DUX_COMM
    printf("Read  Add: %X Reg 0x%02X:", dev_addr, reg);
    for (uint16_t i = 0; i < len; i++) {
        printf(" 0x%02X", bufp[i]);
    }
    printf("\r\n");
#endif
    return retval;
}

static void platform_delay(uint32_t millisec) {
    delay_ms(millisec);
}

static stmdev_ctx_t dev_ctx = {
    .read_reg  = platform_read,
    .write_reg = platform_write,
    .mdelay = platform_delay,
};

typedef enum {
    MOVEMENT_AWAKE_LIS2DW_ASLEEP = 0,
    MOVEMENT_AWAKE_LIS2DW_JUST_WOKE,
    MOVEMENT_AWAKE_LIS2DW_FIRST_SECOND,
    MOVEMENT_AWAKE_LIS2DW_SECOND_SECOND,
    MOVEMENT_AWAKE_LIS2DW_READY_TO_CLEAR_BUFFER,
    MOVEMENT_AWAKE_LIS2DW_COUNTING
} movement_awake_state_lis2dw_t;

static movement_awake_state_lis2dw_t _awake_state_lis2dw = MOVEMENT_AWAKE_LIS2DW_ASLEEP;
static int8_t _lis2dw_reinit_timer = 0;  // We reset the espruino logic when this hits zero
static uint16_t _step_count_prev_lis2dux = 0;  // When the LIS2DUX wakes, its step count resets. This value adds onto it if we get a lower step count

#endif

static uint32_t _total_step_count = 0;
// The last sequence that we have been asked to play while the watch was in deep sleep
static int8_t *_pending_sequence;
static uint16_t _voltage_last_read = 0;
static float _temperature_last_read_c = (float)0xFFFFFFFF;

// The note sequence of the default alarm
int8_t alarm_tune[] = {
    BUZZER_NOTE_C8, 3,
    BUZZER_NOTE_REST, 4,
    BUZZER_NOTE_C8, 3,
    BUZZER_NOTE_REST, 4,
    BUZZER_NOTE_C8, 3,
    BUZZER_NOTE_REST, 4,
    BUZZER_NOTE_C8, 5,
    BUZZER_NOTE_REST, 38,
    -8, 9,
    0
};

int8_t _movement_dst_offset_cache[NUM_ZONE_NAMES] = {0};
#define TIMEZONE_DOES_NOT_OBSERVE (-127)

void cb_mode_btn_interrupt(void);
void cb_light_btn_interrupt(void);
void cb_alarm_btn_interrupt(void);
void cb_start_btn_interrupt(void);
void cb_mode_btn_extwake(void);
void cb_light_btn_extwake(void);
void cb_alarm_btn_extwake(void);
void cb_start_btn_extwake(void);
void cb_minute_alarm_fired(void);
void cb_tick(void);
void cb_mode_btn_timeout_interrupt(void);
void cb_light_btn_timeout_interrupt(void);
void cb_alarm_btn_timeout_interrupt(void);
void cb_start_btn_timeout_interrupt(void);
void cb_single_tap_interrupt(void);
void cb_led_timeout_interrupt(void);
void cb_resign_timeout_interrupt(void);
void cb_sleep_timeout_interrupt(void);
void cb_buzzer_start(void);
void cb_buzzer_stop(void);

void cb_accelerometer_event(void);
void cb_accelerometer_lis2dux_event(void);
void cb_accelerometer_wake(void);
void cb_accelerometer_sleep_change_event(void);

#if __EMSCRIPTEN__
void yield(void) {
}
#else
void yield(void) {
    tud_task();
    cdc_task();
}
#endif

static udatetime_t _movement_convert_date_time_to_udate(watch_date_time_t date_time) {
    return (udatetime_t) {
        .date.dayofmonth = date_time.unit.day,
        .date.dayofweek = dayofweek(UYEAR_FROM_YEAR(date_time.unit.year + WATCH_RTC_REFERENCE_YEAR), date_time.unit.month, date_time.unit.day),
        .date.month = date_time.unit.month,
        .date.year = UYEAR_FROM_YEAR(date_time.unit.year + WATCH_RTC_REFERENCE_YEAR),
        .time.hour = date_time.unit.hour,
        .time.minute = date_time.unit.minute,
        .time.second = date_time.unit.second
    };
}

static watch_buzzer_volume_t _movement_get_buzzer_volume(movement_buzzer_priority_t priority) {
    switch (priority) {
        case BUZZER_PRIORITY_BUTTON:
            return movement_button_volume();
        case BUZZER_PRIORITY_SIGNAL:
        case BUZZER_PRIORITY_ALARM:
            return movement_signal_volume();
        default:
            return WATCH_BUZZER_VOLUME_LOUD;
    }
}

static void _movement_set_top_of_minute_alarm() {
    uint32_t counter = watch_rtc_get_counter();
    uint32_t next_minute_counter;
    watch_date_time_t date_time = watch_rtc_get_date_time();
    uint32_t freq = watch_rtc_get_frequency();
    uint32_t half_freq = freq >> 1;
    uint32_t subsecond_mask = freq - 1;
    uint32_t ticks_per_minute = watch_rtc_get_ticks_per_minute();

    // get the counter at the last second tick
    next_minute_counter = counter & (~subsecond_mask);
    // add/subtract half second shift to sync up second tick with the 1Hz interrupt
    next_minute_counter += (counter & subsecond_mask) >= half_freq ? half_freq : -half_freq;
    // counter at the next top of the minute
    next_minute_counter += (60 - date_time.unit.second) * freq;

    // Since the minute alarm is very important, double/triple check to make sure that it will fire.
    // These are theoretical corner cases that probably can't even happen, but since we do a subtraction
    // above I wanna be certain that we don't schedule the next alarm at a counter value just before the
    // current counter, which would result in the alarm firing after more than one year.
    // This should be robust to the counter overflow, and we should ever iterate once at most.
    if (next_minute_counter == counter) {
        next_minute_counter += ticks_per_minute;
    }

    while ((next_minute_counter - counter) > ticks_per_minute) {
        next_minute_counter += ticks_per_minute;
    }

    movement_volatile_state.minute_counter = next_minute_counter;

    watch_rtc_register_comp_callback_no_schedule(cb_minute_alarm_fired, next_minute_counter, MINUTE_TIMEOUT);
    movement_volatile_state.schedule_next_comp = true;
}

static bool _movement_update_dst_offset_cache(void) {
    uzone_t local_zone;
    udatetime_t udate_time;
    bool dst_changed = false;
    watch_date_time_t system_date_time = watch_rtc_get_date_time();

    for (uint8_t i = 0; i < NUM_ZONE_NAMES; i++) {
        unpack_zone(&zone_defns[i], "", &local_zone);
        watch_date_time_t date_time = watch_utility_date_time_convert_zone(system_date_time, 0, local_zone.offset.hours * 3600 + local_zone.offset.minutes * 60);

        if (!!local_zone.rules_len) {
            // if local zone has DST rules, we need to see if DST applies.
            udate_time = _movement_convert_date_time_to_udate(date_time);
            uoffset_t offset;
            get_current_offset(&local_zone, &udate_time, &offset);
            int8_t new_offset = (offset.hours * 60 + offset.minutes) / OFFSET_INCREMENT;
            if (_movement_dst_offset_cache[i] != new_offset) {
                _movement_dst_offset_cache[i] = new_offset;
                dst_changed = true;
            }
        } else {
            // otherwise set the cache to a constant value that indicates no DST check needs to be performed.
            _movement_dst_offset_cache[i] = TIMEZONE_DOES_NOT_OBSERVE;
        }
    }

    return dst_changed;
}

static inline void _movement_reset_inactivity_countdown(void) {
    rtc_counter_t counter = watch_rtc_get_counter();
    uint32_t freq = watch_rtc_get_frequency();

    watch_rtc_register_comp_callback_no_schedule(
        cb_resign_timeout_interrupt,
        counter + movement_timeout_inactivity_deadlines[movement_state.settings.to_interval] * freq,
        RESIGN_TIMEOUT
    );

    movement_volatile_state.enter_sleep_mode = false;

    if (movement_state.settings.le_interval == 0) {
        watch_rtc_disable_comp_callback_no_schedule(SLEEP_TIMEOUT);
    } else {
        watch_rtc_register_comp_callback_no_schedule(
            cb_sleep_timeout_interrupt,
            //counter + movement_le_inactivity_deadlines[movement_state.settings.le_interval] * freq,
            counter + 5 * freq,
            SLEEP_TIMEOUT
        );
    }

    movement_state.le_mode_and_not_worn_hours = 0;
    movement_volatile_state.woke_for_buzzer = false;
    movement_volatile_state.schedule_next_comp = true;
}

static inline void _movement_disable_inactivity_countdown(void) {
    watch_rtc_disable_comp_callback_no_schedule(RESIGN_TIMEOUT);
    watch_rtc_disable_comp_callback_no_schedule(SLEEP_TIMEOUT);
    movement_volatile_state.schedule_next_comp = true;
}

static void _movement_renew_top_of_minute_alarm(void) {
    // Renew the alarm for a minute from the previous one (ensures no drift)
    movement_volatile_state.minute_counter += watch_rtc_get_ticks_per_minute();
    watch_rtc_register_comp_callback_no_schedule(cb_minute_alarm_fired, movement_volatile_state.minute_counter, MINUTE_TIMEOUT);
    movement_volatile_state.schedule_next_comp = true;
}

#define PRINT_LIS_EVENTS false
static uint64_t _movement_get_accelerometer_events() {
    uint64_t accelerometer_events = 0;
#ifdef I2C_SERCOM
    if (movement_state.has_lis2dw) {
        uint8_t int_src = lis2dw_get_interrupt_source();
#if PRINT_LIS_EVENTS
        printf("_movement_get_accelerometer_events\r\n");
        if (int_src & LIS2DW_REG_ALL_INT_SRC_SLEEP_CHANGE_IA)  printf("Sleep Change IA\r\n");
        if (int_src & LIS2DW_REG_ALL_INT_SRC_6D_IA)            printf("6D IA\r\n");
        if (int_src & LIS2DW_REG_ALL_INT_SRC_SINGLE_TAP)       printf("Single Tap\r\n");
        if (int_src & LIS2DW_REG_ALL_INT_SRC_DOUBLE_TAP)       printf("Double Tap\r\n");
        if (int_src & LIS2DW_REG_ALL_INT_SRC_WU_IA)            printf("Wake Up\r\n");
        if (int_src & LIS2DW_REG_ALL_INT_SRC_FF_IA)            printf("Free Fall\r\n");
#endif
        if (int_src & LIS2DW_REG_ALL_INT_SRC_DOUBLE_TAP) {
            accelerometer_events |= 1ULL << EVENT_DOUBLE_TAP;
        }
        if (int_src & LIS2DW_REG_ALL_INT_SRC_SINGLE_TAP) {
            accelerometer_events |= 1ULL << EVENT_SINGLE_TAP;
        }
    }
    else if (movement_state.has_lis2dux) {
        lis2dux12_all_sources_t int_src;
        lis2dux12_all_sources_get(&dev_ctx, &int_src);
#if PRINT_LIS_EVENTS
        printf("_movement_get_accelerometer_events\r\n");
        if (int_src.drdy)             printf("drdy:             %d\r\n", int_src.drdy);
        if (int_src.free_fall)       printf("free_fall:        %d\r\n", int_src.free_fall);
        if (int_src.wake_up)         printf("wake_up:          %d\r\n", int_src.wake_up);
        if (int_src.wake_up_x)       printf("wake_up_x:        %d\r\n", int_src.wake_up_x);
        if (int_src.wake_up_y)       printf("wake_up_y:        %d\r\n", int_src.wake_up_y);
        if (int_src.wake_up_z)       printf("wake_up_z:        %d\r\n", int_src.wake_up_z);
        if (int_src.single_tap)      printf("single_tap:       %d\r\n", int_src.single_tap);
        if (int_src.double_tap)      printf("double_tap:       %d\r\n", int_src.double_tap);
        if (int_src.triple_tap)      printf("triple_tap:       %d\r\n", int_src.triple_tap);
        if (int_src.six_d)           printf("six_d:            %d\r\n", int_src.six_d);
        if (int_src.six_d_xl)        printf("six_d_xl:         %d\r\n", int_src.six_d_xl);
        if (int_src.six_d_xh)        printf("six_d_xh:         %d\r\n", int_src.six_d_xh);
        if (int_src.six_d_yl)        printf("six_d_yl:         %d\r\n", int_src.six_d_yl);
        if (int_src.six_d_yh)        printf("six_d_yh:         %d\r\n", int_src.six_d_yh);
        if (int_src.six_d_zl)        printf("six_d_zl:         %d\r\n", int_src.six_d_zl);
        if (int_src.six_d_zh)        printf("six_d_zh:         %d\r\n", int_src.six_d_zh);
        if (int_src.sleep_change)    printf("sleep_change:     %d\r\n", int_src.sleep_change);
        if (int_src.sleep_state)     printf("sleep_state:      %d\r\n", int_src.sleep_state);
#endif
        if (int_src.double_tap) {
            accelerometer_events |= 1ULL << EVENT_DOUBLE_TAP;
        }

        if (int_src.single_tap) {
            accelerometer_events |= 1ULL << EVENT_SINGLE_TAP;
        }
    }
#endif

    return accelerometer_events;
}

static void _movement_handle_button_presses(uint64_t pending_events) {
    bool any_up = false;
    bool any_down = false;
    bool any_long = false;

    movement_button_t* buttons[4] = {
        &movement_volatile_state.mode_button,
        &movement_volatile_state.light_button,
        &movement_volatile_state.alarm_button,
        &movement_volatile_state.start_button
    };

    uint64_t button_events_masks[4] = {
        _movement_mode_button_events_mask,
        _movement_light_button_events_mask,
        _movement_alarm_button_events_mask,
        _movement_start_button_events_mask
    };

#ifdef FORCE_GSHOCK_LCD_TYPE
    for (uint8_t i = 0; i < 4; i++) {  // START button logic only runs on the G-Shock
#else
    for (uint8_t i = 0; i < 3; i++) {
#endif
        movement_button_t* button = buttons[i];

        // If a button down occurred
        if (pending_events & (1ULL << button->down_event)) {
            watch_rtc_register_comp_callback_no_schedule(button->cb_longpress, button->down_timestamp + MOVEMENT_LONG_PRESS_TICKS, button->timeout_index);
            any_down = true;
            // this button's events will start getting passed to the face
            movement_volatile_state.passthrough_events &= ~button_events_masks[i];
        }

        // If a long press occurred
        if (pending_events & (1ULL << (button->down_event + 2))) {
            watch_rtc_register_comp_callback_no_schedule(button->cb_longpress, button->down_timestamp + MOVEMENT_REALLY_LONG_PRESS_TICKS, button->timeout_index);
            any_long = true;
        }

        // If a really long press occurred
        if (pending_events & (1ULL << (button->down_event + 4))) {
            watch_rtc_register_comp_callback_no_schedule(button->cb_longpress, button->down_timestamp + MOVEMENT_MAX_LONG_PRESS_TICKS, button->timeout_index);
            any_long = true;
        }

        // If a button up or button long up occurred
        if (pending_events & (
            (1ULL << (button->down_event + 1)) |
            (1ULL << (button->down_event + 3)) |
            (1ULL << (button->down_event + 5))
        )) {
            // We cancel the timeout if it hasn't fired yet
            watch_rtc_disable_comp_callback_no_schedule(button->timeout_index);
            any_up = true;
        }
    }

    if (any_down) {
        // force alarm off if the user pressed a button.
        watch_buzzer_abort_sequence();

        // Delay auto light off if the user is still interacting with the watch.
        if (movement_state.light_on) {
            movement_illuminate_led();
        }
    }

    if (any_down || any_up || any_long) {
        _movement_reset_inactivity_countdown();
        movement_volatile_state.schedule_next_comp = true;
    }
}

static void _check_for_deep_sleep(void) {
    if(movement_state.settings.screen_off_after_le != MOVEMENT_LE_SCREEN_OFF_ENABLE) return;
    if (movement_state.is_deep_sleeping) return;
    if (!movement_volatile_state.is_sleeping) return;
    if (_temperature_last_read_c == (float)0xFFFFFFFF) return;
    if (_temperature_last_read_c >= MOVEMENT_TEMPERATURE_ASSUME_WEARING) {
        movement_state.le_mode_and_not_worn_hours = 0;
    } else if (MOVEMENT_HOURS_BEFORE_DEEPSLEEP > movement_state.le_mode_and_not_worn_hours) {
        movement_state.le_mode_and_not_worn_hours++;
    } else {
        // Re-check temperature in case the user wore the watch after the last reading.
        float temperature = movement_get_temperature();
        if (temperature >= MOVEMENT_TEMPERATURE_ASSUME_WEARING) {
            movement_state.le_mode_and_not_worn_hours = 0;
        } else {
            movement_request_deep_sleep();
        }
    }
}

static void _movement_handle_top_of_minute(void) {
    watch_date_time_t date_time = movement_get_local_date_time();

    // update the DST offset cache every 30 minutes, since someplace in the world could change.
    if (date_time.unit.minute % 30 == 0) {
        _movement_update_dst_offset_cache();
    }

    // Don't turn off the display during hour where people are unlikely to wear it
    if (date_time.unit.minute == 0 && movement_in_daytime_interval(date_time.unit.hour)) {
        _check_for_deep_sleep();
    }

    enable_disable_step_count_times(date_time);
    for(uint8_t i = 0; i < MOVEMENT_NUM_FACES; i++) {
        // For each face that offers an advisory...
        if (watch_faces[i].advise != NULL) {
            // ...we ask for one.
            movement_watch_face_advisory_t advisory = watch_faces[i].advise(watch_face_contexts[i]);

            // If it wants a background task...
            if (advisory.wants_background_task) {
                // we give it one. pretty straightforward!
                movement_event_t background_event = { EVENT_BACKGROUND_TASK, 0 };
                watch_faces[i].loop(background_event, watch_face_contexts[i]);
            }

            // TODO: handle other advisory types
        }
    }
}

static void _movement_handle_scheduled_tasks(void) {
    watch_date_time_t date_time = watch_rtc_get_date_time();
    uint8_t num_active_tasks = 0;

    for(uint8_t i = 0; i < MOVEMENT_NUM_FACES; i++) {
        if (scheduled_tasks[i].reg) {
            if (scheduled_tasks[i].reg <= date_time.reg) {
                scheduled_tasks[i].reg = 0;
                movement_event_t background_event = { EVENT_BACKGROUND_TASK, 0 };
                watch_faces[i].loop(background_event, watch_face_contexts[i]);
                // check if loop scheduled a new task
                if (scheduled_tasks[i].reg) {
                    num_active_tasks++;
                }
            } else {
                num_active_tasks++;
            }
        }
    }

    if (num_active_tasks == 0) {
        movement_state.has_scheduled_background_task = false;
    } else {
        _movement_reset_inactivity_countdown();
    }
}

static void movement_set_location_if_needed(void) {
#if defined(MOVEMENT_DEFAULT_LATITUDE) && defined(MOVEMENT_DEFAULT_LONGITUDE)
    // If there's no location set on the watch already, set it to a default.
    movement_location_t location = {0};
    filesystem_read_file("location.u32", (char *) &location.reg, sizeof(movement_location_t));
    if (location.reg == 0) {
        movement_location_t location;
        location.bit.latitude = MOVEMENT_DEFAULT_LATITUDE;
        location.bit.longitude = MOVEMENT_DEFAULT_LONGITUDE;
        filesystem_write_file("location.u32", (char *) &location.reg, sizeof(movement_location_t));
    }
#endif
}

void movement_request_tick_frequency(uint8_t freq) {
    // Movement requires at least a 1 Hz tick.
    // If we are asked for an invalid frequency, default back to 1 Hz.
    if (freq == 0 || __builtin_popcount(freq) != 1) freq = 1;

    // disable all periodic callbacks
    watch_rtc_disable_matching_periodic_callbacks(0xFF);

    // this left-justifies the period in a 32-bit integer.
    uint32_t tmp = (freq & 0xFF) << 24;
    // now we can count the leading zeroes to get the value we need.
    // 0x01 (1 Hz) will have 7 leading zeros for PER7. 0x80 (128 Hz) will have no leading zeroes for PER0.
    uint8_t per_n = __builtin_clz(tmp);

    movement_state.tick_frequency = freq;
    movement_state.tick_pern = per_n;

    watch_rtc_register_periodic_callback(cb_tick, freq);
}

uint8_t movement_get_color_val(uint8_t led_color) {
#if defined(FORCE_GSHOCK_LCD_TYPE) && !__EMSCRIPTEN__
    // Hardcoded from manual brightness testing.
    switch (led_color)
    {
    case 1:
        return 250;
    case 2:
        return 240;
    case 3:
        return 220;
    case 4:
        return 180;
    case 5:
        return 150;
    case 6:
        return 100;
    case 7:
        return 10;
    case 0:
    default:
        return 0;
    }
#else
    // this bitwise math turns #0000 into #0000000, #111 into #11111111, etc.
    return (led_color >> 1) | (led_color << 2) | (led_color << 5);
#endif
}

void movement_illuminate_led(void) {
    if (movement_state.settings.led_duration != 0b111) {
        movement_state.light_on = true;
        watch_set_led_color_rgb(movement_get_color_val(movement_state.settings.led_red_color),
                                movement_get_color_val(movement_state.settings.led_green_color),
                                movement_get_color_val(movement_state.settings.led_blue_color));
        if (movement_state.settings.led_duration == 0) {
            // Do nothing it'll be turned off on button release
        } else {
            // Set a timeout to turn off the light
            rtc_counter_t counter = watch_rtc_get_counter();
            uint32_t freq = watch_rtc_get_frequency();
            watch_rtc_register_comp_callback_no_schedule(
                cb_led_timeout_interrupt,
                counter + (movement_state.settings.led_duration * 2 - 1) * freq,
                LED_TIMEOUT
            );
            movement_volatile_state.schedule_next_comp = true;
        }
    }
}

void movement_force_led_on(uint8_t red, uint8_t green, uint8_t blue) {
    // this is hacky, we need a way for watch faces to set an arbitrary color and prevent Movement from turning it right back off.
    movement_state.light_on = true;
    watch_set_led_color_rgb(red, green, blue);
    // The led will stay on until movement_force_led_off is called, so disable the led timeout in case we were in the middle of it.
    watch_rtc_disable_comp_callback_no_schedule(LED_TIMEOUT);
    movement_volatile_state.schedule_next_comp = true;
}

void movement_force_led_off(void) {
    movement_state.light_on = false;
    // The led timeout probably already triggered, but still disable just in case we are switching off the light by other means
    watch_rtc_disable_comp_callback_no_schedule(LED_TIMEOUT);
    movement_volatile_state.schedule_next_comp = true;
    watch_set_led_off();
}

bool can_go_to_teriary_face(void) {
    return (MOVEMENT_TERIARY_FACE_INDEX && MOVEMENT_TERIARY_FACE_INDEX < MOVEMENT_NUM_FACES);
}

void go_to_teriary_face(void) {
    movement_move_to_face(MOVEMENT_TERIARY_FACE_INDEX);
}

bool movement_default_loop_handler(movement_event_t event) {
    switch (event.event_type) {
        case EVENT_MODE_BUTTON_UP:
            if (movement_state.current_face_idx == MOVEMENT_TERIARY_FACE_INDEX - 1) {
                movement_move_to_face(0);
            } else if (movement_state.current_face_idx == MOVEMENT_NUM_FACES - 1) {
                go_to_teriary_face();
            } else {
                movement_move_to_next_face();
            }
            break;
        case EVENT_LIGHT_BUTTON_DOWN:
            movement_illuminate_led();
            break;
        case EVENT_LIGHT_BUTTON_UP:
        case EVENT_LIGHT_LONG_UP:
            if (movement_state.settings.led_duration == 0) {
                movement_force_led_off();
            }
            break;
        case EVENT_START_BUTTON_UP:
            if (movement_state.current_face_idx == 0) {
                go_to_teriary_face();
            } else if (movement_state.current_face_idx != (int16_t)MOVEMENT_TERIARY_FACE_INDEX) {
                movement_move_to_previous_face();
            } else {
                movement_move_to_face(0);
            }
            break;
        case EVENT_MODE_LONG_PRESS:
            if (MOVEMENT_SECONDARY_FACE_INDEX && movement_state.current_face_idx == 0) {
                movement_move_to_face(MOVEMENT_SECONDARY_FACE_INDEX);
            } else {
                movement_move_to_face(0);
            }
            break;
        default:
            break;
    }

    return true;
}

void movement_move_to_face(uint8_t watch_face_index) {
    movement_state.watch_face_changed = true;
    movement_state.next_face_idx = watch_face_index;
}

void movement_move_to_next_face(void) {
    uint16_t face_max;
    if ((MOVEMENT_TERIARY_FACE_INDEX > 0) && (movement_state.current_face_idx == MOVEMENT_NUM_FACES - 1)) {
        go_to_teriary_face();
        return;
    }
    if (MOVEMENT_TERIARY_FACE_INDEX > 0 && MOVEMENT_SECONDARY_FACE_INDEX > 0) {
        face_max = (movement_state.current_face_idx < (int16_t)MOVEMENT_SECONDARY_FACE_INDEX) ? MOVEMENT_SECONDARY_FACE_INDEX : 
                (movement_state.current_face_idx < (int16_t)MOVEMENT_TERIARY_FACE_INDEX) ? MOVEMENT_TERIARY_FACE_INDEX : MOVEMENT_NUM_FACES;
    } else if (MOVEMENT_TERIARY_FACE_INDEX) {
        face_max = (movement_state.current_face_idx < (int16_t)MOVEMENT_TERIARY_FACE_INDEX) ? MOVEMENT_TERIARY_FACE_INDEX : MOVEMENT_NUM_FACES;
    } else if (MOVEMENT_SECONDARY_FACE_INDEX) {
        face_max = (movement_state.current_face_idx < (int16_t)MOVEMENT_SECONDARY_FACE_INDEX) ? MOVEMENT_SECONDARY_FACE_INDEX : MOVEMENT_NUM_FACES;
    } else {
        face_max = MOVEMENT_NUM_FACES;
    }
    movement_move_to_face((movement_state.current_face_idx + 1) % face_max);
}

void movement_move_to_previous_face(void) {
    uint16_t face_min;
    uint16_t face_max;
    if ((MOVEMENT_TERIARY_FACE_INDEX > 0) && (movement_state.current_face_idx == MOVEMENT_TERIARY_FACE_INDEX)) {
        movement_move_to_face(MOVEMENT_NUM_FACES - 1);
        return;
    }
    if (MOVEMENT_TERIARY_FACE_INDEX > 0 && MOVEMENT_SECONDARY_FACE_INDEX > 0) {
        if (movement_state.current_face_idx < (int16_t)MOVEMENT_SECONDARY_FACE_INDEX) {
            face_min = 0;
            face_max = MOVEMENT_SECONDARY_FACE_INDEX;
        } else if (movement_state.current_face_idx < (int16_t)MOVEMENT_TERIARY_FACE_INDEX) {
            face_min = MOVEMENT_SECONDARY_FACE_INDEX;
            face_max = MOVEMENT_TERIARY_FACE_INDEX;
        } else {
            face_min = MOVEMENT_TERIARY_FACE_INDEX;
            face_max = MOVEMENT_NUM_FACES;
        }
    } else if (MOVEMENT_TERIARY_FACE_INDEX > 0) {
        if (movement_state.current_face_idx < (int16_t)MOVEMENT_TERIARY_FACE_INDEX) {
            face_min = 0;
            face_max = MOVEMENT_TERIARY_FACE_INDEX;
        } else {
            face_min = MOVEMENT_TERIARY_FACE_INDEX;
            face_max = MOVEMENT_NUM_FACES;
        }
    } else if (MOVEMENT_SECONDARY_FACE_INDEX > 0) {
        if (movement_state.current_face_idx < (int16_t)MOVEMENT_SECONDARY_FACE_INDEX) {
            face_min = 0;
            face_max = MOVEMENT_SECONDARY_FACE_INDEX;
        } else {
            face_min = MOVEMENT_SECONDARY_FACE_INDEX;
            face_max = MOVEMENT_NUM_FACES;
        }
    } else {
        face_min = 0;
        face_max = MOVEMENT_NUM_FACES;
    }
    if (movement_state.current_face_idx == face_min) {
        movement_move_to_face(face_max - 1);
    } else {
        movement_move_to_face(movement_state.current_face_idx - 1);
    }
}

void movement_jump_over_face(void) {
    if (movement_state.current_face_idx < movement_state.previous_face_idx) {
        movement_move_to_previous_face();
    } else {
        movement_move_to_next_face();
    }
}

void movement_schedule_background_task(watch_date_time_t date_time) {
    movement_schedule_background_task_for_face(movement_state.current_face_idx, date_time);
}

void movement_cancel_background_task(void) {
    movement_cancel_background_task_for_face(movement_state.current_face_idx);
}

void movement_schedule_background_task_for_face(uint8_t watch_face_index, watch_date_time_t date_time) {
    watch_date_time_t now = watch_rtc_get_date_time();
    if (date_time.reg > now.reg) {
        movement_state.has_scheduled_background_task = true;
        scheduled_tasks[watch_face_index].reg = date_time.reg;
    }
}

void movement_cancel_background_task_for_face(uint8_t watch_face_index) {
    scheduled_tasks[watch_face_index].reg = 0;
    bool other_tasks_scheduled = false;
    for(uint8_t i = 0; i < MOVEMENT_NUM_FACES; i++) {
        if (scheduled_tasks[i].reg != 0) {
            other_tasks_scheduled = true;
            break;
        }
    }
    movement_state.has_scheduled_background_task = other_tasks_scheduled;
}

void movement_request_sleep(void) {
    movement_volatile_state.enter_sleep_mode = true;
    movement_volatile_state.woke_for_buzzer = false;
}

static void movement_begin_deep_sleep(void) {
    if (!movement_volatile_state.is_sleeping) {
        movement_request_sleep();
    }
    movement_state.is_deep_sleeping = true;
    if (movement_state.counting_steps) movement_disable_step_count(true);
    if (movement_state.tap_enabled) movement_disable_tap_detection_if_available();
    watch_disable_display();
}

void movement_request_deep_sleep(void) {
    movement_volatile_state.enter_deep_sleep_mode = true;
}

bool movement_is_deep_sleeping(void) {
    return movement_state.is_deep_sleeping;
}

void movement_request_wake() {
    movement_volatile_state.exit_sleep_mode = true;
    movement_state.is_deep_sleeping = false;
    _movement_reset_inactivity_countdown();
#if __EMSCRIPTEN__
    _wake_up_simulator();
#endif
}

void cb_buzzer_start(void) {
    movement_volatile_state.is_buzzing = true;
}

void cb_buzzer_stop(void) {
    movement_volatile_state.is_buzzing = false;
    movement_volatile_state.pending_sequence_priority = 0;
}

static inline bool buzzing_not_allowed(void) {
    return movement_state.is_deep_sleeping || movement_volatile_state.enter_deep_sleep_mode;
}

void watch_buzzer_play_sequence(int8_t *note_sequence, void (*callback_on_end)(void)) {
    if (buzzing_not_allowed()) return;
    watch_buzzer_play_sequence_with_volume(note_sequence, callback_on_end, movement_signal_volume());
}

void watch_buzzer_play_raw_source(watch_buzzer_raw_source_t raw_source, void* userdata, watch_cb_t callback_on_end) {
    if (buzzing_not_allowed()) return;
    watch_buzzer_play_raw_source_with_volume(raw_source, userdata, callback_on_end, movement_signal_volume());
}

void watch_buzzer_play_note(watch_buzzer_note_t note, uint16_t duration_ms) {
    if (buzzing_not_allowed()) return;
    watch_buzzer_play_note_with_volume(note, duration_ms, movement_signal_volume());
}

void movement_play_note(watch_buzzer_note_t note, uint16_t duration_ms) {
    static int8_t single_note_sequence[3];

    single_note_sequence[0] = note;
    // 64 ticks per second for the tc0
    // Each tick is approximately 15ms
    uint16_t duration = duration_ms / 15;
    if (duration > 127) duration = 127;
    single_note_sequence[1] = (int8_t)duration;
    single_note_sequence[2] = 0;

    movement_play_sequence(single_note_sequence, BUZZER_PRIORITY_BUTTON);
}

void movement_play_signal(void) {
    movement_play_sequence(signal_tune, BUZZER_PRIORITY_SIGNAL);
}

void movement_play_birthday_signal(void) {
#if defined(MOVEMENT_BIRTH_MONTH) && defined(MOVEMENT_BIRTH_DAY)
    movement_play_sequence(signal_tune_happy_birthday, BUZZER_PRIORITY_SIGNAL);
#endif
}

bool movement_get_today_is_birthday(void) {
#if defined(MOVEMENT_BIRTH_MONTH) && defined(MOVEMENT_BIRTH_DAY)
    watch_date_time_t date_time = movement_get_local_date_time();
    if (date_time.unit.month == MOVEMENT_BIRTH_MONTH && date_time.unit.day == MOVEMENT_BIRTH_DAY) {
        return true;
    }
#endif
    return false;
}

void movement_play_alarm(void) {
    movement_play_sequence(alarm_tune, BUZZER_PRIORITY_ALARM);
}

void movement_play_alarm_beeps(uint8_t rounds, watch_buzzer_note_t alarm_note) {
    // Ugly but necessary to avoid breaking backward compatibility with some faces.
    // Create an alarm tune on the fly with the specified note and repetition.
    static int8_t custom_alarm_tune[19];

    if (rounds == 0) rounds = 1;
    if (rounds > 20) rounds = 20;

    for (uint8_t i = 0; i < 9; i++) {
        uint8_t note_idx = i * 2;
        uint8_t duration_idx = note_idx + 1;

        int8_t note = alarm_tune[note_idx];
        int8_t duration = alarm_tune[duration_idx];

        if (note == BUZZER_NOTE_C8) {
            note = alarm_note;
        } else if (note < 0) {
            duration = rounds;
        }

        custom_alarm_tune[note_idx] = note;
        custom_alarm_tune[duration_idx] = duration;
    }

    custom_alarm_tune[18] = 0;

    movement_play_sequence(custom_alarm_tune, BUZZER_PRIORITY_ALARM);
}

void movement_play_sequence(int8_t *note_sequence, movement_buzzer_priority_t priority) {
    if (buzzing_not_allowed()) return;
    // Priority is used to ensure that lower priority sequences don't cancel higher priority ones
    // Priotity order: alarm(2) > signal(1) > note(0)
    if (priority < movement_volatile_state.pending_sequence_priority) {
        return;
    }

    movement_volatile_state.pending_sequence_priority = priority;

    // The tcc is off during sleep, we can't play immediately.
    // Ask to wake up the watch.
    if (movement_volatile_state.is_sleeping) {
        _pending_sequence = note_sequence;
        movement_volatile_state.has_pending_sequence = true;
        movement_volatile_state.exit_sleep_mode = true;
    } else {
        watch_buzzer_play_sequence_with_volume(note_sequence, NULL, _movement_get_buzzer_volume(priority));
    }
}

uint8_t movement_claim_backup_register(void) {
    // We use backup register 7 in watch_rtc to keep track of the reference time
    if (movement_state.next_available_backup_register >= 7) return 0;
    return movement_state.next_available_backup_register++;
}

int32_t movement_get_current_timezone_offset_for_zone(uint8_t zone_index) {
    int8_t cached_dst_offset = _movement_dst_offset_cache[zone_index];

    if (cached_dst_offset == TIMEZONE_DOES_NOT_OBSERVE) {
        // if time zone doesn't observe DST, we can just return the standard time offset from the zone definition.
        return (int32_t)zone_defns[zone_index].offset_inc_minutes * OFFSET_INCREMENT * 60;
    } else {
        // otherwise, we've precalculated the offset for this zone and can return it.
        return (int32_t)cached_dst_offset * OFFSET_INCREMENT * 60;
    }
}

int32_t movement_get_current_timezone_offset(void) {
    return movement_get_current_timezone_offset_for_zone(movement_state.settings.time_zone);
}

int32_t movement_get_timezone_offset_for_date_in_zone(watch_date_time_t date_time, uint8_t zone_index) {
    int8_t cached_dst_offset = _movement_dst_offset_cache[zone_index];

    if (cached_dst_offset == TIMEZONE_DOES_NOT_OBSERVE) {
        return (int32_t)zone_defns[zone_index].offset_inc_minutes * OFFSET_INCREMENT * 60;
    }

    // Compute the offset for the given date using the zone's DST rules
    uzone_t local_zone;
    unpack_zone(&zone_defns[zone_index], "", &local_zone);
    udatetime_t udt = _movement_convert_date_time_to_udate(date_time);
    uoffset_t offset;
    get_current_offset(&local_zone, &udt, &offset);
    return (int32_t)(offset.hours * 60 + offset.minutes) * 60;
}

int32_t movement_get_timezone_offset_for_date(watch_date_time_t date_time) {
    return movement_get_timezone_offset_for_date_in_zone(date_time, movement_state.settings.time_zone);
}

int32_t movement_get_timezone_index(void) {
    return movement_state.settings.time_zone;
}

void movement_set_timezone_index(uint8_t value) {
    movement_state.settings.time_zone = value;
}

watch_date_time_t movement_get_utc_date_time(void) {
    return watch_rtc_get_date_time();
}

watch_date_time_t movement_get_date_time_in_zone(uint8_t zone_index) {
    int32_t offset = movement_get_current_timezone_offset_for_zone(zone_index);
    unix_timestamp_t timestamp = watch_rtc_get_unix_time();
    return watch_utility_date_time_from_unix_time(timestamp, offset);
}

watch_date_time_t movement_get_local_date_time(void) {
    static struct {
        unix_timestamp_t timestamp;
        rtc_date_time_t datetime;
    } cached_date_time = {.datetime.reg=0, .timestamp=0};

    unix_timestamp_t timestamp = watch_rtc_get_unix_time();

    if (timestamp != cached_date_time.timestamp) {
        cached_date_time.timestamp = timestamp;
        cached_date_time.datetime = watch_utility_date_time_from_unix_time(timestamp, movement_get_current_timezone_offset());
    }

    return cached_date_time.datetime;
}

uint32_t movement_get_utc_timestamp(void) {
    return watch_rtc_get_unix_time();
}

uint8_t movement_get_current_face_section(void) {  // Returns 1 if we're on the primary faces, 2 on secondary, 3 on teriary
    if (movement_state.current_face_idx >= (int16_t)MOVEMENT_TERIARY_FACE_INDEX) {
        return 3;
    } else if (movement_state.current_face_idx >= (int16_t)MOVEMENT_SECONDARY_FACE_INDEX) {
        return 2;
    } else {
        return 1;
    }
}

void movement_set_utc_date_time(watch_date_time_t date_time) {
    movement_set_utc_timestamp(watch_utility_date_time_to_unix_time(date_time, 0));
}

void movement_set_local_date_time(watch_date_time_t date_time) {
    int32_t current_offset = movement_get_current_timezone_offset();
    movement_set_utc_timestamp(watch_utility_date_time_to_unix_time(date_time, current_offset));
}

uint8_t get_step_count_start_hour(void) {
    return MOVEMENT_STEP_COUNT_START;
}

uint8_t get_step_count_end_hour(void) {
    return MOVEMENT_STEP_COUNT_END;
}

bool movement_in_step_counter_interval(uint8_t hour) {
    switch (movement_get_when_to_count_steps())
    {
    case MOVEMENT_SC_ALWAYS:
        return true;
    case MOVEMENT_SC_DAYTIME:
        return hour >= MOVEMENT_STEP_COUNT_START && hour < MOVEMENT_STEP_COUNT_END;
    default:
        return false;
    }
}

#define MOVEMENT_STEP_COUNT_LOW_BATTERY_VOLTAGE_THRESHOLD 1
#define MOVEMENT_STEP_COUNT_HIGH_BATTERY_VOLTAGE_THRESHOLD 2
static bool movement_step_in_low_battery = false;
bool movement_step_counter_in_low_battery(void) {
#if BUILD_TO_SHARE
    return false;
#endif
    if (_voltage_last_read == 0) {
        movement_watch_get_vcc_voltage();
    }
    if (_voltage_last_read < MOVEMENT_STEP_COUNT_LOW_BATTERY_VOLTAGE_THRESHOLD) {
        movement_step_in_low_battery = true;
    } else if (_voltage_last_read >= MOVEMENT_STEP_COUNT_HIGH_BATTERY_VOLTAGE_THRESHOLD) {
        movement_step_in_low_battery = false;
    }
    return movement_step_in_low_battery;
}

uint8_t get_daytime_start_hour(void) {
    return MOVEMENT_DAYTIME_START;
}

uint8_t get_daytime_end_hour(void) {
    return MOVEMENT_DAYTIME_END;
}


bool movement_in_daytime_interval(uint8_t hour) {
    return hour >= MOVEMENT_DAYTIME_START && hour < MOVEMENT_DAYTIME_END;
}

void movement_set_utc_timestamp(uint32_t timestamp) {
    watch_rtc_set_unix_time(timestamp);

    // If the time was changed, the top of the minute alarm needs to be reset accordingly
    _movement_set_top_of_minute_alarm();

    // this may seem wasteful, but if the user's local time is in a zone that observes DST,
    // they may have just crossed a DST boundary, which means the next call to this function
    // could require a different offset to force local time back to UTC. Quelle horreur!
    _movement_update_dst_offset_cache();
}


bool movement_button_should_sound(void) {
    return movement_state.settings.button_should_sound;
}

void movement_set_button_should_sound(bool value) {
    movement_state.settings.button_should_sound = value;
}

watch_buzzer_volume_t movement_button_volume(void) {
    return movement_state.settings.button_volume;
}

void movement_set_button_volume(watch_buzzer_volume_t value) {
    movement_state.settings.button_volume = value;
}

watch_buzzer_volume_t movement_signal_volume(void) {
    return movement_state.settings.signal_volume;
}

void movement_set_signal_volume(watch_buzzer_volume_t value) {
    movement_state.settings.signal_volume = value;
}

bool movement_has_thermistor(void) {
    return movement_state.has_thermistor;
}

void movement_toggle_using_thermistor(void) {
    if (movement_state.has_thermistor) {
        thermistor_driver_disable();
        movement_state.has_thermistor = false;
    } else {
        movement_state.has_thermistor = thermistor_driver_init();
    }
}

uint8_t movement_get_blink_in_sleep(void) {
    // 0 = No blinking
    // 1 = blink date
    // 2 = blink colon
    // 3 = blink both
    return movement_state.settings.blink_in_sleep;
}

void movement_set_blink_in_sleep(uint8_t value) {
    movement_state.settings.blink_in_sleep = value;
}

bool movement_wake_on_motion_allowed(void) {
    return MOVEMENT_WAKE_ON_MOTION && movement_state.has_lis2dw;
}

bool movement_get_wake_on_motion(void) {
    return movement_state.settings.wake_on_motion;
}

void movement_set_wake_on_motion(bool value) {
    movement_state.settings.wake_on_motion = value;
}

movement_step_count_option_t movement_get_when_to_count_steps(void) {
    if (movement_state.has_lis2dw || movement_state.has_lis2dux) return movement_state.settings.when_to_count_steps;
    return MOVEMENT_SC_NOT_INSTALLED;
}

void movement_set_when_to_count_steps(movement_step_count_option_t value) {
    movement_state.settings.when_to_count_steps = value;
}

movement_clock_mode_t movement_clock_mode_24h(void) {
    return movement_state.settings.clock_mode_24h;
}

void movement_set_clock_mode_24h(movement_clock_mode_t value) {
    movement_state.settings.clock_mode_24h = value;
}

bool movement_clock_mode_toggle(void) {
    return movement_state.settings.clock_mode_toggle;
}

bool movement_clock_has_leading_zeroes(void) {
    return (movement_state.settings.clock_mode_24h == MOVEMENT_CLOCK_MODE_012H
        || movement_state.settings.clock_mode_24h == MOVEMENT_CLOCK_MODE_024H);
}

bool movement_clock_is_24h(void) {
    return (movement_state.settings.clock_mode_24h == MOVEMENT_CLOCK_MODE_24H
        || movement_state.settings.clock_mode_24h == MOVEMENT_CLOCK_MODE_024H);
}

void movement_set_clock_mode_toggle(bool value) {
    movement_state.settings.clock_mode_toggle = value;
}

bool movement_use_imperial_units(void) {
    return movement_state.settings.use_imperial_units;
}

void movement_set_use_imperial_units(bool value) {
    movement_state.settings.use_imperial_units = value;
}

uint8_t movement_get_fast_tick_timeout(void) {
    return movement_state.settings.to_interval;
}

void movement_set_fast_tick_timeout(uint8_t value) {
    movement_state.settings.to_interval = value;
}

movement_low_energy_screen_off_t movement_get_low_energy_screen_off_setting(void) {
    return movement_state.settings.screen_off_after_le;
}

void movement_set_low_energy_screen_off_setting(movement_low_energy_screen_off_t value) {
    movement_state.settings.screen_off_after_le = value;
}

uint8_t movement_get_low_energy_timeout(void) {
    return movement_state.settings.le_interval;
}

void movement_set_low_energy_timeout(uint8_t value) {
    movement_state.settings.le_interval = value;
}

movement_color_t movement_backlight_color(void) {
    return (movement_color_t) {
        .red = movement_state.settings.led_red_color,
        .green = movement_state.settings.led_green_color,
        .blue = movement_state.settings.led_blue_color
    };
}

void movement_set_backlight_color(movement_color_t color) {
    movement_state.settings.led_red_color = color.red;
    movement_state.settings.led_green_color = color.green;
    movement_state.settings.led_blue_color = color.blue;
}

uint8_t movement_get_backlight_dwell(void) {
    return movement_state.settings.led_duration;
}

void movement_set_backlight_dwell(uint8_t value) {
    movement_state.settings.led_duration = value;
}

movement_hourly_chime_t movement_get_hourly_chime_times(void) {
    return movement_state.settings.hourly_chime_times;
}

void movement_set_hourly_chime_times(uint8_t value) {
    movement_state.settings.hourly_chime_times = value;
}

void movement_store_settings(void) {
    movement_settings_t old_settings;
    movement_settings_t new_settings = movement_state.settings;
    filesystem_read_file("settings.u32", (char *)&old_settings, sizeof(movement_settings_t));
    if (memcmp(&new_settings, &old_settings, sizeof(movement_settings_t))) {
        filesystem_write_file("settings.u32", (char *)&movement_state.settings, sizeof(movement_settings_t));
    }
}

bool movement_alarm_enabled(void) {
    return movement_state.alarm_enabled;
}

void movement_set_alarm_enabled(bool value) {
    movement_state.alarm_enabled = value;
}

bool movement_enable_tap_detection_if_available(bool enable_double_tap) {
#ifdef I2C_SERCOM
    if (movement_state.has_lis2dw) {

        if (movement_state.counting_steps) {
            movement_state.count_steps_keep_off = true;
            // Step Counter uses a frequency of 12.5Hz, so the 4000Hz reading of tap detection will throw things off
            movement_disable_step_count(true);
        }

        // configure tap duration threshold and enable Z axis
        lis2dw_configure_tap_threshold(0, 0, 12, LIS2DW_REG_TAP_THS_Z_Z_AXIS_ENABLE);
        lis2dw_configure_tap_duration(MOVEMENT_DOUBLE_TAP_LATANCY, MOVEMENT_DOUBLE_TAP_QUIET, MOVEMENT_DOUBLE_TAP_SHOCK);

        // ramp data rate up to 400 Hz and high performance mode
        lis2dw_set_low_noise_mode(true);
        lis2dw_set_data_rate(LIS2DW_DATA_RATE_HP_400_HZ);
        lis2dw_set_mode(LIS2DW_MODE_LOW_POWER);

        if (enable_double_tap) {
            lis2dw_enable_double_tap();
        }

        // Settling time (1 sample duration, i.e. 1/400Hz)
        delay_ms(3);

        // enable tap detection on INT1/A3.
        uint8_t int1_sources = LIS2DW_CTRL4_INT1_SINGLE_TAP;
        if (enable_double_tap) {
            int1_sources |= LIS2DW_CTRL4_INT1_DOUBLE_TAP;
            movement_state.double_tap_enabled = true;
        }
        lis2dw_configure_int1(int1_sources);
        movement_state.tap_enabled = true;

        return true;
    }
    else if (movement_state.has_lis2dux) {
        lis2dux12_md_t md;
        lis2dux12_tap_config_t val;
        lis2dux12_pin_int_route_t int1_route;
        lis2dux12_int_config_t int_mode;
        if (!movement_state.counting_steps) {
            lis2dux12_exit_deep_power_down(&dev_ctx);
            /* Set bdu and if_inc recommended for driver usage */
            lis2dux12_init_set(&dev_ctx, LIS2DUX12_SENSOR_ONLY_ON);
        }

        val.axis = LIS2DUX12_TAP_ON_Z;
        val.pre_still_ths = 4;
        val.post_still_ths = 5;
        val.post_still_time = 3;
        val.peak_ths = 3;
        val.pre_still_start = 0;
        val.pre_still_n = 5;
        val.inverted_peak_time = 4;
        val.shock_wait_time = 3;
        val.rebound = 0;
        val.latency = 4;
        val.single_tap_on = PROPERTY_ENABLE;
        if (enable_double_tap) {
            val.double_tap_on = PROPERTY_ENABLE;
            movement_state.double_tap_enabled = true;
        }
        val.wait_end_latency = 1;
        lis2dux12_tap_config_set(&dev_ctx, val);

        /* Configure interrupt pins */
        lis2dux12_pin_int1_route_get(&dev_ctx, &int1_route);
        int1_route.tap   = PROPERTY_ENABLE;
        lis2dux12_pin_int1_route_set(&dev_ctx, &int1_route);
        int_mode.int_cfg = LIS2DUX12_INT_LEVEL;
        lis2dux12_int_config_set(&dev_ctx, &int_mode);

        /* Set Output Data Rate */
        md.fs =  LIS2DUX12_8g;
        md.odr = LIS2DUX12_400Hz_LP;
        lis2dux12_mode_set(&dev_ctx, &md);
        movement_state.tap_enabled = true;

        return true;
    }

#endif
    (void)enable_double_tap;
    return false;
}

bool movement_disable_tap_detection_if_available(void) {
#ifdef I2C_SERCOM
    if (movement_state.has_lis2dw) {
        movement_state.count_steps_keep_off = false;
        // Ramp data rate back down to the usual lowest rate to save power.
        lis2dw_set_low_noise_mode(false);
        lis2dw_set_data_rate(movement_state.accelerometer_background_rate);
        lis2dw_set_mode(LIS2DW_MODE_LOW_POWER);
        lis2dw_disable_double_tap();
        // ...disable Z axis (not sure if this is needed, does this save power?)...
        lis2dw_configure_tap_threshold(0, 0, 0, 0);
        movement_state.tap_enabled = false;
        movement_state.double_tap_enabled = false;

        return true;
    }
    else if (movement_state.has_lis2dux) {
        lis2dux12_tap_config_t tap_cfg;
        lis2dux12_tap_config_get(&dev_ctx, &tap_cfg);
        tap_cfg.single_tap_on = 0;
        tap_cfg.double_tap_on = 0;
        lis2dux12_tap_config_set(&dev_ctx, tap_cfg);
        lis2dux12_md_t md;
        if (movement_state.counting_steps) {
            md.fs =  LIS2DUX12_16g;
            md.bw = LIS2DUX12_ODR_div_4;
            md.odr = LIS2DUX12_25Hz_ULP;
            lis2dux12_mode_set(&dev_ctx, &md);
        } else {
            lis2dux12_mode_get(&dev_ctx, &md);
            md.odr = movement_state.accelerometer_background_rate;
            lis2dux12_mode_set(&dev_ctx, &md);
            lis2dux12_init_set(&dev_ctx, LIS2DUX12_RESET);
            lis2dux12_enter_deep_power_down(&dev_ctx, 1);
        }
        movement_state.tap_enabled = false;
        movement_state.double_tap_enabled = false;

        return true;
    }

#endif
    return false;
}

bool movement_has_lis2dw(void) {
    return movement_state.has_lis2dw;
}

bool movement_has_lis2dux(void) {
    return movement_state.has_lis2dux;
}

#ifdef I2C_SERCOM
static bool _movement_lis2dux_seen(void) {
    // We've seen the LIS2DUX require multiple reads at times to see the ID correctly
    uint8_t id;
    const uint8_t max_tries = 3;
    
    for (uint8_t i = 0; i < max_tries; i++)
    {
        if (lis2dux12_device_id_get(&dev_ctx, &id) == 0) {
            if (id == LIS2DUX12_ID) {
                return true;
            }
        }
        if (i < max_tries - 1) {
            delay_ms(10);
        }
    }
    return false;
}
#endif

bool movement_still_sees_accelerometer(void) {
#ifdef I2C_SERCOM
    if (movement_state.has_lis2dw) {
        return lis2dw_get_device_id() == LIS2DW_WHO_AM_I_VAL;
    } else if (movement_state.has_lis2dux) {
        return _movement_lis2dux_seen();
    }
#endif
    return false;
}

uint8_t movement_get_accelerometer_id(void) {
    uint8_t id = 0;
#ifdef I2C_SERCOM
    if (movement_state.has_lis2dw) {
        id = lis2dw_get_device_id();
    } else if (movement_state.has_lis2dux) {
        lis2dux12_device_id_get(&dev_ctx, &id);
    }
#endif
    return id;
}

uint8_t movement_get_accelerometer_background_rate(void) {
    if (movement_state.has_lis2dw || movement_state.has_lis2dux) return movement_state.accelerometer_background_rate;
    else return LIS2DW_DATA_RATE_POWERDOWN;
}

bool movement_set_accelerometer_background_rate(uint8_t new_rate) {
#ifdef I2C_SERCOM
    if (movement_state.has_lis2dw) {
        if (movement_state.accelerometer_background_rate != new_rate) {
            lis2dw_set_data_rate(new_rate);
            movement_state.accelerometer_background_rate = new_rate;

            return true;
        }
    }
    else if (movement_state.has_lis2dux) {
        if (movement_state.accelerometer_background_rate != new_rate) {
            lis2dux12_md_t md;
            lis2dux12_mode_get(&dev_ctx, &md);
            md.odr = new_rate;
            lis2dux12_mode_set(&dev_ctx, &md);
            movement_state.accelerometer_background_rate = new_rate;

            return true;
        }
    }

#else
    (void)new_rate;
#endif
    return false;
}

uint8_t movement_get_accelerometer_motion_threshold(void) {
    if (movement_state.has_lis2dw || movement_state.has_lis2dux) return movement_state.accelerometer_motion_threshold;
    else return 0;
}

bool movement_set_accelerometer_motion_threshold(uint8_t new_threshold) {
#ifdef I2C_SERCOM
    if (movement_state.has_lis2dw) {
        if (movement_state.accelerometer_motion_threshold != new_threshold) {
            lis2dw_configure_wakeup_threshold(new_threshold);
            movement_state.accelerometer_motion_threshold = new_threshold;

            return true;
        }
    }
    else if (movement_state.has_lis2dux) {
        if (movement_state.accelerometer_background_rate != new_threshold) {
            lis2dux12_wakeup_config_t val;
            lis2dux12_wakeup_config_get(&dev_ctx, &val);
            val.wake_ths = new_threshold;
            lis2dux12_wakeup_config_set(&dev_ctx, val);
            movement_state.accelerometer_background_rate = new_threshold;

            return true;
        }
    }

#else
    (void)new_threshold;
#endif
    return false;
}

void enable_disable_step_count_times(watch_date_time_t date_time) {
#ifdef I2C_SERCOM
    if (movement_volatile_state.is_sleeping || movement_state.is_deep_sleeping) return;
    movement_step_count_option_t when_to_count_steps = movement_get_when_to_count_steps();
    if (when_to_count_steps == MOVEMENT_SC_OFF || when_to_count_steps == MOVEMENT_SC_NOT_INSTALLED 
        || movement_step_counter_in_low_battery()) {
        if (movement_state.counting_steps) {
            movement_disable_step_count(false);
        }
        return;
    }
    bool in_count_step_hours = movement_in_step_counter_interval(date_time.unit.hour);
    if (movement_state.counting_steps && !in_count_step_hours && !movement_state.count_steps_keep_on) {
        movement_disable_step_count(false);
    } else if (!movement_state.counting_steps && in_count_step_hours && !movement_state.count_steps_keep_off) {
        movement_enable_step_count_multiple_attempts(3, false);
    }
#else
    (void)date_time;
#endif
}

bool movement_enable_step_count(bool force_enable) {
#ifdef I2C_SERCOM
    if (movement_state.count_steps_keep_off) return false;
    movement_state.step_count_disable_req_sec = -1;
    if (!force_enable && movement_state.counting_steps) return true;
    if (movement_state.has_lis2dw) {
#if COUNT_STEPS_USE_ESPRUINO
        count_steps_espruino_init();
#endif
        bool low_noise = true;
        lis2dw_data_rate_t data_rate = LIS2DW_DATA_RATE_12_5_HZ;
        lis2dw_filter_t filter_type = LIS2DW_FILTER_LOW_PASS;
        lis2dw_low_power_mode_t power_mode = LIS2DW_LP_MODE_1;
        lis2dw_bandwidth_filtering_mode_t bandwidth_filtering = LIS2DW_BANDWIDTH_FILTER_DIV2;
        lis2dw_range_t range = LIS2DW_RANGE_4_G;
        lis2dw_mode_t mode = LIS2DW_MODE_LOW_POWER;
        uint8_t threshold = 2;  // 0.06Gs; Used to see if the watch is awake.

        lis2dw_set_low_noise_mode(low_noise);  // Inntesting, this didn't read back True after setting ever...so we're not checking it
        movement_set_accelerometer_background_rate(data_rate);
        if (lis2dw_get_data_rate() != data_rate) return false;
        lis2dw_set_filter_type(filter_type);
        if (lis2dw_get_filter_type() != filter_type) return false;
        lis2dw_set_low_power_mode(power_mode);
        if (lis2dw_get_low_power_mode() != power_mode) return false;
        lis2dw_set_bandwidth_filtering(bandwidth_filtering);
        if (lis2dw_get_bandwidth_filtering() != bandwidth_filtering) return false;
        lis2dw_set_range(range);
        if (lis2dw_get_range() != range) return false;
        lis2dw_set_mode(mode);
        if (lis2dw_get_mode() != mode) return false;
        movement_set_accelerometer_motion_threshold(threshold);
        if (movement_get_accelerometer_motion_threshold() != threshold) return false;
        watch_register_interrupt_callback(HAL_GPIO_A4_pin(), cb_accelerometer_sleep_change_event, INTERRUPT_TRIGGER_BOTH);
        lis2dw_enable_fifo();
        lis2dw_clear_fifo();
        movement_state.counting_steps = true;
        return true;
    }
    else if (movement_state.has_lis2dux) {
        lis2dux12_stpcnt_mode_t stpcnt_mode;
        lis2dux12_emb_pin_int_route_t int1_route;
        lis2dux12_int_config_t int_mode;
        lis2dux12_md_t md;
        lis2dux12_exit_deep_power_down(&dev_ctx);
        /* Set bdu and if_inc recommended for driver usage */
        lis2dux12_init_set(&dev_ctx, LIS2DUX12_SENSOR_EMB_FUNC_ON);
        delay_ms(10);
        lis2dux12_embedded_int_cfg_set(&dev_ctx, LIS2DUX12_EMBEDDED_INT_LEVEL);
        lis2dux12_stpcnt_debounce_set(&dev_ctx, 2);
        stpcnt_mode.step_counter_enable = PROPERTY_ENABLE;
        stpcnt_mode.false_step_rej = PROPERTY_DISABLE;
        lis2dux12_stpcnt_mode_set(&dev_ctx, stpcnt_mode);
        /* Configure interrupt pins */
        int1_route.step_det   = PROPERTY_ENABLE;
        lis2dux12_emb_pin_int1_route_set(&dev_ctx, &int1_route);
        int_mode.int_cfg = LIS2DUX12_INT_LEVEL;
        lis2dux12_int_config_set(&dev_ctx, &int_mode);
        if (!movement_state.tap_enabled) {
            /* Set Output Data Rate */
            md.fs =  LIS2DUX12_16g;
            md.bw = LIS2DUX12_ODR_div_4;
            md.odr = LIS2DUX12_25Hz_ULP;
            lis2dux12_mode_set(&dev_ctx, &md);
            movement_state.accelerometer_background_rate = md.odr;
        }
        movement_state.counting_steps = true;
        return true;
    }
#else
    (void)force_enable;
#endif
    movement_state.counting_steps = false;
    return false;
}

bool movement_enable_step_count_multiple_attempts(uint8_t max_tries, bool force_enable) {
    for (uint8_t i = 0; i < max_tries; i++)
    {  // Truly a hack, but we'll try multiple times to enable the get the step counter working
        if (movement_still_sees_accelerometer()) {
            if (movement_enable_step_count(force_enable)) {
                return true;
            }
        }
        if (i < max_tries - 1) {
            delay_ms(10);
        }
    }
    return false;
}

bool movement_disable_step_count(bool disable_immedietly) {
#ifdef I2C_SERCOM
    if (!disable_immedietly && movement_state.count_steps_keep_on) {
        return false;
    }
    if (!disable_immedietly) {
        // Also reused to make sure we don't turn off step counting immedietly when we leave a screen
        // It's silly to leave the screen, disable the count, and immedietly go to a face that also enables the count.
        movement_state.step_count_disable_req_sec = movement_step_count_disable_delay_sec;
        return false;
    }
    if (movement_state.has_lis2dw) {
        _awake_state_lis2dw = MOVEMENT_AWAKE_LIS2DW_ASLEEP;
        movement_state.counting_steps = false;
        movement_set_accelerometer_motion_threshold(32); // 1G
        lis2dw_clear_fifo();
        lis2dw_disable_fifo();
        if (movement_state.tap_enabled) return true;
        lis2dw_set_low_noise_mode(false);
        movement_set_accelerometer_background_rate(LIS2DW_DATA_RATE_POWERDOWN);
        lis2dw_set_mode(LIS2DW_MODE_LOW_POWER);
        return true;
    }
    else if (movement_state.has_lis2dux) {
        movement_state.counting_steps = false;
        lis2dux12_emb_pin_int_route_t emb_pin_int;
        lis2dux12_stpcnt_mode_t mode = {
            .step_counter_enable = PROPERTY_DISABLE,
            .false_step_rej = PROPERTY_DISABLE,
            .step_counter_in_fifo = PROPERTY_DISABLE
        };
        lis2dux12_stpcnt_mode_set(&dev_ctx, mode);
        lis2dux12_emb_pin_int1_route_get(&dev_ctx, &emb_pin_int);
        emb_pin_int.tilt = PROPERTY_DISABLE;
        lis2dux12_emb_pin_int1_route_set(&dev_ctx, &emb_pin_int);
        lis2dux12_emb_pin_int2_route_get(&dev_ctx, &emb_pin_int);
        emb_pin_int.tilt = PROPERTY_DISABLE;
        lis2dux12_emb_pin_int2_route_set(&dev_ctx, &emb_pin_int);
        movement_volatile_state.step_count_needs_updating = false;
        if (!movement_state.tap_enabled) {
            movement_set_accelerometer_background_rate(LIS2DUX12_OFF);
            lis2dux12_init_set(&dev_ctx, LIS2DUX12_RESET);
            lis2dux12_enter_deep_power_down(&dev_ctx, 1);
        }
        return true;
    }
#else
    (void)disable_immedietly;
#endif
    return false;
}

bool movement_step_count_is_enabled(void) {
    return movement_state.counting_steps;
}

bool movement_step_count_keep_on(void) {
    return movement_state.count_steps_keep_on;
}

bool movement_step_count_keep_off(void) {
    return movement_state.count_steps_keep_off;
}

void movement_set_step_count_keep_on(bool keep_on) {
    movement_state.count_steps_keep_on = keep_on;
}

void movement_set_step_count_keep_off(bool keep_off) {
    movement_state.count_steps_keep_off = keep_off;
}

#ifdef I2C_SERCOM
static uint8_t movement_count_new_steps_lis2dw(void)
{
    uint8_t new_steps = 0;
    if (movement_state.tick_frequency != 1)
        return 0;
    
    if (_awake_state_lis2dw == MOVEMENT_AWAKE_LIS2DW_ASLEEP) {
        return 0;
    }
    if (_awake_state_lis2dw == MOVEMENT_AWAKE_LIS2DW_READY_TO_CLEAR_BUFFER) {
        _awake_state_lis2dw = MOVEMENT_AWAKE_LIS2DW_COUNTING;
        _movement_reset_inactivity_countdown();
        lis2dw_clear_fifo();  // likely stale data at this point.
        return 0;
    }
    lis2dw_fifo_t fifo = {0};
    lis2dw_read_fifo(&fifo);
#if COUNT_STEPS_USE_ESPRUINO
    new_steps = count_steps_espruino(&fifo);
#else
    new_steps = count_steps_simple(&fifo);
#endif
    _total_step_count += new_steps;
    lis2dw_clear_fifo();
    return new_steps;
}
#endif

void movement_reset_step_count(void) {
#ifdef I2C_SERCOM
    if (movement_state.has_lis2dux) {
        lis2dux12_stpcnt_rst_step_set(&dev_ctx);
        _step_count_prev_lis2dux = 0;
    }
#endif
    _total_step_count = 0;
}

void movement_update_step_count_lis2dux(void) {
#ifdef I2C_SERCOM
    if (movement_state.has_lis2dux) {
        movement_volatile_state.step_count_needs_updating = false;
        uint16_t step_count = 0;
        if (lis2dux12_stpcnt_steps_get(&dev_ctx, &step_count) != 0) {
            // Failed to properly read steps.
            return;
        }
        if (step_count >= _step_count_prev_lis2dux) {
            // Normal increase
            _total_step_count += (step_count - _step_count_prev_lis2dux);
        } else {
            _total_step_count += step_count;
        }
        _step_count_prev_lis2dux = step_count;
    }
#endif
}

uint32_t movement_get_step_count(void) {
#ifdef I2C_SERCOM
    if (movement_volatile_state.step_count_needs_updating) {
        movement_update_step_count_lis2dux();
    }
/*
    if (movement_state.has_lis2dux) {
        uint8_t debounce;
        lis2dux12_stpcnt_debounce_get(&dev_ctx, &debounce);
        printf("debounce: %d\r\n", debounce);
        uint16_t period;
        lis2dux12_stpcnt_period_get(&dev_ctx, &period);
        printf("period: %d\r\n", period);
        printf("Steps : %lu\r\n", _total_step_count);
    }
*/
#endif
    return _total_step_count;
}

uint8_t movement_get_lis2dw_awake(void) {
#ifdef I2C_SERCOM
    return (uint8_t)_awake_state_lis2dw;
#else
    return 0;
#endif
}

uint16_t movement_watch_get_vcc_voltage(void) {
    uint16_t voltage = watch_get_vcc_voltage();
    _voltage_last_read = voltage;
    return voltage;
}

uint16_t movement_watch_get_last_read_vcc_voltage(void) {
    return _voltage_last_read;
}

float movement_get_temperature(void) {
    float temperature_c = (float)0xFFFFFFFF;
#if __EMSCRIPTEN__
    temperature_c = EM_ASM_DOUBLE({
        return temp_c || 25.0;
    });
#else

    if (movement_state.has_thermistor) {
        thermistor_driver_enable();
        temperature_c = thermistor_driver_get_temperature();
        thermistor_driver_disable();
    }
#ifdef I2C_SERCOM
    else if (movement_state.has_lis2dw) {
        int16_t val = lis2dw_get_temperature();
        val = val >> 4;
        temperature_c = 25 + (float)val / 16.0;
    }
    else if (movement_state.has_lis2dux) {
        lis2dux12_outt_data_t data;
        lis2dux12_outt_data_get(&dev_ctx, &data);
        temperature_c = data.heat.deg_c;
    }
#endif
#endif

    _temperature_last_read_c = temperature_c;
    return temperature_c;
}

void gshock_display_current_time_top_right(void) {
#ifdef FORCE_GSHOCK_LCD_TYPE
    char buf[4];
    watch_date_time_t date_time = movement_get_local_date_time();
    watch_set_indicator(WATCH_INDICATOR_BOX_COLON_TOP);
    watch_set_indicator(WATCH_INDICATOR_BOX_COLON_BOTTOM);
    uint8_t hour = date_time.unit.hour;
    if (!movement_clock_is_24h()) {
        hour %= 12;
        if (hour == 0) hour = 12;
    }
    sprintf( buf, "%2d", hour);
    watch_display_text(WATCH_POSITION_MONTH_GSHOCK, buf);
    sprintf( buf, "%02d", date_time.unit.minute);
    watch_display_text(WATCH_POSITION_DAY_GSHOCK, buf);
#endif
}

void app_init(void) {
    _watch_init();

    filesystem_init();

    // check if we are plugged into USB power.
    HAL_GPIO_VBUS_DET_in();
    HAL_GPIO_VBUS_DET_pulldown();
    delay_ms(100);
    if (HAL_GPIO_VBUS_DET_read()){
        /// if so, enable USB functionality.
        _watch_enable_usb();
    }
    HAL_GPIO_VBUS_DET_off();

    memset((void *)&movement_state, 0, sizeof(movement_state));

    movement_volatile_state.pending_events = 0;
    movement_volatile_state.turn_led_off = false;

    movement_volatile_state.minute_alarm_fired = false;
    movement_volatile_state.tick_fired_second = false;
    movement_volatile_state.minute_counter = 0;

    movement_volatile_state.enter_sleep_mode = false;
    movement_volatile_state.exit_sleep_mode = false;
    movement_volatile_state.has_pending_sequence = false;
    movement_volatile_state.has_pending_accelerometer = false;
    movement_volatile_state.is_sleeping = false;
    movement_volatile_state.woke_for_buzzer = false;

    movement_volatile_state.step_count_needs_updating = false;
    movement_volatile_state.is_buzzing = false;
    movement_volatile_state.pending_sequence_priority = 0;

    movement_volatile_state.mode_button.down_event = EVENT_MODE_BUTTON_DOWN;
    movement_volatile_state.mode_button.is_down = false;
    movement_volatile_state.mode_button.down_timestamp = 0;
    movement_volatile_state.mode_button.timeout_index = MODE_BUTTON_TIMEOUT;
    movement_volatile_state.mode_button.cb_longpress = cb_mode_btn_timeout_interrupt;

    movement_volatile_state.light_button.down_event = EVENT_LIGHT_BUTTON_DOWN;
    movement_volatile_state.light_button.is_down = false;
    movement_volatile_state.light_button.down_timestamp = 0;
    movement_volatile_state.light_button.timeout_index = LIGHT_BUTTON_TIMEOUT;
    movement_volatile_state.light_button.cb_longpress = cb_light_btn_timeout_interrupt;

    movement_volatile_state.alarm_button.down_event = EVENT_ALARM_BUTTON_DOWN;
    movement_volatile_state.alarm_button.is_down = false;
    movement_volatile_state.alarm_button.down_timestamp = 0;
    movement_volatile_state.alarm_button.timeout_index = ALARM_BUTTON_TIMEOUT;
    movement_volatile_state.alarm_button.cb_longpress = cb_alarm_btn_timeout_interrupt;

#ifdef FORCE_GSHOCK_LCD_TYPE
    movement_volatile_state.start_button.down_event = EVENT_START_BUTTON_DOWN;
    movement_volatile_state.start_button.is_down = false;
    movement_volatile_state.start_button.down_timestamp = 0;
    movement_volatile_state.start_button.timeout_index = START_BUTTON_TIMEOUT;
    movement_volatile_state.start_button.cb_longpress = cb_start_btn_timeout_interrupt;
#endif

    movement_state.is_deep_sleeping = false;
    movement_state.has_thermistor = thermistor_driver_init();

    bool settings_file_exists = filesystem_file_exists("settings.u32");
    movement_settings_t maybe_settings;
    if (settings_file_exists) {
        filesystem_read_file("settings.u32", (char *) &maybe_settings, sizeof(movement_settings_t));
    }

    if (settings_file_exists && maybe_settings.version == MOVEMENT_SETTINGS_VERSION) {
        // If settings file exists and has a valid version, restore it!
        movement_state.settings = maybe_settings;
    } else {
        // Otherwise set default values.
        movement_state.settings.version = MOVEMENT_SETTINGS_VERSION;
        movement_state.settings.clock_mode_24h = MOVEMENT_DEFAULT_24H_MODE == 1;
        movement_state.settings.clock_mode_toggle = MOVEMENT_DEFAULT_24H_MODE == 2;
        movement_state.settings.time_zone = UTZ_UTC;
        movement_state.settings.led_red_color = MOVEMENT_DEFAULT_RED_COLOR;
        movement_state.settings.led_green_color = MOVEMENT_DEFAULT_GREEN_COLOR;
    #if defined(WATCH_BLUE_TCC_CHANNEL) && !defined(WATCH_GREEN_TCC_CHANNEL)
        // If there is a blue LED but no green LED, this is a blue Special Edition board.
        // In the past, the "green color" showed up as the blue color on the blue board.
        if (MOVEMENT_DEFAULT_RED_COLOR == 0 && MOVEMENT_DEFAULT_BLUE_COLOR == 0) {
            // If the red color is 0 and the blue color is 0, we'll fall back to the old
            // behavior, since otherwise there would be no default LED color.
            movement_state.settings.led_blue_color = MOVEMENT_DEFAULT_GREEN_COLOR;
        } else {
            // however if either the red or blue color is nonzero, we'll assume the user
            // has used the new defaults and knows what color they want. this could be red
            // if blue is 0, or a custom color if both are nonzero.
            movement_state.settings.led_blue_color = MOVEMENT_DEFAULT_BLUE_COLOR;
        }
    #else
        movement_state.settings.led_blue_color = MOVEMENT_DEFAULT_BLUE_COLOR;
    #endif
        movement_state.settings.button_should_sound = MOVEMENT_DEFAULT_BUTTON_SOUND;
        movement_state.settings.button_volume = MOVEMENT_DEFAULT_BUTTON_VOLUME;
        movement_state.settings.signal_volume = MOVEMENT_DEFAULT_SIGNAL_VOLUME;
        movement_state.settings.to_interval = MOVEMENT_DEFAULT_TIMEOUT_INTERVAL;
#ifdef MOVEMENT_LOW_ENERGY_MODE_FORBIDDEN
        movement_state.settings.le_interval = 0;
        movement_state.settings.screen_off_after_le = MOVEMENT_LE_SCREEN_OFF_DISABLE;
#else
        movement_state.settings.le_interval = MOVEMENT_DEFAULT_LOW_ENERGY_INTERVAL;
        movement_state.settings.screen_off_after_le = MOVEMENT_DEFAULT_TURN_SCREEN_OFF_AFTER_LE;
#endif
        movement_state.settings.led_duration = MOVEMENT_DEFAULT_LED_DURATION;
        movement_state.settings.hourly_chime_times = MOVEMENT_DEFAULT_HOURLY_CHIME;
        movement_state.settings.when_to_count_steps = MOVEMENT_DEFAULT_COUNT_STEPS;
        movement_store_settings();
    }
    movement_set_location_if_needed();

    watch_date_time_t date_time = watch_rtc_get_date_time();
    if (date_time.reg == 0) {
        date_time = watch_get_init_date_time();
        // but convert from local time to UTC
        date_time = watch_utility_date_time_convert_zone(date_time, movement_get_current_timezone_offset(), 0);
        watch_rtc_set_date_time(date_time);
    }

    // register callbacks to be notified when buzzer starts/stops playing.
    // this is so movement can be notified even when triggered by a face bypassing movement
    watch_buzzer_register_global_callbacks(cb_buzzer_start, cb_buzzer_stop);

    // populate the DST offset cache
    _movement_update_dst_offset_cache();

    if (movement_state.accelerometer_motion_threshold == 0) movement_state.accelerometer_motion_threshold = 32;

    movement_state.counting_steps = false;
    movement_state.count_steps_keep_on = false;
    movement_state.count_steps_keep_off = false;
    movement_state.tap_enabled = false;
    movement_state.double_tap_enabled = false;
    movement_state.step_count_disable_req_sec = -1;
    movement_state.light_on = false;
    movement_state.next_available_backup_register = 2;
    _movement_reset_inactivity_countdown();

    // set up the 1 minute alarm (for background tasks and low power updates)
    _movement_set_top_of_minute_alarm();

    watch_enable_external_interrupts();
}

void app_wake_from_backup(void) {
}

void app_setup(void) {
    static bool is_first_launch = true;

    if (is_first_launch) {
        #ifdef MOVEMENT_CUSTOM_BOOT_COMMANDS
        MOVEMENT_CUSTOM_BOOT_COMMANDS()
        #endif

        for(uint8_t i = 0; i < MOVEMENT_NUM_FACES; i++) {
            watch_face_contexts[i] = NULL;
            scheduled_tasks[i].reg = 0;
            is_first_launch = false;
        }

        movement_get_temperature();  // To initialize _temperature_last_read_c

#ifdef BUILD_TIMEZONE
        for (int i = 0; i < NUM_ZONE_NAMES; i++) {
            if (movement_get_current_timezone_offset_for_zone(i) == BUILD_TIMEZONE * 60) {
                movement_state.settings.time_zone = i;
                break;
            }
        }
#elif __EMSCRIPTEN__
        int32_t time_zone_offset = EM_ASM_INT({
            return -new Date().getTimezoneOffset();
        });
        for (int i = 0; i < NUM_ZONE_NAMES; i++) {
            if (movement_get_current_timezone_offset_for_zone(i) == time_zone_offset * 60) {
                movement_state.settings.time_zone = i;
                break;
            }
        }
#endif
    }

    if (!movement_volatile_state.is_sleeping && !movement_state.is_deep_sleeping) {
        _movement_update_dst_offset_cache();
        watch_register_interrupt_callback(HAL_GPIO_BTN_MODE_pin(), cb_mode_btn_interrupt, INTERRUPT_TRIGGER_BOTH);
        watch_register_interrupt_callback(HAL_GPIO_BTN_LIGHT_pin(), cb_light_btn_interrupt, INTERRUPT_TRIGGER_BOTH);
        watch_register_interrupt_callback(HAL_GPIO_BTN_ALARM_pin(), cb_alarm_btn_interrupt, INTERRUPT_TRIGGER_BOTH);
#ifdef FORCE_GSHOCK_LCD_TYPE
        watch_register_interrupt_callback(HAL_GPIO_BTN_START_pin(), cb_start_btn_interrupt, INTERRUPT_TRIGGER_BOTH);
#endif

#ifdef I2C_SERCOM
        static bool accessory_port_checked = false;
        if (!accessory_port_checked) {
            bool device_found = false;
            movement_state.has_lis2dw = false;
            movement_state.has_lis2dux = false;
            watch_enable_i2c();
            movement_state.has_lis2dw = lis2dw_begin();
            device_found |= movement_state.has_lis2dw;
            if (!device_found) {
                movement_state.has_lis2dux = _movement_lis2dux_seen();
                device_found |= movement_state.has_lis2dux;
            }
            if (!device_found) {
                watch_disable_i2c();
            }
            accessory_port_checked = true;
        } else if (movement_state.has_lis2dw) {
            watch_enable_i2c();
            lis2dw_begin();
        } else if (movement_state.has_lis2dux) {
            watch_enable_i2c();
        }

        if (movement_state.has_lis2dw) {
            lis2dw_set_mode(LIS2DW_MODE_LOW_POWER);         // select low power (not high performance) mode
            lis2dw_set_low_power_mode(LIS2DW_LP_MODE_1);    // lowest power mode, 12-bit
            lis2dw_set_low_noise_mode(false);               // low noise mode raises power consumption slightly; we don't need it
            lis2dw_enable_stationary_motion_detection();    // stationary/motion detection mode keeps the data rate at 1.6 Hz even in sleep
            lis2dw_configure_wake_duration(3);            // In terms of 1/ODR (so 3 is 3 * 1 / 12.5 = 240ms)
            lis2dw_configure_sleep_duration(0);             // In terms of 512/ODR (so 0 is 16 * 1 / 12.5 = 1.28s)
            lis2dw_set_range(LIS2DW_RANGE_2_G);             // Application note AN5038 recommends 2g range
            lis2dw_enable_sleep();                          // allow acceleromter to sleep and wake on activity
            lis2dw_configure_wakeup_threshold(movement_state.accelerometer_motion_threshold); // g threshold to wake up: (THS * FS / 64) where FS is "full scale" of ±2g.
            lis2dw_configure_6d_threshold(3);               // 0-3 is 80, 70, 60, or 50 degrees. 50 is least precise, hopefully most sensitive?

            // set up interrupts:
            // INT1 is wired to pin A3. We'll configure the accelerometer to output an interrupt on INT1 when it detects an orientation change.
            /// TODO: We had routed this interrupt to TC2 to count orientation changes, but TC2 consumed too much power.
            /// Orientation changes helped with sleep tracking; would love to bring this back if we can find a low power solution.
            /// For now, commenting these lines out; check commit 27f0c629d865f4bc56bc6e678da1eb8f4b919093 for power-hungry but working code.
            // lis2dw_configure_int1(LIS2DW_CTRL4_INT1_6D);
            // HAL_GPIO_A3_in();

            // next: INT2 is wired to pin A4. We'll configure the accelerometer to output the sleep state on INT2.
            // a falling edge on INT2 indicates the accelerometer has woken up.
            lis2dw_configure_int2(LIS2DW_CTRL5_INT2_SLEEP_STATE | LIS2DW_CTRL5_INT2_SLEEP_CHG);
            HAL_GPIO_A4_in();

            // later on, we are going to use INT1 for tap detection. We'll set up that interrupt here,
            // but it will only fire once tap recognition is enabled.
            watch_register_interrupt_callback(HAL_GPIO_A3_pin(), cb_accelerometer_event, INTERRUPT_TRIGGER_RISING);

            // Enable the interrupts...
            lis2dw_enable_interrupts();

            // At first boot, this next line sets the accelerometer's sampling rate to 0, which is LIS2DW_DATA_RATE_POWERDOWN.
            // This means the interrupts we just configured won't fire.
            // Tap detection will ramp up sesing and make use of the A3 interrupt.
            // If a watch face wants to check in on the A4 interrupt pin for motion status, it can call
            // movement_set_accelerometer_background_rate with another rate like LIS2DW_DATA_RATE_LOWEST or LIS2DW_DATA_RATE_25_HZ.
            lis2dw_set_data_rate(movement_state.accelerometer_background_rate);
        }
        else if (movement_state.has_lis2dux) {
            lis2dux12_exit_deep_power_down(&dev_ctx);
            lis2dux12_init_set(&dev_ctx, LIS2DUX12_RESET);
            movement_set_accelerometer_background_rate(LIS2DUX12_OFF);
            lis2dux12_sixd_config_t sixd = {
                .threshold = LIS2DUX12_DEG_50,
                .mode = LIS2DUX12_6D
            };
            lis2dux12_sixd_config_set(&dev_ctx, sixd);
            HAL_GPIO_A4_in();
            watch_register_interrupt_callback(HAL_GPIO_A3_pin(), cb_accelerometer_lis2dux_event, INTERRUPT_TRIGGER_RISING);
        }
#endif

        movement_request_tick_frequency(1);

        if (movement_volatile_state.woke_for_buzzer) return;
        // LCD autodetect uses the buttons as a a failsafe, so we should run it before we enable the button interrupts
        watch_enable_display();
        
        for(uint8_t i = 0; i < MOVEMENT_NUM_FACES; i++) {
            watch_faces[i].setup(i, &watch_face_contexts[i]);
        }

        watch_faces[movement_state.current_face_idx].activate(watch_face_contexts[movement_state.current_face_idx]);
        movement_volatile_state.pending_events |=  1 << EVENT_ACTIVATE;
        watch_clear_sleep_indicator_if_possible();

#ifdef I2C_SERCOM
        if (movement_state.count_steps_keep_on) {
            movement_enable_step_count_multiple_attempts(3, true);
        } else {
            enable_disable_step_count_times(movement_get_local_date_time());
        }

        if (movement_state.tap_enabled) {
            movement_enable_tap_detection_if_available(movement_state.double_tap_enabled);
        }
#endif
    }
}

#ifndef MOVEMENT_LOW_ENERGY_MODE_FORBIDDEN

static void _sleep_mode_app_loop(void) {
    // as long as we are in low energy mode, we wake up here, update the screen, and go right back to sleep.
    while (movement_volatile_state.is_sleeping) {
        if (movement_volatile_state.enter_deep_sleep_mode) {
            movement_volatile_state.enter_deep_sleep_mode = false;
            movement_begin_deep_sleep();
        }

        // if we need to wake immediately, do it!
        if (movement_volatile_state.exit_sleep_mode) {
            movement_volatile_state.exit_sleep_mode = false;
            movement_volatile_state.is_sleeping = false;

            return;
        }

        // we also have to handle top-of-the-minute tasks here in the mini-runloop
        if (movement_volatile_state.minute_alarm_fired) {
            movement_volatile_state.minute_alarm_fired = false;
            _movement_renew_top_of_minute_alarm();
            _movement_handle_top_of_minute();
        }

        movement_event_t event;
        event.event_type = EVENT_LOW_ENERGY_UPDATE;
        event.subsecond = 0;
        watch_faces[movement_state.current_face_idx].loop(event, watch_face_contexts[movement_state.current_face_idx]);

        // Show the sleep indicator if the current watch face wouldn't have shown it otherwise.
        if (!watch_sleep_animation_is_running()) {
            watch_set_sleep_indicator_if_possible();
        }

        // If any of the previous loops requested to wake up, do it!
        if (movement_volatile_state.exit_sleep_mode) {
            movement_volatile_state.exit_sleep_mode = false;
            movement_volatile_state.is_sleeping = false;

            return;
        }

        // If we have made changes to any of the RTC comp timers, schedule the next one in the queue
        if (movement_volatile_state.schedule_next_comp) {
            movement_volatile_state.schedule_next_comp = false;
            watch_rtc_schedule_next_comp();
        }

        // otherwise enter sleep mode, until either the top of the minute interrupt or extwake wakes us up.
        watch_enter_sleep_mode();
    }
}

#endif

// True if wake-on-motion is active and the accelerometer currently reports motion.
static inline bool _movement_accelerometer_in_motion(void) {
    if (!MOVEMENT_WAKE_ON_MOTION) return false;
    if (!movement_state.has_lis2dw) return false;
    if (!movement_get_wake_on_motion()) return false;
    if (movement_state.accelerometer_background_rate == LIS2DW_DATA_RATE_POWERDOWN) return false;
    return !(HAL_GPIO_A4_read());  // Alternatively, you can use lis2dw_get_wakeup_source() & LIS2DW_WAKEUP_SRC_SLEEP_STATE, but a digital read is cheaper than a serial call.
}

static bool _switch_face(void) {
    const watch_face_t *wf = &watch_faces[movement_state.current_face_idx];

    wf->resign(watch_face_contexts[movement_state.current_face_idx]);
    movement_state.previous_face_idx = movement_state.current_face_idx;
    movement_state.current_face_idx = movement_state.next_face_idx;
    // we have just updated the face idx, so we must recache the watch face pointer.
    wf = &watch_faces[movement_state.current_face_idx];
    watch_clear_display();
    movement_request_tick_frequency(1);

    if (movement_state.settings.button_should_sound) {
        // low note for nonzero case, high note for return to watch_face 0
        movement_play_note(movement_state.next_face_idx ? BUZZER_NOTE_C7 : BUZZER_NOTE_C8, 50);
    }

    wf->activate(watch_face_contexts[movement_state.current_face_idx]);

    movement_event_t event;
    event.subsecond = 0;
    event.event_type = EVENT_ACTIVATE;
    enable_disable_step_count_times(movement_get_local_date_time());
    movement_state.watch_face_changed = false;
    bool can_sleep = wf->loop(event, watch_face_contexts[movement_state.current_face_idx]);

    // Button events that follow a down event that happened on the previous face should not be forwarded to the new face
    movement_volatile_state.passthrough_events = _movement_button_events_mask;

    return can_sleep;
}

bool app_loop(void) {
    const watch_face_t *wf = &watch_faces[movement_state.current_face_idx];

    // default to being allowed to sleep by the face.
    bool can_sleep = true;

    // Any events that have been added by the various interrupts in between app_loop invokations
    uint64_t pending_events = movement_volatile_state.pending_events;
    movement_volatile_state.pending_events = 0;

    movement_event_t event;
    event.event_type = EVENT_NONE;
    // Subsecond is determined by the TICK event, if concurrent events have happened,
    // they will all have the same subsecond as they should to keep backward compatibility.
    event.subsecond = movement_volatile_state.subsecond;

    // if the LED should be off, turn it off
    if (movement_volatile_state.turn_led_off) {
        // unless the user is holding down the LIGHT button, in which case, give them more time.
        if (movement_volatile_state.light_button.is_down) {
        } else {
            movement_volatile_state.turn_led_off = false;
            movement_force_led_off();
        }
    }

    if (movement_volatile_state.has_pending_accelerometer) {
        movement_volatile_state.has_pending_accelerometer = false;
        uint64_t accelerometer_events = _movement_get_accelerometer_events();
        if (movement_state.double_tap_enabled) {
            uint64_t single_tap_seen = accelerometer_events & (1ULL << EVENT_SINGLE_TAP);
            accelerometer_events &= ~(1ULL << EVENT_SINGLE_TAP);
            if (accelerometer_events & (1ULL << EVENT_DOUBLE_TAP) && movement_volatile_state.single_tap_timestamp != 0) {
                movement_volatile_state.single_tap_timestamp = 0;
                watch_rtc_disable_comp_callback_no_schedule(SINGLE_TAP_TIMEOUT);
                movement_volatile_state.schedule_next_comp = true;
            }
            if (single_tap_seen && movement_volatile_state.single_tap_timestamp == 0) {
                movement_volatile_state.single_tap_timestamp = watch_rtc_get_counter();
                watch_rtc_register_comp_callback_no_schedule(
                    cb_single_tap_interrupt,
                    movement_volatile_state.single_tap_timestamp + MOVEMENT_LATENCY_FOR_DOUBLE_TAP_TICKS,
                    SINGLE_TAP_TIMEOUT
                );
                movement_volatile_state.schedule_next_comp = true;
            }
        }
        pending_events |= accelerometer_events;
    }

    // handle any button up/down events that occurred, e.g. schedule longpress timeouts, reset inactivity, etc.
    _movement_handle_button_presses(pending_events);

    // if we have a scheduled background task, handle that here:
    if (
        (pending_events & (1ULL << EVENT_TICK))
        && event.subsecond == 0
        && movement_state.has_scheduled_background_task
    ) {
        _movement_handle_scheduled_tasks();
    }

    // Pop the EVENT_TIMEOUT out of the pending_events so it can be handled separately
    bool resign_timeout = (pending_events & (1ULL << EVENT_TIMEOUT)) != 0;
    if (resign_timeout) {
        pending_events &= ~(1ULL << EVENT_TIMEOUT);
    }

    // Consume all the pending events
    uint64_t passthrough_pending_events = pending_events & movement_volatile_state.passthrough_events;
    pending_events = pending_events & ~movement_volatile_state.passthrough_events;

    movement_event_type_t event_type = 0;
    while (passthrough_pending_events) {
        uint8_t next_event = __builtin_ctzll(passthrough_pending_events);
        event.event_type = event_type + next_event;
        can_sleep = movement_default_loop_handler(event) && can_sleep;
        passthrough_pending_events = passthrough_pending_events >> (next_event + 1);
        event_type = event_type + next_event + 1;
    }

    event_type = 0;
    while (pending_events) {
        uint8_t next_event = __builtin_ctzll(pending_events);
        event.event_type = event_type + next_event;
        can_sleep = wf->loop(event, watch_face_contexts[movement_state.current_face_idx]) && can_sleep;
        pending_events = pending_events >> (next_event + 1);
        event_type = event_type + next_event + 1;
    }

    if (movement_volatile_state.tick_fired_second)
    {
        movement_volatile_state.tick_fired_second = false;
#ifdef I2C_SERCOM
        if (movement_state.counting_steps) {
            if (movement_state.step_count_disable_req_sec > 0 && --movement_state.step_count_disable_req_sec == 0) {
                if (!movement_state.count_steps_keep_on) movement_disable_step_count(true);
            }
            else if (movement_state.has_lis2dw) {
#if COUNT_STEPS_USE_ESPRUINO
                if (_lis2dw_reinit_timer > 0 && --_lis2dw_reinit_timer == 0) {
                    count_steps_espruino_init();
                }
#endif
                if (_awake_state_lis2dw >= MOVEMENT_AWAKE_LIS2DW_JUST_WOKE && _awake_state_lis2dw < MOVEMENT_AWAKE_LIS2DW_READY_TO_CLEAR_BUFFER) {
                    _awake_state_lis2dw++;
                } else {
                    movement_count_new_steps_lis2dw();
                }
            }
        }
#endif
        if (movement_volatile_state.turn_led_off && movement_volatile_state.light_button.is_down) {
            // If the light is on after its timeout check to see if the LED button is still pressed, just in case the up event wasn't caught
            cb_light_btn_interrupt();
        }

#if __EMSCRIPTEN__
        // If we're on the simulator and we finally got the long/lat info, update it.
        movement_location_t location = {0};
        filesystem_read_file("location.u32", (char *) &location.reg, sizeof(movement_location_t));
        if (location.reg == 0) {
            location.bit.latitude = EM_ASM_INT({ return lat; });
            location.bit.longitude = EM_ASM_INT({ return lon; });
            if (location.reg != 0) {
                filesystem_write_file("location.u32", (char *) &location.reg, sizeof(movement_location_t));
                printf("Location set to: %d, %d\r\n", (int16_t)location.bit.latitude, (int16_t)location.bit.longitude);
            }
        }
#endif
    }

    // handle top-of-minute tasks, if the alarm handler told us we need to
    if (movement_volatile_state.minute_alarm_fired) {
        movement_volatile_state.minute_alarm_fired = false;
        _movement_renew_top_of_minute_alarm();
        _movement_handle_top_of_minute();
    }

    // Now handle the EVENT_TIMEOUT
    if (resign_timeout && movement_state.current_face_idx != 0) {
        event.event_type = EVENT_TIMEOUT;
        can_sleep = wf->loop(event, watch_face_contexts[movement_state.current_face_idx]) && can_sleep;
    }

    // The watch_face_changed flag might be set again by the face loop, so check it again
    if (movement_state.watch_face_changed) {
        can_sleep = _switch_face() && can_sleep;
    }

#ifndef MOVEMENT_LOW_ENERGY_MODE_FORBIDDEN
#ifdef I2C_SERCOM
    // Wake-on-motion: if the countdown expired but the accelerometer still reports
    // motion, restart the countdown and stay awake instead of sleeping.
    // Also stay awake if we are currently counting steps.
    if (movement_volatile_state.enter_sleep_mode &&
        (_movement_accelerometer_in_motion() || _awake_state_lis2dw == MOVEMENT_AWAKE_LIS2DW_COUNTING)) {
        movement_volatile_state.enter_sleep_mode = false;
        movement_volatile_state.enter_deep_sleep_mode = false;
        _movement_reset_inactivity_countdown();
    }
#endif
    if (movement_volatile_state.enter_deep_sleep_mode) {
        movement_volatile_state.enter_deep_sleep_mode = false;
        movement_begin_deep_sleep();
    }
    // if we have timed out of our low energy mode countdown, enter low energy mode.
    if (movement_volatile_state.enter_sleep_mode && !movement_volatile_state.is_buzzing) {
        movement_volatile_state.enter_sleep_mode = false;
        movement_volatile_state.is_sleeping = true;

        // No need to fire resign and sleep interrupts while in sleep mode
        _movement_disable_inactivity_countdown();

        watch_register_interrupt_callback(HAL_GPIO_BTN_MODE_pin(), cb_mode_btn_interrupt, INTERRUPT_TRIGGER_NONE);
        watch_register_interrupt_callback(HAL_GPIO_BTN_LIGHT_pin(), cb_light_btn_interrupt, INTERRUPT_TRIGGER_NONE);
        watch_register_interrupt_callback(HAL_GPIO_BTN_ALARM_pin(), cb_alarm_btn_interrupt, INTERRUPT_TRIGGER_NONE);
        watch_register_interrupt_callback(HAL_GPIO_BTN_MODE_pin(), cb_mode_btn_extwake, INTERRUPT_TRIGGER_RISING);
        watch_register_interrupt_callback(HAL_GPIO_BTN_LIGHT_pin(), cb_light_btn_extwake, INTERRUPT_TRIGGER_RISING);
        watch_register_interrupt_callback(HAL_GPIO_BTN_ALARM_pin(), cb_alarm_btn_extwake, INTERRUPT_TRIGGER_RISING);
#ifdef FORCE_GSHOCK_LCD_TYPE
        watch_register_interrupt_callback(HAL_GPIO_BTN_START_pin(), cb_start_btn_interrupt, INTERRUPT_TRIGGER_NONE);
        watch_register_interrupt_callback(HAL_GPIO_BTN_START_pin(), cb_start_btn_extwake, INTERRUPT_TRIGGER_FALLING);
#endif

#ifdef I2C_SERCOM
        if (movement_state.counting_steps) {
            movement_disable_step_count(true);
        }

        if (movement_state.tap_enabled) {
            movement_disable_tap_detection_if_available();
            movement_state.tap_enabled = true; // This is to come back and reset it on wake
        }
#if MOVEMENT_WAKE_ON_MOTION
        if (movement_state.has_lis2dw && movement_get_wake_on_motion()) {
            movement_set_accelerometer_background_rate(LIS2DW_DATA_RATE_LOWEST);
            lis2dw_set_mode(LIS2DW_MODE_LOW_POWER);
            lis2dw_configure_int2(LIS2DW_CTRL5_INT2_SLEEP_STATE | LIS2DW_CTRL5_INT2_SLEEP_CHG);
            lis2dw_configure_wakeup_threshold(8);  // 8 is around 0.25g
            delay_ms(50);
            watch_register_interrupt_callback(HAL_GPIO_A4_pin(), cb_accelerometer_wake, INTERRUPT_TRIGGER_FALLING);
        }
#endif
#endif

        // _sleep_mode_app_loop takes over at this point and loops until exit_sleep_mode is set by the extwake handler,
        // or wake is requested using the movement_request_wake function.
        _sleep_mode_app_loop();
        // as soon as _sleep_mode_app_loop returns, we prepare to reactivate

        movement_volatile_state.woke_for_buzzer = movement_volatile_state.has_pending_sequence;
        // // this is a hack tho: waking from sleep mode, app_setup does get called, but it happens before we have reset our ticks.
        // // need to figure out if there's a better heuristic for determining how we woke up.
        app_setup();

        // If we woke up to play a note sequence, actually play the note sequence we were asked to play while in deep sleep.
        if (movement_volatile_state.has_pending_sequence) {
            movement_volatile_state.has_pending_sequence = false;
            watch_buzzer_play_sequence_with_volume(_pending_sequence, movement_request_sleep, _movement_get_buzzer_volume(movement_volatile_state.pending_sequence_priority));
            // When this sequence is done playing, movement_request_sleep is invoked and the watch will go,
            // back to sleep (unless the user interacts with it in the meantime)
            _pending_sequence = NULL;
        }

        // don't let the watch sleep when exiting deep sleep mode,
        // so that app_loop will run again and process the events that may have fired.
        can_sleep = false;
    }
#endif

    // If we have made changes to any of the RTC comp timers, schedule the next one in the queue
    if (movement_volatile_state.schedule_next_comp) {
        movement_volatile_state.schedule_next_comp = false;
        watch_rtc_schedule_next_comp();
    }

#if __EMSCRIPTEN__
    shell_task();
#else
    // if we are plugged into USB, handle the serial shell
    if (usb_is_enabled()) {
        shell_task();
    }
#endif

    // if we are plugged into USB, we can't sleep because we need to keep the serial shell running.
    if (usb_is_enabled()) {
        yield();
        can_sleep = false;
    }

    return can_sleep;
}

static movement_event_type_t _process_button_event(bool pin_level, movement_button_t* button) {
    movement_event_type_t event_type = EVENT_NONE;

    // This shouldn't happen normally
    if (pin_level == button->is_down) {
        return event_type;
    }

    uint32_t counter = watch_rtc_get_counter();

#if MOVEMENT_DEBOUNCE_TICKS
    if (
        (counter - button->up_timestamp) <= MOVEMENT_DEBOUNCE_TICKS &&
        (counter - button->down_timestamp) <= MOVEMENT_DEBOUNCE_TICKS
    ) {
        return event_type;
    }
#endif

    button->is_down = pin_level;

    if (pin_level) {
        button->down_timestamp = counter;
        event_type = button->down_event;
    } else {
#if MOVEMENT_DEBOUNCE_TICKS
        button->up_timestamp = counter;
#endif
        if ((counter - button->down_timestamp) >= MOVEMENT_REALLY_LONG_PRESS_TICKS) {
            event_type = button->down_event + 5;
        } else if ((counter - button->down_timestamp) >= MOVEMENT_LONG_PRESS_TICKS) {
            event_type = button->down_event + 3;
        } else {
            event_type = button->down_event + 1;
        }
    }

    return event_type;
}

void cb_light_btn_interrupt(void) {
    bool pin_level = HAL_GPIO_BTN_LIGHT_read();

    movement_volatile_state.pending_events |= 1ULL << _process_button_event(pin_level, &movement_volatile_state.light_button);
}

void cb_mode_btn_interrupt(void) {
    bool pin_level = HAL_GPIO_BTN_MODE_read();

    movement_volatile_state.pending_events |= 1ULL << _process_button_event(pin_level, &movement_volatile_state.mode_button);
}

void cb_alarm_btn_interrupt(void) {
    bool pin_level = HAL_GPIO_BTN_ALARM_read();

    movement_volatile_state.pending_events |= 1ULL << _process_button_event(pin_level, &movement_volatile_state.alarm_button);
}

void cb_start_btn_interrupt(void) {
#ifdef FORCE_GSHOCK_LCD_TYPE
    bool pin_level = HAL_GPIO_BTN_START_read();

    movement_volatile_state.pending_events |= 1ULL << _process_button_event(pin_level, &movement_volatile_state.start_button);
#endif
}

static movement_event_type_t _process_button_longpress_timeout(bool pin_level, movement_button_t* button) {
    if (!button->is_down) {
        return EVENT_NONE;
    }

    uint32_t counter = watch_rtc_get_counter();
    bool max_long_press = (counter - button->down_timestamp) >= MOVEMENT_MAX_LONG_PRESS_TICKS;
    bool really_long_press = (counter - button->down_timestamp) >= MOVEMENT_REALLY_LONG_PRESS_TICKS;

    if (pin_level) {
        if (max_long_press) {
            return EVENT_NONE; // no further events left to emit
        } else if (really_long_press) {
            return button->down_event + 4; // event_really_longpress
        } else {
            return button->down_event + 2; // event_longpress
        }
    } else {
    // hypotetical corner case: if the timeout fired but the pin level is actually up, we may have missed/rejected the up event, so fire it here
#if MOVEMENT_DEBOUNCE_TICKS
        // we're in a corner case, we don't know when the up actually happened.
        button->up_timestamp = button->down_timestamp;
#endif
        button->is_down = false;
        if (max_long_press) {
            return button->down_event + 5; // event_really_long_up
        } else if (really_long_press) {
            return button->down_event + 3; // event_long_up
        } else {
            return button->down_event + 1; // event_up
        }
    }
}

void cb_light_btn_timeout_interrupt(void) {
    bool pin_level = HAL_GPIO_BTN_LIGHT_read();

    movement_button_t* button = &movement_volatile_state.light_button;

    movement_volatile_state.pending_events |= 1ULL << _process_button_longpress_timeout(pin_level, button);
}

void cb_mode_btn_timeout_interrupt(void) {
    bool pin_level = HAL_GPIO_BTN_MODE_read();
    movement_button_t* button = &movement_volatile_state.mode_button;

    movement_volatile_state.pending_events |= 1ULL << _process_button_longpress_timeout(pin_level, button);
}

void cb_alarm_btn_timeout_interrupt(void) {
    bool pin_level = HAL_GPIO_BTN_ALARM_read();
    movement_button_t* button = &movement_volatile_state.alarm_button;

    movement_volatile_state.pending_events |= 1ULL << _process_button_longpress_timeout(pin_level, button);
}

void cb_start_btn_timeout_interrupt(void) {
#ifdef FORCE_GSHOCK_LCD_TYPE
    bool pin_level = HAL_GPIO_BTN_START_read();
    movement_button_t* button = &movement_volatile_state.start_button;

    movement_volatile_state.pending_events |= 1ULL << _process_button_longpress_timeout(pin_level, button);
#endif
}

void cb_single_tap_interrupt(void) {
    movement_volatile_state.single_tap_timestamp = 0;
    movement_volatile_state.pending_events |= 1ULL << EVENT_SINGLE_TAP;
}

void cb_led_timeout_interrupt(void) {
    movement_volatile_state.turn_led_off = true;
}

void cb_resign_timeout_interrupt(void) {
    movement_volatile_state.pending_events |= 1ULL << EVENT_TIMEOUT;
}

void cb_sleep_timeout_interrupt(void) {
    movement_request_sleep();
}

void cb_mode_btn_extwake(void) {
    movement_request_wake();
}

void cb_light_btn_extwake(void) {
    movement_request_wake();
}

void cb_alarm_btn_extwake(void) {
    movement_request_wake();
}

void cb_start_btn_extwake(void) {
    movement_request_wake();
}

void cb_minute_alarm_fired(void) {
    movement_volatile_state.pending_events |= 1ULL << EVENT_MINUTE;
    movement_volatile_state.minute_alarm_fired = true;

#if __EMSCRIPTEN__
    _wake_up_simulator();
#endif
}

void cb_tick(void) {
    if (movement_volatile_state.woke_for_buzzer) return;
    rtc_counter_t counter = watch_rtc_get_counter();
    uint32_t freq = watch_rtc_get_frequency();
    uint32_t half_freq = freq >> 1;
    uint32_t subsecond_mask = freq - 1;
    movement_volatile_state.pending_events |= 1ULL << EVENT_TICK;
    movement_volatile_state.subsecond = ((counter + half_freq) & subsecond_mask) >> movement_state.tick_pern;
    movement_volatile_state.tick_fired_second = movement_volatile_state.subsecond == 0;
}

void cb_accelerometer_event(void) {
    movement_volatile_state.has_pending_accelerometer = true;
}

void cb_accelerometer_lis2dux_event(void) {
    if (movement_state.tap_enabled) {
        movement_volatile_state.has_pending_accelerometer = true;
    }
    if (movement_state.counting_steps) {
        movement_volatile_state.step_count_needs_updating = true;
    }
}

void cb_accelerometer_sleep_change_event(void) {
#ifdef I2C_SERCOM
    _awake_state_lis2dw = HAL_GPIO_A4_read() ? MOVEMENT_AWAKE_LIS2DW_ASLEEP : MOVEMENT_AWAKE_LIS2DW_JUST_WOKE;
    _lis2dw_reinit_timer = _awake_state_lis2dw == MOVEMENT_AWAKE_LIS2DW_ASLEEP ? COUNT_STEPS_ESPRUINO_TIMEOUT_SEC : -1;
#endif
}

void cb_accelerometer_wake(void) {
    movement_volatile_state.pending_events |= 1 << EVENT_ACCELEROMETER_WAKE;
    // also: wake up!
    movement_request_wake();
}
