// Kernel-level keyboard remapper with selectable devices and chord mappings.
#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

// Both paths are overridable so tests/test_fn_remap_profiles.c can point them at
// a temporary directory; the shipped build never defines them.
#ifndef CONFIG_PATH
#define CONFIG_PATH "/data/adb/modules/Gold_Keyboardremaps/config.conf"
#endif
// While this exists, the profile in it wins. Anland creates it on entering
// immersive mode and removes it on the way out, so the switch needs no restart
// and no intervention from the daemon's supervisor.
#ifndef ANLAND_PROFILE_REQUEST
#define ANLAND_PROFILE_REQUEST "/data/adb/modules/Gold_Keyboardremaps/anland-profile"
#endif
#define PROFILE_NAME_MAX 64
// Rules written before any profile= line belong to this one, which is what
// makes a config from an older build keep working untouched.
#define DEFAULT_PROFILE_NAME "默认"
#define ANLAND_PROFILE_NAME "Anland"
// Overridable so tests/test_fn_remap_input_status.c can point it at a temporary
// directory; the shipped build never defines it.
#ifndef INPUT_STATUS_PATH
#define INPUT_STATUS_PATH "/data/adb/modules/Gold_Keyboardremaps/input-status"
#endif
#define INPUT_STATUS_TMP INPUT_STATUS_PATH ".tmp"
// Overridable the same way, for the same reason.
#ifndef LATENCY_STATUS_PATH
#define LATENCY_STATUS_PATH "/data/adb/modules/Gold_Keyboardremaps/latency-status"
#endif
#define LATENCY_STATUS_TMP LATENCY_STATUS_PATH ".tmp"
// How many recent key transitions the published figures describe. A lifetime
// average would be dominated by whatever happened in the first seconds and
// would never move again; what the readout is for is what the keyboard is
// doing now.
#define LATENCY_WINDOW 64
#define INPUT_STATUS_NODE_NAME 16
// How often a running worker refreshes the snapshot. keyboardctl treats a
// snapshot older than a few of these as abandoned.
#define INPUT_STATUS_HEARTBEAT_SECONDS 1
#ifndef INPUT_DIR_PATH
#define INPUT_DIR_PATH "/dev/input"
#endif
#define VIRTUAL_NAME_PREFIX "Gold Keyboardremaps"
#define COLOROS_LAUNCHER "/data/adb/modules/Gold_Keyboardremaps/bin/coloros-window-launcher.jar"
#define COLOROS_LAUNCHER_CLASS "gold.keyboardremaps.ColorOS"
// Identity of the virtual keyboard Gold creates. 0xffff:0xffff is deliberately a
// pair no real device should present: Android hands a device its key layout by
// vendor and product, so an id borrowed from hardware that exists in the wild
// would hand our layout to that hardware as well. The pair used to be
// 0x22d9:0x386a -- the vendor of the tablet keyboards this was written for, one
// product id above the physical keyboard's own -- which is exactly the collision
// worth avoiding.
//
// Zero would not do instead: Android only takes the vendor/product branch when
// both are non-zero, and falls back to Generic.kl otherwise.
//
// Anland's root input helper identifies these output nodes by name and ids,
// grabs them during immersive sessions, and streams the already-remapped evdev
// events to the desktop. Android receives the output again after it ungrabs.
// tests/test_device_identity.sh checks the native helper and app discovery.
#define VIRTUAL_VENDOR 0xffff
#define VIRTUAL_PRODUCT 0xffff
#define RETRY_DELAY_INITIAL_SECONDS 2
#define RETRY_DELAY_MAX_SECONDS 30
#define MAX_DEVICES 16
#define MAX_RULES 96
#define MAX_COMBO_KEYS 8
#define MAX_FN_TRANSFORMS 8
#define MAX_SHELL_COMMAND 640
#define EVENT_SCAN_LIMIT 64
#define OUTPUT_BATCH_EVENTS 16
#define RULE_INDEX_WORDS ((MAX_RULES + 63) / 64)

typedef struct {
    const char *name;
    int code;
} KeyName;

typedef enum {
    RULE_ACTION_KEYS,
    RULE_ACTION_LAUNCH_APP,
    RULE_ACTION_SHELL,
    RULE_ACTION_COLOROS,
} RuleAction;

typedef enum {
    SCREENSHOT_NORMAL,
    SCREENSHOT_LONG,
    SCREENSHOT_AREA,
    SIDEBAR_TOGGLE,
} ColorOSAction;

typedef struct {
    int source[MAX_COMBO_KEYS];
    size_t source_count;
    RuleAction action;
    int target[MAX_COMBO_KEYS];
    size_t target_count;
    char component[256];
    bool launch_freeform;
    bool close_on_repeat;
    char shell_command[MAX_SHELL_COMMAND + 1];
    bool shell_run_as_root;
    ColorOSAction coloros_action;
} MappingRule;

typedef struct {
    char path[64];
    unsigned int bus;
    unsigned int vendor;
    unsigned int product;
} DeviceSelector;

typedef struct {
    bool auto_select;
    DeviceSelector selectors[MAX_DEVICES];
    size_t selector_count;
    int fn_transform_sources[MAX_FN_TRANSFORMS];
    size_t fn_transform_count;
    MappingRule rules[MAX_RULES];
    size_t rule_count;
    bool mapping_sources[KEY_MAX + 1];
    bool key_action_sources[KEY_MAX + 1];
    bool key_action_prefix_sources[KEY_MAX + 1];
    bool app_trigger_sources[KEY_MAX + 1];
    uint64_t trigger_rules[KEY_MAX + 1][RULE_INDEX_WORDS];
    uint64_t source_rules[KEY_MAX + 1][RULE_INDEX_WORDS];
} Config;

typedef struct {
    int source_fd;
    int virtual_fd;
    char source_path[64];
    char source_name[128];
    struct input_id source_id;
    bool pressed[KEY_MAX + 1];
    bool pending[KEY_MAX + 1];
    bool suppressed[KEY_MAX + 1];
    bool forwarded[KEY_MAX + 1];
    // Track what actually reached uinput, including fast passthrough and Fn.
    bool output_down[KEY_MAX + 1];
    // After input loss, held physical keys re-arm only on their real release.
    bool ignore_until_up[KEY_MAX + 1];
    bool discarding_frame;
    bool active_rules[MAX_RULES];
    unsigned int target_refs[KEY_MAX + 1];
    struct input_event output_batch[OUTPUT_BATCH_EVENTS];
    size_t output_batch_count;
    bool batching_output;
} DeviceContext;

static volatile sig_atomic_t keep_running = 1;

static void index_config_keys(Config *config);
static void canonicalize_config_rules(Config *config);
static int canonical_key(const Config *config, int key);
static bool is_modifier_key(int key);
static int emit_key(DeviceContext *device, const struct input_event *original, int key, int value);
static int flush_forwarded_events(DeviceContext *device);
static int write_event(int fd, const struct input_event *event);

static const KeyName k_key_names[] = {
    {"KEY_ESC", KEY_ESC}, {"KEY_1", KEY_1}, {"KEY_2", KEY_2},
    {"KEY_3", KEY_3}, {"KEY_4", KEY_4}, {"KEY_5", KEY_5},
    {"KEY_6", KEY_6}, {"KEY_7", KEY_7}, {"KEY_8", KEY_8},
    {"KEY_9", KEY_9}, {"KEY_0", KEY_0}, {"KEY_MINUS", KEY_MINUS},
    {"KEY_EQUAL", KEY_EQUAL}, {"KEY_BACKSPACE", KEY_BACKSPACE},
    {"KEY_TAB", KEY_TAB}, {"KEY_Q", KEY_Q}, {"KEY_W", KEY_W},
    {"KEY_E", KEY_E}, {"KEY_R", KEY_R}, {"KEY_T", KEY_T},
    {"KEY_Y", KEY_Y}, {"KEY_U", KEY_U}, {"KEY_I", KEY_I},
    {"KEY_O", KEY_O}, {"KEY_P", KEY_P},
    {"KEY_LEFTBRACE", KEY_LEFTBRACE}, {"KEY_RIGHTBRACE", KEY_RIGHTBRACE},
    {"KEY_ENTER", KEY_ENTER}, {"KEY_LEFTCTRL", KEY_LEFTCTRL},
    {"KEY_A", KEY_A}, {"KEY_S", KEY_S}, {"KEY_D", KEY_D},
    {"KEY_F", KEY_F}, {"KEY_G", KEY_G}, {"KEY_H", KEY_H},
    {"KEY_J", KEY_J}, {"KEY_K", KEY_K}, {"KEY_L", KEY_L},
    {"KEY_SEMICOLON", KEY_SEMICOLON}, {"KEY_APOSTROPHE", KEY_APOSTROPHE},
    {"KEY_GRAVE", KEY_GRAVE}, {"KEY_LEFTSHIFT", KEY_LEFTSHIFT},
    {"KEY_BACKSLASH", KEY_BACKSLASH}, {"KEY_Z", KEY_Z}, {"KEY_X", KEY_X},
    {"KEY_C", KEY_C}, {"KEY_V", KEY_V}, {"KEY_B", KEY_B},
    {"KEY_N", KEY_N}, {"KEY_M", KEY_M}, {"KEY_COMMA", KEY_COMMA},
    {"KEY_DOT", KEY_DOT}, {"KEY_SLASH", KEY_SLASH},
    {"KEY_RIGHTSHIFT", KEY_RIGHTSHIFT}, {"KEY_LEFTALT", KEY_LEFTALT},
    {"KEY_SPACE", KEY_SPACE}, {"KEY_CAPSLOCK", KEY_CAPSLOCK},
    {"KEY_KPASTERISK", KEY_KPASTERISK},
    {"KEY_F1", KEY_F1}, {"KEY_F2", KEY_F2}, {"KEY_F3", KEY_F3},
    {"KEY_F4", KEY_F4}, {"KEY_F5", KEY_F5}, {"KEY_F6", KEY_F6},
    {"KEY_F7", KEY_F7}, {"KEY_F8", KEY_F8}, {"KEY_F9", KEY_F9},
    {"KEY_F10", KEY_F10}, {"KEY_NUMLOCK", KEY_NUMLOCK},
    {"KEY_KP7", KEY_KP7}, {"KEY_KP8", KEY_KP8}, {"KEY_KP9", KEY_KP9},
    {"KEY_KPMINUS", KEY_KPMINUS}, {"KEY_KP4", KEY_KP4}, {"KEY_KP5", KEY_KP5},
    {"KEY_KP6", KEY_KP6}, {"KEY_KPPLUS", KEY_KPPLUS}, {"KEY_KP1", KEY_KP1},
    {"KEY_KP2", KEY_KP2}, {"KEY_KP3", KEY_KP3}, {"KEY_KP0", KEY_KP0},
    {"KEY_KPDOT", KEY_KPDOT}, {"KEY_SYSRQ", KEY_SYSRQ},
    {"KEY_SCROLLLOCK", KEY_SCROLLLOCK}, {"KEY_PAUSE", KEY_PAUSE}, {"KEY_F11", KEY_F11},
    {"KEY_F12", KEY_F12},
    {"KEY_KPENTER", KEY_KPENTER}, {"KEY_RIGHTCTRL", KEY_RIGHTCTRL},
    {"KEY_KPSLASH", KEY_KPSLASH},
    {"KEY_RIGHTALT", KEY_RIGHTALT}, {"KEY_HOME", KEY_HOME},
    {"KEY_UP", KEY_UP}, {"KEY_PAGEUP", KEY_PAGEUP}, {"KEY_LEFT", KEY_LEFT},
    {"KEY_RIGHT", KEY_RIGHT}, {"KEY_END", KEY_END}, {"KEY_DOWN", KEY_DOWN},
    {"KEY_PAGEDOWN", KEY_PAGEDOWN}, {"KEY_INSERT", KEY_INSERT},
    {"KEY_DELETE", KEY_DELETE}, {"KEY_MUTE", KEY_MUTE},
    {"KEY_VOLUMEDOWN", KEY_VOLUMEDOWN}, {"KEY_VOLUMEUP", KEY_VOLUMEUP},
    {"KEY_LEFTMETA", KEY_LEFTMETA}, {"KEY_RIGHTMETA", KEY_RIGHTMETA},
    {"KEY_COMPOSE", KEY_COMPOSE}, {"KEY_F13", KEY_F13}, {"KEY_F14", KEY_F14},
    {"KEY_F15", KEY_F15}, {"KEY_F16", KEY_F16}, {"KEY_F17", KEY_F17},
    {"KEY_F18", KEY_F18}, {"KEY_F19", KEY_F19}, {"KEY_F20", KEY_F20},
    {"KEY_F21", KEY_F21}, {"KEY_F22", KEY_F22}, {"KEY_F23", KEY_F23},
    {"KEY_F24", KEY_F24}, {"KEY_FN", KEY_FN},
    {"KEY_BRIGHTNESSDOWN", KEY_BRIGHTNESSDOWN},
    {"KEY_BRIGHTNESSUP", KEY_BRIGHTNESSUP}, {"KEY_PLAYPAUSE", KEY_PLAYPAUSE},
    {"KEY_NEXTSONG", KEY_NEXTSONG}, {"KEY_PREVIOUSSONG", KEY_PREVIOUSSONG},
    {"KEY_BACK", KEY_BACK}, {"KEY_MENU", KEY_MENU}, {"KEY_SEARCH", KEY_SEARCH},
    {"BTN_LEFT", BTN_LEFT}, {"BTN_RIGHT", BTN_RIGHT}, {"BTN_MIDDLE", BTN_MIDDLE},
    {"BTN_SIDE", BTN_SIDE}, {"BTN_EXTRA", BTN_EXTRA}, {"BTN_TOUCH", BTN_TOUCH},
    {"BTN_TOOL_PEN", BTN_TOOL_PEN}, {"BTN_TOOL_RUBBER", BTN_TOOL_RUBBER},
    {"BTN_TOOL_BRUSH", BTN_TOOL_BRUSH}, {"BTN_TOOL_PENCIL", BTN_TOOL_PENCIL},
    {"BTN_TOOL_AIRBRUSH", BTN_TOOL_AIRBRUSH}, {"BTN_TOOL_FINGER", BTN_TOOL_FINGER},
    {"BTN_TOOL_MOUSE", BTN_TOOL_MOUSE}, {"BTN_TOOL_LENS", BTN_TOOL_LENS},
    {"BTN_TOOL_DOUBLETAP", BTN_TOOL_DOUBLETAP}, {"BTN_TOOL_TRIPLETAP", BTN_TOOL_TRIPLETAP},
};

