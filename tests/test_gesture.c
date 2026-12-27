#include "../src/config.h"
#include "../src/gesture.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int emitted_keys[64][2];
    int emitted_key_count;
    int emitted_taps[64];
    int emitted_tap_count;
    MediaAction triggered_actions[64];
    int triggered_action_count;
    bool media_active;
    bool screen_on;
} MockEnv;

static void mock_reset(MockEnv *m) {
    memset(m, 0, sizeof(*m));
}

static void mock_emit_key(void *ud, int code, int val) {
    MockEnv *m = (MockEnv *)ud;
    assert(m->emitted_key_count < 64);
    m->emitted_keys[m->emitted_key_count][0] = code;
    m->emitted_keys[m->emitted_key_count][1] = val;
    m->emitted_key_count++;
}

static void mock_emit_tap(void *ud, int code) {
    MockEnv *m = (MockEnv *)ud;
    assert(m->emitted_tap_count < 64);
    m->emitted_taps[m->emitted_tap_count++] = code;
}

static void mock_trigger_action(void *ud, MediaAction act) {
    MockEnv *m = (MockEnv *)ud;
    assert(m->triggered_action_count < 64);
    m->triggered_actions[m->triggered_action_count++] = act;
}

static bool mock_is_media_active(void *ud) {
    MockEnv *m = (MockEnv *)ud;
    return m->media_active;
}

static bool mock_is_screen_on(void *ud) {
    MockEnv *m = (MockEnv *)ud;
    return m->screen_on;
}

static GestureCallbacks make_cbs(MockEnv *m) {
    GestureCallbacks cb = {
        .user_data = m,
        .emit_key = mock_emit_key,
        .emit_tap = mock_emit_tap,
        .trigger_action = mock_trigger_action,
        .is_media_active = mock_is_media_active,
        .is_screen_on = mock_is_screen_on
    };
    return cb;
}

static void test_config_parsing(void) {
    AppConfig cfg;
    config_set_defaults(&cfg);
    assert(cfg.enabled == true);
    assert(cfg.long_vol_up == ACTION_NEXT);
    assert(cfg.long_vol_down == ACTION_PREV);
    assert(cfg.long_power == ACTION_PLAY_PAUSE);
    assert(cfg.both_press == ACTION_PLAY_PAUSE);
    assert(cfg.double_vol_up == ACTION_NONE);
    assert(cfg.allow_when_screen_on == false);
    assert(cfg.only_when_media_active == false);
    assert(cfg.dispatch_mode == DISPATCH_MEDIA_SESSION);

    assert(config_parse_line(&cfg, "long_press_ms = 550 # custom"));
    assert(cfg.long_press_ms == 550);

    assert(config_parse_line(&cfg, "long_press_ms = 10")); /* clamped to 150 */
    assert(cfg.long_press_ms == 150);

    assert(config_parse_line(&cfg, "double_vol_up = \"fast_forward\""));
    assert(cfg.double_vol_up == ACTION_FAST_FORWARD);

    assert(config_parse_line(&cfg, "long_power = stop"));
    assert(cfg.long_power == ACTION_STOP);

    assert(config_parse_line(&cfg, "dispatch_mode = uinput"));
    assert(cfg.dispatch_mode == DISPATCH_UINPUT);

    assert(config_parse_line(&cfg, "allow_when_screen_on = 1"));
    assert(cfg.allow_when_screen_on == true);

    assert(config_parse_line(&cfg, "only_when_media_active = 1"));
    assert(cfg.only_when_media_active == true);

    assert(!config_parse_line(&cfg, "# pure comment"));
    assert(!config_parse_line(&cfg, "unknown_key = 123"));
    printf("[PASS] test_config_parsing\n");
}

static void test_short_tap_passthrough(void) {
    MockEnv m;
    mock_reset(&m);
    AppConfig cfg;
    config_set_defaults(&cfg);

    GestureEngine eng;
    gesture_init(&eng, &cfg, make_cbs(&m));

    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 1000);
    assert(gesture_is_busy(&eng));
    assert(gesture_next_timeout_ms(&eng, 1000) == 400);
    assert(m.emitted_tap_count == 0);
    assert(m.triggered_action_count == 0);

    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 1150);
    assert(!gesture_is_busy(&eng));
    assert(gesture_next_timeout_ms(&eng, 1150) == -1);
    assert(m.emitted_tap_count == 1);
    assert(m.emitted_taps[0] == KEY_VOLUMEUP);
    assert(m.triggered_action_count == 0);
    printf("[PASS] test_short_tap_passthrough\n");
}

