#ifndef VOLMEDIA_CONFIG_H
#define VOLMEDIA_CONFIG_H

#include <stdbool.h>

typedef enum {
    ACTION_NONE = 0,
    ACTION_NEXT,
    ACTION_PREV,
    ACTION_PLAY_PAUSE,
    ACTION_PLAY,
    ACTION_PAUSE,
    ACTION_STOP,
    ACTION_MUTE,
    ACTION_FAST_FORWARD,
    ACTION_REWIND
} MediaAction;

typedef enum {
    DISPATCH_MEDIA_SESSION = 0,
    DISPATCH_UINPUT,
    DISPATCH_INPUT
} DispatchMode;

typedef struct {
    bool enabled;

    MediaAction long_vol_up;
    MediaAction long_vol_down;
    MediaAction long_power;
    MediaAction both_press;
    MediaAction double_vol_up;
    MediaAction double_vol_down;

    int long_press_ms;
    int double_press_ms;
    int both_chord_ms;

    bool allow_when_screen_on;
    bool only_when_media_active;
    DispatchMode dispatch_mode;

    bool haptic_feedback;
    int haptic_ms;

    bool include_external_devices;
    bool debug_log;
} AppConfig;

void config_set_defaults(AppConfig *cfg);
bool config_load_file(AppConfig *cfg, const char *path);
bool config_parse_line(AppConfig *cfg, const char *line);

const char *action_to_string(MediaAction action);
MediaAction action_from_string(const char *str);

const char *dispatch_mode_to_string(DispatchMode mode);
DispatchMode dispatch_mode_from_string(const char *str);

#endif /* VOLMEDIA_CONFIG_H */