static void stop(int signal_number) {
    (void)signal_number;
    keep_running = 0;
}

static void sleep_seconds(unsigned int seconds) {
    struct timespec delay = {.tv_sec = seconds, .tv_nsec = 0};
    while (nanosleep(&delay, &delay) == -1 && errno == EINTR && keep_running) {
    }
}

static unsigned int next_retry_delay(unsigned int delay) {
    if (delay >= RETRY_DELAY_MAX_SECONDS / 2) {
        return RETRY_DELAY_MAX_SECONDS;
    }
    return delay * 2;
}

static bool bit_is_set(const uint8_t *bits, unsigned int bit) {
    return (bits[bit / 8] & (1U << (bit % 8))) != 0;
}

static char *trim(char *text) {
    while (isspace((unsigned char)*text)) {
        text++;
    }
    char *end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) {
        *--end = '\0';
    }
    return text;
}

static int base64_value(char character) {
    if (character >= 'A' && character <= 'Z') return character - 'A';
    if (character >= 'a' && character <= 'z') return character - 'a' + 26;
    if (character >= '0' && character <= '9') return character - '0' + 52;
    if (character == '+') return 62;
    if (character == '/') return 63;
    return -1;
}

static bool decode_base64(const char *encoded, char *decoded, size_t decoded_size) {
    size_t output_size = 0;
    unsigned int buffer = 0;
    unsigned int bits = 0;
    bool padding = false;
    for (const char *cursor = encoded; *cursor != '\0'; cursor++) {
        if (isspace((unsigned char)*cursor)) continue;
        if (*cursor == '=') {
            padding = true;
            continue;
        }
        if (padding) return false;
        int value = base64_value(*cursor);
        if (value < 0) return false;
        buffer = (buffer << 6) | (unsigned int)value;
        bits += 6;
        if (bits < 8) continue;
        bits -= 8;
        if (output_size + 1 >= decoded_size) return false;
        decoded[output_size++] = (char)((buffer >> bits) & 0xffU);
    }
    if (output_size == 0) return false;
    decoded[output_size] = '\0';
    return true;
}

static int key_code_from_name(const char *name) {
    if (name == NULL || *name == '\0') {
        return -1;
    }
    for (size_t index = 0; index < sizeof(k_key_names) / sizeof(k_key_names[0]); index++) {
        if (strcmp(name, k_key_names[index].name) == 0) {
            return k_key_names[index].code;
        }
    }

    const char *numeric_text = name;
    if (strncmp(name, "CODE_", 5) == 0) {
        numeric_text = name + 5;
    }
    char *end = NULL;
    long numeric = strtol(numeric_text, &end, 0);
    if (end != numeric_text && *end == '\0' && numeric >= 0 && numeric <= KEY_MAX) {
        return (int)numeric;
    }
    return -1;
}

static bool parse_combo(char *text, int output[MAX_COMBO_KEYS], size_t *count) {
    size_t parsed = 0;
    char *save_pointer = NULL;
    for (char *token = strtok_r(text, "+", &save_pointer); token != NULL;
         token = strtok_r(NULL, "+", &save_pointer)) {
        if (parsed == MAX_COMBO_KEYS) {
            return false;
        }
        int key = key_code_from_name(trim(token));
        if (key < 0) {
            return false;
        }
        bool duplicate = false;
        for (size_t index = 0; index < parsed; index++) {
            if (output[index] == key) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            output[parsed++] = key;
        }
    }
    *count = parsed;
    return parsed != 0;
}

static bool add_mapping(Config *config, const char *mapping_text) {
    char text[256];
    snprintf(text, sizeof(text), "%s", mapping_text);
    char *separator = strstr(text, "=>");
    if (separator == NULL) {
        return false;
    }
    *separator = '\0';
    char *source_text = trim(text);
    char *target_text = trim(separator + 2);
    MappingRule rule = {0};
    if (!parse_combo(source_text, rule.source, &rule.source_count) ||
        !parse_combo(target_text, rule.target, &rule.target_count)) {
        return false;
    }
    if (rule.source_count == 1 && rule.target_count == 1 && rule.target[0] == KEY_FN) {
        if (config->fn_transform_count == MAX_FN_TRANSFORMS || rule.source[0] == KEY_FN) {
            return false;
        }
        for (size_t index = 0; index < config->fn_transform_count; index++) {
            if (config->fn_transform_sources[index] == rule.source[0]) {
                return true;
            }
        }
        config->fn_transform_sources[config->fn_transform_count++] = rule.source[0];
        return true;
    }
    if (config->rule_count == MAX_RULES) {
        return false;
    }
    config->rules[config->rule_count++] = rule;
    return true;
}

static bool component_is_safe(const char *component) {
    const char *slash = NULL;
    if (*component == '\0') {
        return false;
    }
    for (const char *cursor = component; *cursor != '\0'; cursor++) {
        unsigned char character = (unsigned char)*cursor;
        if (character == '/') {
            if (slash != NULL) {
                return false;
            }
            slash = cursor;
            continue;
        }
        if (!isalnum(character) && character != '.' && character != '_' && character != '$') {
            return false;
        }
    }
    return slash != NULL && slash != component && slash[1] != '\0';
}

static bool add_launch_rule(Config *config, const char *launch_text) {
    if (config->rule_count == MAX_RULES) {
        return false;
    }
    char text[384];
    snprintf(text, sizeof(text), "%s", launch_text);
    char *separator = strstr(text, "=>");
    if (separator == NULL) {
        return false;
    }
    *separator = '\0';
    char *source_text = trim(text);
    char *destination = trim(separator + 2);
    char *option_separator = strchr(destination, '|');
    bool freeform = false;
    bool close_on_repeat = false;
    if (option_separator != NULL) {
        *option_separator = '\0';
        char *option = trim(option_separator + 1);
        char *repeat_separator = strchr(option, '|');
        if (repeat_separator != NULL) {
            *repeat_separator = '\0';
            if (strcmp(trim(repeat_separator + 1), "toggle") != 0) {
                return false;
            }
            close_on_repeat = true;
        }
        if (strcmp(option, "freeform") == 0) {
            freeform = true;
        } else if (strcmp(option, "normal") != 0) {
            return false;
        }
    }
    destination = trim(destination);
    if (!component_is_safe(destination) || strlen(destination) >= sizeof(((MappingRule *)0)->component)) {
        return false;
    }
    MappingRule rule = {
        .action = RULE_ACTION_LAUNCH_APP,
        .launch_freeform = freeform,
        .close_on_repeat = close_on_repeat,
    };
    if (!parse_combo(source_text, rule.source, &rule.source_count)) {
        return false;
    }
    snprintf(rule.component, sizeof(rule.component), "%s", destination);
    config->rules[config->rule_count++] = rule;
    return true;
}

static bool add_shell_rule(Config *config, const char *shell_text) {
    if (config->rule_count == MAX_RULES) return false;
    char text[1200];
    snprintf(text, sizeof(text), "%s", shell_text);
    char *separator = strstr(text, "=>");
    if (separator == NULL) return false;
    *separator = '\0';
    char *source_text = trim(text);
    char *destination = trim(separator + 2);
    char *option_separator = strchr(destination, '|');
    if (option_separator == NULL) return false;
    *option_separator = '\0';
    const char *mode = trim(destination);
    const char *encoded = trim(option_separator + 1);
    if (strcmp(mode, "shell") != 0 && strcmp(mode, "root") != 0) return false;
    if (strncmp(encoded, "b64:", 4) != 0) return false;

    MappingRule rule = {0};
    rule.action = RULE_ACTION_SHELL;
    rule.shell_run_as_root = strcmp(mode, "root") == 0;
    if (!parse_combo(source_text, rule.source, &rule.source_count) ||
        !decode_base64(encoded + 4, rule.shell_command, sizeof(rule.shell_command))) {
        return false;
    }
    if (rule.shell_command[0] == '\0') return false;
    config->rules[config->rule_count++] = rule;
    return true;
}

static bool add_coloros_rule(Config *config, const char *rule_text, bool screenshot) {
    if (config->rule_count == MAX_RULES) return false;
    char text[384];
    snprintf(text, sizeof(text), "%s", rule_text);
    char *separator = strstr(text, "=>");
    if (separator == NULL) return false;
    *separator = '\0';
    char *source_text = trim(text);
    const char *mode = trim(separator + 2);
    MappingRule rule = {.action = RULE_ACTION_COLOROS};
    if (!screenshot) {
        if (strcmp(mode, "sidebar") != 0) return false;
        rule.coloros_action = SIDEBAR_TOGGLE;
    } else if (strcmp(mode, "normal") == 0) {
        rule.coloros_action = SCREENSHOT_NORMAL;
    } else if (strcmp(mode, "long") == 0) {
        rule.coloros_action = SCREENSHOT_LONG;
    } else if (strcmp(mode, "area") == 0) {
        rule.coloros_action = SCREENSHOT_AREA;
    } else {
        return false;
    }
    if (!parse_combo(source_text, rule.source, &rule.source_count)) {
        return false;
    }
    config->rules[config->rule_count++] = rule;
    return true;
}

static void add_default_mappings(Config *config) {
    static const char *const mappings[] = {
        "KEY_F23=>KEY_FN",
        "KEY_FN+KEY_1=>KEY_F1", "KEY_FN+KEY_2=>KEY_F2",
        "KEY_FN+KEY_3=>KEY_F3", "KEY_FN+KEY_4=>KEY_F4",
        "KEY_FN+KEY_5=>KEY_F5", "KEY_FN+KEY_6=>KEY_F6",
        "KEY_FN+KEY_7=>KEY_F7", "KEY_FN+KEY_8=>KEY_F8",
        "KEY_FN+KEY_9=>KEY_F9", "KEY_FN+KEY_0=>KEY_F10",
        "KEY_FN+KEY_MINUS=>KEY_F11", "KEY_FN+KEY_EQUAL=>KEY_F12",
    };
    for (size_t index = 0; index < sizeof(mappings) / sizeof(mappings[0]); index++) {
        (void)add_mapping(config, mappings[index]);
    }
}

static bool parse_device_selector(Config *config, char *text) {
    if (config->selector_count == MAX_DEVICES) {
        return false;
    }
    DeviceSelector selector = {0};
    char *save_pointer = NULL;
    char *path = strtok_r(text, "|", &save_pointer);
    char *bus = strtok_r(NULL, "|", &save_pointer);
    char *vendor = strtok_r(NULL, "|", &save_pointer);
    char *product = strtok_r(NULL, "|", &save_pointer);
    if (path == NULL || bus == NULL || vendor == NULL || product == NULL ||
        strncmp(path, "/dev/input/event", 16) != 0) {
        return false;
    }
    snprintf(selector.path, sizeof(selector.path), "%s", path);
    selector.bus = (unsigned int)strtoul(bus, NULL, 16);
    selector.vendor = (unsigned int)strtoul(vendor, NULL, 16);
    selector.product = (unsigned int)strtoul(product, NULL, 16);
    config->selectors[config->selector_count++] = selector;
    return true;
}

/*
 * The profile currently in force. Swapped in place when the request file
 * appears or disappears, so a switch costs no re-grab and no gap in forwarding.
 */
static char g_active_profile[PROFILE_NAME_MAX];
static bool g_profile_fallback_pending;

static const char *profile_from_request_file(void) {
    return access(ANLAND_PROFILE_REQUEST, F_OK) == 0 ? ANLAND_PROFILE_NAME : NULL;
}

// Whether the config actually defines a section by this name.
static bool config_has_profile(const char *profile) {
    FILE *file = fopen(CONFIG_PATH, "r");
    if (file == NULL) {
        return false;
    }
    char line[1200];
    bool found = false;
    while (fgets(line, sizeof(line), file) != NULL) {
        char *value = trim(line);
        if (strncmp(value, "profile=", 8) != 0) {
            continue;
        }
        if (strcmp(trim(value + 8), profile) == 0) {
            found = true;
            break;
        }
    }
    fclose(file);
    return found;
}

// Which profile should be in force: Anland's request first, then whatever the
// config nominates, then the implicit default that older configs use.
static void resolve_active_profile(char *out, size_t out_size) {
    g_profile_fallback_pending = false;
    const char *requested = profile_from_request_file();
    // Only honour the request if the profile exists. Switching to one that does
    // not would empty the rule set and silently stop every mapping the user has
    // -- the opposite of what asking for a profile is meant to do. Until the
    // Anland section is written, its request leaves the current profile alone.
    if (requested != NULL && config_has_profile(requested)) {
        snprintf(out, out_size, "%s", requested);
        return;
    }

    char nominated[PROFILE_NAME_MAX] = "";
    char first_profile[PROFILE_NAME_MAX] = "";
    FILE *file = fopen(CONFIG_PATH, "r");
    if (file != NULL) {
        char line[1200];
        while (fgets(line, sizeof(line), file) != NULL) {
            char *value = trim(line);
            if (strncmp(value, "profile=", 8) == 0 && first_profile[0] == '\0') {
                snprintf(first_profile, sizeof(first_profile), "%s", trim(value + 8));
                continue;
            }
            if (strncmp(value, "active_profile=", 15) == 0 && nominated[0] == '\0') {
                snprintf(nominated, sizeof(nominated), "%s", trim(value + 15));
            }
        }
        fclose(file);
    }

    if (nominated[0] != '\0') {
        // The implicit section is addressable even without a profile= line.
        if (strcmp(nominated, DEFAULT_PROFILE_NAME) == 0 || config_has_profile(nominated)) {
            snprintf(out, out_size, "%s", nominated);
            return;
        }
        // A stale active_profile= used to load zero rules while status still
        // reported "running". Fall back to a profile that exists and say so at
        // the next actual load (resolve alone runs on every heartbeat).
        g_profile_fallback_pending = true;
        snprintf(out, out_size, "%s",
                 first_profile[0] != '\0' ? first_profile : DEFAULT_PROFILE_NAME);
        return;
    }

    snprintf(out, out_size, "%s", DEFAULT_PROFILE_NAME);
}