static void test_long_press_next_and_prev(void) {
    MockEnv m;
    mock_reset(&m);
    AppConfig cfg;
    config_set_defaults(&cfg);

    GestureEngine eng;
    gesture_init(&eng, &cfg, make_cbs(&m));

    /* Hold Vol+ for 400ms -> ACTION_NEXT, zero volume taps */
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 1000);
    gesture_tick(&eng, 1399);
    assert(m.triggered_action_count == 0);
    gesture_tick(&eng, 1400);
    assert(m.triggered_action_count == 1);
    assert(m.triggered_actions[0] == ACTION_NEXT);
    assert(m.emitted_tap_count == 0);
    assert(m.emitted_key_count == 0);

    /* Release after hold must be swallowed */
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 1600);
    assert(!gesture_is_busy(&eng));
    assert(m.emitted_tap_count == 0);
    assert(m.emitted_key_count == 0);

    /* Hold Vol- for 400ms -> ACTION_PREV */
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 1, 2000);
    gesture_tick(&eng, 2400);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 0, 2500);
    assert(m.triggered_action_count == 2);
    assert(m.triggered_actions[1] == ACTION_PREV);
    assert(m.emitted_tap_count == 0);
    printf("[PASS] test_long_press_next_and_prev\n");
}

static void test_both_buttons_chord(void) {
    MockEnv m;
    mock_reset(&m);
    AppConfig cfg;
    config_set_defaults(&cfg);

    GestureEngine eng;
    gesture_init(&eng, &cfg, make_cbs(&m));

    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 1000);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 1, 1050);

    assert(m.triggered_action_count == 1);
    assert(m.triggered_actions[0] == ACTION_PLAY_PAUSE);

    /* Even if held past long_press_ms, no extra next/prev should fire */
    gesture_tick(&eng, 1600);
    assert(m.triggered_action_count == 1);

    /* Releases must be swallowed with zero volume change */
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 1650);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 0, 1680);
    assert(!gesture_is_busy(&eng));
    assert(m.emitted_tap_count == 0);
    assert(m.emitted_key_count == 0);
    printf("[PASS] test_both_buttons_chord\n");
}

static void test_double_tap_mode_and_continuous_hold(void) {
    MockEnv m;
    mock_reset(&m);
    AppConfig cfg;
    config_set_defaults(&cfg);
    cfg.long_vol_up = ACTION_NONE;
    cfg.long_vol_down = ACTION_NONE;
    cfg.double_vol_up = ACTION_NEXT;
    cfg.double_vol_down = ACTION_PREV;
    cfg.double_press_ms = 300;

    GestureEngine eng;
    gesture_init(&eng, &cfg, make_cbs(&m));

    /* 1. Quick double tap Vol+ -> ACTION_NEXT, zero volume taps */
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 1000);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 1080);
    assert(m.emitted_tap_count == 0);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 1200);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 1270);
    assert(m.triggered_action_count == 1);
    assert(m.triggered_actions[0] == ACTION_NEXT);
    assert(m.emitted_tap_count == 0);

    /* 2. Single tap Vol- -> waits double_press_ms, then emits 1 normal tap */
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 1, 2000);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 0, 2080);
    gesture_tick(&eng, 2379);
    assert(m.emitted_tap_count == 0);
    gesture_tick(&eng, 2380);
    assert(m.emitted_tap_count == 1);
    assert(m.emitted_taps[0] == KEY_VOLUMEDOWN);

    /* 3. Hold Vol+ with long_vol_up=none -> passes through KEY DOWN for volume ramp */
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 3000);
    gesture_tick(&eng, 3350);
    assert(m.emitted_key_count == 1);
    assert(m.emitted_keys[0][0] == KEY_VOLUMEUP && m.emitted_keys[0][1] == 1);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 2, 3450); /* repeat forwarded */
    assert(m.emitted_key_count == 2);
    assert(m.emitted_keys[1][1] == 2);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 3600);
    assert(m.emitted_key_count == 3);
    assert(m.emitted_keys[2][1] == 0);
    printf("[PASS] test_double_tap_mode_and_continuous_hold\n");
}

