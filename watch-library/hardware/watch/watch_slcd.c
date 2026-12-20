/*
 * MIT License
 *
 * Copyright (c) 2020-2024 Joey Castillo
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
#include "delay.h"
#include "usb.h"
#include "pins.h"
#include "watch_slcd.h"
#include "watch_common_display.h"
#include "movement.h"
#include "slcd.h"
#include "tc.h"
#include "adc.h"

 //////////////////////////////////////////////////////////////////////////////////////////
// Segmented Display

static uint16_t _slcd_framerate = 0;
static uint16_t _slcd_fc_min_ms_bypass = 0;

static watch_lcd_type_t _installed_display = WATCH_LCD_TYPE_UNKNOWN;



#include "dma.h"

// Seconds display: tens digit SEG13/14, ones digit SEG11/12.
// Indirect ISDATA offsets: COM0=1, COM1=7, COM2=13, COM3=19.

#define SECONDS_COM0_OFFSET  1u
#define SECONDS_COM1_OFFSET  7u
#define SECONDS_COM2_OFFSET  13u
#define SECONDS_COM3_OFFSET  19u



#define SECONDS_COUNT              60u
#define SECONDS_COM_COUNT          4u
#define SECONDS_DMA_WORD_COUNT     (SECONDS_COUNT * SECONDS_COM_COUNT)


static gossamer_dma_job_t _seconds_dma_job;

static uint32_t _seconds_dma_data[SECONDS_DMA_WORD_COUNT]
    __attribute__((aligned(4)));

static bool _seconds_dma_setup = false;
static bool _seconds_animation_active = false;


// Construct an ISDATA write.

static uint32_t _seconds_isdata_word(
    uint8_t offset,
    uint8_t data,
    uint8_t mask
) {
    return SLCD_ISDATA_OFF(offset) |
           SLCD_ISDATA_SDMASK(mask) |
           SLCD_ISDATA_SDATA(data);
}


// Generate four ISDATA writes for one seconds value.

static void _seconds_generate_single_char(digit_mapping_t segmap, uint8_t segdata,
                            uint8_t *com0, uint8_t *com1, uint8_t *com2, uint8_t *com3) {
    for (int i = 0; i < 8; i++) {
        if (segmap.segment[i].value == segment_does_not_exist) {
            // Segment does not exist; skip it.
            segdata = segdata >> 1;
            continue;
        }
        uint8_t com = segmap.segment[i].address.com;
        uint8_t seg = segmap.segment[i].address.seg;
        switch (com)
        {
        case 0:
            *com0 |= ((segdata & 1u) << (seg % 8));
            break;
        case 1:
            *com1 |= ((segdata & 1u) << (seg % 8));
            break;
        case 2:
            *com2 |= ((segdata & 1u) << (seg % 8));
            break;
        case 3:
            *com3 |= ((segdata & 1u) << (seg % 8));
            break;
        default:
            break;
        }
        segdata >>= 1;
    }
}

static void _seconds_generate_sdata_masks(digit_mapping_t segmap, uint8_t *com0_mask,
                            uint8_t *com1_mask, uint8_t *com2_mask, uint8_t *com3_mask) {
    *com0_mask = 0xFF;
    *com1_mask = 0xFF;
    *com2_mask = 0xFF;
    *com3_mask = 0xFF;
    for (uint8_t i = 0; i < 8; i++) {
        if (segmap.segment[i].value == segment_does_not_exist) {
            continue;
        }
        uint8_t com = segmap.segment[i].address.com;
        uint8_t seg = segmap.segment[i].address.seg;
        uint8_t bit = 1u << (seg % 8);
        switch (com) {
            case 0:
                *com0_mask &= ~bit;
                break;
            case 1:
                *com1_mask &= ~bit;
                break;
            case 2:
                *com2_mask &= ~bit;
                break;
            case 3:
                *com3_mask &= ~bit;
                break;
            default:
                break;
        }
    }
}

static void _seconds_generate_words(uint8_t seconds, uint32_t *buffer) {

    uint8_t tens = seconds / 10;
    uint8_t ones = seconds % 10;
    uint8_t com0 = 0, com1 = 0, com2 = 0, com3 = 0;
    uint8_t mask0, mask1, mask2, mask3;
    digit_mapping_t segmap_tens, segmap_ones;
    uint8_t segdata_tens, segdata_ones;
    if (_installed_display == WATCH_LCD_TYPE_CUSTOM) {
        segmap_tens = Custom_LCD_Display_Mapping[8];
        segmap_ones = Custom_LCD_Display_Mapping[9];
        segdata_tens = Custom_LCD_Character_Set[tens + '0' - 0x20];
        segdata_ones = Custom_LCD_Character_Set[ones + '0' - 0x20];
    } else if (_installed_display == WATCH_LCD_TYPE_GSHOCK) {
        segmap_tens = GShock_LCD_Display_Mapping[8];
        segmap_ones = GShock_LCD_Display_Mapping[9];
        segdata_tens = GShock_LCD_Character_Set[tens + '0' - 0x20];
        segdata_ones = GShock_LCD_Character_Set[ones + '0' - 0x20];
    } else {
        segmap_tens = Classic_LCD_Display_Mapping[8];
        segmap_ones = Classic_LCD_Display_Mapping[9];
        segdata_tens = Classic_LCD_Character_Set[tens + '0' - 0x20];
        segdata_ones = Classic_LCD_Character_Set[ones + '0' - 0x20];
    }
    _seconds_generate_single_char(segmap_tens, segdata_tens, &com0, &com1, &com2, &com3);
    _seconds_generate_single_char(segmap_ones, segdata_ones, &com0, &com1, &com2, &com3);
    _seconds_generate_sdata_masks(segmap_tens, &mask0, &mask1, &mask2, &mask3);
    _seconds_generate_sdata_masks(segmap_ones, &mask0, &mask1, &mask2, &mask3);
    buffer[0] = _seconds_isdata_word(SECONDS_COM0_OFFSET, com0, mask0);
    buffer[1] = _seconds_isdata_word(SECONDS_COM1_OFFSET, com1, mask1);
    buffer[2] = _seconds_isdata_word(SECONDS_COM2_OFFSET, com2, mask2);
    buffer[3] = _seconds_isdata_word(SECONDS_COM3_OFFSET, com3, mask3);
}


// Write an initial seconds value directly to the LCD.

static void _seconds_write_initial(uint8_t seconds) {

    uint32_t words[SECONDS_COM_COUNT];

    _seconds_generate_words(seconds, words);

    for (uint8_t i = 0; i < SECONDS_COM_COUNT; i++) {
        SLCD->ISDATA.reg = words[i];
    }
}


// Generate the circular DMA sequence.
//
// The initial seconds are written directly.
// DMA starts with the following second.

static void _seconds_generate_sequence(uint8_t initial_seconds) {

    for (uint8_t i = 0; i < SECONDS_COUNT; i++) {

        uint8_t seconds = (initial_seconds + i + 1u) % SECONDS_COUNT;

        _seconds_generate_words(
            seconds,
            &_seconds_dma_data[i * SECONDS_COM_COUNT]
        );
    }
}


// Configure DMA.

static bool _setup_seconds_animation_dma(uint8_t initial_seconds) {

    if (_seconds_dma_setup) return true;

    dma_init();

    _seconds_generate_sequence(initial_seconds);

    if (!dma_configure(
            &_seconds_dma_job,
            SLCD_DMAC_ID_ABMDRDY,
            DMA_TRIGGER_ACTION_BEAT,
            DMA_CONFIG_LOOP | DMA_CONFIG_RUNSTDBY)) {
        return false;
    }

    if (dma_add_descriptor(
            &_seconds_dma_job,
            _seconds_dma_data,
            (void *)&SLCD->ISDATA.reg,
            SECONDS_DMA_WORD_COUNT,
            DMA_BEAT_SIZE_WORD,
            DMA_INCREMENT_SOURCE,
            DMA_STEPSIZE_1,
            DMA_STEPSEL_SOURCE) == NULL) {
        return false;
    }

    if (!dma_start_job(&_seconds_dma_job)) {
        return false;
    }

    _seconds_dma_setup = true;

    return true;
}

// Stop seconds animation.

static void _stop_seconds_animation(bool leave_on) {

    if (_seconds_animation_active) {

        SLCD->CTRLC.bit.ABMEN = 0;

        slcd_set_frame_counter_enabled(0, false);

        _seconds_animation_active = false;
    }

    DMAC->CHID.bit.ID = _seconds_dma_job.channel;
    DMAC->CHCTRLA.bit.ENABLE = 0;

    // Allow SRAM back-biasing again.
    PM->STDBYCFG.bit.BBIASHS = 1;

    if (leave_on) {
        // No need to modify the seconds display.
    }
}



// Start seconds animation.
//
// initial_seconds: initial RTC seconds (0-59)
// duration: time between seconds updates, normally 1000 ms.

static bool _start_seconds_animation(uint8_t initial_seconds, uint32_t duration) {

    if (initial_seconds >= SECONDS_COUNT || duration == 0) {
        return false;
    }

    if (_seconds_animation_active) {
        _stop_seconds_animation(false);
    }

    if (!_setup_seconds_animation_dma(initial_seconds)) {
        return false;
    }

    // Disable the DMA channel before reinitializing the animation.
    DMAC->CHID.bit.ID = _seconds_dma_job.channel;
    DMAC->CHCTRLA.bit.ENABLE = 0;

    slcd_set_frame_counter_enabled(0, false);
    slcd_disable();

    // Configure the frame counter using the existing timing logic.
    if (duration <= _slcd_fc_min_ms_bypass) {
        slcd_configure_frame_counter(
            0,
            (duration / (1000 / _slcd_framerate)) - 1,
            false
        );
    } else {
        slcd_configure_frame_counter(
            0,
            ((duration / (1000 / _slcd_framerate)) / 8 - 1),
            true
        );
    }

    // Four ISDATA writes per seconds update.
    SLCD->ABMCFG.bit.FCS = 0;
    SLCD->ABMCFG.bit.SIZE = 4;

    slcd_enable();

    // Display the requested initial seconds immediately.
    _seconds_write_initial(initial_seconds);

    // Enable DMA.
    DMAC->CHID.bit.ID = _seconds_dma_job.channel;
    DMAC->CHCTRLA.bit.ENABLE = 1;

    // Enable ABM and start the frame counter.
    SLCD->CTRLC.bit.ABMEN = 1;

    slcd_set_frame_counter_enabled(0, true);

    PM->STDBYCFG.bit.BBIASHS = 0;

    _seconds_animation_active = true;

    return true;
}




#if MOVEMENT_BLINK_IN_SLEEP
#include "dma.h"

#if defined(FORCE_GSHOCK_LCD_TYPE)
#define COLON_ANIMATION_ISDATA_OFFSET 15u
#define COLON_ANIMATION_COLON_BIT 2u
#elif defined(FORCE_CLASSIC_LCD_TYPE)
#define COLON_ANIMATION_ISDATA_OFFSET 8u
#define COLON_ANIMATION_COLON_BIT 0u
#endif

// Keep the tested direct-write mask: set mask bits preserve all other segments.
#define COLON_ANIMATION_ISDATA_MASK ((uint8_t)~(1U << COLON_ANIMATION_COLON_BIT))

static gossamer_dma_job_t _colon_animation_dma_job;
static uint32_t _colon_animation_dma_data[2] __attribute__((aligned(4)));
static bool _colon_animation_setup = false;
static bool _colon_animation_active;

static bool _setup_colon_animation_dma(void) {
    if (_colon_animation_setup) return true;
    dma_init();
    if (!dma_configure(&_colon_animation_dma_job, SLCD_DMAC_ID_ABMDRDY, DMA_TRIGGER_ACTION_BEAT,
                       DMA_CONFIG_LOOP | DMA_CONFIG_RUNSTDBY)) {
        return false;
    }

    uint32_t isdata_base = (COLON_ANIMATION_ISDATA_OFFSET << SLCD_ISDATA_OFF_Pos) |
                           (COLON_ANIMATION_ISDATA_MASK << SLCD_ISDATA_SDMASK_Pos);
    uint32_t colon_bit = 1U << COLON_ANIMATION_COLON_BIT;
    _colon_animation_dma_data[0] = isdata_base | colon_bit;
    _colon_animation_dma_data[1] = isdata_base;
    if (dma_add_descriptor(&_colon_animation_dma_job, _colon_animation_dma_data, (void *)&SLCD->ISDATA.reg,
                           2, DMA_BEAT_SIZE_WORD, DMA_INCREMENT_SOURCE,
                           DMA_STEPSIZE_1, DMA_STEPSEL_SOURCE) == NULL) {
        return false;
    }
    if (!dma_start_job(&_colon_animation_dma_job)) {
        return false;
    }
    _colon_animation_setup = true;
    return true;
}

static bool _start_colon_animation(uint32_t duration) {
    _start_seconds_animation(0, 1000);
    return true;
    if (!_setup_colon_animation_dma()) return false;
    DMAC->CHID.bit.ID = _colon_animation_dma_job.channel;
    DMAC->CHCTRLA.bit.ENABLE = 1;
    slcd_set_frame_counter_enabled(0, false);
    slcd_disable();

    if (duration <= _slcd_fc_min_ms_bypass) {
        slcd_configure_frame_counter(0, (duration / (1000 / _slcd_framerate)) - 1, false);
    } else {
        slcd_configure_frame_counter(0, ((duration / (1000 / _slcd_framerate)) / 8 - 1), true);
    }
    SLCD->ABMCFG.bit.FCS = 0;
    SLCD->ABMCFG.bit.SIZE = 1;
    slcd_enable();

    watch_set_colon();
    _colon_animation_active = true;
    SLCD->CTRLC.bit.ABMEN = 1;
    slcd_set_frame_counter_enabled(0, true);
    PM->STDBYCFG.bit.BBIASHS = 0;
    return true;
}

static void _stop_colon_animation(bool leave_on) {
    _stop_seconds_animation(leave_on);
    return;
    if (_colon_animation_active) {
        SLCD->CTRLC.bit.ABMEN = 0;
        slcd_set_frame_counter_enabled(0, false);
        _colon_animation_active = false;
    }
    DMAC->CHID.bit.ID = _colon_animation_dma_job.channel;
    DMAC->CHCTRLA.bit.ENABLE = 0;
    // Allow SRAM back-biasing again
    PM->STDBYCFG.bit.BBIASHS = 1;
    if (leave_on) watch_set_colon();
}
#else
static bool _start_colon_animation(uint32_t duration) {
    (void)duration;
    return false;
}

static void _stop_colon_animation(bool leave_on) {
    (void)leave_on;
}
#endif

/// NOTE: The function below was commented out because LCD autodetection proved unreliable.
/// While I would love to fix it, I can't figure it out in time for the product launch.
/// Instead, this function simply implements the failsafe: red LED glows until one of two
/// buttons is pressed: bottom left button for classic LCD, bottom right button for custom.
/// 
void watch_discover_lcd_type(void) {
    #if defined(FORCE_CUSTOM_LCD_TYPE)
    _installed_display = WATCH_LCD_TYPE_CUSTOM;
    _watch_update_indicator_segments();
    return;
    #elif defined(FORCE_GSHOCK_LCD_TYPE)
    _installed_display = WATCH_LCD_TYPE_GSHOCK;
    _watch_update_indicator_segments_gshock();
    return;
    #elif defined(FORCE_CLASSIC_LCD_TYPE)
    _installed_display = WATCH_LCD_TYPE_CLASSIC;
    return;
    #endif

    // Don't bother detecting the LCD type if we're plugged into USB.
    if (usb_is_enabled()) return;

    // Set red LED to indicate that LED detection is active.
    watch_enable_leds();
    watch_set_led_color_rgb(16, 0, 0);

    // Configure buttons as inputs.
    HAL_GPIO_BTN_MODE_in();
    HAL_GPIO_BTN_MODE_pulldown();
    HAL_GPIO_BTN_ALARM_in();
    HAL_GPIO_BTN_ALARM_pulldown();

    // Press MODE for classic, ALARM for new. The mnemonic to remember this: left button,
    // backwards in time: classic LCD; right button, forward in time: new custom LCD.
    while(1) {
        if (HAL_GPIO_BTN_MODE_read()) {
            _installed_display = WATCH_LCD_TYPE_CLASSIC;
            break;
        }
        if (HAL_GPIO_BTN_ALARM_read()) {
            _installed_display = WATCH_LCD_TYPE_CUSTOM;
            break;
        }

        delay_ms(4);
    }

    // LCD was detected. Kill the LED.
    // Don't worry about the buttons, they'll be taken care of later.
    watch_set_led_off();
    watch_disable_leds();

    // Update indicator segment mapping based on the detected display (they are v different).
    _watch_update_indicator_segments();
}

/*
void watch_discover_lcd_type(void) {
    #if defined(FORCE_CUSTOM_LCD_TYPE)
    _installed_display = WATCH_LCD_TYPE_CUSTOM;
    goto valid_display_detected;
    #elif defined(FORCE_CLASSIC_LCD_TYPE)
    _installed_display = WATCH_LCD_TYPE_CLASSIC;
    goto valid_display_detected;
    #endif

    // Don't bother detecting the LCD type if we're plugged into USB.
    if (usb_is_enabled()) return;
    
    uint16_t slcd3, slcd4;
    int difference;
    uint8_t valid_frames_classic = 0;
    uint8_t valid_frames_custom = 0;

    /// TODO: Test this at lower battery levels. Do the thresholds hold up?
    const uint16_t lo_threshold = 12000;
    const uint16_t hi_threshold = 32000;

    // taking advantage of the fact that LCD segments are like little capacitors,
    // we're going to introduce an alternating voltage on SLCD2, or COM2.
    HAL_GPIO_SLCD2_out();

    // Then we're going to read the voltage on SLCD3 and SLCD4:
    //  * On classic LCD, we will expect to see the voltage change on SLCD3 (SEG0) and SLCD4 (SEG1)
    //  * On custom LCD, we will expect to see the voltage change on SLCD4 (SEG1) but not SLCD3 (COM4)
    adc_init();
    adc_enable();
    HAL_GPIO_SLCD3_pmuxen(HAL_GPIO_PMUX_ADC);
    HAL_GPIO_SLCD4_pmuxen(HAL_GPIO_PMUX_ADC);

    // as a failsafe, we have button inputs: MODE for classic, ALARM for new.
    // (think: left button, backwards in time: classic; right button, forward, new: custom)
    HAL_GPIO_BTN_MODE_in();
    HAL_GPIO_BTN_MODE_pulldown();
    HAL_GPIO_BTN_ALARM_in();
    HAL_GPIO_BTN_ALARM_pulldown();

    /// TODO: Remove this and the watch_set_led_off below; it's here for testing (people will see red if their LCD was undetectable)
    watch_set_led_red();

    while(1) {
        HAL_GPIO_SLCD2_set();
        slcd3 = adc_get_analog_value(HAL_GPIO_SLCD3_pin());
        slcd4 = adc_get_analog_value(HAL_GPIO_SLCD4_pin());
        difference = abs((int)slcd4 - (int)slcd3);
        // printf("1, slcd3: %d, slcd4: %d, diff: %d\n", slcd3, slcd4, difference);
        if (slcd3 > hi_threshold && slcd4 > hi_threshold && abs(difference) < 1000) {
            valid_frames_classic++;
        } else if (slcd4 > hi_threshold && abs(difference) > 5000) {
            valid_frames_custom++;
        }
        delay_ms(4);

        HAL_GPIO_SLCD2_clr();
        slcd3 = adc_get_analog_value(HAL_GPIO_SLCD3_pin());
        slcd4 = adc_get_analog_value(HAL_GPIO_SLCD4_pin());
        difference = (int)slcd4 - (int)slcd3;
        // printf("0, slcd3: %d, slcd4: %d, diff: %d\n", slcd3, slcd4, difference);
        if (slcd3 < lo_threshold && slcd4 < lo_threshold && abs(difference) < 100) {
            valid_frames_classic++;
        } else if (slcd4 < lo_threshold && abs(difference) > 5000) {
            valid_frames_custom++;
        }

        if (valid_frames_classic > 16 || valid_frames_custom > 16) {
            break;
        }

        // The failsafe: if our detection isn't working, the user can tell us which display is installed.
        if (HAL_GPIO_BTN_MODE_read()) {
            _installed_display = WATCH_LCD_TYPE_CLASSIC;
            goto valid_display_detected;
        }
        if (HAL_GPIO_BTN_ALARM_read()) {
            _installed_display = WATCH_LCD_TYPE_CUSTOM;
            goto valid_display_detected;
        }

        delay_ms(4);
    }

    watch_set_led_off();

    HAL_GPIO_SLCD2_off();
    HAL_GPIO_SLCD3_off();
    HAL_GPIO_SLCD4_off();
    adc_disable();

    if (valid_frames_classic > 16) {
        _installed_display = WATCH_LCD_TYPE_CLASSIC;
    } else if (valid_frames_custom > 16) {
        _installed_display = WATCH_LCD_TYPE_CUSTOM;
    }

valid_display_detected:
    _watch_update_indicator_segments();
}

*/