static void log_rejected_rule(size_t line_number, const char *kind, const char *rule) {
    fprintf(stderr, "fn-remap: ignoring invalid %s on line %zu: %s\n", kind, line_number,
            rule == NULL ? "" : rule);
}

static void load_config_profile(Config *config, const char *profile) {
    memset(config, 0, sizeof(*config));
    config->auto_select = true;

    FILE *file = fopen(CONFIG_PATH, "r");
    if (file == NULL) {
        add_default_mappings(config);
        index_config_keys(config);
        return;
    }

    config->auto_select = false;
    char section[PROFILE_NAME_MAX];
    snprintf(section, sizeof(section), "%s", DEFAULT_PROFILE_NAME);

    char line[1200];
    size_t line_number = 0;
    while (fgets(line, sizeof(line), file) != NULL) {
        line_number++;
        char *value = trim(line);
        if (*value == '\0' || *value == '#') {
            continue;
        }
        if (strncmp(value, "profile=", 8) == 0) {
            snprintf(section, sizeof(section), "%s", trim(value + 8));
            continue;
        }
        // Device selection is not part of a profile: which keyboard to take is a
        // property of the machine, not of the mapping in force. It applies
        // wherever it appears.
        if (strncmp(value, "device=", 7) == 0) {
            char *device = trim(value + 7);
            if (strcmp(device, "auto") == 0) {
                config->auto_select = true;
            } else if (!parse_device_selector(config, device)) {
                log_rejected_rule(line_number, "device selector", device);
            }
            continue;
        }
        // Everything else is a rule, and belongs to the section it is under.
        // A NULL profile asks for every section, which is how the union of all
        // profiles' targets is collected for the key-bit declaration.
        if (profile != NULL && strcmp(section, profile) != 0) {
            continue;
        }
        if (strncmp(value, "mapping=", 8) == 0) {
            char *rule = trim(value + 8);
            if (!add_mapping(config, rule)) {
                log_rejected_rule(line_number, "mapping rule", rule);
            }
        } else if (strncmp(value, "launch=", 7) == 0) {
            char *rule = trim(value + 7);
            if (!add_launch_rule(config, rule)) {
                log_rejected_rule(line_number, "launch rule", rule);
            }
        } else if (strncmp(value, "shell=", 6) == 0) {
            char *rule = trim(value + 6);
            if (!add_shell_rule(config, rule)) {
                log_rejected_rule(line_number, "shell rule", rule);
            }
        } else if (strncmp(value, "screenshot=", 11) == 0) {
            char *rule = trim(value + 11);
            if (!add_coloros_rule(config, rule, true)) {
                log_rejected_rule(line_number, "screenshot rule", rule);
            }
        } else if (strncmp(value, "coloros=", 8) == 0) {
            char *rule = trim(value + 8);
            if (!add_coloros_rule(config, rule, false)) {
                log_rejected_rule(line_number, "ColorOS rule", rule);
            }
        }
    }
    fclose(file);

    if (config->selector_count == 0 && !config->auto_select) {
        config->auto_select = true;
    }
    index_config_keys(config);
}

static void load_config(Config *config) {
    char profile[PROFILE_NAME_MAX];
    resolve_active_profile(profile, sizeof(profile));
    if (g_profile_fallback_pending) {
        fprintf(stderr, "fn-remap: configured active profile is missing; using '%s'\n", profile);
        g_profile_fallback_pending = false;
    }
    snprintf(g_active_profile, sizeof(g_active_profile), "%s", profile);
    load_config_profile(config, profile);
    fprintf(stderr, "fn-remap: profile '%s' loaded with %zu rule(s)\n", profile,
            config->rule_count);
}

// Whether the profile that should be in force is not the one loaded.
static bool profile_switch_pending(void) {
    char wanted[PROFILE_NAME_MAX];
    resolve_active_profile(wanted, sizeof(wanted));
    return strcmp(wanted, g_active_profile) != 0;
}

/*
 * Let go of everything a device is holding.
 *
 * Called when the profile changes. A target key pressed under one profile has
 * to be released under that same profile -- the one replacing it may have no
 * rule that would ever release it, and the key would stay down on the desktop
 * for good. Whatever the user is still holding physically simply stops being
 * forwarded until they press it again: an interruption, not a stuck key.
 */
static int release_all_keys(DeviceContext *device) {
    if (flush_forwarded_events(device) < 0) {
        return -1;
    }
    struct input_event release;
    memset(&release, 0, sizeof(release));
    release.type = EV_KEY;
    bool released = false;

    for (int key = 0; key <= KEY_MAX; key++) {
        if (device->output_down[key] || device->target_refs[key] != 0) {
            if (emit_key(device, &release, key, 0) < 0) {
                return -1;
            }
            released = true;
        }
        device->target_refs[key] = 0;
        device->pressed[key] = false;
        device->pending[key] = false;
        device->suppressed[key] = false;
        device->forwarded[key] = false;
    }
    memset(device->active_rules, 0, sizeof(device->active_rules));
    if (released) {
        // Commit releases even if no further physical event follows a profile
        // switch. The exclusive Anland reader also waits for SYN_REPORT.
        struct input_event sync = {.type = EV_SYN, .code = SYN_REPORT};
        if (flush_forwarded_events(device) < 0 ||
            write_event(device->virtual_fd, &sync) < 0) {
            return -1;
        }
    }
    return flush_forwarded_events(device);
}

static bool is_virtual_name(const char *name) {
    return strncmp(name, VIRTUAL_NAME_PREFIX, strlen(VIRTUAL_NAME_PREFIX)) == 0;
}

static const char *key_name_from_code(int code) {
    for (size_t index = 0; index < sizeof(k_key_names) / sizeof(k_key_names[0]); index++) {
        if (k_key_names[index].code == code) {
            return k_key_names[index].name;
        }
    }
    return NULL;
}

static bool read_device_info(int fd, char *name, size_t name_size, struct input_id *id) {
    memset(name, 0, name_size);
    memset(id, 0, sizeof(*id));
    return ioctl(fd, EVIOCGNAME(name_size), name) >= 0 && ioctl(fd, EVIOCGID, id) >= 0;
}

static bool has_key_events(int fd) {
    uint8_t key_bits[(KEY_MAX + 8) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
        return false;
    }
    for (size_t index = 0; index < sizeof(key_bits); index++) {
        if (key_bits[index] != 0) {
            return true;
        }
    }
    return false;
}

static bool contains_text(const char *text, const char *needle) {
    char lower[128];
    snprintf(lower, sizeof(lower), "%s", text);
    for (char *cursor = lower; *cursor != '\0'; cursor++) {
        *cursor = (char)tolower((unsigned char)*cursor);
    }
    return strstr(lower, needle) != NULL;
}

static bool is_button_input_code(unsigned int code) {
    return (code >= BTN_MISC && code <= BTN_GEAR_DOWN) ||
           (code >= BTN_DPAD_UP && code <= BTN_DPAD_RIGHT) ||
           (code >= BTN_TRIGGER_HAPPY1 && code <= BTN_TRIGGER_HAPPY40);
}

static bool has_non_button_key_events(int fd) {
    uint8_t key_bits[(KEY_MAX + 8) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
        return false;
    }
    for (unsigned int key = 1; key <= KEY_MAX; key++) {
        if (bit_is_set(key_bits, key) && !is_button_input_code(key)) {
            return true;
        }
    }
    return false;
}

static bool is_pointing_device(int fd, const char *name) {
    if (contains_text(name, "touch") || contains_text(name, "pencil") ||
        contains_text(name, "stylus") || contains_text(name, "mouse") ||
        contains_text(name, "trackball") || contains_text(name, "touchpad")) {
        return true;
    }
    uint8_t prop_bits[(INPUT_PROP_MAX + 8) / 8] = {0};
    if (ioctl(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits) >= 0) {
        if (bit_is_set(prop_bits, INPUT_PROP_POINTER) ||
            bit_is_set(prop_bits, INPUT_PROP_DIRECT)) {
            return true;
        }
    }
    uint8_t rel_bits[(REL_MAX + 8) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)), rel_bits) >= 0) {
        if (bit_is_set(rel_bits, REL_X) || bit_is_set(rel_bits, REL_Y)) {
            return true;
        }
    }
    uint8_t abs_bits[(ABS_MAX + 8) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0) {
        if (bit_is_set(abs_bits, ABS_X) || bit_is_set(abs_bits, ABS_Y) ||
            bit_is_set(abs_bits, ABS_MT_POSITION_X)) {
            return true;
        }
    }
    return false;
}

static bool is_alphanumeric_keyboard(int fd) {
    uint8_t key_bits[(KEY_MAX + 8) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
        return false;
    }
    return bit_is_set(key_bits, KEY_A) && bit_is_set(key_bits, KEY_Z) &&
           bit_is_set(key_bits, KEY_SPACE) && bit_is_set(key_bits, KEY_ENTER);
}

static bool is_auto_keyboard(int fd, const char *name) {
    if (!has_key_events(fd) || is_pointing_device(fd, name)) {
        return false;
    }
    if (contains_text(name, "power") || contains_text(name, "volume") ||
        contains_text(name, "consumer")) {
        return false;
    }
    return is_alphanumeric_keyboard(fd) || contains_text(name, "keyboard") ||
           contains_text(name, "keypad") || contains_text(name, "kbd") ||
           contains_text(name, "hid");
}

static bool same_hardware_endpoint_group(const struct input_id *first,
                                         const struct input_id *second) {
    return first->vendor != 0 && first->product != 0 &&
           first->bustype == second->bustype &&
           first->vendor == second->vendor &&
           first->product == second->product;
}

// Companion key interfaces (such as a keyboard's Consumer Control node) share
// the exact bus/vendor/product of an already-identified primary keyboard.
static bool is_companion_endpoint(int fd, const char *name, const struct input_id *id,
                                  const struct input_id *primary_ids, size_t primary_count) {
    if (is_pointing_device(fd, name) || contains_text(name, "power")) {
        return false;
    }
    if (!has_non_button_key_events(fd)) {
        return false;
    }
    for (size_t index = 0; index < primary_count; index++) {
        if (same_hardware_endpoint_group(id, &primary_ids[index])) {
            return true;
        }
    }
    return false;
}

static bool matches_selector(const struct input_id *id, const DeviceSelector *selector) {
    return id->bustype == selector->bus && id->vendor == selector->vendor &&
           id->product == selector->product;
}

static bool matches_any_selector(const struct input_id *id, const Config *config) {
    for (size_t index = 0; index < config->selector_count; index++) {
        if (matches_selector(id, &config->selectors[index])) {
            return true;
        }
    }
    return false;
}

static int open_source(const char *path, int access_mode, char *name, size_t name_size,
                       struct input_id *id) {
    int fd = open(path, access_mode | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (!read_device_info(fd, name, name_size, id) || is_virtual_name(name)) {
        close(fd);
        return -1;
    }
    return fd;
}

typedef struct {
    int fd;
    char path[64];
    char name[128];
    struct input_id id;
} InputSource;

static bool open_selected_source(InputSource *source, const char *path, int access_mode,
                                 const DeviceSelector *selector) {
    source->fd = open_source(path, access_mode, source->name, sizeof(source->name), &source->id);
    if (source->fd < 0) {
        return false;
    }
    if (!matches_selector(&source->id, selector) || !has_key_events(source->fd)) {
        close(source->fd);
        return false;
    }
    snprintf(source->path, sizeof(source->path), "%s", path);
    return true;
}

static bool selection_has_path(const InputSource *sources, size_t count, const char *path) {
    for (size_t index = 0; index < count; index++) {
        if (strcmp(sources[index].path, path) == 0) {
            return true;
        }
    }
    return false;
}

// When an event number changes, a keyboard interface is a better match than
// the same device's media controls. Pointer and button-only interfaces cannot
// be a fallback.
static int fallback_source_rank(int fd, const char *name) {
    if (is_pointing_device(fd, name)) {
        return 0;
    }
    uint8_t keys[(KEY_MAX + 8) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0) {
        return 0;
    }
    if (bit_is_set(keys, KEY_A) || bit_is_set(keys, KEY_1) || bit_is_set(keys, KEY_SPACE)) {
        return 2;
    }
    for (unsigned int key = 1; key <= KEY_MAX; key++) {
        if (bit_is_set(keys, key) && !is_button_input_code(key)) {
            return 1;
        }
    }
    return 0;
}

static bool find_replugged_source(InputSource *source, const DeviceSelector *selector,
                                  int access_mode, const InputSource *selected, size_t count) {
    int best_rank = 0;
    bool ambiguous = false;
    for (int number = 0; number < EVENT_SCAN_LIMIT; number++) {
        char path[64];
        snprintf(path, sizeof(path), "%s/event%d", INPUT_DIR_PATH, number);
        InputSource candidate;
        if (selection_has_path(selected, count, path) ||
            !open_selected_source(&candidate, path, access_mode, selector)) {
            continue;
        }
        int rank = fallback_source_rank(candidate.fd, candidate.name);
        if (rank > best_rank) {
            if (best_rank != 0) {
                close(source->fd);
            }
            *source = candidate;
            best_rank = rank;
            ambiguous = false;
        } else {
            ambiguous |= rank != 0 && rank == best_rank;
            close(candidate.fd);
        }
    }
    if (ambiguous) {
        close(source->fd);
        fprintf(stderr, "fn-remap: multiple devices match missing node %s\n", selector->path);
    }
    return best_rank != 0 && !ambiguous;
}

static size_t resolve_selected_sources(const Config *config, int access_mode,
                                       InputSource selected[MAX_DEVICES]) {
    size_t count = 0;
    bool needs_fallback[MAX_DEVICES] = {0};
    // Reserve exact paths before looking for replacements for missing nodes.
    for (size_t index = 0; index < config->selector_count; index++) {
        const DeviceSelector *selector = &config->selectors[index];
        if (selection_has_path(selected, count, selector->path)) {
            continue;
        }
        if (open_selected_source(&selected[count], selector->path, access_mode, selector)) {
            count++;
        } else {
            needs_fallback[index] = true;
        }
    }
    for (size_t index = 0; index < config->selector_count; index++) {
        if (needs_fallback[index] &&
            find_replugged_source(&selected[count], &config->selectors[index], access_mode,
                                  selected, count)) {
            count++;
        }
    }
    return count;
}

static bool source_already_open(const DeviceContext devices[MAX_DEVICES], size_t count,
                                const char *path) {
    for (size_t index = 0; index < count; index++) {
        if (strcmp(devices[index].source_path, path) == 0) {
            return true;
        }
    }
    return false;
}

static bool is_companion_keyboard_transport(const struct input_id *first,
                                            const struct input_id *second) {
    return (first->bustype == BUS_HOST && second->bustype == BUS_BLUETOOTH) ||
           (first->bustype == BUS_BLUETOOTH && second->bustype == BUS_HOST);
}

static bool source_is_transport_duplicate(const DeviceContext devices[MAX_DEVICES], size_t count,
                                          const char *name, const struct input_id *id) {
    if (id->vendor == 0 || id->product == 0) {
        return false;
    }
    for (size_t index = 0; index < count; index++) {
        const DeviceContext *existing = &devices[index];
        if (existing->source_id.vendor == id->vendor &&
            existing->source_id.product == id->product &&
            strcmp(existing->source_name, name) == 0 &&
            is_companion_keyboard_transport(&existing->source_id, id)) {
            return true;
        }
    }
    return false;
}

/*
 * Per-event latency: the gap between the kernel stamping a physical event --
 * which every forwarded event carries in .time -- and this daemon writing it
 * back out. Both ends are read on the clock the kernel used, so the figure has
 * no measuring tool inside it, which a shell-based measurement cannot avoid:
 * there, sendevent's own process startup is tens of milliseconds and buries
 * anything the daemon does.
 *
 * Deliberately cheap: two clock reads and an array slot per key transition, so
 * it can stay on in normal use rather than being a special build.
 */
static struct {
    unsigned int window[LATENCY_WINDOW];
    size_t next;
    size_t filled;
    unsigned long long total;
    unsigned int last_us;
} g_latency;

/*
 * input_event.time is CLOCK_REALTIME, so this has to be read the same way --
 * and in the same width. Realtime microseconds need 51 bits; narrowing either
 * side to 32 makes the subtraction below come out negative, and the probe then
 * discards every sample without saying anything.
 */
static unsigned long long latency_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (unsigned long long)ts.tv_sec * 1000000ULL
         + (unsigned long long)ts.tv_nsec / 1000ULL;
}