static void test_power_combo_protection(void) {
    MockEnv m;
    mock_reset(&m);
    AppConfig cfg;
    config_set_defaults(&cfg);

    GestureEngine eng;
    gesture_init(&eng, &cfg, make_cbs(&m));

    /* Case A: Power pressed first, then Vol- (screenshot) -> promotes Power then passes Vol- */
    gesture_on_power_key(&eng, 1, 1000);
    assert(m.emitted_key_count == 0);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 1, 1020);
    assert(m.emitted_key_count == 2);
    assert(m.emitted_keys[0][0] == KEY_POWER && m.emitted_keys[0][1] == 1);
    assert(m.emitted_keys[1][0] == KEY_VOLUMEDOWN && m.emitted_keys[1][1] == 1);
    gesture_tick(&eng, 1500);
    assert(m.triggered_action_count == 0);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 0, 1520);
    gesture_on_power_key(&eng, 0, 1530);
    assert(m.emitted_key_count == 4);
    assert(m.emitted_keys[2][0] == KEY_VOLUMEDOWN && m.emitted_keys[2][1] == 0);
    assert(m.emitted_keys[3][0] == KEY_POWER && m.emitted_keys[3][1] == 0);
    assert(m.triggered_action_count == 0);

    /* Case B: Vol- pressed first, then Power pressed 30ms later -> promotes Vol- and passes Power */
    mock_reset(&m);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 1, 2000);
    assert(m.emitted_key_count == 0);
    gesture_on_power_key(&eng, 1, 2030);
    assert(m.emitted_key_count == 2);
    assert(m.emitted_keys[0][0] == KEY_VOLUMEDOWN && m.emitted_keys[0][1] == 1);
    assert(m.emitted_keys[1][0] == KEY_POWER && m.emitted_keys[1][1] == 1);
    gesture_tick(&eng, 2500);
    assert(m.triggered_action_count == 0);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 0, 2550);
    gesture_on_power_key(&eng, 0, 2560);
    assert(m.emitted_key_count == 4);
    assert(m.emitted_keys[2][0] == KEY_VOLUMEDOWN && m.emitted_keys[2][1] == 0);
    assert(m.emitted_keys[3][0] == KEY_POWER && m.emitted_keys[3][1] == 0);
    printf("[PASS] test_power_combo_protection\n");
}

static void test_power_long_press_and_short_tap(void) {
    MockEnv m;
    mock_reset(&m);
    AppConfig cfg;
    config_set_defaults(&cfg);

    GestureEngine eng;
    gesture_init(&eng, &cfg, make_cbs(&m));

    /* 1. Screen OFF + short press Power -> emits tap to wake screen, no media action */
    m.screen_on = false;
    gesture_on_power_key(&eng, 1, 1000);
    assert(gesture_is_busy(&eng));
    assert(gesture_next_timeout_ms(&eng, 1000) == 400);
    gesture_on_power_key(&eng, 0, 1120);
    assert(!gesture_is_busy(&eng));
    assert(m.emitted_tap_count == 1);
    assert(m.emitted_taps[0] == KEY_POWER);
    assert(m.triggered_action_count == 0);

    /* 2. Screen OFF + hold Power >= 400ms -> ACTION_PLAY_PAUSE, KEY_POWER swallowed */
    mock_reset(&m);
    m.screen_on = false;
    gesture_on_power_key(&eng, 1, 2000);
    gesture_tick(&eng, 2399);
    assert(m.triggered_action_count == 0);
    gesture_tick(&eng, 2400);
    assert(m.triggered_action_count == 1);
    assert(m.triggered_actions[0] == ACTION_PLAY_PAUSE);
    gesture_on_power_key(&eng, 0, 2550);
    assert(!gesture_is_busy(&eng));
    assert(m.emitted_tap_count == 0);
    assert(m.emitted_key_count == 0);

    /* 3. Screen ON + default allow_when_screen_on=false -> Power passes straight through */
    mock_reset(&m);
    m.screen_on = true;
    gesture_on_power_key(&eng, 1, 3000);
    assert(m.emitted_key_count == 1);
    assert(m.emitted_keys[0][0] == KEY_POWER && m.emitted_keys[0][1] == 1);
    gesture_tick(&eng, 3600);
    assert(m.triggered_action_count == 0);
    gesture_on_power_key(&eng, 0, 3700);
    assert(m.emitted_key_count == 2);
    assert(m.emitted_keys[1][0] == KEY_POWER && m.emitted_keys[1][1] == 0);

    /* 4. Screen ON + allow_when_screen_on=true -> Power hold triggers play_pause */
    mock_reset(&m);
    m.screen_on = true;
    cfg.allow_when_screen_on = true;
    gesture_update_config(&eng, &cfg);
    gesture_on_power_key(&eng, 1, 4000);
    gesture_tick(&eng, 4400);
    gesture_on_power_key(&eng, 0, 4500);
    assert(m.triggered_action_count == 1);
    assert(m.triggered_actions[0] == ACTION_PLAY_PAUSE);
    assert(m.emitted_key_count == 0);

    /* 5. long_power=none -> Power passes straight through even when screen OFF */
    mock_reset(&m);
    m.screen_on = false;
    cfg.long_power = ACTION_NONE;
    gesture_update_config(&eng, &cfg);
    gesture_on_power_key(&eng, 1, 5000);
    assert(m.emitted_key_count == 1);
    gesture_tick(&eng, 5500);
    assert(m.triggered_action_count == 0);
    gesture_on_power_key(&eng, 0, 5600);
    assert(m.emitted_key_count == 2);

    printf("[PASS] test_power_long_press_and_short_tap\n");
}

