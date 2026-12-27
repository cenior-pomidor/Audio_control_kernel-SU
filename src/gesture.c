#include "gesture.h"

#include <limits.h>
#include <stddef.h>

static KeySlot *get_slot(GestureEngine *eng, int code) {
    if (code == KEY_VOLUMEUP) return &eng->vol_up;
    if (code == KEY_VOLUMEDOWN) return &eng->vol_down;
    return NULL;
}

static KeySlot *get_other_slot(GestureEngine *eng, int code) {
    if (code == KEY_VOLUMEUP) return &eng->vol_down;
    if (code == KEY_VOLUMEDOWN) return &eng->vol_up;
    return NULL;
}

static MediaAction get_long_action(const GestureEngine *eng, int code) {
    if (code == KEY_VOLUMEUP) return eng->cfg.long_vol_up;
    if (code == KEY_VOLUMEDOWN) return eng->cfg.long_vol_down;
    if (code == KEY_POWER) return eng->cfg.long_power;
    return ACTION_NONE;
}

static MediaAction get_double_action(const GestureEngine *eng, int code) {
    if (code == KEY_VOLUMEUP) return eng->cfg.double_vol_up;
    if (code == KEY_VOLUMEDOWN) return eng->cfg.double_vol_down;
    return ACTION_NONE;
}

static void emit_key(const GestureEngine *eng, int code, int value) {
    if (eng->cb.emit_key) {
        eng->cb.emit_key(eng->cb.user_data, code, value);
    }
}

static void emit_tap(const GestureEngine *eng, int code) {
    if (eng->cb.emit_tap) {
        eng->cb.emit_tap(eng->cb.user_data, code);
    } else if (eng->cb.emit_key) {
        eng->cb.emit_key(eng->cb.user_data, code, 1);
        eng->cb.emit_key(eng->cb.user_data, code, 0);
    }
}

static void trigger_action(const GestureEngine *eng, MediaAction action) {
    if (action != ACTION_NONE && eng->cb.trigger_action) {
        eng->cb.trigger_action(eng->cb.user_data, action);
    }
}

static bool should_intercept(const GestureEngine *eng) {
    if (!eng->cfg.enabled) return false;
    if (eng->power_down) return false;
    if (!eng->cfg.allow_when_screen_on && eng->cb.is_screen_on) {
        if (eng->cb.is_screen_on(eng->cb.user_data)) {
            return false;
        }
    }
    if (eng->cfg.only_when_media_active && eng->cb.is_media_active) {
        return eng->cb.is_media_active(eng->cb.user_data);
    }
    return true;
}

static void flush_wait_double(const GestureEngine *eng, KeySlot *slot) {
    if (slot->state == KEY_STATE_WAIT_DOUBLE) {
        slot->state = KEY_STATE_IDLE;
        slot->deadline_ms = 0;
        emit_tap(eng, slot->code);
    }
}

static void promote_pending_to_passthrough(const GestureEngine *eng, KeySlot *slot) {
    if (slot->state == KEY_STATE_PENDING_HOLD) {
        slot->state = KEY_STATE_PASSTHROUGH;
        slot->deadline_ms = 0;
        emit_key(eng, slot->code, 1);
    }
}

void gesture_init(GestureEngine *eng, const AppConfig *cfg, GestureCallbacks cb) {
    if (!eng) return;
    if (cfg) {
        eng->cfg = *cfg;
    } else {
        config_set_defaults(&eng->cfg);
    }
    eng->cb = cb;

    eng->vol_up.code = KEY_VOLUMEUP;
    eng->vol_up.state = KEY_STATE_IDLE;
    eng->vol_up.press_time_ms = 0;
    eng->vol_up.deadline_ms = 0;

    eng->vol_down.code = KEY_VOLUMEDOWN;
    eng->vol_down.state = KEY_STATE_IDLE;
    eng->vol_down.press_time_ms = 0;
    eng->vol_down.deadline_ms = 0;

    eng->power.code = KEY_POWER;
    eng->power.state = KEY_STATE_IDLE;
    eng->power.press_time_ms = 0;
    eng->power.deadline_ms = 0;

    eng->power_down = false;
}

void gesture_update_config(GestureEngine *eng, const AppConfig *cfg) {
    if (!eng || !cfg) return;
    /* Flush any waiting double-taps before changing config */
    flush_wait_double(eng, &eng->vol_up);
    flush_wait_double(eng, &eng->vol_down);
    eng->cfg = *cfg;
}

static void reset_slot(const GestureEngine *eng, KeySlot *slot) {
    if (slot->state == KEY_STATE_PASSTHROUGH) {
        emit_key(eng, slot->code, 0);
    }
    slot->state = KEY_STATE_IDLE;
    slot->press_time_ms = 0;
    slot->deadline_ms = 0;
}