static void latency_note(const struct input_event *event) {
    // One sample per key transition, not per event: a repeat carries the
    // original press's timestamp and would drag the window backwards.
    if (event->type != EV_KEY || event->value == 2) {
        return;
    }
    unsigned long long stamped = (unsigned long long)event->time.tv_sec * 1000000ULL
                               + (unsigned long long)event->time.tv_usec;
    unsigned long long now = latency_now_us();
    if (stamped == 0 || now == 0 || now < stamped) {
        return;
    }
    unsigned long long delta = now - stamped;
    // A gap this large is a clock that moved, not a key press this daemon was
    // slow to handle; the window is microseconds and would be meaningless.
    if (delta > 0xFFFFFFFFULL) {
        return;
    }
    g_latency.window[g_latency.next] = (unsigned int)delta;
    g_latency.next = (g_latency.next + 1) % LATENCY_WINDOW;
    if (g_latency.filled < LATENCY_WINDOW) {
        g_latency.filled++;
    }
    g_latency.total++;
    g_latency.last_us = delta;
}

static int write_events(int fd, const struct input_event *events, size_t count) {
    for (size_t index = 0; index < count; index++) {
        latency_note(&events[index]);
    }
    const uint8_t *data = (const uint8_t *)events;
    size_t remaining = count * sizeof(*events);
    while (remaining != 0) {
        ssize_t written = write(fd, data, remaining);
        if (written > 0) {
            data += written;
            remaining -= (size_t)written;
        } else if (written < 0 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

static int write_event(int fd, const struct input_event *event) {
    return write_events(fd, event, 1);
}

// Record successful output in one place; input/rule state is not an output ledger.
static int write_forwarded_events(DeviceContext *device, const struct input_event *events,
                                  size_t count) {
    if (write_events(device->virtual_fd, events, count) < 0) {
        return -1;
    }
    for (size_t index = 0; index < count; index++) {
        const struct input_event *event = &events[index];
        if (event->type == EV_KEY && event->code <= KEY_MAX && event->value != 2) {
            device->output_down[event->code] = event->value != 0;
        }
    }
    return 0;
}

static int flush_forwarded_events(DeviceContext *device) {
    if (device->output_batch_count == 0) {
        return 0;
    }
    int result = write_forwarded_events(device, device->output_batch,
                                        device->output_batch_count);
    device->output_batch_count = 0;
    return result;
}

static int forward_event(DeviceContext *device, const struct input_event *event) {
    if (!device->batching_output) {
        return write_forwarded_events(device, event, 1);
    }
    if (device->output_batch_count == OUTPUT_BATCH_EVENTS &&
        flush_forwarded_events(device) < 0) {
        return -1;
    }
    device->output_batch[device->output_batch_count++] = *event;
    return 0;
}

static bool is_mapping_target(const Config *config, int key) {
    for (size_t rule_index = 0; rule_index < config->rule_count; rule_index++) {
        const MappingRule *rule = &config->rules[rule_index];
        for (size_t key_index = 0; key_index < rule->target_count; key_index++) {
            if (rule->target[key_index] == key) {
                return true;
            }
        }
    }
    return false;
}

/*
 * Declares a key bit for every key any profile in the config could emit.
 *
 * The mask has to cover every profile, not just the one loaded when the device
 * is created. A profile switch keeps the same virtual device -- see the switch
 * path, which only reloads the config -- and the input core drops EV_KEY events
 * for codes a device never declared. Declaring only the active profile's targets
 * therefore leaves the next profile's mappings silently doing nothing until
 * Gold restarts.
 *
 * Declaring more than the active profile uses costs nothing: the device still
 * emits only what the rules say.
 */
static int declare_mapping_targets(int fd) {
    Config *all = calloc(1, sizeof(*all));
    if (all == NULL) {
        return -1;
    }
    // A NULL profile means "every section", so this collects the union.
    load_config_profile(all, NULL);
    int result = 0;
    // A single-source mapping whose target is Fn becomes a transform, not a
    // rule, so it is invisible to is_mapping_target(). The virtual device still
    // has to declare Fn or the input core discards what the transform emits.
    if (all->fn_transform_count > 0 && ioctl(fd, UI_SET_KEYBIT, KEY_FN) < 0) {
        free(all);
        return -1;
    }
    for (int key = 0; key <= KEY_MAX && result == 0; key++) {
        if (!is_mapping_target(all, key)) {
            continue;
        }
        if (ioctl(fd, UI_SET_KEYBIT, key) < 0) {
            result = -1;
        }
    }
    free(all);
    return result;
}

static int create_virtual_keyboard(int source_fd, const char *source_path) {
    uint8_t key_bits[(KEY_MAX + 8) / 8] = {0};
    uint8_t led_bits[(LED_MAX + 8) / 8] = {0};
    if (ioctl(source_fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
        return -1;
    }

    int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0) {
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }

    for (int key = 0; key <= KEY_MAX; key++) {
        if (!bit_is_set(key_bits, (unsigned int)key)) {
            continue;
        }
        if (ioctl(fd, UI_SET_KEYBIT, key) < 0) {
            close(fd);
            return -1;
        }
    }
    if (declare_mapping_targets(fd) < 0) {
        close(fd);
        return -1;
    }
    if (ioctl(source_fd, EVIOCGBIT(EV_LED, sizeof(led_bits)), led_bits) >= 0) {
        if (ioctl(fd, UI_SET_EVBIT, EV_LED) < 0) {
            close(fd);
            return -1;
        }
        for (int led = 0; led <= LED_MAX; led++) {
            if (bit_is_set(led_bits, (unsigned int)led) &&
                ioctl(fd, UI_SET_LEDBIT, led) < 0) {
                close(fd);
                return -1;
            }
        }
    }

    const char *event_name = strrchr(source_path, '/');
    struct uinput_setup setup = {0};
    snprintf(setup.name, sizeof(setup.name), "%s %s", VIRTUAL_NAME_PREFIX,
             event_name == NULL ? source_path : event_name + 1);
    setup.id.bustype = BUS_USB;
    setup.id.vendor = VIRTUAL_VENDOR;
    setup.id.product = VIRTUAL_PRODUCT;
    setup.id.version = 0x0101;
    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool is_modifier_key(int key) {
    switch (key) {
        case KEY_LEFTCTRL:
        case KEY_RIGHTCTRL:
        case KEY_LEFTSHIFT:
        case KEY_RIGHTSHIFT:
        case KEY_LEFTALT:
        case KEY_RIGHTALT:
        case KEY_LEFTMETA:
        case KEY_RIGHTMETA:
        case KEY_COMPOSE:
            return true;
        default:
            return false;
    }
}

static void index_config_keys(Config *config) {
    canonicalize_config_rules(config);
    for (size_t rule_index = 0; rule_index < config->rule_count; rule_index++) {
        const MappingRule *rule = &config->rules[rule_index];
        for (size_t key_index = 0; key_index < rule->source_count; key_index++) {
            int key = rule->source[key_index];
            if (key < 0 || key > KEY_MAX) {
                continue;
            }
            config->mapping_sources[key] = true;
            config->source_rules[key][rule_index / 64] |= UINT64_C(1) << (rule_index % 64);
            if (rule->action == RULE_ACTION_KEYS) {
                config->key_action_sources[key] = true;
                // A chord is completed by its final key. Earlier keys are
                // prefixes and must not trigger on their own; otherwise a key
                // like 1 in Fn+1 would be swallowed on press and could never
                // repeat.
                if (key_index + 1 == rule->source_count) {
                    config->trigger_rules[key][rule_index / 64] |=
                        UINT64_C(1) << (rule_index % 64);
                } else {
                    config->key_action_prefix_sources[key] = true;
                }
            } else if (rule->action == RULE_ACTION_LAUNCH_APP ||
                       rule->action == RULE_ACTION_SHELL ||
                       rule->action == RULE_ACTION_COLOROS) {
                if (key_index + 1 == rule->source_count) {
                    config->app_trigger_sources[key] = true;
                    config->trigger_rules[key][rule_index / 64] |=
                        UINT64_C(1) << (rule_index % 64);
                }
            }
        }
    }
}

static void improve_scheduling_latency(void) {
    if (setpriority(PRIO_PROCESS, 0, -10) < 0) {
        fprintf(stderr, "fn-remap: cannot raise process priority: %s\n", strerror(errno));
    }
}

static int canonical_key(const Config *config, int key) {
    for (size_t index = 0; index < config->fn_transform_count; index++) {
        if (config->fn_transform_sources[index] == key) {
            return KEY_FN;
        }
    }
    return key;
}

static bool is_prefix_source(int key) {
    return is_modifier_key(key) || key == KEY_FN;
}

/*
 * Make the source list match what the trigger semantics require.
 *
 * A chord is completed by its final source key, so every source that is a
 * modifier or the Fn layer must come first: "Ctrl + Tab" has to be stored as
 * Ctrl,Tab, never Tab,Ctrl. The web UI used to emit the latter because its
 * select returns options in list order, not press order. Transforming sources
 * (F23 -> Fn) are resolved here as well: a rule written against the raw code
 * would otherwise wait forever for a pressed[F23] that canonical_key never
 * sets.
 *
 * Order among the remaining non-prefix keys is preserved. It cannot be
 * recovered from the config, so the UI also preserves capture order for those.
 */
static void canonicalize_config_rules(Config *config) {
    for (size_t rule_index = 0; rule_index < config->rule_count; rule_index++) {
        MappingRule *rule = &config->rules[rule_index];
        int normalized[MAX_COMBO_KEYS];
        size_t normalized_count = 0;
        for (size_t index = 0; index < rule->source_count; index++) {
            int key = canonical_key(config, rule->source[index]);
            bool duplicate = false;
            for (size_t seen = 0; seen < normalized_count; seen++) {
                if (normalized[seen] == key) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                normalized[normalized_count++] = key;
            }
        }

        int ordered[MAX_COMBO_KEYS];
        size_t ordered_count = 0;
        for (int pass = 0; pass < 2; pass++) {
            bool want_prefix = pass == 0;
            for (size_t index = 0; index < normalized_count; index++) {
                if (is_prefix_source(normalized[index]) == want_prefix) {
                    ordered[ordered_count++] = normalized[index];
                }
            }
        }
        memcpy(rule->source, ordered, ordered_count * sizeof(ordered[0]));
        rule->source_count = ordered_count;
    }
}

static bool rule_is_complete(const MappingRule *rule, const DeviceContext *device) {
    for (size_t index = 0; index < rule->source_count; index++) {
        if (!device->pressed[rule->source[index]]) {
            return false;
        }
    }
    return true;
}

/*
 * Whether every prefix of a key-action chord is still held for it.
 *
 * A key that has already been forwarded -- because its own press could not be
 * part of a chord at that moment, or because it was held until autorepeat
 * started -- has reached Android as an ordinary key. Letting a later press
 * complete a chord around it would emit the target on top of a key the user
 * already produced. Such a chord is no longer formable.
 *
 * App-launch, shell and ColorOS rules are exempt: their modifiers are
 * deliberately forwarded, and they emit no target keys to contaminate.
 */
static bool chord_prefixes_not_forwarded(const MappingRule *rule,
                                         const DeviceContext *device,
                                         int trigger_key) {
    for (size_t index = 0; index < rule->source_count; index++) {
        int key = rule->source[index];
        if (key == trigger_key) {
            continue;
        }
        // A chord can lift forwarded modifiers around its own output.
        if (is_modifier_key(key)) {
            continue;
        }
        if (key >= 0 && key <= KEY_MAX && device->forwarded[key]) {
            return false;
        }
    }
    return true;
}

static int matching_rule(const Config *config, const DeviceContext *device, int trigger_key) {
    int selected = -1;
    size_t selected_size = 0;
    for (size_t word_index = 0; word_index < RULE_INDEX_WORDS; word_index++) {
        uint64_t candidates = config->trigger_rules[trigger_key][word_index];
        while (candidates != 0) {
            unsigned int bit = (unsigned int)__builtin_ctzll(candidates);
            size_t rule_index = word_index * 64 + bit;
            candidates &= candidates - 1;
            if (rule_index >= config->rule_count || device->active_rules[rule_index]) {
                continue;
            }
            const MappingRule *rule = &config->rules[rule_index];
            if (rule->action == RULE_ACTION_KEYS &&
                !chord_prefixes_not_forwarded(rule, device, trigger_key)) {
                continue;
            }
            if (rule_is_complete(rule, device) && rule->source_count > selected_size) {
                selected = (int)rule_index;
                selected_size = rule->source_count;
            }
        }
    }
    return selected;
}

static int emit_key(DeviceContext *device, const struct input_event *original, int key, int value) {
    struct input_event output = *original;
    output.type = EV_KEY;
    output.code = (uint16_t)key;
    output.value = value;
    return forward_event(device, &output);
}

static void launch_rule_app(const MappingRule *rule) {
    char command[1024];
    int length;

    if (rule->launch_freeform) {
        length = snprintf(command, sizeof(command),
                          "CLASSPATH='%s' exec /system/bin/app_process /system/bin %s '%s' %s",
                          COLOROS_LAUNCHER, COLOROS_LAUNCHER_CLASS,
                          rule->component, rule->close_on_repeat ? "toggle" : "open");
    } else if (rule->close_on_repeat) {
        char package[256];
        const char *slash = strchr(rule->component, '/');
        size_t package_length = (size_t)(slash - rule->component);
        memcpy(package, rule->component, package_length);
        package[package_length] = '\0';
        length = snprintf(command, sizeof(command),
                          "top_component=$(/system/bin/dumpsys activity top 2>/dev/null | "
                          "/system/bin/sed -n '/^[[:space:]]*ACTIVITY / { "
                          "s/^[[:space:]]*ACTIVITY \\([^[:space:]]*\\).*/\\1/; h; }; "
                          "/mResumed=true/ { x; p; q; }'); "
                          "case \"$top_component\" in '%s/'*) "
                          "exec /system/bin/am start -a android.intent.action.MAIN "
                          "-c android.intent.category.HOME ;; *) "
                          "exec /system/bin/am start -n '%s' ;; esac",
                          package, rule->component);
    } else {
        length = snprintf(command, sizeof(command), "exec /system/bin/am start -n '%s'",
                          rule->component);
    }

    if (length < 0 || (size_t)length >= sizeof(command)) {
        fprintf(stderr, "fn-remap: launch command is too long for %s\n", rule->component);
        return;
    }

    pid_t child = fork();
    if (child < 0) {
        fprintf(stderr, "fn-remap: cannot launch %s: %s\n", rule->component, strerror(errno));
        return;
    }
    if (child != 0) {
        return;
    }

    // cmd activity transfers its standard streams over Binder. Module log files
    // cannot be transferred to system_server reliably, so use stable null FDs.
    int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null_fd < 0 || dup2(null_fd, STDIN_FILENO) < 0 ||
        dup2(null_fd, STDOUT_FILENO) < 0 || dup2(null_fd, STDERR_FILENO) < 0) {
        if (null_fd >= 0) {
            close(null_fd);
        }
        _exit(127);
    }
    if (null_fd > STDERR_FILENO) {
        close(null_fd);
    }

    setenv("PATH", "/system/bin:/system/xbin:/product/bin:/system_ext/bin:/vendor/bin:"
                   "/vendor/xbin:/odm/bin:/data/adb/ksu/bin", 1);
    setenv("ANDROID_ROOT", "/system", 1);
    setenv("ANDROID_DATA", "/data", 1);
    signal(SIGCHLD, SIG_DFL);
    execl("/system/bin/su", "su", "-c", command, (char *)NULL);
    fprintf(stderr, "fn-remap: cannot execute su for %s: %s\n", rule->component, strerror(errno));
    _exit(127);
}

static void launch_rule_coloros(const MappingRule *rule) {
    // ColorOS records 0 while the panel is expanded and 1 when it is collapsed.
    // Read it on each press so gestures and taps outside the panel also count.
    static const char sidebar_command[] =
        "user=$(/system/bin/am get-current-user) || exit 1; "
        "case \"$user\" in ''|*[!0-9]*) exit 1 ;; esac; "
        "[ \"$(/system/bin/settings --user \"$user\" get secure edge_panel_toggle)\" = 1 ] || exit 1; "
        "case \"$(/system/bin/settings --user \"$user\" get secure system_sidebar_state)\" in "
        "0) exec /system/bin/am broadcast --user \"$user\" "
        "-a com.oplus.smartsidebar.action.DismissExpandingPanel -p com.coloros.smartsidebar ;; "
        "1) exec /system/bin/content call --user \"$user\" --uri content://com.coloros.sidebar "
        "--method OVOICE_OPEN_FLOATBAR_ACTION ;; "
        "*) exit 1 ;; esac";

    char screenshot_command[512];
    const char *command = sidebar_command;
    if (rule->coloros_action != SIDEBAR_TOGGLE) {
        const char *mode = "normal";
        if (rule->coloros_action == SCREENSHOT_LONG) {
            mode = "long";
        } else if (rule->coloros_action == SCREENSHOT_AREA) {
            mode = "area";
        }
        int length = snprintf(screenshot_command, sizeof(screenshot_command),
                              "CLASSPATH='%s' exec /system/bin/app_process /system/bin %s %s",
                              COLOROS_LAUNCHER, COLOROS_LAUNCHER_CLASS, mode);
        if (length < 0 || (size_t)length >= sizeof(screenshot_command)) {
            fprintf(stderr, "fn-remap: screenshot command is too long\n");
            return;
        }
        command = screenshot_command;
    }

    pid_t child = fork();
    if (child < 0) {
        fprintf(stderr, "fn-remap: cannot launch ColorOS action: %s\n", strerror(errno));
        return;
    }
    if (child != 0) {
        return;
    }

    int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null_fd < 0 || dup2(null_fd, STDIN_FILENO) < 0 ||
        dup2(null_fd, STDOUT_FILENO) < 0 || dup2(null_fd, STDERR_FILENO) < 0) {
        if (null_fd >= 0) close(null_fd);
        _exit(127);
    }
    if (null_fd > STDERR_FILENO) close(null_fd);

    setenv("PATH", "/system/bin:/system/xbin:/product/bin:/system_ext/bin:/vendor/bin:"
                   "/vendor/xbin:/odm/bin:/data/adb/ksu/bin", 1);
    setenv("ANDROID_ROOT", "/system", 1);
    setenv("ANDROID_DATA", "/data", 1);
    signal(SIGCHLD, SIG_DFL);
    execl("/system/bin/su", "su", "-c", command, (char *)NULL);
    _exit(127);
}

static void launch_rule_shell(const MappingRule *rule) {
    pid_t child = fork();
    if (child < 0) {
        fprintf(stderr, "fn-remap: cannot run shell command: %s\n", strerror(errno));
        return;
    }
    if (child != 0) return;

    int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null_fd < 0 || dup2(null_fd, STDIN_FILENO) < 0 ||
        dup2(null_fd, STDOUT_FILENO) < 0 || dup2(null_fd, STDERR_FILENO) < 0) {
        if (null_fd >= 0) close(null_fd);
        _exit(127);
    }
    if (null_fd > STDERR_FILENO) close(null_fd);

    setenv("PATH", "/system/bin:/system/xbin:/product/bin:/system_ext/bin:/vendor/bin:"
                   "/vendor/xbin:/odm/bin:/data/adb/ksu/bin", 1);
    setenv("ANDROID_ROOT", "/system", 1);
    setenv("ANDROID_DATA", "/data", 1);
    signal(SIGCHLD, SIG_DFL);
    if (rule->shell_run_as_root) {
        execl("/system/bin/su", "su", "-c", rule->shell_command, (char *)NULL);
    } else {
        execl("/system/bin/su", "su", "shell", "-c", rule->shell_command, (char *)NULL);
    }
    fprintf(stderr, "fn-remap: cannot execute shell command: %s\n", strerror(errno));
    _exit(127);
}

static bool rule_targets_key(const MappingRule *rule, int key) {
    for (size_t index = 0; index < rule->target_count; index++) {
        if (rule->target[index] == key) {
            return true;
        }
    }
    return false;
}

// Lift physical source modifiers only around events emitted by this rule.
// Between those events ordinary input must still see the modifiers held.
static int emit_rule_targets(DeviceContext *device, const MappingRule *rule,
                             const struct input_event *event, int value) {
    unsigned int targets = 0;
    for (size_t index = 0; index < rule->target_count; index++) {
        int key = rule->target[index];
        unsigned int *refs = &device->target_refs[key];
        bool physical_modifier = is_modifier_key(key) && device->forwarded[key];
        bool emit;
        if (value == 1) {
            emit = (*refs)++ == 0 && !physical_modifier;
        } else if (value == 0) {
            emit = *refs != 0 && --(*refs) == 0 && !physical_modifier;
        } else {
            emit = *refs != 0;
        }
        if (emit) {
            targets |= 1u << index;
        }
    }
    if (targets == 0) {
        return 0;
    }

    unsigned int lifted = 0;
    for (size_t index = 0; index < rule->source_count; index++) {
        int key = rule->source[index];
        if (!is_modifier_key(key) || !device->forwarded[key] ||
            device->target_refs[key] != 0 || rule_targets_key(rule, key)) {
            continue;
        }
        if (emit_key(device, event, key, 0) < 0) {
            return -1;
        }
        lifted |= 1u << index;
    }

    for (size_t index = 0; index < rule->target_count; index++) {
        size_t target_index = value == 0 ? rule->target_count - 1 - index : index;
        if ((targets & (1u << target_index)) != 0 &&
            emit_key(device, event, rule->target[target_index], value) < 0) {
            return -1;
        }
    }

    for (size_t index = rule->source_count; index > 0; index--) {
        size_t source_index = index - 1;
        if ((lifted & (1u << source_index)) == 0) {
            continue;
        }
        int key = rule->source[source_index];
        if (!device->pressed[key]) {
            device->forwarded[key] = false;
        } else if (emit_key(device, event, key, 1) < 0) {
            return -1;
        }
    }
    return 0;
}

static int activate_rule(DeviceContext *device, const Config *config, size_t rule_index,
                         const struct input_event *event) {
    const MappingRule *rule = &config->rules[rule_index];
    device->active_rules[rule_index] = true;
    for (size_t index = 0; index < rule->source_count; index++) {
        int key = rule->source[index];
        device->pending[key] = false;
        device->suppressed[key] = !device->forwarded[key];
    }
    if (rule->action == RULE_ACTION_LAUNCH_APP) {
        launch_rule_app(rule);
        return 0;
    }
    if (rule->action == RULE_ACTION_SHELL) {
        launch_rule_shell(rule);
        return 0;
    }
    if (rule->action == RULE_ACTION_COLOROS) {
        launch_rule_coloros(rule);
        return 0;
    }
    return emit_rule_targets(device, rule, event, 1);
}

static int handle_key_event(DeviceContext *device, const Config *config,
                            const struct input_event *event) {
    int raw_key = event->code;
    if (raw_key < 0 || raw_key > KEY_MAX) {
        return forward_event(device, event);
    }
    int key = canonical_key(config, raw_key);
    bool transformed_key = key != raw_key;
    bool mapping_source = config->mapping_sources[key];
    bool modifier = is_modifier_key(key);

    if (event->value == 1) {
        device->pressed[key] = true;
        int rule = mapping_source ? matching_rule(config, device, key) : -1;
        if (rule >= 0) {
            return activate_rule(device, config, (size_t)rule, event);
        }
        if (modifier) {
            device->forwarded[key] = true;
            return device->target_refs[key] == 0 ? forward_event(device, event) : 0;
        }
        // A key that can also be a prefix must stay available for a later
        // trigger. Keys used only as triggers can be delivered immediately.
        if (!mapping_source || (!config->key_action_prefix_sources[key] &&
            (config->key_action_sources[key] || config->app_trigger_sources[key]))) {
            device->forwarded[key] = true;
            return transformed_key ? emit_key(device, event, key, 1)
                                   : forward_event(device, event);
        }
        device->pending[key] = true;
        return 0;
    }

    if (event->value == 2) {
        if (!mapping_source && !transformed_key) {
            return forward_event(device, event);
        }
        bool repeated_rule = false;
        for (size_t word_index = 0; word_index < RULE_INDEX_WORDS; word_index++) {
            uint64_t candidates = config->source_rules[key][word_index];
            while (candidates != 0) {
                unsigned int bit = (unsigned int)__builtin_ctzll(candidates);
                size_t rule_index = word_index * 64 + bit;
                candidates &= candidates - 1;
                if (rule_index >= config->rule_count || !device->active_rules[rule_index] ||
                    config->rules[rule_index].action != RULE_ACTION_KEYS) {
                    continue;
                }
                if (emit_rule_targets(device, &config->rules[rule_index], event, 2) < 0) {
                    return -1;
                }
                repeated_rule = true;
            }
        }
        if (repeated_rule) {
            return 0;
        }
        // A trigger key pressed without its chord -- and any key delivered by
        // fast passthrough -- is really held down on the virtual keyboard now.
        // Forward the hardware autorepeat instead of swallowing it.
        if (device->forwarded[key]) {
            return transformed_key ? emit_key(device, event, key, 2)
                                   : forward_event(device, event);
        }
        // A printable prefix (A in A+B) waits for the chord's final key. Once
        // the keyboard starts repeating it, the user is holding it as a normal
        // key; publish the press now so it can repeat. Fn is a layer key and
        // must stay silent.
        if (device->pending[key] && !transformed_key && key != KEY_FN) {
            device->pending[key] = false;
            device->forwarded[key] = true;
            if (emit_key(device, event, key, 1) < 0) {
                return -1;
            }
            return forward_event(device, event);
        }
        return 0;
    }

    if (event->value == 0) {
        // Clear the physical state before a rule is deactivated: restoring a
        // modifier that is being released must not press it again.
        device->pressed[key] = false;
        if (mapping_source) {
            for (size_t word_index = 0; word_index < RULE_INDEX_WORDS; word_index++) {
                uint64_t candidates = config->source_rules[key][word_index];
                while (candidates != 0) {
                    unsigned int bit = (unsigned int)__builtin_ctzll(candidates);
                    size_t rule_index = word_index * 64 + bit;
                    candidates &= candidates - 1;
                    if (rule_index < config->rule_count && device->active_rules[rule_index]) {
                        device->active_rules[rule_index] = false;
                        const MappingRule *rule = &config->rules[rule_index];
                        if (rule->action == RULE_ACTION_KEYS &&
                            emit_rule_targets(device, rule, event, 0) < 0) {
                            return -1;
                        }
                    }
                }
            }
        }
        if (modifier) {
            bool emit = device->forwarded[key] && device->target_refs[key] == 0;
            device->forwarded[key] = false;
            device->suppressed[key] = false;
            return emit ? forward_event(device, event) : 0;
        }
        if (device->suppressed[key]) {
            device->suppressed[key] = false;
            device->pending[key] = false;
            device->forwarded[key] = false;
            return 0;
        }
        if (mapping_source && device->pending[key]) {
            device->pending[key] = false;
            if (transformed_key || key == KEY_FN) {
                return 0;
            }
            if (emit_key(device, event, key, 1) < 0) {
                return -1;
            }
        }
        device->forwarded[key] = false;
        // The matching half of the press above: a transformed key leaves as the
        // canonical key it was re-labelled to, not as nothing.
        return transformed_key ? emit_key(device, event, key, 0)
                               : forward_event(device, event);
    }

    return transformed_key ? emit_key(device, event, key, 0)
                           : forward_event(device, event);
}

static bool is_direct_passthrough_event(const DeviceContext *device,
                                       const struct input_event *event, const Config *config) {
    if (event->type == EV_SYN && event->code == SYN_DROPPED) {
        return false;
    }
    if (event->type == EV_KEY && event->code <= KEY_MAX &&
        device->ignore_until_up[event->code]) {
        return false;
    }
    if (event->type == EV_MSC && event->code == MSC_SCAN) {
        return false;
    }
    if (event->type != EV_KEY || event->code > KEY_MAX) {
        return true;
    }
    int key = canonical_key(config, event->code);
    return key == event->code && !config->mapping_sources[key] && !is_modifier_key(key);
}

static bool is_syn_report(const struct input_event *event) {
    return event->type == EV_SYN && event->code == SYN_REPORT;
}

static int handle_source(DeviceContext *device, const Config *config) {
    struct input_event events[32];
    ssize_t count = read(device->source_fd, events, sizeof(events));
    if (count <= 0) {
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
            // A single consumer cannot get EAGAIN after poll says POLLIN unless the
            // input node became unreliable. Recreate it instead of spinning on it.
            fprintf(stderr, "fn-remap: %s reported POLLIN but read no input: %s\n",
                    device->source_path, strerror(errno));
        }
        return -1;
    }
    if ((size_t)count % sizeof(*events) != 0) {
        fprintf(stderr, "fn-remap: %s returned a partial input event\n", device->source_path);
        return -1;
    }
    size_t event_count = (size_t)count / sizeof(*events);
    for (size_t index = 0; index < event_count;) {
        const struct input_event *current = &events[index];
        if (current->type == EV_SYN && current->code == SYN_DROPPED) {
            // Do not trust any queued transition until the recovery SYN_REPORT.
            // Clear uinput too: an Anland reconnect waits for these keys to be up.
            if (release_all_keys(device) < 0) {
                return -1;
            }
            device->discarding_frame = true;
            index++;
            continue;
        }
        if (device->discarding_frame) {
            if (is_syn_report(current)) {
                uint8_t held[(KEY_MAX + 8) / 8] = {0};
                if (ioctl(device->source_fd, EVIOCGKEY(sizeof(held)), held) < 0) {
                    return -1; // Recreate the device if its state cannot be read.
                }
                for (int key = 0; key <= KEY_MAX; key++) {
                    device->ignore_until_up[key] = bit_is_set(held, (unsigned int)key);
                }
                device->discarding_frame = false;
            }
            index++;
            continue;
        }
        if (current->type == EV_KEY && current->code <= KEY_MAX &&
            device->ignore_until_up[current->code]) {
            if (current->value == 0) {
                device->ignore_until_up[current->code] = false;
            }
            index++;
            continue;
        }
        if (is_direct_passthrough_event(device, &events[index], config)) {
            size_t first = index++;
            while (index < event_count && is_direct_passthrough_event(device, &events[index], config)) {
                index++;
            }
            if (write_forwarded_events(device, &events[first], index - first) < 0) {
                return -1;
            }
            continue;
        }
        const struct input_event *event = &events[index];
        index++;
        if (event->type == EV_MSC && event->code == MSC_SCAN) {
            continue;
        }
        bool batch_with_syn = event->type == EV_KEY && index < event_count &&
                              is_syn_report(&events[index]);
        device->batching_output = batch_with_syn;
        int result = event->type == EV_KEY ? handle_key_event(device, config, event)
                                            : forward_event(device, event);
        if (result == 0 && batch_with_syn) {
            result = forward_event(device, &events[index++]);
        }
        if (batch_with_syn && flush_forwarded_events(device) < 0) {
            result = -1;
        }
        device->batching_output = false;
        if (result < 0) {
            return -1;
        }
    }
    return flush_forwarded_events(device);
}