watch_lcd_type_t watch_get_lcd_type(void) {
    return _installed_display;
}

void watch_enable_display(void) {
    // No need to do anything if the display is already enabled.
    /// TODO: Wrap this in a gossamer call.
    if (SLCD->CTRLA.bit.ENABLE) return;

    watch_discover_lcd_type();

    HAL_GPIO_SLCD0_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD1_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD2_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD3_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD4_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD5_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD6_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD7_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD8_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD9_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD10_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD11_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD12_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD13_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD14_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD15_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD16_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD17_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD18_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD19_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD20_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD21_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD22_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD23_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD24_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD25_pmuxen(HAL_GPIO_PMUX_B);
    HAL_GPIO_SLCD26_pmuxen(HAL_GPIO_PMUX_B);

    if (_installed_display == WATCH_LCD_TYPE_CUSTOM) {
        // Custom LCD: 1/3 bias, 1/4 duty with a frame rate of 32 Hz
        slcd_init(LCD_PIN_ENABLE, SLCD_BIAS_THIRD, SLCD_DUTY_4_COMMON, SLCD_CLOCKSOURCE_XOSC, SLCD_PRESCALER_DIV64, SLCD_CLOCKDIV_4, SLCD_XVLCD_INTERNAL);
        // exact frame rate is: 32768 / (4 * 64 * 4) ≈ 32 Hz
        _slcd_framerate = 32;
    } else if (_installed_display == WATCH_LCD_TYPE_GSHOCK) {
        // Custom LCD: 1/3 bias, 1/4 duty with a frame rate of 32 Hz
        slcd_init(LCD_PIN_ENABLE, SLCD_BIAS_THIRD, SLCD_DUTY_4_COMMON, SLCD_CLOCKSOURCE_XOSC, SLCD_PRESCALER_DIV64, SLCD_CLOCKDIV_4, SLCD_XVLCD_EXTERNAL);
        // exact frame rate is: 32768 / (3 * 64 * 5) ≈ 34.13 Hz
        _slcd_framerate = 34;
    } else {
        // Original famous Casio LCD: 1/3 bias, 1/3 duty with a frame rate of ~34 Hz
        slcd_init(LCD_PIN_ENABLE, SLCD_BIAS_THIRD, SLCD_DUTY_3_COMMON, SLCD_CLOCKSOURCE_XOSC, SLCD_PRESCALER_DIV64, SLCD_CLOCKDIV_5, SLCD_XVLCD_INTERNAL);
        // exact frame rate is: 32768 / (3 * 64 * 5) ≈ 34.13 Hz
        _slcd_framerate = 34;
    }
    // calculate the smallest duration we can time before we have to engage the frame counter prescaler bypass
    _slcd_fc_min_ms_bypass = 32 * (1000 / _slcd_framerate);

    slcd_clear();

    if (_installed_display == WATCH_LCD_TYPE_CUSTOM) {
        slcd_set_contrast(0);
    } else if (_installed_display == WATCH_LCD_TYPE_GSHOCK) {
        slcd_set_contrast(15);  // Does nothing on G-Shock due to SLCD_XVLCD_EXTERNAL
    } else {
        slcd_set_contrast(9);
    }

    slcd_enable();
}

