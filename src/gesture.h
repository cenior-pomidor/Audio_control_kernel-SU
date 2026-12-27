#ifndef VOLMEDIA_GESTURE_H
#define VOLMEDIA_GESTURE_H

#include "config.h"
#include <stdbool.h>
#include <stdint.h>

#ifndef KEY_VOLUMEDOWN
#define KEY_VOLUMEDOWN 114
#endif
#ifndef KEY_VOLUMEUP
#define KEY_VOLUMEUP 115
#endif
#ifndef KEY_POWER
#define KEY_POWER 116
#endif

typedef enum {
    KEY_STATE_IDLE = 0,
    KEY_STATE_PENDING_HOLD,
    KEY_STATE_PASSTHROUGH,
    KEY_STATE_CONSUMED,
    KEY_STATE_WAIT_DOUBLE
} KeySlotState;

typedef struct {
    int code;
    KeySlotState state;
    int64_t press_time_ms;
    int64_t deadline_ms;
} KeySlot;

typedef struct {
    void *user_data;
    void (*emit_key)(void *user_data, int code, int value);
    void (*emit_tap)(void *user_data, int code);
    void (*trigger_action)(void *user_data, MediaAction action);
    bool (*is_media_active)(void *user_data);
    bool (*is_screen_on)(void *user_data);
} GestureCallbacks;

typedef struct {
    AppConfig cfg;
    GestureCallbacks cb;
    KeySlot vol_up;
    KeySlot vol_down;
    KeySlot power;
    bool power_down;
} GestureEngine;

void gesture_init(GestureEngine *eng, const AppConfig *cfg, GestureCallbacks cb);
void gesture_update_config(GestureEngine *eng, const AppConfig *cfg);

/* Reset all key slots to IDLE, releasing any keys currently in PASSTHROUGH */
void gesture_reset(GestureEngine *eng);

/* Returns true if any key slot is non-IDLE */
bool gesture_is_busy(const GestureEngine *eng);

/* Returns true only while a finite gesture timer (PENDING_HOLD / WAIT_DOUBLE) is running */
bool gesture_has_active_timer(const GestureEngine *eng);

/* Returns milliseconds until next deadline, or -1 if no timers active */
int gesture_next_timeout_ms(const GestureEngine *eng, int64_t now_ms);

/* Must be called on poll timeout or before handling new events */
void gesture_tick(GestureEngine *eng, int64_t now_ms);

/* Notify engine about hardware power key (preserves Power+Vol screenshot/reboot combos) */
void gesture_on_power_key(GestureEngine *eng, int value, int64_t now_ms);

/* Feed KEY_VOLUMEUP / KEY_VOLUMEDOWN events (value: 0=up, 1=down, 2=repeat) */
void gesture_on_volume_key(GestureEngine *eng, int code, int value, int64_t now_ms);

#endif /* VOLMEDIA_GESTURE_H */