static int handle_virtual_output(DeviceContext *device) {
    struct input_event events[16];
    ssize_t count = read(device->virtual_fd, events, sizeof(events));
    if (count <= 0) {
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
            fprintf(stderr, "fn-remap: virtual keyboard for %s reported POLLIN but read no "
                            "output: %s\n",
                    device->source_path, strerror(errno));
        }
        return -1;
    }
    if ((size_t)count % sizeof(*events) != 0) {
        fprintf(stderr, "fn-remap: virtual keyboard for %s returned a partial input event\n",
                device->source_path);
        return -1;
    }
    for (ssize_t index = 0; index < count / (ssize_t)sizeof(struct input_event); index++) {
        if (events[index].type == EV_LED && write_event(device->source_fd, &events[index]) < 0) {
            return -1;
        }
    }
    return 0;
}

static void close_device(DeviceContext *device) {
    if (device->source_fd >= 0) {
        (void)ioctl(device->source_fd, EVIOCGRAB, 0);
    }
    if (device->virtual_fd >= 0) {
        (void)ioctl(device->virtual_fd, UI_DEV_DESTROY);
        close(device->virtual_fd);
    }
    if (device->source_fd >= 0) {
        close(device->source_fd);
    }
    device->source_fd = -1;
    device->virtual_fd = -1;
}