void watch_disable_display(void) {
    slcd_disable();
}

inline void watch_set_pixel(uint8_t com, uint8_t seg) {
    slcd_set_segment(com, seg);
}

inline void watch_clear_pixel(uint8_t com, uint8_t seg) {
    slcd_clear_segment(com, seg);
}

void watch_clear_display(void) {
    slcd_clear();
}

void watch_start_character_blink(char character, uint32_t duration) {
    slcd_set_frame_counter_enabled(0, false);

    if (duration <= _slcd_fc_min_ms_bypass) {
        slcd_configure_frame_counter(0, (duration / (1000 / _slcd_framerate)) - 1, false);
    } else {
        slcd_configure_frame_counter(0, ((duration / (1000 / _slcd_framerate)) / 8 - 1), true);
    }
    slcd_set_frame_counter_enabled(0, true);

    watch_display_character(character, 7);
    watch_clear_pixel(2, 10); // clear segment B of position 7 since it can't blink

    slcd_disable();
    slcd_set_blink_enabled(false);
    slcd_configure_blink(false, 0x0F, 0x0F, 0);
    slcd_set_blink_enabled(true);
    slcd_enable();
}

void watch_start_indicator_blink_if_possible(watch_indicator_t indicator, uint32_t duration) {
    if (_installed_display == WATCH_LCD_TYPE_CUSTOM) {
        // Indicators can only blink on the custom LCD.
        uint8_t mask = 0;
        switch (indicator) {
        case WATCH_INDICATOR_COLON:
            mask = 0b0001;
            break;
        case WATCH_INDICATOR_LAP:
            mask = 0b0010;
            break;
        case WATCH_INDICATOR_ARROWS:
            mask = 0b0100;
            break;
        case WATCH_INDICATOR_SLEEP:
            mask = 0b1000;
            break;
        default:
            return;
        }
        watch_set_indicator(indicator);

        if (duration <= _slcd_fc_min_ms_bypass) {
            slcd_configure_frame_counter(0, (duration / (1000 / _slcd_framerate)) - 1, false);
        } else {
            slcd_configure_frame_counter(0, ((duration / (1000 / _slcd_framerate)) / 8 - 1), true);
        }
        slcd_set_frame_counter_enabled(0, true);


        slcd_disable();
        slcd_set_blink_enabled(false);
        slcd_configure_blink(false, mask, 0, 0);
        slcd_set_blink_enabled(true);
        slcd_enable();
    }
    else if (true || movement_get_blink_in_sleep() > 1) {
        _start_colon_animation(duration);
    }
}

