#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int clamp_int(int val, int min_val, int max_val) {
    if (val < min_val) return min_val;
    if (val > max_val) return max_val;
    return val;
}

static char *trim_whitespace(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s;
}

static bool parse_bool(const char *val) {
    if (!val) return false;
    if (strcmp(val, "1") == 0 ||
        strcmp(val, "true") == 0 ||
        strcmp(val, "TRUE") == 0 ||
        strcmp(val, "yes") == 0 ||
        strcmp(val, "on") == 0) {
        return true;
    }
    return false;
}

void config_set_defaults(AppConfig *cfg) {
    if (!cfg) return;
    cfg->enabled = true;

    cfg->long_vol_up = ACTION_NEXT;
    cfg->long_vol_down = ACTION_PREV;
    cfg->long_power = ACTION_PLAY_PAUSE;
    cfg->both_press = ACTION_PLAY_PAUSE;
    cfg->double_vol_up = ACTION_NONE;
    cfg->double_vol_down = ACTION_NONE;

    cfg->long_press_ms = 400;
    cfg->double_press_ms = 300;
    cfg->both_chord_ms = 200;

    cfg->allow_when_screen_on = false;
    cfg->only_when_media_active = false;
    cfg->dispatch_mode = DISPATCH_MEDIA_SESSION;

    cfg->haptic_feedback = true;
    cfg->haptic_ms = 25;

    cfg->include_external_devices = false;
    cfg->debug_log = false;
}

const char *action_to_string(MediaAction action) {
    switch (action) {
        case ACTION_NEXT:         return "next";
        case ACTION_PREV:         return "prev";
        case ACTION_PLAY_PAUSE:   return "play_pause";
        case ACTION_PLAY:         return "play";
        case ACTION_PAUSE:        return "pause";
        case ACTION_STOP:         return "stop";
        case ACTION_MUTE:         return "mute";
        case ACTION_FAST_FORWARD: return "fast_forward";
        case ACTION_REWIND:       return "rewind";
        case ACTION_NONE:
        default:                  return "none";
    }
}

MediaAction action_from_string(const char *str) {
    if (!str) return ACTION_NONE;
    if (strcmp(str, "next") == 0) return ACTION_NEXT;
    if (strcmp(str, "prev") == 0 || strcmp(str, "previous") == 0) return ACTION_PREV;
    if (strcmp(str, "play_pause") == 0 || strcmp(str, "play-pause") == 0) return ACTION_PLAY_PAUSE;
    if (strcmp(str, "play") == 0) return ACTION_PLAY;
    if (strcmp(str, "pause") == 0) return ACTION_PAUSE;
    if (strcmp(str, "stop") == 0) return ACTION_STOP;
    if (strcmp(str, "mute") == 0) return ACTION_MUTE;
    if (strcmp(str, "fast_forward") == 0 || strcmp(str, "fast-forward") == 0) return ACTION_FAST_FORWARD;
    if (strcmp(str, "rewind") == 0) return ACTION_REWIND;
    return ACTION_NONE;
}

const char *dispatch_mode_to_string(DispatchMode mode) {
    switch (mode) {
        case DISPATCH_UINPUT:        return "uinput";
        case DISPATCH_INPUT:         return "input";
        case DISPATCH_MEDIA_SESSION:
        default:                     return "media_session";
    }
}

DispatchMode dispatch_mode_from_string(const char *str) {
    if (!str) return DISPATCH_MEDIA_SESSION;
    if (strcmp(str, "uinput") == 0) return DISPATCH_UINPUT;
    if (strcmp(str, "input") == 0) return DISPATCH_INPUT;
    return DISPATCH_MEDIA_SESSION;
}

bool config_parse_line(AppConfig *cfg, const char *line) {
    if (!cfg || !line) return false;

    char buf[512];
    strncpy(buf, line, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    /* Strip inline comments */
    char *comment = strchr(buf, '#');
    if (comment) *comment = '\0';

    char *trimmed = trim_whitespace(buf);
    if (*trimmed == '\0') return false;

    char *eq = strchr(trimmed, '=');
    if (!eq) return false;

    *eq = '\0';
    char *key = trim_whitespace(trimmed);
    char *val = trim_whitespace(eq + 1);

    /* Strip optional surrounding quotes */
    size_t vlen = strlen(val);
    if (vlen >= 2 && ((val[0] == '"' && val[vlen - 1] == '"') ||
                      (val[0] == '\'' && val[vlen - 1] == '\''))) {
        val[vlen - 1] = '\0';
        val++;
    }

    if (strcmp(key, "enabled") == 0) {
        cfg->enabled = parse_bool(val);
    } else if (strcmp(key, "long_vol_up") == 0) {
        cfg->long_vol_up = action_from_string(val);
    } else if (strcmp(key, "long_vol_down") == 0) {
        cfg->long_vol_down = action_from_string(val);
    } else if (strcmp(key, "long_power") == 0) {
        cfg->long_power = action_from_string(val);
    } else if (strcmp(key, "both_press") == 0) {
        cfg->both_press = action_from_string(val);
    } else if (strcmp(key, "double_vol_up") == 0) {
        cfg->double_vol_up = action_from_string(val);
    } else if (strcmp(key, "double_vol_down") == 0) {
        cfg->double_vol_down = action_from_string(val);
    } else if (strcmp(key, "long_press_ms") == 0) {
        cfg->long_press_ms = clamp_int(atoi(val), 150, 2000);
    } else if (strcmp(key, "double_press_ms") == 0) {
        cfg->double_press_ms = clamp_int(atoi(val), 120, 800);
    } else if (strcmp(key, "both_chord_ms") == 0) {
        cfg->both_chord_ms = clamp_int(atoi(val), 40, 500);
    } else if (strcmp(key, "allow_when_screen_on") == 0) {
        cfg->allow_when_screen_on = parse_bool(val);
    } else if (strcmp(key, "only_when_media_active") == 0) {
        cfg->only_when_media_active = parse_bool(val);
    } else if (strcmp(key, "dispatch_mode") == 0) {
        cfg->dispatch_mode = dispatch_mode_from_string(val);
    } else if (strcmp(key, "haptic_feedback") == 0) {
        cfg->haptic_feedback = parse_bool(val);
    } else if (strcmp(key, "haptic_ms") == 0) {
        cfg->haptic_ms = clamp_int(atoi(val), 5, 150);
    } else if (strcmp(key, "include_external_devices") == 0) {
        cfg->include_external_devices = parse_bool(val);
    } else if (strcmp(key, "debug_log") == 0) {
        cfg->debug_log = parse_bool(val);
    } else {
        return false;
    }

    return true;
}

bool config_load_file(AppConfig *cfg, const char *path) {
    if (!cfg || !path) return false;
    config_set_defaults(cfg);

    FILE *f = fopen(path, "r");
    if (!f) return false;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        config_parse_line(cfg, line);
    }

    fclose(f);
    return true;
}