static bool add_device(DeviceContext devices[MAX_DEVICES], size_t *count, int source_fd,
                       const char *source_path, const char *source_name,
                       const struct input_id *source_id,
                       bool skip_companion_transport) {
    bool companion_transport =
        skip_companion_transport &&
        source_is_transport_duplicate(devices, *count, source_name, source_id);
    if (*count == MAX_DEVICES || source_already_open(devices, *count, source_path) ||
        companion_transport) {
        if (companion_transport) {
            fprintf(stderr, "fn-remap: skipping companion keyboard transport %s (%s)\n",
                    source_path, source_name);
        }
        close(source_fd);
        return false;
    }
    DeviceContext device = {.source_fd = source_fd, .virtual_fd = -1};
    snprintf(device.source_path, sizeof(device.source_path), "%s", source_path);
    snprintf(device.source_name, sizeof(device.source_name), "%s", source_name);
    device.source_id = *source_id;
    device.virtual_fd = create_virtual_keyboard(source_fd, source_path);
    if (device.virtual_fd < 0) {
        fprintf(stderr, "fn-remap: cannot create virtual keyboard for %s: %s\n", source_path,
                strerror(errno));
        close(source_fd);
        return false;
    }
    if (ioctl(source_fd, EVIOCGRAB, 1) < 0) {
        fprintf(stderr, "fn-remap: cannot grab %s: %s\n", source_path, strerror(errno));
        close_device(&device);
        return false;
    }
    devices[(*count)++] = device;
    return true;
}

/*
 * Auto-selection scans twice.
 *
 * A keyboard that is offered over both a wired transport and Bluetooth exposes
 * two nodes with the same vendor, product and name. Picking whichever has the
 * lower event number is a coin toss decided by how the kernel happened to number
 * them this boot -- and this daemon's own virtual keyboard shifts those numbers
 * around, so the same tablet can pick a different node after a replug.
 *
 * The physically attached transport wins the first pass: a keyboard sitting on
 * the dock is the one whose keys are being pressed, and it is the transport that
 * does not depend on a radio link staying up. The second pass keeps working for
 * keyboards that are only offered over Bluetooth.
 */
static void find_default_device(DeviceContext devices[MAX_DEVICES], size_t *count) {
    for (int pass = 0; pass < 2 && *count == 0; pass++) {
        bool physical_only = (pass == 0);
        for (int event_number = 0;
             event_number < EVENT_SCAN_LIMIT && *count < MAX_DEVICES; event_number++) {
            char path[64];
            char name[128];
            struct input_id id;
            snprintf(path, sizeof(path), "%s/event%d", INPUT_DIR_PATH, event_number);
            int fd = open_source(path, O_RDWR, name, sizeof(name), &id);
            if (fd < 0) {
                continue;
            }
            if (physical_only && id.bustype == BUS_BLUETOOTH) {
                close(fd);
                continue;
            }
            if (!is_auto_keyboard(fd, name)) {
                close(fd);
                continue;
            }
            (void)add_device(devices, count, fd, path, name, &id, true);
        }

        if (*count == 0) {
            continue;
        }

        // Companion pass: capture non-pointer key endpoints (e.g. Consumer Control)
        // sharing the exact bus/vendor/product of any primary keyboard on the
        // winning transport.
        struct input_id primary_ids[MAX_DEVICES];
        size_t primary_count = *count;
        for (size_t index = 0; index < primary_count; index++) {
            primary_ids[index] = devices[index].source_id;
        }
        for (int event_number = 0;
             event_number < EVENT_SCAN_LIMIT && *count < MAX_DEVICES; event_number++) {
            char path[64];
            char name[128];
            struct input_id id;
            snprintf(path, sizeof(path), "%s/event%d", INPUT_DIR_PATH, event_number);
            if (source_already_open(devices, *count, path)) {
                continue;
            }
            int fd = open_source(path, O_RDWR, name, sizeof(name), &id);
            if (fd < 0) {
                continue;
            }
            if (!is_companion_endpoint(fd, name, &id, primary_ids, primary_count)) {
                close(fd);
                continue;
            }
            (void)add_device(devices, count, fd, path, name, &id, false);
        }
    }
}

static char g_claimed[EVENT_SCAN_LIMIT][16];
static size_t g_claimed_count;

static void claim_source_path(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *name = slash == NULL ? path : slash + 1;
    for (size_t index = 0; index < g_claimed_count; index++) {
        if (strcmp(g_claimed[index], name) == 0) {
            return;
        }
    }
    if (g_claimed_count < EVENT_SCAN_LIMIT && strlen(name) < sizeof(g_claimed[0])) {
        snprintf(g_claimed[g_claimed_count++], sizeof(g_claimed[0]), "%s", name);
    }
}

static void find_claimed_keyboards(const Config *config, const InputSource *selected,
                                  size_t selected_count) {
    g_claimed_count = 0;
    for (size_t index = 0; index < selected_count; index++) {
        claim_source_path(selected[index].path);
    }
    if (!config->auto_select) {
        return;
    }

    // Reserve the whole family in auto mode: either transport (and its companion
    // key endpoints) may be taken after a replug, and other readers should keep
    // clear of all of them.
    struct input_id primary_ids[MAX_DEVICES];
    size_t primary_count = 0;
    for (int event_number = 0; event_number < EVENT_SCAN_LIMIT; event_number++) {
        char path[64];
        char name[128];
        struct input_id id;
        snprintf(path, sizeof(path), "%s/event%d", INPUT_DIR_PATH, event_number);
        int fd = open_source(path, O_RDONLY, name, sizeof(name), &id);
        if (fd >= 0) {
            if (is_auto_keyboard(fd, name)) {
                claim_source_path(path);
                if (primary_count < MAX_DEVICES && id.vendor != 0 && id.product != 0) {
                    primary_ids[primary_count++] = id;
                }
            }
            close(fd);
        }
    }
    if (primary_count == 0) {
        return;
    }
    for (int event_number = 0; event_number < EVENT_SCAN_LIMIT; event_number++) {
        char path[64];
        char name[128];
        struct input_id id;
        snprintf(path, sizeof(path), "%s/event%d", INPUT_DIR_PATH, event_number);
        int fd = open_source(path, O_RDONLY, name, sizeof(name), &id);
        if (fd >= 0) {
            if (is_companion_endpoint(fd, name, &id, primary_ids, primary_count)) {
                claim_source_path(path);
            }
            close(fd);
        }
    }
}