void watch_start_character_blink_if_possible(uint8_t character, uint32_t duration) {
    if (_installed_display == WATCH_LCD_TYPE_GSHOCK) {
        uint8_t segdata = GShock_LCD_Character_Set[character - 0x20];
        // Indicators can only blink on the custom LCD.
        uint8_t mask0 = 0;
        uint8_t mask1 = 0;
        const uint8_t mask_table[] = {0b1000, 0b0100, 0b0010, 0b0010, 0b0000, 0b1000, 0b0100, 0b0000};
        //                            sg0cm3, sg0cm2, sg0cm1, sg1cm1,   none, sg1cm3, sg1cm2, none
        for (int i = 0; i < 8; i++) {
            if (segdata & 1) {
                if (i < 3) {
                    mask0 |= mask_table[i];
                } else {
                    mask1 |= mask_table[i];
                }
            }
            segdata = segdata >> 1;
        }
        watch_display_character(character, 3);
        if (duration == 0) {
            slcd_disable();
            slcd_set_blink_enabled(false);
            slcd_configure_blink(false, mask0, mask1, 0);
            slcd_set_blink_enabled(true);
            slcd_enable();
            return;
        }

        if (duration <= _slcd_fc_min_ms_bypass) {
            slcd_configure_frame_counter(0, (duration / (1000 / _slcd_framerate)) - 1, false);
        } else {
            slcd_configure_frame_counter(0, ((duration / (1000 / _slcd_framerate)) / 8 - 1), true);
        }
        slcd_set_frame_counter_enabled(0, true);


        slcd_disable();
        slcd_set_blink_enabled(false);
        slcd_configure_blink(false, mask0, mask1, 0);
        slcd_set_blink_enabled(true);
        slcd_enable();
    }
}

