WATCH_FACE_SRCS_ALL := \
  ./watch-faces/clock/clock_face.c \
  ./watch-faces/clock/beats_face.c \
  ./watch-faces/clock/world_clock_face.c \
  ./watch-faces/clock/mars_time_face.c \
  ./watch-faces/clock/ish_face.c \
  ./watch-faces/complication/alarm_face.c \
  ./watch-faces/complication/advanced_alarm_face.c \
  ./watch-faces/complication/countdown_face.c \
  ./watch-faces/complication/stopwatch_face.c \
  ./watch-faces/complication/fast_stopwatch_face.c \
  ./watch-faces/complication/sunrise_sunset_face.c \
  ./watch-faces/complication/moon_phase_face.c \
  ./watch-faces/complication/days_since_face.c \
  ./watch-faces/complication/breathing_face.c \
  ./watch-faces/complication/squash_face.c \
  ./watch-faces/complication/totp_face.c \
  ./watch-faces/complication/totp_lfs_face.c \
  ./watch-faces/demo/all_segments_face.c \
  ./watch-faces/demo/character_set_face.c \
  ./watch-faces/demo/light_sensor_face.c \
  ./watch-faces/demo/peek_memory_face.c \
  ./watch-faces/demo/rtccount_face.c \
  ./watch-faces/sensor/accelerometer_status_face.c \
  ./watch-faces/sensor/temperature_display_face.c \
  ./watch-faces/sensor/temperature_logging_face.c \
  ./watch-faces/sensor/activity_logging_face.c \
  ./watch-faces/sensor/voltage_face.c \
  ./watch-faces/settings/set_time_face.c \
  ./watch-faces/settings/settings_face.c \
  ./watch-faces/settings/finetune_face.c \
  ./watch-faces/settings/nanosec_face.c \
  ./watch-faces/settings/firmware_flasher_face.c \
  ./watch-faces/io/chirpy_demo_face.c \
  ./watch-faces/complication/tally_face.c \
  ./watch-faces/complication/party_face.c \
  ./watch-faces/complication/festival_schedule_face.c \
  ./watch-faces/complication/wordle_face.c \
  ./watch-faces/io/ir_rx_face.c \
  ./watch-faces/io/ir_tx_face.c \
  ./watch-faces/complication/probability_face.c \
  ./watch-faces/clock/close_enough_face.c \
  ./watch-faces/complication/tarot_face.c \
  ./watch-faces/complication/kitchen_conversions_face.c \
  ./watch-faces/complication/periodic_table_face.c \
  ./watch-faces/clock/ke_decimal_time_face.c \
  ./watch-faces/complication/baby_kicks_face.c \
  ./watch-faces/complication/counter_face.c \
  ./watch-faces/complication/hydration_face.c \
  ./watch-faces/complication/pulsometer_face.c \
  ./watch-faces/complication/interval_face.c \
  ./watch-faces/complication/timer_face.c \
  ./watch-faces/complication/simple_coin_flip_face.c \
  ./watch-faces/sensor/lis2dw_monitor_face.c \
  ./watch-faces/complication/wareki_face.c \
  ./watch-faces/complication/deadline_face.c \
  ./watch-faces/complication/step_counter_face.c \
  ./watch-faces/complication/blackjack_face.c \
  ./watch-faces/complication/endless_runner_face.c \
  ./watch-faces/complication/higher_lower_game_face.c \
  ./watch-faces/complication/lander_face.c \
  ./watch-faces/complication/simon_face.c \
  ./watch-faces/complication/ping_face.c \
  ./watch-faces/complication/tomato_face.c \
  ./watch-faces/clock/solar_time_face.c \
  ./watch-faces/complication/tide_face.c \
  ./watch-faces/complication/cyclic_countdown_face.c \
  ./watch-faces/clock/world_clock2_face.c \
  ./watch-faces/complication/virtual_pet_face.c \
  ./watch-faces/complication/wumpus_face.c \
  ./watch-faces/complication/sun_moon_compass_face.c \
  ./watch-faces/complication/poker_face.c \
# New watch faces go above this line.

# Read the active watch_faces initializer after preprocessing movement.c, so
# build-time conditionals and face aliases are handled the same way as C.
ifneq ($(strip $(MAKECMDGOALS)),)
ifneq ($(strip $(filter-out clean install,$(MAKECMDGOALS))),)
WATCH_FACE_NAMES := $(shell $(CC) $(INCLUDES) $(DEFINES) $(filter -D%,$(CFLAGS)) -E -P movement.c | sed -n '/const watch_face_t watch_faces\[\] = {/,/};/p' | grep -oE '[[:alnum:]_]+_face_setup' | sed 's/_setup$$//' | sort -u)
endif
else
WATCH_FACE_NAMES := $(shell $(CC) $(INCLUDES) $(DEFINES) $(filter -D%,$(CFLAGS)) -E -P movement.c | sed -n '/const watch_face_t watch_faces\[\] = {/,/};/p' | grep -oE '[[:alnum:]_]+_face_setup' | sed 's/_setup$$//' | sort -u)
endif

ifneq ($(strip $(WATCH_FACE_NAMES)),)
WATCH_FACE_SRCS := $(foreach face,$(WATCH_FACE_NAMES),$(filter %/$(face).c,$(WATCH_FACE_SRCS_ALL)))
ifneq ($(words $(WATCH_FACE_NAMES)),$(words $(WATCH_FACE_SRCS)))
$(error Could not find a source file in watch-faces.mk for every face in movement_config.h)
endif
SRCS += $(WATCH_FACE_SRCS)
else ifeq ($(strip $(MAKECMDGOALS)),)
$(error Could not determine configured watch faces from movement.c)
else ifneq ($(strip $(filter-out clean install,$(MAKECMDGOALS))),)
$(error Could not determine configured watch faces from movement.c)
else
SRCS += $(WATCH_FACE_SRCS_ALL)
endif