static int64_t monotonic_milliseconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int capture_key_events(unsigned int seconds, bool collect_all) {
    Config config;
    load_config(&config);
    InputSource selected[MAX_DEVICES];
    int sources[MAX_DEVICES];
    size_t source_count = resolve_selected_sources(&config, O_RDONLY, selected);
    for (size_t index = 0; index < source_count; index++) {
        sources[index] = selected[index].fd;
    }
    if (source_count == 0 && config.auto_select) {
        char open_paths[MAX_DEVICES][64];
        struct input_id primary_ids[MAX_DEVICES];
        size_t primary_count = 0;
        for (int event_number = 0; event_number < EVENT_SCAN_LIMIT && source_count < MAX_DEVICES;
             event_number++) {
            char path[64];
            char name[128];
            struct input_id id;
            snprintf(path, sizeof(path), "%s/event%d", INPUT_DIR_PATH, event_number);
            int fd = open_source(path, O_RDONLY, name, sizeof(name), &id);
            if (fd < 0) {
                continue;
            }
            if (!is_auto_keyboard(fd, name)) {
                close(fd);
                continue;
            }
            snprintf(open_paths[source_count], sizeof(open_paths[0]), "%s", path);
            if (primary_count < MAX_DEVICES && id.vendor != 0 && id.product != 0) {
                primary_ids[primary_count++] = id;
            }
            sources[source_count++] = fd;
        }
        for (int event_number = 0;
             primary_count > 0 && event_number < EVENT_SCAN_LIMIT && source_count < MAX_DEVICES;
             event_number++) {
            char path[64];
            char name[128];
            struct input_id id;
            snprintf(path, sizeof(path), "%s/event%d", INPUT_DIR_PATH, event_number);
            bool already = false;
            for (size_t index = 0; index < source_count; index++) {
                if (strcmp(open_paths[index], path) == 0) {
                    already = true;
                    break;
                }
            }
            if (already) {
                continue;
            }
            int fd = open_source(path, O_RDONLY, name, sizeof(name), &id);
            if (fd < 0) {
                continue;
            }
            if (!is_companion_endpoint(fd, name, &id, primary_ids, primary_count)) {
                close(fd);
                continue;
            }
            snprintf(open_paths[source_count], sizeof(open_paths[0]), "%s", path);
            sources[source_count++] = fd;
        }
    }
    if (source_count == 0) {
        fprintf(stderr, "fn-remap: no input nodes available for capture\n");
        return 1;
    }

    bool captured[KEY_MAX + 1] = {0};
    fprintf(stderr, "fn-remap: capture listening for %u seconds%s\n", seconds,
            collect_all ? " (collecting combinations)" : "");
    const int64_t deadline = monotonic_milliseconds() + (int64_t)seconds * 1000;
    struct pollfd fds[MAX_DEVICES];
    while (keep_running) {
        int64_t remaining = deadline - monotonic_milliseconds();
        if (remaining <= 0) {
            break;
        }
        nfds_t count = 0;
        for (size_t index = 0; index < source_count; index++) {
            fds[count++] = (struct pollfd){.fd = sources[index], .events = POLLIN};
        }
        int ready = poll(fds, count, remaining > INT_MAX ? INT_MAX : (int)remaining);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (ready == 0) {
            break;
        }
        for (size_t index = 0; index < source_count; index++) {
            if ((fds[index].revents & POLLIN) == 0) {
                continue;
            }
            struct input_event events[32];
            ssize_t bytes = read(sources[index], events, sizeof(events));
            if (bytes <= 0) {
                continue;
            }
            for (ssize_t event_index = 0;
                 event_index < bytes / (ssize_t)sizeof(struct input_event); event_index++) {
                const struct input_event *event = &events[event_index];
                if (event->type != EV_KEY || event->value != 1 ||
                    is_button_input_code(event->code)) {
                    continue;
                }
                if (event->code > KEY_MAX || captured[event->code]) {
                    continue;
                }
                captured[event->code] = true;
                const char *name = key_name_from_code(event->code);
                if (name != NULL) {
                    printf("%s\n", name);
                } else {
                    printf("CODE_%u\n", event->code);
                }
                fflush(stdout);
                if (!collect_all) {
                    goto capture_done;
                }
            }
        }
    }
capture_done:
    for (size_t index = 0; index < source_count; index++) {
        close(sources[index]);
    }
    return 0;
}

// ---- authoritative input occupancy snapshot ------------------------------
//
// Anland needs to know which physical nodes Gold holds right now, because those
// are the ones it must keep its hands off. The only honest source for that is
// this process: it is the thing that called EVIOCGRAB. So the daemon publishes
// what it actually holds, and keyboardctl refuses to answer when that
// publication is missing, stale or malformed. An unreadable Gold is not an idle
// Gold — the reader is told "unknown" rather than "nothing is taken".
//
// The file is replaced via a temp file and rename(), so a reader never sees a
// half-written line. Its mtime is the heartbeat: every poll tick refreshes it,
// so a snapshot whose mtime has stopped moving comes from a process that is no
// longer running, and is treated as unknown rather than believed.

static char g_status_instance[33];
static char g_status_boot_id[128];
static unsigned long long g_status_generation;
static struct timespec g_status_last_publish;
static bool g_status_has_published;

// The heartbeat is driven by elapsed time, never by "nothing happened". A busy
// keyboard keeps poll() returning events forever, and a retry backoff can sleep
// for thirty seconds; keying the refresh off either one would let a perfectly
// healthy daemon look dead exactly when it is working hardest.
static bool status_heartbeat_due(void) {
    if (!g_status_has_published) {
        return true;
    }
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return true;
    }
    time_t elapsed = now.tv_sec - g_status_last_publish.tv_sec;
    return elapsed >= INPUT_STATUS_HEARTBEAT_SECONDS;
}

static void status_read_boot_id(void) {
    g_status_boot_id[0] = '\0';
    FILE *file = fopen("/proc/sys/kernel/random/boot_id", "r");
    if (file != NULL) {
        if (fgets(g_status_boot_id, sizeof(g_status_boot_id), file) == NULL) {
            g_status_boot_id[0] = '\0';
        }
        fclose(file);
    }
    size_t length = strlen(g_status_boot_id);
    while (length > 0 &&
           (g_status_boot_id[length - 1] == '\n' || g_status_boot_id[length - 1] == '\r')) {
        g_status_boot_id[--length] = '\0';
    }
    if (length == 0) {
        snprintf(g_status_boot_id, sizeof(g_status_boot_id), "unknown");
    }
}

// One identity per worker process. The generation counter alone cannot tell two
// workers apart, because it starts over every time this process does.
static void status_init_identity(void) {
    status_read_boot_id();

    unsigned char raw[16];
    bool seeded = false;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t got = read(fd, raw, sizeof(raw));
        seeded = (got == (ssize_t)sizeof(raw));
        close(fd);
    }
    if (!seeded) {
        // Uniqueness only has to hold across restarts of one module, so pid and
        // clock are enough when urandom is somehow unavailable.
        struct timespec now;
        (void)clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t mix = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
        mix ^= (uint64_t)(unsigned int)getpid() << 32;
        memset(raw, 0, sizeof(raw));
        memcpy(raw, &mix, sizeof(mix));
    }

    static const char digits[] = "0123456789abcdef";
    for (size_t index = 0; index < sizeof(raw); index++) {
        g_status_instance[index * 2] = digits[raw[index] >> 4];
        g_status_instance[index * 2 + 1] = digits[raw[index] & 0x0f];
    }
    g_status_instance[sizeof(raw) * 2] = '\0';
}

// A worker may publish when the snapshot is absent or already its own. A
// snapshot belonging to a different worker is that worker's claim: a worker on
// its way out must not clear it, and a stale one must not overwrite it.
static bool status_publish_allowed(void) {
    FILE *file = fopen(INPUT_STATUS_PATH, "r");
    if (file == NULL) {
        return true;
    }
    char line[512];
    // Claimable unless the file positively identifies a different worker. A
    // truncated or empty file must not wedge a worker into never publishing.
    bool ours = true;
    if (fgets(line, sizeof(line), file) != NULL) {
        const char *field = strstr(line, "\tinstance=");
        if (field != NULL) {
            field += strlen("\tinstance=");
            const char *end = strchr(field, '\t');
            size_t length = (end == NULL) ? strlen(field) : (size_t)(end - field);
            ours = (length == strlen(g_status_instance)) &&
                   memcmp(field, g_status_instance, length) == 0;
        }
    }
    fclose(file);
    return ours;
}

static int status_compare_nodes(const void *left, const void *right) {
    return strcmp((const char *)left, (const char *)right);
}

// "/dev/input/event9" -> "event9". The node name, not the fd, is what Anland
// can act on.
static bool status_node_name(const DeviceContext *device, char *out, size_t out_size) {
    const char *base = strrchr(device->source_path, '/');
    base = (base == NULL) ? device->source_path : base + 1;
    size_t length = strlen(base);
    if (length == 0 || length >= out_size) {
        return false;
    }
    memcpy(out, base, length + 1);
    return true;
}

// Publishes the set this process currently holds under EVIOCGRAB. A device only
// reaches `devices` after its grab succeeded, and a closed device is skipped
// here, so the file can never claim a node this process does not hold.
static void status_publish(const DeviceContext *devices, size_t count) {

    char names[MAX_DEVICES][INPUT_STATUS_NODE_NAME];
    size_t node_count = 0;
    for (size_t index = 0; index < count && index < MAX_DEVICES; index++) {
        if (devices[index].source_fd < 0) {
            continue;
        }
        if (status_node_name(&devices[index], names[node_count], sizeof(names[0]))) {
            node_count++;
        }
    }
    qsort(names, node_count, sizeof(names[0]), status_compare_nodes);

    char nodes[INPUT_STATUS_NODE_NAME * MAX_DEVICES + MAX_DEVICES];
    size_t written = 0;
    if (node_count == 0) {
        // Verified empty is spelled as a dash; the reader rejects an empty list
        // spelled any other way.
        memcpy(nodes, "-", 1);
        written = 1;
    } else {
        for (size_t index = 0; index < node_count; index++) {
            int added = snprintf(nodes + written, sizeof(nodes) - written, "%s%s",
                                 index == 0 ? "" : ",", names[index]);
            if (added < 0 || (size_t)added >= sizeof(nodes) - written) {
                return;  // Cannot describe the truth, so publish nothing at all.
            }
            written += (size_t)added;
        }
    }
    nodes[written] = '\0';

    // The keyboards this daemon is responsible for, held or not. A reader that
    // only avoided the held ones would take the other transport of the same
    // keyboard the moment this daemon let go of it.
    char claimed[INPUT_STATUS_NODE_NAME * EVENT_SCAN_LIMIT];
    size_t claimed_written = 0;
    if (g_claimed_count == 0) {
        memcpy(claimed, "-", 1);
        claimed_written = 1;
    } else {
        char sorted[EVENT_SCAN_LIMIT][INPUT_STATUS_NODE_NAME];
        memcpy(sorted, g_claimed, sizeof(sorted));
        qsort(sorted, g_claimed_count, sizeof(sorted[0]), status_compare_nodes);
        for (size_t index = 0; index < g_claimed_count; index++) {
            int added = snprintf(claimed + claimed_written, sizeof(claimed) - claimed_written,
                                 "%s%s", index == 0 ? "" : ",", sorted[index]);
            if (added < 0 || (size_t)added >= sizeof(claimed) - claimed_written) {
                return;
            }
            claimed_written += (size_t)added;
        }
    }
    claimed[claimed_written] = '\0';

    g_status_generation++;

    char line[2048];
    int length = snprintf(line, sizeof(line),
                          "GOLDCTL1\tinput-status\tok\tcode=ready\tboot_id=%s"
                          "\tgeneration=%llu\tinstance=%s\tcount=%zu\tnodes=%s\tclaimed=%s\n",
                          g_status_boot_id, g_status_generation, g_status_instance, node_count,
                          nodes, claimed);
    if (length < 0 || (size_t)length >= sizeof(line)) {
        return;
    }

    int fd = open(INPUT_STATUS_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return;
    }
    ssize_t done = write(fd, line, (size_t)length);
    if (done != (ssize_t)length) {
        close(fd);
        (void)unlink(INPUT_STATUS_TMP);
        return;
    }
    (void)fsync(fd);
    close(fd);
    // rename() is the publication: a reader sees the old line or the new one.
    if (rename(INPUT_STATUS_TMP, INPUT_STATUS_PATH) != 0) {
        (void)unlink(INPUT_STATUS_TMP);
        return;
    }
    g_status_has_published = true;
    (void)clock_gettime(CLOCK_MONOTONIC, &g_status_last_publish);
}

// The departing worker's final word. This is the one publication that races
// with a successor, so it is the one that checks ownership first: a snapshot
// belonging to a different worker is that worker's claim, and clearing it on
// the way out would erase a live claim with a dead one. Normal publishing is
// unconditional on purpose — a worker that is running is the current truth,
// and gating it on ownership would let a leftover file silence its successor
// forever.
static void status_release(const DeviceContext *devices, size_t count) {
    if (status_publish_allowed()) {
        status_publish(devices, count);
    }
}

// Refreshes only when the heartbeat is due, so callers can run this every loop
// iteration without writing on every keystroke.
/*
 * Publishes what the latency window currently says, in the same snapshot
 * grammar the device status uses and written the same way -- temp file, then
 * rename -- so a reader sees one whole line or the previous one.
 *
 * Units are microseconds. A caller wanting milliseconds should divide rather
 * than have this round: the interesting end of the range is tens of
 * microseconds, and rounding here would throw most of it away.
 */
static void latency_publish(void) {
    unsigned int lowest = 0;
    unsigned int highest = 0;
    unsigned long long sum = 0;
    size_t count = g_latency.filled;
    for (size_t index = 0; index < count; index++) {
        unsigned int sample = g_latency.window[index];
        if (index == 0 || sample < lowest) {
            lowest = sample;
        }
        if (index == 0 || sample > highest) {
            highest = sample;
        }
        sum += sample;
    }

    char line[320];
    int length = snprintf(line, sizeof(line),
                          "GOLDCTL1\tlatency\tok\tcode=ready\tboot_id=%s\tinstance=%s"
                          "\tcount=%llu\twindow=%zu\tlast_us=%u\tmin_us=%u"
                          "\tavg_us=%llu\tmax_us=%u\n",
                          g_status_boot_id, g_status_instance, g_latency.total, count,
                          g_latency.last_us, lowest,
                          count == 0 ? 0ULL : sum / count, highest);
    if (length < 0 || (size_t)length >= sizeof(line)) {
        return;
    }

    int fd = open(LATENCY_STATUS_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return;
    }
    ssize_t done = write(fd, line, (size_t)length);
    if (done != (ssize_t)length) {
        close(fd);
        (void)unlink(LATENCY_STATUS_TMP);
        return;
    }
    (void)fsync(fd);
    close(fd);
    if (rename(LATENCY_STATUS_TMP, LATENCY_STATUS_PATH) != 0) {
        (void)unlink(LATENCY_STATUS_TMP);
    }
}