void watch_stop_blink(void) {
    _stop_colon_animation(true);
    slcd_set_frame_counter_enabled(0, false);
    slcd_set_blink_enabled(false);
}

void watch_set_sleep_indicator_if_possible(void) {
    if (_installed_display == WATCH_LCD_TYPE_CUSTOM || _installed_display == WATCH_LCD_TYPE_GSHOCK) {
        watch_set_indicator(WATCH_INDICATOR_SLEEP);
    }
}

void watch_start_sleep_animation(uint32_t duration) {
    if (_installed_display == WATCH_LCD_TYPE_CUSTOM) {
        watch_set_indicator(WATCH_INDICATOR_SLEEP);
    } else if (_installed_display == WATCH_LCD_TYPE_GSHOCK) {
        watch_set_indicator(WATCH_INDICATOR_SLEEP);
    } else {
        // on classic LCD we do the "tick/tock" animation
        watch_display_character(' ', 8);
        watch_display_character(' ', 9);

        slcd_disable();
        slcd_set_frame_counter_enabled(1, false);
        slcd_set_circular_shift_animation_enabled(false);

        if (duration <= _slcd_fc_min_ms_bypass) {
            slcd_configure_frame_counter(1, (duration / (1000 / _slcd_framerate)) - 1, false);
        } else {
            slcd_configure_frame_counter(1, ((duration / (1000 / _slcd_framerate)) / 8 - 1), true);
        }
        slcd_set_frame_counter_enabled(1, true);

        slcd_configure_circular_shift_animation(0b00000001, 1, SLCD_CSRSHIFT_LEFT, 1);
        slcd_set_circular_shift_animation_enabled(true);
        slcd_enable();
    }
}