void gesture_reset(GestureEngine *eng) {
    if (!eng) return;
    reset_slot(eng, &eng->vol_up);
    reset_slot(eng, &eng->vol_down);
    reset_slot(eng, &eng->power);
    eng->power_down = false;
}

bool gesture_is_busy(const GestureEngine *eng) {
    if (!eng) return false;
    return eng->vol_up.state != KEY_STATE_IDLE ||
           eng->vol_down.state != KEY_STATE_IDLE ||
           eng->power.state != KEY_STATE_IDLE;
}

static bool slot_has_timer(const KeySlot *slot) {
    return slot->state == KEY_STATE_PENDING_HOLD ||
           slot->state == KEY_STATE_WAIT_DOUBLE;
}

bool gesture_has_active_timer(const GestureEngine *eng) {
    if (!eng) return false;
    return slot_has_timer(&eng->vol_up) ||
           slot_has_timer(&eng->vol_down) ||
           slot_has_timer(&eng->power);
}

static void consider_deadline(const KeySlot *slot, int64_t now_ms, int *min_ms) {
    if (slot->state != KEY_STATE_PENDING_HOLD &&
        slot->state != KEY_STATE_WAIT_DOUBLE) {
        return;
    }
    int64_t rem = slot->deadline_ms - now_ms;
    if (rem < 0) rem = 0;
    if (rem > INT_MAX) rem = INT_MAX;
    if (*min_ms < 0 || (int)rem < *min_ms) {
        *min_ms = (int)rem;
    }
}

int gesture_next_timeout_ms(const GestureEngine *eng, int64_t now_ms) {
    if (!eng) return -1;
    int min_ms = -1;
    consider_deadline(&eng->vol_up, now_ms, &min_ms);
    consider_deadline(&eng->vol_down, now_ms, &min_ms);
    consider_deadline(&eng->power, now_ms, &min_ms);
    return min_ms;
}

static void tick_slot(GestureEngine *eng, KeySlot *slot, int64_t now_ms) {
    if (slot->state == KEY_STATE_PENDING_HOLD && now_ms >= slot->deadline_ms) {
        MediaAction long_act = get_long_action(eng, slot->code);
        if (long_act != ACTION_NONE) {
            slot->state = KEY_STATE_CONSUMED;
            slot->deadline_ms = 0;
            trigger_action(eng, long_act);
        } else {
            /* No long-press action mapped: pass key DOWN so continuous volume ramp works */
            promote_pending_to_passthrough(eng, slot);
        }
    } else if (slot->state == KEY_STATE_WAIT_DOUBLE && now_ms >= slot->deadline_ms) {
        flush_wait_double(eng, slot);
    }
}

void gesture_tick(GestureEngine *eng, int64_t now_ms) {
    if (!eng) return;
    tick_slot(eng, &eng->vol_up, now_ms);
    tick_slot(eng, &eng->vol_down, now_ms);
    tick_slot(eng, &eng->power, now_ms);
}

void gesture_on_power_key(GestureEngine *eng, int value, int64_t now_ms) {
    if (!eng) return;
    gesture_tick(eng, now_ms);

    /* Hardware auto-repeat (value == 2) */
    if (value == 2) {
        if (eng->power.state == KEY_STATE_PASSTHROUGH) {
            emit_key(eng, KEY_POWER, 2);
        }
        return;
    }

    if (value == 1) {
        bool vol_held = (eng->vol_up.state == KEY_STATE_PENDING_HOLD ||
                         eng->vol_up.state == KEY_STATE_PASSTHROUGH ||
                         eng->vol_down.state == KEY_STATE_PENDING_HOLD ||
                         eng->vol_down.state == KEY_STATE_PASSTHROUGH);

        /* Preserve Power + Vol- (screenshot) and Power + Vol+ combos */
        promote_pending_to_passthrough(eng, &eng->vol_up);
        promote_pending_to_passthrough(eng, &eng->vol_down);
        flush_wait_double(eng, &eng->vol_up);
        flush_wait_double(eng, &eng->vol_down);

        bool intercept_power = !vol_held &&
                               eng->cfg.long_power != ACTION_NONE &&
                               should_intercept(eng);

        eng->power_down = true;

        if (!intercept_power) {
            eng->power.state = KEY_STATE_PASSTHROUGH;
            eng->power.press_time_ms = now_ms;
            eng->power.deadline_ms = 0;
            emit_key(eng, KEY_POWER, 1);
            return;
        }

        eng->power.state = KEY_STATE_PENDING_HOLD;
        eng->power.press_time_ms = now_ms;
        eng->power.deadline_ms = now_ms + eng->cfg.long_press_ms;
        return;
    }

    if (value == 0) {
        eng->power_down = false;
        switch (eng->power.state) {
            case KEY_STATE_PASSTHROUGH:
                eng->power.state = KEY_STATE_IDLE;
                eng->power.deadline_ms = 0;
                emit_key(eng, KEY_POWER, 0);
                break;

            case KEY_STATE_CONSUMED:
                eng->power.state = KEY_STATE_IDLE;
                eng->power.deadline_ms = 0;
                break;

            case KEY_STATE_PENDING_HOLD:
                eng->power.state = KEY_STATE_IDLE;
                eng->power.deadline_ms = 0;
                emit_tap(eng, KEY_POWER);
                break;

            case KEY_STATE_WAIT_DOUBLE:
            case KEY_STATE_IDLE:
            default:
                break;
        }
    }
}