static void status_heartbeat(const DeviceContext *devices, size_t count) {
    if (status_heartbeat_due()) {
        status_publish(devices, count);
        // Same tick, same cadence: whoever reads one is reading a picture of
        // the same second.
        latency_publish();
    }
}

typedef enum {
    FORWARD_ERROR = -1,
    FORWARD_STOPPED = 0,
    FORWARD_HOTPLUG = 1,
} ForwardResult;

static int open_input_inotify(uint32_t mask) {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (inotify_add_watch(fd, INPUT_DIR_PATH, mask) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool is_event_node_name(const char *name) {
    if (strncmp(name, "event", 5) != 0 || !isdigit((unsigned char)name[5])) {
        return false;
    }
    for (const char *cursor = name + 6; *cursor != '\0'; cursor++) {
        if (!isdigit((unsigned char)*cursor)) {
            return false;
        }
    }
    return true;
}

static bool is_hotplug_event_relevant(const struct inotify_event *event, const Config *config,
                                      const DeviceContext *devices, size_t count,
                                      bool *claim_only, char *out_path, size_t out_path_size) {
    *claim_only = false;
    if (event->len == 0 || !is_event_node_name(event->name)) {
        return false;
    }
    int length = snprintf(out_path, out_path_size, "%s/%s", INPUT_DIR_PATH, event->name);
    if (length < 0 || (size_t)length >= out_path_size) {
        return false;
    }
    if ((event->mask & IN_DELETE) != 0) {
        // Only tear down forwarding if one of our own grabbed nodes disappeared.
        return count > 0 && source_already_open(devices, count, out_path);
    }
    if ((event->mask & IN_CREATE) == 0) {
        return false;
    }
    if (count > 0 && source_already_open(devices, count, out_path)) {
        return false;
    }

    char dev_name[128];
    struct input_id dev_id;
    int dev_fd = open_source(out_path, O_RDONLY, dev_name, sizeof(dev_name), &dev_id);
    if (dev_fd < 0) {
        return false;
    }

    bool relevant = false;
    if (config->selector_count > 0) {
        relevant = matches_any_selector(&dev_id, config) && has_key_events(dev_fd);
    } else if (config->auto_select) {
        if (is_auto_keyboard(dev_fd, dev_name)) {
            if (count > 0 && dev_id.bustype == BUS_BLUETOOTH &&
                source_is_transport_duplicate(devices, count, dev_name, &dev_id)) {
                // Physical transport is already held; add the standby Bluetooth
                // node to `claimed` without interrupting active typing.
                *claim_only = true;
            } else {
                relevant = true;
            }
        } else if (count > 0) {
            struct input_id primary_ids[MAX_DEVICES];
            for (size_t index = 0; index < count; index++) {
                primary_ids[index] = devices[index].source_id;
            }
            relevant = is_companion_endpoint(dev_fd, dev_name, &dev_id, primary_ids, count);
        }
    }
    close(dev_fd);
    return relevant;
}

static bool drain_inotify_hotplug(int inotify_fd, const Config *config,
                                  const DeviceContext *devices, size_t count) {
    _Alignas(struct inotify_event) char buffer[1024];
    bool relevant = false;
    bool claims_updated = false;
    for (;;) {
        ssize_t bytes_read = read(inotify_fd, buffer, sizeof(buffer));
        if (bytes_read <= 0) {
            if (bytes_read < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        size_t total = (size_t)bytes_read;
        size_t offset = 0;
        while (total - offset >= sizeof(struct inotify_event)) {
            const struct inotify_event *event = (const struct inotify_event *)(buffer + offset);
            size_t step = sizeof(struct inotify_event) + event->len;
            if (event->len > total - offset - sizeof(struct inotify_event)) {
                break;
            }
            bool claim_only = false;
            char path[64];
            if (is_hotplug_event_relevant(event, config, devices, count, &claim_only, path,
                                          sizeof(path))) {
                relevant = true;
            } else if (claim_only) {
                claim_source_path(path);
                claims_updated = true;
            }
            offset += step;
        }
    }
    if (claims_updated && !relevant && count > 0) {
        status_publish(devices, count);
    }
    return relevant;
}

// Waits while keeping the heartbeat alive. The daemon is still running and still
// holds exactly this set, and the snapshot has to keep saying so.
static void status_sleep(unsigned int seconds, const DeviceContext *devices, size_t count) {
    for (unsigned int elapsed = 0; elapsed < seconds && keep_running; elapsed++) {
        status_heartbeat(devices, count);
        sleep_seconds(1);
    }
}

// Waits up to `seconds` while keeping the 1s heartbeat alive, waking immediately
// if a relevant keyboard appears under INPUT_DIR_PATH.
static bool status_wait_for_hotplug(unsigned int seconds, const DeviceContext *devices,
                                    size_t count, const Config *config) {
    int inotify_fd = open_input_inotify(IN_CREATE);
    if (inotify_fd < 0) {
        status_sleep(seconds, devices, count);
        return false;
    }

    bool woke_by_hotplug = false;
    int64_t deadline = monotonic_milliseconds() + (int64_t)seconds * 1000;
    while (keep_running) {
        status_heartbeat(devices, count);
        int64_t remaining = deadline - monotonic_milliseconds();
        if (remaining <= 0) {
            break;
        }
        int timeout_ms = remaining > 1000 ? 1000 : (int)remaining;
        struct pollfd pfd = {.fd = inotify_fd, .events = POLLIN};
        int ready = poll(&pfd, 1, timeout_ms);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (ready > 0 && (pfd.revents & POLLIN) != 0) {
            if (drain_inotify_hotplug(inotify_fd, config, devices, count)) {
                woke_by_hotplug = true;
                break;
            }
        }
    }
    close(inotify_fd);
    return woke_by_hotplug;
}

static ForwardResult forward_devices(DeviceContext devices[MAX_DEVICES], size_t count,
                                     Config *config, unsigned int *retry_delay) {
    int inotify_fd = open_input_inotify(IN_CREATE | IN_DELETE);
    struct pollfd fds[MAX_DEVICES * 2 + 1];
    ForwardResult result = FORWARD_STOPPED;

    while (keep_running) {
        // Driven by elapsed time, never by "poll timed out": a keyboard that is
        // being typed on keeps poll() returning events forever, and the snapshot
        // still has to be refreshed every second or the reader would conclude
        // this process had died exactly when it was working hardest.
        if (status_heartbeat_due()) {
            status_heartbeat(devices, count);
            // Same tick, same reason: the request file has to be noticed within
            // about a second, and the devices stay grabbed while the rules are
            // swapped underneath them.
            if (profile_switch_pending()) {
                for (size_t index = 0; index < count; index++) {
                    if (release_all_keys(&devices[index]) < 0) {
                        result = FORWARD_ERROR;
                        goto cleanup;
                    }
                }
                char profile[PROFILE_NAME_MAX];
                resolve_active_profile(profile, sizeof(profile));
                load_config_profile(config, profile);
                snprintf(g_active_profile, sizeof(g_active_profile), "%s", profile);
                fprintf(stderr, "fn-remap: profile switched to '%s'\n", profile);
            }
        }
        nfds_t fd_count = 0;
        for (size_t index = 0; index < count; index++) {
            fds[fd_count++] = (struct pollfd){.fd = devices[index].source_fd, .events = POLLIN};
            fds[fd_count++] = (struct pollfd){.fd = devices[index].virtual_fd, .events = POLLIN};
        }
        int inotify_index = -1;
        if (inotify_fd >= 0) {
            inotify_index = (int)fd_count;
            fds[fd_count++] = (struct pollfd){.fd = inotify_fd, .events = POLLIN};
        }

        int ready = poll(fds, fd_count, 1000);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            result = FORWARD_ERROR;
            goto cleanup;
        }
        for (size_t index = 0; index < count; index++) {
            struct pollfd *source = &fds[index * 2];
            struct pollfd *virtual = &fds[index * 2 + 1];
            if (source->revents & (POLLERR | POLLHUP | POLLNVAL) ||
                virtual->revents & (POLLERR | POLLHUP | POLLNVAL)) {
                result = FORWARD_ERROR;
                goto cleanup;
            }
        }
        // Drain real input/output events before handling hotplug so keys that
        // arrived in the same poll wakeup are never dropped.
        for (size_t index = 0; index < count; index++) {
            struct pollfd *source = &fds[index * 2];
            if ((source->revents & POLLIN) && handle_source(&devices[index], config) < 0) {
                result = FORWARD_ERROR;
                goto cleanup;
            }
            if (source->revents & POLLIN) {
                // A real input event means this device has recovered; the next failure can
                // use the short retry instead of inheriting an earlier disconnect backoff.
                *retry_delay = RETRY_DELAY_INITIAL_SECONDS;
            }
        }
        for (size_t index = 0; index < count; index++) {
            struct pollfd *virtual = &fds[index * 2 + 1];
            if ((virtual->revents & POLLIN) && handle_virtual_output(&devices[index]) < 0) {
                result = FORWARD_ERROR;
                goto cleanup;
            }
        }

        if (inotify_index >= 0 && (fds[inotify_index].revents & POLLIN) != 0) {
            if (drain_inotify_hotplug(inotify_fd, config, devices, count)) {
                for (size_t index = 0; index < count; index++) {
                    (void)release_all_keys(&devices[index]);
                }
                fprintf(stderr, "fn-remap: input device hotplug detected via inotify\n");
                result = FORWARD_HOTPLUG;
                goto cleanup;
            }
        }
    }
    result = FORWARD_STOPPED;

cleanup:
    if (inotify_fd >= 0) {
        close(inotify_fd);
    }
    return result;
}

int main(int argc, char **argv) {
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    signal(SIGHUP, stop);
    signal(SIGCHLD, SIG_IGN);
    improve_scheduling_latency();
    status_init_identity();

    if (argc >= 2 && strcmp(argv[1], "--capture") == 0) {
        unsigned long seconds = 5;
        bool collect_all = false;
        if (argc >= 3) {
            char *end = NULL;
            seconds = strtoul(argv[2], &end, 10);
            if (end == argv[2] || *end != '\0' || seconds == 0 || seconds > 30) {
                fprintf(stderr, "usage: fn-remap --capture [seconds 1-30]\n");
                return 2;
            }
        }
        if (argc >= 4) {
            if (strcmp(argv[3], "--all") != 0 || argc != 4) {
                fprintf(stderr, "usage: fn-remap --capture [seconds 1-30] [--all]\n");
                return 2;
            }
            collect_all = true;
        }
        return capture_key_events((unsigned int)seconds, collect_all);
    }

    unsigned int retry_delay = RETRY_DELAY_INITIAL_SECONDS;
    while (keep_running) {
        Config config;
        load_config(&config);
        // Before anything is grabbed: this is what the snapshot claims, so it
        // has to reflect the devices present and the current selection now,
        // not the ones from last cycle.
        InputSource selected[MAX_DEVICES];
        size_t selected_count = resolve_selected_sources(&config, O_RDWR, selected);
        find_claimed_keyboards(&config, selected, selected_count);
        DeviceContext devices[MAX_DEVICES];
        memset(devices, 0, sizeof(devices));
        for (size_t index = 0; index < MAX_DEVICES; index++) {
            devices[index].source_fd = -1;
            devices[index].virtual_fd = -1;
        }

        size_t count = 0;
        for (size_t index = 0; index < selected_count; index++) {
            const InputSource *source = &selected[index];
            (void)add_device(devices, &count, source->fd, source->path, source->name,
                             &source->id, false);
        }
        if (count == 0 && config.auto_select) {
            find_default_device(devices, &count);
        }
        if (count == 0) {
            fprintf(stderr, "fn-remap: no selected keyboard is available; waiting up to %u seconds\n",
                    retry_delay);
            // Alive and holding nothing. Saying so is what separates "verified
            // empty" from "no snapshot at all" for the reader, and waiting via
            // inotify keeps the 1s heartbeat going while waking immediately if a
            // matching keyboard appears.
            if (status_wait_for_hotplug(retry_delay, devices, 0, &config)) {
                fprintf(stderr, "fn-remap: input device hotplug detected while waiting\n");
                retry_delay = RETRY_DELAY_INITIAL_SECONDS;
            } else {
                retry_delay = next_retry_delay(retry_delay);
            }
            continue;
        }

        fprintf(stderr, "fn-remap: active on %zu keyboard(s), %zu rule(s)\n", count,
                config.rule_count);
        status_publish(devices, count);
        int64_t started_ms = monotonic_milliseconds();
        ForwardResult forward_result = forward_devices(devices, count, &config, &retry_delay);
        for (size_t index = 0; index < count; index++) {
            close_device(&devices[index]);
        }
        // The grabs are gone. Say so now, rather than leaving the previous claim
        // standing through any retry wait.
        status_release(devices, 0);
        if (!keep_running) {
            break;
        }
        int64_t ran_ms = monotonic_milliseconds() - started_ms;
        if (forward_result == FORWARD_HOTPLUG && ran_ms >= 200) {
            retry_delay = RETRY_DELAY_INITIAL_SECONDS;
            continue;
        }
        if (forward_result == FORWARD_ERROR && ran_ms >= 1000) {
            fprintf(stderr, "fn-remap: input device disconnected, rescanning immediately\n");
            retry_delay = RETRY_DELAY_INITIAL_SECONDS;
            continue;
        }
        fprintf(stderr, "fn-remap: input device changed, retrying in %u seconds\n", retry_delay);
        if (status_wait_for_hotplug(retry_delay, devices, 0, &config)) {
            retry_delay = RETRY_DELAY_INITIAL_SECONDS;
        } else {
            retry_delay = next_retry_delay(retry_delay);
        }
    }
    // Shutting down cleanly: every grab is already released, so publish the
    // empty set with a fresh timestamp instead of leaving a stale claim behind
    // for the reader to age out.
    status_release(NULL, 0);
    return 0;
}