bool watch_sleep_animation_is_running(void) {
    // TODO: wrap this in gossamer call
    if (_installed_display == WATCH_LCD_TYPE_CUSTOM) {
        // COM3, SEG0 contains the half moon icon
        return SLCD->SDATAL3.bit.SDATA & 1;
    } else if (_installed_display == WATCH_LCD_TYPE_GSHOCK) {
        // COM0, SEG12 contains the sun icon
        return SLCD->SDATAL0.bit.SDATA & (1 << 12);
    } else {
        // CSREN indicates that the tick/tick animation is running
        return SLCD->CTRLD.bit.CSREN;
    }
}

void watch_clear_sleep_indicator_if_possible(void) {
    if (_installed_display == WATCH_LCD_TYPE_CUSTOM || _installed_display == WATCH_LCD_TYPE_GSHOCK) {
        watch_clear_indicator(WATCH_INDICATOR_SLEEP);
    }
}

void watch_stop_sleep_animation(void) {
    if (_installed_display == WATCH_LCD_TYPE_CUSTOM || _installed_display == WATCH_LCD_TYPE_GSHOCK) {
        watch_clear_indicator(WATCH_INDICATOR_SLEEP);
    } else {
        slcd_set_circular_shift_animation_enabled(false);
        watch_display_character(' ', 8);
    }
}