void gesture_on_volume_key(GestureEngine *eng, int code, int value, int64_t now_ms) {
    if (!eng) return;
    gesture_tick(eng, now_ms);

    KeySlot *slot = get_slot(eng, code);
    KeySlot *other = get_other_slot(eng, code);
    if (!slot || !other) return;

    /* Hardware auto-repeat (value == 2) */
    if (value == 2) {
        if (slot->state == KEY_STATE_PASSTHROUGH) {
            emit_key(eng, code, 2);
        }
        return;
    }

    /* Key DOWN (value == 1) */
    if (value == 1) {
        /* If Power is currently pending a hold, promote it first to preserve Power+Vol combos */
        if (eng->power_down) {
            promote_pending_to_passthrough(eng, &eng->power);
        }

        /* If another key was waiting for a double-tap, flush it as a normal tap */
        flush_wait_double(eng, other);

        /* Check if this is a 2nd press of a pending double-tap */
        if (slot->state == KEY_STATE_WAIT_DOUBLE) {
            MediaAction dbl_act = get_double_action(eng, code);
            slot->state = KEY_STATE_CONSUMED;
            slot->deadline_ms = 0;
            if (dbl_act != ACTION_NONE) {
                trigger_action(eng, dbl_act);
            }
            return;
        }

        /* Check if the OTHER volume key is already pending -> both-buttons chord! */
        if (eng->cfg.both_press != ACTION_NONE &&
            other->state == KEY_STATE_PENDING_HOLD &&
            (now_ms - other->press_time_ms) <= eng->cfg.both_chord_ms) {
            other->state = KEY_STATE_CONSUMED;
            other->deadline_ms = 0;
            slot->state = KEY_STATE_CONSUMED;
            slot->deadline_ms = 0;
            trigger_action(eng, eng->cfg.both_press);
            return;
        }

        /* Decide whether to intercept or pass straight through */
        MediaAction long_act = get_long_action(eng, code);
        MediaAction dbl_act = get_double_action(eng, code);
        bool has_any_gesture = (long_act != ACTION_NONE) ||
                               (dbl_act != ACTION_NONE) ||
                               (eng->cfg.both_press != ACTION_NONE);

        if (!has_any_gesture || !should_intercept(eng)) {
            slot->state = KEY_STATE_PASSTHROUGH;
            slot->press_time_ms = now_ms;
            slot->deadline_ms = 0;
            emit_key(eng, code, 1);
            return;
        }

        /* Buffer the press and start hold timer */
        slot->state = KEY_STATE_PENDING_HOLD;
        slot->press_time_ms = now_ms;
        if (long_act != ACTION_NONE) {
            slot->deadline_ms = now_ms + eng->cfg.long_press_ms;
        } else {
            /* Only double-tap or both-chord is configured: after a brief hold
             * threshold, pass through so holding volume still ramps continuously. */
            int passthrough_delay = eng->cfg.both_press != ACTION_NONE
                                        ? eng->cfg.both_chord_ms
                                        : eng->cfg.double_press_ms;
            if (passthrough_delay < 180) passthrough_delay = 180;
            if (passthrough_delay > 300) passthrough_delay = 300;
            slot->deadline_ms = now_ms + passthrough_delay;
        }
        return;
    }

    /* Key UP (value == 0) */
    if (value == 0) {
        switch (slot->state) {
            case KEY_STATE_PASSTHROUGH:
                slot->state = KEY_STATE_IDLE;
                slot->deadline_ms = 0;
                emit_key(eng, code, 0);
                break;

            case KEY_STATE_CONSUMED:
                slot->state = KEY_STATE_IDLE;
                slot->deadline_ms = 0;
                break;

            case KEY_STATE_PENDING_HOLD: {
                MediaAction dbl_act = get_double_action(eng, code);
                if (dbl_act != ACTION_NONE) {
                    slot->state = KEY_STATE_WAIT_DOUBLE;
                    slot->deadline_ms = now_ms + eng->cfg.double_press_ms;
                } else {
                    slot->state = KEY_STATE_IDLE;
                    slot->deadline_ms = 0;
                    emit_tap(eng, code);
                }
                break;
            }

            case KEY_STATE_WAIT_DOUBLE:
            case KEY_STATE_IDLE:
            default:
                break;
        }
    }
}