static void test_only_when_media_active_and_disabled(void) {
    MockEnv m;
    mock_reset(&m);
    AppConfig cfg;
    config_set_defaults(&cfg);
    cfg.only_when_media_active = true;

    GestureEngine eng;
    gesture_init(&eng, &cfg, make_cbs(&m));

    /* Media inactive -> direct passthrough */
    m.media_active = false;
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 1000);
    assert(m.emitted_key_count == 1);
    gesture_tick(&eng, 1500);
    assert(m.triggered_action_count == 0);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 1600);
    assert(m.emitted_key_count == 2);

    /* Media active -> intercepts long press */
    mock_reset(&m);
    m.media_active = true;
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 2000);
    gesture_tick(&eng, 2400);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 2500);
    assert(m.triggered_action_count == 1);
    assert(m.triggered_actions[0] == ACTION_NEXT);
    assert(m.emitted_key_count == 0);

    /* Disabled -> direct passthrough even when media active */
    mock_reset(&m);
    m.media_active = true;
    cfg.enabled = false;
    gesture_update_config(&eng, &cfg);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 3000);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 3100);
    assert(m.emitted_key_count == 2);
    assert(m.triggered_action_count == 0);
    printf("[PASS] test_only_when_media_active_and_disabled\n");
}

static void test_screen_off_only_and_allow_screen_on(void) {
    MockEnv m;
    mock_reset(&m);
    AppConfig cfg;
    config_set_defaults(&cfg);
    assert(cfg.allow_when_screen_on == false);

    GestureEngine eng;
    gesture_init(&eng, &cfg, make_cbs(&m));

    /* Screen ON + default allow_when_screen_on=false -> long press passes straight through */
    m.screen_on = true;
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 1000);
    assert(m.emitted_key_count == 1);
    assert(m.emitted_keys[0][0] == KEY_VOLUMEUP && m.emitted_keys[0][1] == 1);
    gesture_tick(&eng, 1500);
    assert(m.triggered_action_count == 0);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 1600);
    assert(m.emitted_key_count == 2);
    assert(m.emitted_keys[1][1] == 0);

    /* Screen ON + default allow_when_screen_on=false -> both-button chord passes through */
    mock_reset(&m);
    m.screen_on = true;
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 2000);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 1, 2040);
    assert(m.triggered_action_count == 0);
    assert(m.emitted_key_count == 2);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 2100);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 0, 2120);
    assert(m.emitted_key_count == 4);

    /* Screen ON + default allow_when_screen_on=false -> double tap passes through */
    mock_reset(&m);
    m.screen_on = true;
    cfg.long_vol_up = ACTION_NONE;
    cfg.double_vol_up = ACTION_STOP;
    gesture_update_config(&eng, &cfg);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 3000);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 3060);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 3140);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 3200);
    assert(m.triggered_action_count == 0);
    assert(m.emitted_key_count == 4);

    /* Screen OFF + allow_when_screen_on=false -> gestures trigger normally */
    mock_reset(&m);
    m.screen_on = false;
    config_set_defaults(&cfg);
    gesture_update_config(&eng, &cfg);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 4000);
    gesture_tick(&eng, 4400);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 4500);
    assert(m.triggered_action_count == 1);
    assert(m.triggered_actions[0] == ACTION_NEXT);
    assert(m.emitted_key_count == 0);

    /* Screen ON + allow_when_screen_on=true -> gestures trigger even when screen is on */
    mock_reset(&m);
    m.screen_on = true;
    cfg.allow_when_screen_on = true;
    gesture_update_config(&eng, &cfg);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 5000);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 1, 5050);
    assert(m.triggered_action_count == 1);
    assert(m.triggered_actions[0] == ACTION_PLAY_PAUSE);
    assert(m.emitted_key_count == 0);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 5150);
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 0, 5170);

    printf("[PASS] test_screen_off_only_and_allow_screen_on\n");
}

