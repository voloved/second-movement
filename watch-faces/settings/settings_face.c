/*
 * MIT License
 *
 * Copyright (c) 2025 Joey Castillo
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

#include <stdlib.h>
#include "settings_face.h"
#include "watch.h"

static void clock_setting_display(uint8_t subsecond) {
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP, "CLoCK", "CLOCK", "CL");
    if (subsecond % 2) {
        if (movement_clock_mode_toggle()) {
            watch_display_text(WATCH_POSITION_BOTTOM, "Btn");
            return;
        }
        switch (movement_clock_mode_24h())
        {
        case MOVEMENT_CLOCK_MODE_012H:
            watch_display_text(WATCH_POSITION_BOTTOM, "012h");
            break;
        case MOVEMENT_CLOCK_MODE_024H:
            watch_display_text(WATCH_POSITION_BOTTOM, "024h");
            break;
        case MOVEMENT_CLOCK_MODE_24H:
            watch_display_text(WATCH_POSITION_BOTTOM, "24h");
            break;
        case MOVEMENT_CLOCK_MODE_12H:
        default:
            watch_display_text(WATCH_POSITION_BOTTOM, "12h");
            break;
        }
    } else {
        watch_display_text(WATCH_POSITION_BOTTOM, "      ");
    }
}

static void clock_setting_advance(void) {
    if (movement_clock_mode_toggle()) {
        movement_set_clock_mode_toggle(false);
        movement_set_clock_mode_24h(MOVEMENT_CLOCK_MODE_12H);
        return;
    }
    movement_clock_mode_t next_mode = (movement_clock_mode_24h() + 1) % (MOVEMENT_LAST_CLOCK_MODE + 1);
    if (next_mode == 0)
        movement_set_clock_mode_toggle(true);
    movement_set_clock_mode_24h(next_mode);
}

static void beep_setting_display(uint8_t subsecond) {
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_LEFT, "BT", "BTN", "BT");
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_BOTTOM, " beep ", "beep  ", " beep ");
    if (subsecond % 2) {
        if (movement_button_should_sound()) {
            if (movement_button_volume() == WATCH_BUZZER_VOLUME_LOUD) {
                // H for HIGH
                watch_display_text(WATCH_POSITION_TOP_RIGHT, " H");
            }
            else {
                // L for LOW
                watch_display_text(WATCH_POSITION_TOP_RIGHT, " L");
            }
        } else {
            // N for NONE
            watch_display_text(WATCH_POSITION_TOP_RIGHT, " N");
        }
    } else {
        watch_display_text(WATCH_POSITION_TOP_RIGHT, "  ");
    }
}

static void beep_setting_advance(void) {
    if (!movement_button_should_sound()) {
        // was muted. make it soft.
        movement_set_button_should_sound(true);
        movement_set_button_volume(WATCH_BUZZER_VOLUME_SOFT);
        beep_setting_display(1);
        watch_buzzer_play_note_with_volume(BUZZER_NOTE_C7, 50, WATCH_BUZZER_VOLUME_SOFT);
    } else if (movement_button_volume() == WATCH_BUZZER_VOLUME_SOFT) {
        // was soft. make it loud.
        movement_set_button_volume(WATCH_BUZZER_VOLUME_LOUD);
        beep_setting_display(1);
        watch_buzzer_play_note_with_volume(BUZZER_NOTE_C7, 50, WATCH_BUZZER_VOLUME_LOUD);
    } else {
        // was loud. make it silent.
        movement_set_button_should_sound(false);
        beep_setting_display(1);
#ifdef WATCH_BUZZER_IS_BOOSTED
        // Default to beeps being quiet on the Sensorwatch Pro
        movement_set_button_volume(WATCH_BUZZER_VOLUME_SOFT);
#endif
    }
}

static void signal_setting_display(uint8_t subsecond) {
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_LEFT, "SI", "SIG", "SI");
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_BOTTOM, " beep ", "beep  ", " beep ");
    if (subsecond % 2) {
        if (movement_signal_volume() == WATCH_BUZZER_VOLUME_LOUD) {
            // H for HIGH
            watch_display_text(WATCH_POSITION_TOP_RIGHT, " H");
        }
        else {
            // L for LOW
            watch_display_text(WATCH_POSITION_TOP_RIGHT, " L");
        }
    } else {
        watch_display_text(WATCH_POSITION_TOP_RIGHT, "  ");
    }
}

static void signal_setting_advance(void) {
    if (movement_signal_volume() == WATCH_BUZZER_VOLUME_SOFT) {
        // was soft. make it loud.
        movement_set_signal_volume(WATCH_BUZZER_VOLUME_LOUD);
    } else {
        // was loud. make it soft.
        movement_set_signal_volume(WATCH_BUZZER_VOLUME_SOFT);
    }

    signal_setting_display(1);
    movement_play_signal();
}

static void timeout_setting_display(uint8_t subsecond) {
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP, "TMoUt", "TMOUt", "TO");
    if (subsecond % 2) {
        switch (movement_get_fast_tick_timeout()) {
            case 0:
                watch_display_text(WATCH_POSITION_BOTTOM, "60 SeC");
                break;
            case 1:
                watch_display_text(WATCH_POSITION_BOTTOM, "2 n&in");
                break;
            case 2:
                watch_display_text(WATCH_POSITION_BOTTOM, "5 n&in");
                break;
            case 3:
                watch_display_text(WATCH_POSITION_BOTTOM, "30n&in");
                break;
        }
    } else {
        watch_display_text(WATCH_POSITION_BOTTOM, "      ");
    }
}

static void timeout_setting_advance(void) {
    movement_set_fast_tick_timeout((movement_get_fast_tick_timeout() + 1));
}

static void low_energy_setting_display(uint8_t subsecond) {
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP, "LoEne", "LoEne", "LE");
    if (subsecond % 2) {
        switch (movement_get_low_energy_timeout()) {
            case 0:
                watch_display_text(WATCH_POSITION_BOTTOM, " Never");
                break;
            case 1:
                watch_display_text(WATCH_POSITION_BOTTOM, " 5 sec");
                break;
            case 2:
                watch_display_text(WATCH_POSITION_BOTTOM, "10n&in");
                break;
            case 3:
                watch_display_text(WATCH_POSITION_BOTTOM, "1 hour");
                break;
            case 4:
                watch_display_text(WATCH_POSITION_BOTTOM, "6 hour");
                break;
            case 5:
                watch_display_text(WATCH_POSITION_BOTTOM, "12 hr");
                break;
            case 6:
                watch_display_text(WATCH_POSITION_BOTTOM, " 1 day");
                break;
            case 7:
                watch_display_text(WATCH_POSITION_BOTTOM, " 7 day");
                break;
        }
    } else {
        watch_display_text(WATCH_POSITION_BOTTOM, "      ");
    }
}

static void low_energy_setting_advance(void) {
    movement_set_low_energy_timeout((movement_get_low_energy_timeout() + 1));
}

static void low_energy_deep_sleep_setting_display(uint8_t subsecond) {
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_LEFT, "LE", "DPS", "LE");
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_RIGHT, "ds", "LP", "ds");
    if (subsecond % 2) {
        switch (movement_get_low_energy_screen_off_setting()) {
            case MOVEMENT_LE_SCREEN_OFF_DISABLE:
                watch_display_text(WATCH_POSITION_BOTTOM, "   OFF");
                break;
            case MOVEMENT_LE_SCREEN_OFF_ENABLE:
                watch_display_text(WATCH_POSITION_BOTTOM, "   ON ");
                break;
            case MOVEMENT_LE_SCREEN_OFF_NOW:
                watch_display_text_with_gshock_and_fallback(WATCH_POSITION_BOTTOM, "   Now", "   Now", "  Nowj");
                break;
            default:
                break;
        }
    } else {
        watch_display_text(WATCH_POSITION_BOTTOM, "      ");
    }
}

static void low_energy_deep_sleep_setting_advance(void) {
    movement_low_energy_screen_off_t next_mode = (movement_get_low_energy_screen_off_setting() + 1) % MOVEMENT_LE_SCREEN_OFF_MODES;
    movement_set_low_energy_screen_off_setting(next_mode);
}

static void hourly_chime_setting_display(uint8_t subsecond) {
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP, "CHIME", "CHIME", "CH");
    char buf[9];
    if (subsecond % 2) {
        switch (movement_get_hourly_chime_times()) {
            case MOVEMENT_HC_ALWAYS:
                watch_display_text_with_gshock_and_fallback(WATCH_POSITION_BOTTOM, "Always", "Always"," Alway");
                break;
            case MOVEMENT_HC_DAYTIME:
                sprintf(buf, "%d-%d", get_daytime_start_hour(), get_daytime_end_hour());
                watch_display_text(WATCH_POSITION_BOTTOM, buf);
                break;
            case MOVEMENT_HC_SUN:
                watch_display_text_with_gshock_and_fallback(WATCH_POSITION_BOTTOM, "Sun", " Sun", "Sun");
                break;
            default:
                break;
        }
    } else {
        watch_display_text(WATCH_POSITION_BOTTOM, "      ");
    }
}

static void hourly_chime_setting_advance(void) {
    movement_low_energy_screen_off_t next_mode = (movement_get_hourly_chime_times() + 1) % MOVEMENT_HC_MODES;
    movement_set_hourly_chime_times(next_mode);
}

static void step_counter_setting_display(uint8_t subsecond) {
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP, "STEP", "STEP", "SC");
    movement_step_count_option_t when_to_count_steps = movement_get_when_to_count_steps();
    if (when_to_count_steps == MOVEMENT_SC_NOT_INSTALLED) {
        watch_display_text(WATCH_POSITION_BOTTOM, "NO SNS");
        return;
    }
    char buf[9];
    if (subsecond % 2) {
        switch (when_to_count_steps) {
            case MOVEMENT_SC_OFF:
                watch_display_text_with_gshock_and_fallback(WATCH_POSITION_BOTTOM, "OFF", "OFF", "   OFF");
                break;
            case MOVEMENT_SC_ALWAYS:
                watch_display_text_with_gshock_and_fallback(WATCH_POSITION_BOTTOM, "Always", "Always", " Alway");
                break;
            case MOVEMENT_SC_DAYTIME:
                sprintf(buf, "%d-%d", get_step_count_start_hour(), get_step_count_end_hour());
                watch_display_text(WATCH_POSITION_BOTTOM, buf);
                break;
            default:
                break;
        }
    } else {
        watch_display_text(WATCH_POSITION_BOTTOM, "      ");
    }
}

static void step_counter_setting_advance(void) {
    movement_step_count_option_t when_to_count_steps = movement_get_when_to_count_steps();
    if (when_to_count_steps == MOVEMENT_SC_NOT_INSTALLED) return;
    movement_step_count_option_t next_mode = (when_to_count_steps + 1) % MOVEMENT_SC_NOT_INSTALLED;
    movement_set_when_to_count_steps(next_mode);
}

static void blink_in_sleep_setting_display(uint8_t subsecond) {
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_LEFT, "LE", "LE", "LE");
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_BOTTOM, "blink ", "blink ", "Blink ");
    if (subsecond % 2) {
        switch (movement_get_blink_in_sleep()) {
            case MOVEMENT_BLINK_DATE:
                watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_RIGHT, " day", " d", " d");
                break;
            case MOVEMENT_BLINK_COLON:
                watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_RIGHT, " col", " c", " c");
                break;
            case MOVEMENT_BLINK_BOTH:
                watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_RIGHT, "Both", " b", " b");
                break;
            case MOVEMENT_BLINK_SECONDS:
                watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_RIGHT, " Sec", " s", " s");
                break;
            case MOVEMENT_BLINK_OFF:
            default:
                watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_RIGHT, " OFF", " N", " N");
                break;
        }
    } else {
        watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_RIGHT, "    ", "  ", "  ");
    }
}

static void blink_in_sleep_setting_advance(void) {
    movement_blink_option_t next_mode = (movement_get_blink_in_sleep() + 1) % MOVEMENT_BLINK_MODES;
    movement_set_blink_in_sleep(next_mode);
}

static void wake_on_motion_setting_display(uint8_t subsecond) {
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_LEFT, "LE", "LE", "LE");
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_BOTTOM, "motion", "motion", "motion");
    if (subsecond % 2) {
        if (movement_get_wake_on_motion()) {
            watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_RIGHT, "  On", " Y", " Y");
        } else {
            watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_RIGHT, " OFF", " N", " N");
        }
    } else {
        watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_RIGHT, "    ", "  ", "  ");
    }
}

static void wake_on_motion_setting_advance(void) {
    movement_set_wake_on_motion(!movement_get_wake_on_motion());
}

static void led_duration_setting_display(uint8_t subsecond) {
    char buf[8];

    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_LEFT, "LT", "LED", "LT");
    if (subsecond % 2) {
        if (movement_get_backlight_dwell() == 0) {
            watch_display_text(WATCH_POSITION_BOTTOM, "instnt");
        } else if (movement_get_backlight_dwell() == 0b111) {
            watch_display_text(WATCH_POSITION_BOTTOM, "no LEd");
        } else {
            sprintf(buf, " %1d SeC", (movement_get_backlight_dwell() * 2 - 1) % 10);
            watch_display_text(WATCH_POSITION_BOTTOM, buf);
        }
    } else {
        watch_display_text(WATCH_POSITION_BOTTOM, "      ");
    }
}

static void led_duration_setting_advance(void) {
    movement_set_backlight_dwell(movement_get_backlight_dwell() + 1);
    if (movement_get_backlight_dwell() > 3) {
        // set all bits to disable the LED
        movement_set_backlight_dwell(0b111);
    }
}

static void red_led_setting_display(uint8_t subsecond) {
    char buf[8];
    movement_color_t color = movement_backlight_color();

    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP_LEFT, "LT", "LED", "LT");
#ifdef FORCE_GSHOCK_LCD_TYPE
    watch_display_text(WATCH_POSITION_BOTTOM, "bright");
#else
    watch_display_text(WATCH_POSITION_BOTTOM, " red  ");
#endif
    if (subsecond % 2) {
        sprintf(buf, "%2d", color.red);
        watch_display_text(WATCH_POSITION_TOP_RIGHT, buf);
    } else {
        watch_display_text(WATCH_POSITION_TOP_RIGHT, "  ");
    }
}

static void red_led_setting_advance(void) {
    movement_color_t color = movement_backlight_color();
    color.red++;
    movement_set_backlight_color(color);
}

static void green_led_setting_display(uint8_t subsecond) {
    char buf[8];
    movement_color_t color = movement_backlight_color();

    watch_display_text_with_fallback(WATCH_POSITION_TOP_LEFT, "LED", "LT");
    watch_display_text(WATCH_POSITION_BOTTOM, " green");
    if (subsecond % 2) {
        sprintf(buf, "%2d", color.green);
        watch_display_text(WATCH_POSITION_TOP_RIGHT, buf);
    } else {
        watch_display_text(WATCH_POSITION_TOP_RIGHT, "  ");
    }
}

static void green_led_setting_advance(void) {
    movement_color_t color = movement_backlight_color();
    color.green++;
    movement_set_backlight_color(color);
}

static void blue_led_setting_display(uint8_t subsecond) {
    char buf[8];
    movement_color_t color = movement_backlight_color();

    watch_display_text_with_fallback(WATCH_POSITION_TOP_LEFT, "LED", "LT");
    watch_display_text_with_fallback(WATCH_POSITION_BOTTOM, "blue  ", " blue ");
    if (subsecond % 2) {
        sprintf(buf, "%2d", color.blue);
        watch_display_text(WATCH_POSITION_TOP_RIGHT, buf);
    } else {
        watch_display_text(WATCH_POSITION_TOP_RIGHT, "  ");
    }
}

static void blue_led_setting_advance(void) {
    movement_color_t color = movement_backlight_color();
    color.blue++;
    movement_set_backlight_color(color);
}

#ifdef BUILD_GIT_HASH
static void  git_hash_setting_display(uint8_t subsecond) {
    (void) subsecond;
    char buf[8];
    // BUILD_GIT_HASH will already be truncated to 6 characters in the makefile, but this is to be safe.
    sprintf(buf, "%.6s", BUILD_GIT_HASH);
    watch_display_text_with_gshock_and_fallback(WATCH_POSITION_TOP, "BUILd ", "Bu{d ", "bU");
    watch_display_text(WATCH_POSITION_BOTTOM, buf);
}

static void git_hash_setting_advance(void) {
    return;
}
#endif

void settings_face_setup(uint8_t watch_face_index, void ** context_ptr) {
    (void) watch_face_index;
    if (*context_ptr == NULL) {
        *context_ptr = malloc(sizeof(settings_state_t));
        settings_state_t *state = (settings_state_t *)*context_ptr;
        int8_t current_setting = 0;
        state->current_page = 0;
        state->num_settings = 7; // baseline, without LED settings
#ifndef MOVEMENT_LOW_ENERGY_MODE_FORBIDDEN
        state->num_settings++;
#endif
#ifdef BUILD_GIT_HASH
        state->num_settings++;
#endif
#ifdef WATCH_RED_TCC_CHANNEL
        state->num_settings++;
#endif
#ifdef WATCH_GREEN_TCC_CHANNEL
        state->num_settings++;
#endif
#ifdef WATCH_BLUE_TCC_CHANNEL
        state->num_settings++;
#endif
#ifdef I2C_SERCOM
        state->num_settings++;
#endif

        state->settings_screens = malloc(state->num_settings * sizeof(settings_screen_t));
        state->settings_screens[current_setting].display = clock_setting_display;
        state->settings_screens[current_setting].advance = clock_setting_advance;
        current_setting++;
        state->settings_screens[current_setting].display = beep_setting_display;
        state->settings_screens[current_setting].advance = beep_setting_advance;
        current_setting++;
        state->settings_screens[current_setting].display = signal_setting_display;
        state->settings_screens[current_setting].advance = signal_setting_advance;
        current_setting++;
        state->settings_screens[current_setting].display = timeout_setting_display;
        state->settings_screens[current_setting].advance = timeout_setting_advance;
        current_setting++;
#ifndef MOVEMENT_LOW_ENERGY_MODE_FORBIDDEN
        state->settings_screens[current_setting].display = low_energy_setting_display;
        state->settings_screens[current_setting].advance = low_energy_setting_advance;
        current_setting++;
        state->settings_screens[current_setting].display = low_energy_deep_sleep_setting_display;
        state->settings_screens[current_setting].advance = low_energy_deep_sleep_setting_advance;
        state->screen_off_screen = current_setting;
        current_setting++;
#if MOVEMENT_BLINK_IN_SLEEP
            state->settings_screens[current_setting].display = blink_in_sleep_setting_display;
            state->settings_screens[current_setting].advance = blink_in_sleep_setting_advance;
            state->num_settings++;
            current_setting++;
#else
        (void)blink_in_sleep_setting_display;
        (void)blink_in_sleep_setting_advance;
#endif
        (void)wake_on_motion_setting_display;
        (void)wake_on_motion_setting_advance;
#ifdef I2C_SERCOM
        if (movement_wake_on_motion_allowed()) {
            state->settings_screens[current_setting].display = wake_on_motion_setting_display;
            state->settings_screens[current_setting].advance = wake_on_motion_setting_advance;
            state->num_settings++;
            current_setting++;
        }
#endif
#endif
        state->settings_screens[current_setting].display = hourly_chime_setting_display;
        state->settings_screens[current_setting].advance = hourly_chime_setting_advance;
        current_setting++;
#ifdef I2C_SERCOM
        state->settings_screens[current_setting].display = step_counter_setting_display;
        state->settings_screens[current_setting].advance = step_counter_setting_advance;
        current_setting++;
#else
        (void)step_counter_setting_display;
        (void)step_counter_setting_advance;
#endif
        state->settings_screens[current_setting].display = led_duration_setting_display;
        state->settings_screens[current_setting].advance = led_duration_setting_advance;
        current_setting++;
        state->led_color_start = current_setting;
#ifdef WATCH_RED_TCC_CHANNEL
        state->settings_screens[current_setting].display = red_led_setting_display;
        state->settings_screens[current_setting].advance = red_led_setting_advance;
        current_setting++;
#else
        (void)red_led_setting_display;
        (void)red_led_setting_advance;
#endif
#ifdef WATCH_GREEN_TCC_CHANNEL
        state->settings_screens[current_setting].display = green_led_setting_display;
        state->settings_screens[current_setting].advance = green_led_setting_advance;
        current_setting++;
#else
        (void)green_led_setting_display;
        (void)green_led_setting_advance;
#endif
#ifdef WATCH_BLUE_TCC_CHANNEL
        state->settings_screens[current_setting].display = blue_led_setting_display;
        state->settings_screens[current_setting].advance = blue_led_setting_advance;
        current_setting++;
#else
        (void)blue_led_setting_display;
        (void)blue_led_setting_advance;
#endif
    state->led_color_end = current_setting;
#ifdef BUILD_GIT_HASH
        state->settings_screens[current_setting].display = git_hash_setting_display;
        state->settings_screens[current_setting].advance = git_hash_setting_advance;
        current_setting++;
#endif
    }
}

void settings_face_activate(void *context) {
    (void) context;
    movement_request_tick_frequency(4); // we need to manually blink some pixels
}

bool settings_face_loop(movement_event_t event, void *context) {
    settings_state_t *state = (settings_state_t *)context;

    switch (event.event_type) {
        case EVENT_LIGHT_BUTTON_DOWN:
            break;
        case EVENT_LIGHT_BUTTON_UP:
            if (movement_get_low_energy_screen_off_setting() == MOVEMENT_LE_SCREEN_OFF_NOW 
                && state->current_page == state->screen_off_screen) {
                movement_request_deep_sleep();
            }else {
                state->current_page = (state->current_page + 1) % state->num_settings;
                watch_clear_display();
            }
            // fall through
        case EVENT_TICK:
        case EVENT_ACTIVATE:
            state->settings_screens[state->current_page].display(event.subsecond);
            break;
        case EVENT_MODE_BUTTON_UP:
            movement_force_led_off();
            movement_move_to_next_face();
            return true;
        case EVENT_ALARM_BUTTON_UP:
            state->settings_screens[state->current_page].advance();
            break;
        case EVENT_START_BUTTON_UP:
            state->current_page = (state->current_page + state->num_settings - 1) % state->num_settings;
            watch_clear_display();
            state->settings_screens[state->current_page].display(event.subsecond);
            break;
        case EVENT_TIMEOUT:
            movement_move_to_face(0);
            break;
        default:
            return movement_default_loop_handler(event);
    }

    if (state->current_page >= state->led_color_start && state->current_page < state->led_color_end) {
        movement_color_t color = movement_backlight_color();
        movement_force_led_on(movement_get_color_val(color.red),
                              movement_get_color_val(color.green),
                              movement_get_color_val(color.blue));
        return true;
    } else {
        movement_force_led_off();
        return true;
    }
}

void settings_face_resign(void *context) {
    settings_state_t *state = (settings_state_t *)context;
    state->current_page = 0;
    movement_force_led_off();
    movement_store_settings();
}