static void test_active_timer_and_reset(void) {
    MockEnv m;
    mock_reset(&m);
    AppConfig cfg;
    config_set_defaults(&cfg);

    GestureEngine eng;
    gesture_init(&eng, &cfg, make_cbs(&m));

    /* Idle -> no active timer */
    assert(!gesture_is_busy(&eng));
    assert(!gesture_has_active_timer(&eng));

    /* Screen ON passthrough -> busy while held, but NEVER has an active timer */
    m.screen_on = true;
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 1000);
    assert(gesture_is_busy(&eng));
    assert(!gesture_has_active_timer(&eng));
    assert(gesture_next_timeout_ms(&eng, 1000) == -1);

    /* Reset while key is in PASSTHROUGH must emit key UP and return to IDLE */
    gesture_reset(&eng);
    assert(!gesture_is_busy(&eng));
    assert(!gesture_has_active_timer(&eng));
    assert(m.emitted_key_count == 2);
    assert(m.emitted_keys[0][0] == KEY_VOLUMEUP && m.emitted_keys[0][1] == 1);
    assert(m.emitted_keys[1][0] == KEY_VOLUMEUP && m.emitted_keys[1][1] == 0);

    /* Screen OFF hold -> active timer during PENDING_HOLD, clears once CONSUMED */
    mock_reset(&m);
    m.screen_on = false;
    gesture_on_power_key(&eng, 1, 2000);
    assert(gesture_is_busy(&eng));
    assert(gesture_has_active_timer(&eng));
    assert(gesture_next_timeout_ms(&eng, 2000) == 400);

    gesture_tick(&eng, 2400);
    assert(m.triggered_action_count == 1);
    assert(m.triggered_actions[0] == ACTION_PLAY_PAUSE);
    /* Even if KEY_POWER release is lost (stays CONSUMED), timer is inactive -> no wakelock leak */
    assert(gesture_is_busy(&eng));
    assert(!gesture_has_active_timer(&eng));
    assert(gesture_next_timeout_ms(&eng, 2400) == -1);

    /* Reset clears stuck CONSUMED state and power_down without emitting spurious keys */
    gesture_reset(&eng);
    assert(!gesture_is_busy(&eng));
    assert(!gesture_has_active_timer(&eng));
    assert(eng.power_down == false);
    assert(m.emitted_key_count == 0);

    /* Subsequent gestures work cleanly after reset */
    gesture_on_volume_key(&eng, KEY_VOLUMEDOWN, 1, 3000);
    assert(gesture_has_active_timer(&eng));
    gesture_tick(&eng, 3400);
    assert(m.triggered_action_count == 2);
    assert(m.triggered_actions[1] == ACTION_PREV);
    assert(!gesture_has_active_timer(&eng));

    /* Double-tap WAIT_DOUBLE counts as an active timer until flushed */
    mock_reset(&m);
    cfg.long_vol_up = ACTION_NONE;
    cfg.double_vol_up = ACTION_NEXT;
    gesture_update_config(&eng, &cfg);
    gesture_reset(&eng);
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 1, 4000);
    assert(gesture_has_active_timer(&eng));
    gesture_on_volume_key(&eng, KEY_VOLUMEUP, 0, 4060);
    assert(gesture_has_active_timer(&eng));
    assert(gesture_next_timeout_ms(&eng, 4060) == 300);
    gesture_tick(&eng, 4360);
    assert(!gesture_has_active_timer(&eng));
    assert(!gesture_is_busy(&eng));
    assert(m.emitted_tap_count == 1);

    printf("[PASS] test_active_timer_and_reset\n");
}

int main(void) {
    test_config_parsing();
    test_short_tap_passthrough();
    test_long_press_next_and_prev();
    test_both_buttons_chord();
    test_double_tap_mode_and_continuous_hold();
    test_power_combo_protection();
    test_power_long_press_and_short_tap();
    test_only_when_media_active_and_disabled();
    test_screen_off_only_and_allow_screen_on();
    test_active_timer_and_reset();
    printf("All gesture & config unit tests passed!\n");
    return 0;
}
