/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * mojito-input-mux: Kernel evdev multiplexer for Lenovo Legion Y900 13 (mojito)
 * Plan D2: Grabs target HID/stylus/trackpad devices ONLY while Android ('A')
 * controller enables grab, forwards normalized events to kwin_wayland_mojito ('K'),
 * intercepts OS-switch / lock / toolbar hotkeys, and passes F20/Vol/Bright/Media
 * keys cleanly to Android via /dev/uinput Mojito-Hotkey-Passthrough.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "android_pointer.h"
#include "../kwin_hwc/mojito_hwc_protocol.h"
#include "../kwin_hwc/mojito_unix_listener.h"

namespace {

constexpr const char* kDefaultSockPath = mojito_hwc::kInputSocketPath;
constexpr const char* kDefaultWakeSockPath = mojito_hwc::kWakeSocketPath;
constexpr const char* kFallbackWakeSockPath = "/tmp/mojito_hwc/wake.sock";
constexpr const char* kInputDir = "/dev/input";
constexpr const char* kPassthroughName = "Mojito-Hotkey-Passthrough";
constexpr size_t kMaxClientKTxBytes = 262144;

constexpr uint32_t kShwcInputMagic = 0x53494E50u; // 'SINP'
constexpr uint32_t kKmuxMagic = 0x534B544Du;      // 'SKTM' (KWin -> mojito-input-mux)
constexpr uint16_t kInputFlagTouchpad = 0x0010u;
// A compositor action, not a physical key. Never reinterpret an external F-key.
constexpr uint16_t kInputFlagPogoAction = 0x0020u;
constexpr uint16_t kInputFlagPanelPixels = 0x0040u;
constexpr uint16_t kInputFlagScrollInverted = 0x0080u;
constexpr uint16_t kKmuxFlagHasTapAndDrag = 0x0001u;
constexpr uint16_t kKmuxFlagHasDisplayMode = 0x0002u;
constexpr uint16_t kKmuxFlagExternalDisplay = 0x0004u;

enum ShwcKmuxType : uint16_t {
    SHWC_KMUX_SET_LEDS = 1,
    SHWC_KMUX_SET_INPUT_CONFIG = 2,
};

struct ShwcKmuxPacket {
    uint32_t magic;
    uint16_t type;
    uint16_t flags;
    uint32_t led_mask;
    float mouse_speed;
    float touchpad_speed;
    float mouse_scroll_factor;
    float touchpad_scroll_factor;
    uint8_t mouse_accel_adaptive;
    uint8_t mouse_natural_scroll;
    uint8_t mouse_left_handed;
    uint8_t mouse_enabled;
    uint8_t touchpad_enabled;
    uint8_t touchpad_accel_adaptive;
    uint8_t touchpad_natural_scroll;
    uint8_t touchpad_tap_to_click;
    uint8_t touchpad_right_click_zone;
    uint8_t touchpad_two_finger_scroll;
    uint8_t touchpad_left_handed;
    uint8_t touchpad_tap_and_drag;
    uint8_t reserved[8];
};
static_assert(sizeof(ShwcKmuxPacket) == 48, "ShwcKmuxPacket must be 48 bytes");

struct MuxInputConfig {
    float mouse_speed = 0.0f;
    float touchpad_speed = 0.0f;
    float mouse_scroll_factor = 1.0f;
    float touchpad_scroll_factor = 1.0f;
    bool mouse_accel_adaptive = true;
    bool mouse_natural_scroll = false;
    bool mouse_left_handed = false;
    bool mouse_enabled = true;
    bool touchpad_enabled = true;
    bool touchpad_accel_adaptive = true;
    bool touchpad_natural_scroll = false;
    bool touchpad_tap_to_click = true;
    bool touchpad_right_click_zone = true;
    bool touchpad_two_finger_scroll = true;
    bool touchpad_left_handed = false;
    bool touchpad_tap_and_drag = true;
};

enum ShwcInputType : uint16_t {
    SHWC_INPUT_KEY = 1,
    SHWC_INPUT_REL_MOTION = 2,
    SHWC_INPUT_POINTER_BTN = 3,
    SHWC_INPUT_SCROLL = 4,
    SHWC_INPUT_TABLET_TOOL = 5,
    SHWC_INPUT_ABS_MOTION = 6,
};

constexpr uint16_t kTabletFlagInProximity = 0x0001u;
constexpr uint16_t kTabletFlagTipDown = 0x0002u;
constexpr uint16_t kTabletFlagBtn1 = 0x0004u;
constexpr uint16_t kTabletFlagBtn2 = 0x0008u;

constexpr uint32_t kScrollAxisVertical = 0;
constexpr uint32_t kScrollAxisHorizontal = 1;
constexpr uint16_t kScrollSourceWheel = 0;
constexpr uint16_t kScrollSourceFinger = 1;
constexpr uint16_t kTouchpadScrollFlags = kInputFlagTouchpad | kScrollSourceFinger;

enum HotkeyId : uint32_t {
    HOTKEY_OS_SWITCH_TO_ANDROID = 1,
    HOTKEY_TOGGLE_KEY_LOCK = 2,
    HOTKEY_TOGGLE_TOOLBAR = 3,
};

struct ShwcInputPacket {
    uint32_t magic;
    uint16_t type;
    uint16_t flags;
    uint32_t code;
    int32_t value;
    float x;
    float y;
    float pressure;
    float tilt_x;
    float tilt_y;
    uint64_t time_usec;
};
static_assert(sizeof(ShwcInputPacket) == 48, "ShwcInputPacket must be 48 bytes");

struct MuxControlMsg {
    uint8_t grab_enable;
    uint8_t fn_lock;
    uint8_t panel_rotation; // Surface.ROTATION_* + 1, zero keeps the legacy mapping.
    uint8_t density_div_4; // 0 = legacy (320 dpi). Only mice use Android density.
};
static_assert(sizeof(MuxControlMsg) == 4, "MuxControlMsg must be 4 bytes");

struct MuxHotkeyEvent {
    uint32_t hotkey_id;
};
static_assert(sizeof(MuxHotkeyEvent) == 4, "MuxHotkeyEvent must be 4 bytes");

enum DeviceRole {
    ROLE_NONE = 0,
    ROLE_KEYBOARD,
    ROLE_MOUSE,
    ROLE_TOUCHPAD,
    ROLE_CONSUMER,
    ROLE_STYLUS,
    ROLE_GENERIC_HID,
    ROLE_VOLUME_KEYS,
};

#ifndef BITS_PER_LONG
#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#endif
#define NLONGS(x) (((x) + BITS_PER_LONG - 1) / BITS_PER_LONG)

inline bool test_bit(const unsigned long* bits, unsigned int bit) {
    return (bits[bit / BITS_PER_LONG] & (1UL << (bit % BITS_PER_LONG))) != 0;
}

inline uint64_t monotonic_usec() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
           static_cast<uint64_t>(ts.tv_nsec / 1000L);
}

inline uint64_t monotonic_msec() {
    return monotonic_usec() / 1000ULL;
}

inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// Strict NEVER-GRAB filter checked by EVIOCGNAME and EVIOCGID before anything else.
// NOTE: pmic_pwrkey* (KEY_POWER / bark) is ALWAYS never-grabbed. gpio-keys and pmic_resin
// are ONLY eligible for ROLE_VOLUME_KEYS if capability verification proves they expose
// EXCLUSIVELY volume keys (zero KEY_POWER, zero EV_SW/EV_REL/EV_ABS).
bool is_never_grab_device(const char* name, uint16_t bustype, uint16_t vendor, uint16_t product) {
    (void)bustype;
    if (!name || name[0] == '\0') {
        return true;
    }
    if (strncmp(name, "pmic_pwrkey", 11) == 0) return true;
    if (strcmp(name, "qcom-hv-haptics") == 0) return true;
    if (strcmp(name, "xiaomi-hall") == 0) return true;
    if (strcmp(name, "NVTCapacitiveTouchScreen") == 0) return true;
    if (strcmp(name, "xiaomi keyboard WakeUp") == 0) return true;
    if (strncmp(name, "sun-qrd-sku2-snd-card", 21) == 0) return true;
    if (strncmp(name, "kalama-mtp-snd-card", 19) == 0) return true;
    if (strstr(name, "-snd-card") != nullptr) return true;
    if (strcmp(name, "uinput-fpc") == 0) return true;
    if (strcmp(name, "uinput-folio") == 0) return true;
    if (strcmp(name, kPassthroughName) == 0) return true;

    // Additional ID guards for known internal non-HID devices
    if (vendor == 0x0827 && product == 0x0094) return true; // xiaomi keyboard WakeUp
    if (vendor == 0x0666 && product == 0x0888) return true; // uinput-fpc
    return false;
}

bool is_strict_volume_only_buttons(
    const char* name,
    const unsigned long* ev_bits,
    const unsigned long* key_bits) {
    if (!name || (strcmp(name, "gpio-keys") != 0 && strcmp(name, "pmic_resin") != 0)) {
        return false;
    }
    if (!test_bit(ev_bits, EV_KEY) || test_bit(ev_bits, EV_REL) ||
        test_bit(ev_bits, EV_ABS) || test_bit(ev_bits, EV_SW)) {
        return false;
    }
    bool has_vol_key = false;
    for (unsigned int k = 0; k < KEY_CNT; ++k) {
        if (!test_bit(key_bits, k)) continue;
        if (k == KEY_VOLUMEUP || k == KEY_VOLUMEDOWN) {
            has_vol_key = true;
        } else if (k == KEY_MUTE) {
            continue;
        } else {
            // Any non-volume key (e.g. KEY_POWER, KEY_HOME) strictly disqualifies grabbing!
            return false;
        }
    }
    return has_vol_key;
}

static bool contains_ascii_icase(const char* hay, const char* needle) {
    if (!hay || !needle || !*needle) return false;
    const size_t nlen = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i]) {
            char a = p[i];
            char b = needle[i];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
            if (a != b) break;
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

// Wireless gaming mouse dongles (e.g. Compx 8k NANO dongle-L) often expose a
// virtual macro keyboard interface advertising EV_LED (Caps/Num/Scroll) despite
// having no physical lock LEDs. Sending USB SET_REPORT URBs to such dongles can
// stall their 2.4 GHz radio link.
static bool is_mouse_dongle_virtual_kbd(const char* name) {
    if (!name || !*name) return false;
    if (!contains_ascii_icase(name, "mouse")) return false;
    if (contains_ascii_icase(name, "keyboard") ||
        contains_ascii_icase(name, "kbd") ||
        contains_ascii_icase(name, "keypad")) {
        return false;
    }
    return true;
}

DeviceRole classify_device_caps(
    const char* name,
    const struct input_id& id,
    const unsigned long* ev_bits,
    const unsigned long* key_bits,
    const unsigned long* rel_bits,
    const unsigned long* abs_bits,
    const unsigned long* prop_bits,
    bool* out_is_pogo_kbd,
    bool* out_is_apple_hid = nullptr,
    bool* out_remap_back_to_esc = nullptr) {
    *out_is_pogo_kbd = false;
    if (out_is_apple_hid) *out_is_apple_hid = false;
    if (out_remap_back_to_esc) *out_remap_back_to_esc = false;

    if (is_never_grab_device(name, id.bustype, id.vendor, id.product)) {
        return ROLE_NONE;
    }

    if (strcmp(name, "gpio-keys") == 0 || strcmp(name, "pmic_resin") == 0) {
        return is_strict_volume_only_buttons(name, ev_bits, key_bits) ? ROLE_VOLUME_KEYS : ROLE_NONE;
    }

    if (strcmp(name, "NVTCapacitivePen") == 0) {
        return ROLE_STYLUS;
    }
    // Lenovo Legion Y900 13 Pogo Keyboard + Touchpad (VID 0x17EF, PID 0x62DA)
    if (id.vendor == 0x17ef && id.product == 0x62da) {
        const bool pogo_has_abs = test_bit(ev_bits, EV_ABS) &&
            ((test_bit(abs_bits, ABS_MT_POSITION_X) && test_bit(abs_bits, ABS_MT_POSITION_Y)) ||
             (test_bit(abs_bits, ABS_X) && test_bit(abs_bits, ABS_Y)));
        const bool pogo_has_alpha = test_bit(ev_bits, EV_KEY) &&
            (test_bit(key_bits, KEY_A) || test_bit(key_bits, KEY_ENTER) || test_bit(key_bits, KEY_SPACE));
        if (pogo_has_abs && (test_bit(prop_bits, INPUT_PROP_POINTER) || test_bit(key_bits, BTN_TOOL_FINGER))) {
            return ROLE_TOUCHPAD;
        }
        if (pogo_has_alpha) {
            *out_is_pogo_kbd = true;
            if (out_remap_back_to_esc) *out_remap_back_to_esc = true;
            return ROLE_KEYBOARD;
        }
        if (test_bit(ev_bits, EV_REL) && (test_bit(rel_bits, REL_X) || test_bit(rel_bits, REL_Y))) {
            return ROLE_MOUSE;
        }
        if (test_bit(ev_bits, EV_KEY)) {
            if (out_remap_back_to_esc) *out_remap_back_to_esc = true;
            return ROLE_CONSUMER;
        }
        return ROLE_NONE;
    }
    // Lenovo Tab Pen Pro 2 Bluetooth HID companion (VID 0x17EF, PID 0x622E)
    if (id.vendor == 0x17ef && id.product == 0x622e) {
        return ROLE_CONSUMER;
    }

    const bool is_verify = (strncmp(name, "VerifyHID", 9) == 0);
    const bool is_ext_bus = (id.bustype == BUS_USB || id.bustype == BUS_BLUETOOTH);
    if (!is_verify && !is_ext_bus) {
        return ROLE_NONE;
    }

    const bool has_ev_key = test_bit(ev_bits, EV_KEY);
    const bool has_ev_rel = test_bit(ev_bits, EV_REL);
    const bool has_ev_abs = test_bit(ev_bits, EV_ABS);
    const bool prop_direct = test_bit(prop_bits, INPUT_PROP_DIRECT);
    const bool prop_pointer = test_bit(prop_bits, INPUT_PROP_POINTER);

    const bool has_pen_tool =
        has_ev_key && (test_bit(key_bits, BTN_DIGI) || test_bit(key_bits, BTN_TOOL_PEN));
    if (prop_direct && !has_pen_tool) {
        // Never grab external direct touchscreens.
        return ROLE_NONE;
    }

    if (has_ev_abs &&
        ((test_bit(abs_bits, ABS_MT_POSITION_X) && test_bit(abs_bits, ABS_MT_POSITION_Y)) ||
         (test_bit(abs_bits, ABS_X) && test_bit(abs_bits, ABS_Y)))) {
        if (has_pen_tool) {
            return ROLE_STYLUS;
        }
        if (prop_pointer || (has_ev_key && test_bit(key_bits, BTN_TOOL_FINGER))) {
            return ROLE_TOUCHPAD;
        }
    }

    if (has_ev_rel || has_ev_key) {
        const bool has_alpha_kbd_keys = has_ev_key &&
            (test_bit(key_bits, KEY_A) || test_bit(key_bits, KEY_ENTER) ||
             test_bit(key_bits, KEY_ESC) || test_bit(key_bits, KEY_SPACE) ||
             test_bit(key_bits, KEY_LEFTCTRL));
        if (id.vendor == 0x05ac && out_is_apple_hid) {
            *out_is_apple_hid = true;
        }
        if (has_alpha_kbd_keys && out_remap_back_to_esc) {
            *out_remap_back_to_esc = true;
        }
        if (is_verify) {
            return ROLE_GENERIC_HID;
        }
        // Standalone REL_HWHEEL (AC Pan) appears on USB Consumer Control nodes;
        // require real pointer axes (REL_X/REL_Y/REL_WHEEL) or mouse buttons.
        bool has_rel_pointer = has_ev_rel &&
            (test_bit(rel_bits, REL_X) || test_bit(rel_bits, REL_Y) ||
             test_bit(rel_bits, REL_WHEEL));
        bool has_mouse_btn = has_ev_key &&
            (test_bit(key_bits, BTN_LEFT) || test_bit(key_bits, BTN_RIGHT) ||
             test_bit(key_bits, BTN_MIDDLE));
        // Never hijack USB/BT system-control HIDs (KEY_POWER/SLEEP/WAKEUP) or
        // consumer/audio-control HIDs (USB-C dock DACs, headsets, Compx/T88
        // consumer interfaces advertising KEY_VOLUMEUP without real keyboard
        // modifiers). Real keyboards with media keys expose modifier keys.
        const bool has_kbd_modifiers = has_ev_key &&
            (test_bit(key_bits, KEY_LEFTCTRL) || test_bit(key_bits, KEY_RIGHTCTRL) ||
             test_bit(key_bits, KEY_LEFTSHIFT) || test_bit(key_bits, KEY_RIGHTSHIFT) ||
             test_bit(key_bits, KEY_LEFTALT) || test_bit(key_bits, KEY_RIGHTALT));
        if (!has_rel_pointer && !has_mouse_btn) {
            if (has_ev_key && test_bit(key_bits, KEY_POWER) && !has_alpha_kbd_keys) {
                return ROLE_NONE;
            }
            if (has_ev_key && test_bit(key_bits, KEY_VOLUMEUP) && !has_kbd_modifiers) {
                return ROLE_NONE;
            }
        }
        bool has_kbd_keys = has_alpha_kbd_keys;
        if (has_rel_pointer || has_mouse_btn || has_kbd_keys) {
            return ROLE_GENERIC_HID;
        }
    }

    return ROLE_NONE;
}

constexpr int kMaxSlots = 10;

struct TouchSlot {
    bool active = false;
    bool is_palm = false;
    int32_t tracking_id = -1;
    int32_t x = 0;
    int32_t y = 0;
    int32_t prev_x = 0;
    int32_t prev_y = 0;
    bool has_prev = false;
    int32_t anchor_x = 0;
    int32_t anchor_y = 0;
};

struct TouchpadState {
    int32_t x_min = 0;
    int32_t x_max = 3047;
    int32_t y_min = 0;
    int32_t y_max = 2031;
    int32_t x_res = 0;
    int32_t y_res = 0;
    bool has_mt = false;
    bool is_buttonpad = false;
    int cur_slot = 0;
    TouchSlot slots[kMaxSlots];

    // Tap & gesture state
    int prev_active_count = 0;
    bool tap_candidate = false;
    int tap_max_fingers = 0;
    uint64_t tap_start_usec = 0;
    bool tap_btn_pending_release = false;
    uint32_t tap_btn_code = BTN_LEFT;
    uint64_t tap_release_deadline_us = 0;
    bool tap_drag_active = false;
    bool two_finger_scroll = false;
    bool scroll_sent_v = false;
    bool scroll_sent_h = false;
    int scroll_axis_lock = 0; // 0=free, 1=vertical, 2=horizontal
    float scroll_opp_accum = 0.0f;
    bool physical_btn_down = false;
    uint32_t physical_btn_mask = 0;
    uint32_t physical_btn_code = BTN_LEFT;
    bool pending_phys_click_valid = false;
    bool pending_phys_click_down = false;
    uint64_t phys_click_down_usec = 0;
    float phys_click_anchor_x = 0.0f;
    float phys_click_anchor_y = 0.0f;
    uint64_t last_motion_usec = 0;
    mojito::pointer::TouchpadVelocity velocity;
    float scroll_accum_v = 0.0f;
    float scroll_accum_h = 0.0f;
    float pending_scroll_v = 0.0f;
    float pending_scroll_h = 0.0f;
    uint64_t pending_scroll_ts = 0;
    float pending_rel_x = 0.0f;
    float pending_rel_y = 0.0f;
    uint64_t pending_rel_ts = 0;

    // Single-touch fallback if a touchpad lacks ABS_MT_SLOT
    bool st_touch_down = false;
    int32_t st_x = 0;
    int32_t st_y = 0;
    bool dirty = false;
};

struct StylusState {
    int32_t x_min = 0;
    int32_t x_max = 25600;
    int32_t y_min = 0;
    int32_t y_max = 38400;
    int32_t p_min = 0;
    int32_t p_max = 8191;
    bool panel_mounted = false;
    uint8_t default_rotation = 0;
    float last_x = 0;
    float last_y = 0;

    int32_t raw_x = 0;
    int32_t raw_y = 0;
    int32_t raw_pressure = 0;
    int32_t raw_tilt_x = 0;
    int32_t raw_tilt_y = 0;
    bool tool_pen = false;
    bool tip_down = false;
    bool btn1_down = false;
    bool btn2_down = false;
    bool last_in_proximity = false;
    bool dirty = false;
};

struct RelAccumulator {
    int64_t dx = 0;
    int64_t dy = 0;
    float pixels_x = 0;
    float pixels_y = 0;
    uint64_t time_us = 0;
    int32_t wheel_v = 0;
    int32_t wheel_hi_v = 0;
    int32_t wheel_h = 0;
    int32_t wheel_hi_h = 0;
    bool has_hi_v = false;
    bool has_hi_h = false;
};

struct InputDev {
    int fd = -1;
    std::string path;
    std::string name;
    struct input_id id {};
    DeviceRole role = ROLE_NONE;
    bool is_pogo_kbd = false;
    bool is_apple_hid = false;
    bool remap_back_to_esc = false;
    bool has_mono_clock = false;
    bool has_leds = false;
    // Android retains its own lock state across EVIOCGRAB. Restore the lights
    // it last owned, even when Linux never toggled a lock key.
    int host_led_mask = -1;
    int last_written_led_mask = -1;
    uint32_t led_write_count = 0;
    uint32_t epoll_events = 0;
    uint64_t last_mouse_flush_us = 0;
    uint32_t last_msc_scan = 0;
    uint32_t unknown_key_code = 0;
    mojito::pointer::MouseVelocity mouse_velocity;
    float wheel_remainder_v = 0;
    float wheel_remainder_h = 0;
    uint32_t btn_mapped_code[KEY_CNT] {};
    bool sync_lost = false;
    bool grabbed = false;
    bool pending_grab = false;
    uint64_t pending_grab_deadline_ms = 0;
    uint64_t grab_mono_usec = 0;
    bool pending_grab_wait_keys[KEY_CNT] {};
    int pending_grab_wait_count = 0;

    bool phys_key_down[KEY_CNT] {};
    bool sent_raw_down[KEY_CNT] {};
    uint16_t translated_key_down[KEY_CNT] {};
    uint16_t sent_key_refs[KEY_CNT] {};
    bool swallowed_key_down[KEY_CNT] {};
    bool passthrough_key_down[KEY_CNT] {};
    bool btn_down[KEY_CNT] {};

    RelAccumulator rel {};
    TouchpadState tp {};
    StylusState stylus {};
};

enum FdKind {
    FD_LISTEN = 1,
    FD_INOTIFY = 2,
    FD_SIGNAL_EFD = 3,
    FD_CLIENT_UNAUTH = 4,
    FD_CLIENT_A = 5,
    FD_CLIENT_K = 6,
    FD_EVDEV = 7,
    FD_SYSCTRL = 8,
    FD_TAP_TIMER = 9,
    FD_MOTION_TIMER = 10,
};

// High-polling-rate mouse (1-8 kHz) motion coalescing window (2 ms = 500 Hz max IPC rate,
// well below 120/144 Hz frame period; flushed immediately before any key/button/wheel event).
static constexpr uint64_t kMouseMotionCoalesceUs = 2000ULL;
static constexpr int kMaxEvdevReadsPerTurn = 16;

struct ScopedSyntheticRelease {
    bool& flag;
    bool prev;
    explicit ScopedSyntheticRelease(bool& f) : flag(f), prev(f) {
        flag = true;
    }
    ~ScopedSyntheticRelease() {
        flag = prev;
    }
};

struct EpollTag {
    FdKind kind;
    int fd;
    bool alive;
};

static volatile sig_atomic_t g_stop = 0;
static int g_signal_efd = -1;

void signal_handler(int sig) {
    (void)sig;
    g_stop = 1;
    if (g_signal_efd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(g_signal_efd, &one, sizeof(one));
        (void)r;
    }
}

bool is_passthrough_key(DeviceRole role, uint32_t code) {
    switch (code) {
        case KEY_F16:
        case KEY_F17:
        case KEY_F20:
        case KEY_F21:
        case KEY_MICMUTE:
        case KEY_KBDILLUMTOGGLE:
        case KEY_KBDILLUMDOWN:
        case KEY_KBDILLUMUP:
            return true;
        case KEY_NEXTSONG:
        case KEY_PLAYPAUSE:
        case KEY_PREVIOUSSONG:
        case KEY_STOPCD:
        case KEY_RECORD:
        case KEY_REWIND:
        case KEY_PLAY:
        case KEY_PAUSE:
        case KEY_PLAYCD:
        case KEY_PAUSECD:
        case KEY_FASTFORWARD:
        case KEY_STOP:
        case KEY_MEDIA:
            return role == ROLE_CONSUMER || role == ROLE_GENERIC_HID;
        default:
            return false;
    }
}

bool is_pointer_button(uint32_t code) {
    return code >= BTN_MOUSE && code <= BTN_TASK;
}

bool is_modifier_key(uint32_t code) {
    switch (code) {
        case KEY_LEFTCTRL:
        case KEY_RIGHTCTRL:
        case KEY_LEFTALT:
        case KEY_RIGHTALT:
        case KEY_LEFTMETA:
        case KEY_RIGHTMETA:
        case KEY_LEFTSHIFT:
        case KEY_RIGHTSHIFT:
            return true;
        default:
            return false;
    }
}

void write_sysfs_param_if_needed(const char* path, char expected_char) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char cur[16] {};
    ssize_t n = read(fd, cur, sizeof(cur) - 1);
    close(fd);
    if (n > 0 && cur[0] == expected_char) {
        return;
    }
    int wfd = open(path, O_WRONLY | O_CLOEXEC);
    if (wfd < 0) return;
    char val[2] = {expected_char, '\n'};
    ssize_t r = write(wfd, val, sizeof(val));
    (void)r;
    close(wfd);
}

// Many wireless mechanical keyboards (e.g. T88-2.4G) spoof Apple USB VID:PID 05ac:024f,
// causing kernel hid_apple to default to fnmode=1 (F1..F12 emit media keys) & iso_layout=1.
// Setting fnmode=2 makes F1..F12 emit real F-keys by default (Fn+F1..F12 emit media keys)
// and iso_layout=0 prevents grave/tilde swapping.
void tune_hid_apple_params() {
    write_sysfs_param_if_needed("/sys/module/hid_apple/parameters/fnmode", '2');
    write_sysfs_param_if_needed("/sys/module/hid_apple/parameters/iso_layout", '0');
}

// T88 wireless/BT keyboards (e.g. T88-2.4G, 05ac:024f) emit Consumer 0x0c/0x0183 (KEY_CONFIG)
// and 0x0c/0x0192 (KEY_CALC) on Fn+F1/Fn+F2 without asserting Apple Fn byte (0x00ff0003).
// Remap those two scancodes via EVIOCSKEYCODE_V2 to KEY_BRIGHTNESSDOWN / KEY_BRIGHTNESSUP
// so F1..F12 stay standard F-keys under fnmode=2 and Fn+F1/Fn+F2 adjust brightness cleanly.
void remap_t88_consumer_brightness_keys(const std::string& path, int fd, const char* name) {
    if (!name || strncmp(name, "T88", 3) != 0) {
        return;
    }
    struct RemapRule {
        uint32_t scancode;
        uint32_t expected_old;
        uint32_t target_new;
    };
    static const RemapRule kRemaps[2] = {
        { 0x000c0183U, KEY_CONFIG, KEY_BRIGHTNESSDOWN },
        { 0x000c0192U, KEY_CALC,   KEY_BRIGHTNESSUP   },
    };
    bool need[2] = { false, false };
    bool any_needed = false;
    for (int i = 0; i < 2; ++i) {
        struct input_keymap_entry ke {};
        ke.len = sizeof(uint32_t);
        memcpy(ke.scancode, &kRemaps[i].scancode, sizeof(uint32_t));
        if (ioctl(fd, EVIOCGKEYCODE_V2, &ke) == 0 && ke.keycode == kRemaps[i].expected_old) {
            need[i] = true;
            any_needed = true;
        }
    }
    if (!any_needed) {
        return;
    }
    int ioctl_fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    bool close_tmp = (ioctl_fd >= 0);
    if (ioctl_fd < 0) {
        ioctl_fd = fd;
    }
    int applied = 0;
    for (int i = 0; i < 2; ++i) {
        if (!need[i]) continue;
        struct input_keymap_entry ke {};
        ke.len = sizeof(uint32_t);
        ke.keycode = kRemaps[i].target_new;
        memcpy(ke.scancode, &kRemaps[i].scancode, sizeof(uint32_t));
        if (ioctl(ioctl_fd, EVIOCSKEYCODE_V2, &ke) == 0) {
            ++applied;
        }
    }
    if (close_tmp) {
        close(ioctl_fd);
    }
    if (applied > 0) {
        fprintf(stderr,
                "mojito-input-mux: remapped T88 consumer Fn+F1/F2 (0x0c0183->%d, 0x0c0192->%d, applied=%d) on %s (%s)\n",
                KEY_BRIGHTNESSDOWN, KEY_BRIGHTNESSUP, applied, path.c_str(), name);
    }
}

// Translate legacy USB/BT consumer and Apple HID fnmode=1 keys to F1..F12
// when a modifier is held or software Fn-lock is enabled.
// The 17ef:62da firmware selects its own row and bypasses this table.
// Returns 0 if unmapped.
uint32_t translate_action_key_to_f_row(
    DeviceRole role,
    bool is_pogo_kbd,
    uint32_t code,
    bool is_apple_hid = false) {
    if (is_apple_hid) {
        // Exact hid_apple fnmode=1 F1..F12 media table (fallback if kernel fnmode=1)
        switch (code) {
            case KEY_BRIGHTNESSDOWN: return KEY_F1;
            case KEY_BRIGHTNESSUP:   return KEY_F2;
            case KEY_SCALE:          return KEY_F3;
            case KEY_DASHBOARD:      return KEY_F4;
            case KEY_KBDILLUMDOWN:   return KEY_F5;
            case KEY_KBDILLUMUP:     return KEY_F6;
            case KEY_PREVIOUSSONG:   return KEY_F7;
            case KEY_PLAYPAUSE:      return KEY_F8;
            case KEY_NEXTSONG:       return KEY_F9;
            case KEY_MUTE:           return KEY_F10;
            case KEY_VOLUMEDOWN:     return KEY_F11;
            case KEY_VOLUMEUP:       return KEY_F12;
            default:                 return 0;
        }
    }
    switch (code) {
        // F1: Brightness Down / Homepage consumer alias
        case KEY_BRIGHTNESSDOWN:
        case KEY_BRIGHTNESS_MIN:
        case KEY_KBDILLUMDOWN:
        case KEY_HOMEPAGE:
            return KEY_F1;
        // F2: Brightness Up
        case KEY_BRIGHTNESSUP:
        case KEY_BRIGHTNESS_MAX:
        case KEY_KBDILLUMUP:
            return KEY_F2;
        // F3: Mic Mute / Backlight Toggle / Search
        case KEY_MICMUTE:
        case KEY_F20:
        case KEY_KBDILLUMTOGGLE:
        case KEY_SEARCH:
            return KEY_F3;
        // F4: Screenshot / Print / Scale (Overview) / AppSelect / Camera / F19
        case KEY_PRINT:
        case KEY_SCALE:
        case KEY_APPSELECT:
        case KEY_CAMERA:
        case KEY_F19:
            return KEY_F4;
        case KEY_SYSRQ:
            if (is_pogo_kbd || role == ROLE_CONSUMER) {
                return KEY_F4;
            }
            return 0;
        // F5: Do Not Disturb / Sleep / Refresh / AI-Dictate (F22/F24)
        case KEY_DO_NOT_DISTURB:
        case KEY_F23:
        case KEY_SLEEP:
        case KEY_REFRESH:
        case KEY_DICTATE:
        case KEY_VOICECOMMAND:
        case KEY_ASSISTANT:
        case KEY_F22:
        case KEY_F24:
            return KEY_F5;
        // F6: Previous Track / Rewind
        case KEY_PREVIOUSSONG:
        case KEY_PREVIOUS:
        case KEY_REWIND:
            return KEY_F6;
        // F7: Play / Pause / Stop / Media
        case KEY_PLAYPAUSE:
        case KEY_PLAY:
        case KEY_PLAYCD:
        case KEY_PAUSECD:
        case KEY_STOPCD:
        case KEY_STOP:
        case KEY_MEDIA:
            return KEY_F7;
        case KEY_PAUSE:
            if (is_pogo_kbd || role == ROLE_CONSUMER) {
                return KEY_F7;
            }
            return 0;
        // F8: Next Track / Fast-Forward
        case KEY_NEXTSONG:
        case KEY_NEXT:
        case KEY_FASTFORWARD:
            return KEY_F8;
        // F9: Audio Mute (Pogo/consumer rows only; never hijack external USB audio keys)
        case KEY_MUTE:
            return (is_pogo_kbd || role == ROLE_CONSUMER) ? KEY_F9 : 0;
        // F10: Volume Down
        case KEY_VOLUMEDOWN:
            return (is_pogo_kbd || role == ROLE_CONSUMER) ? KEY_F10 : 0;
        // F11: Volume Up
        case KEY_VOLUMEUP:
            return (is_pogo_kbd || role == ROLE_CONSUMER) ? KEY_F11 : 0;
        // F12: Lock Screen / Calculator
        case KEY_COFFEE:
        case KEY_SCREENSAVER:
        case KEY_F21:
        case KEY_CALC:
            return KEY_F12;
        default:
            return 0;
    }
}

int run_filter_self_test();

class InputMux {
public:
    InputMux(const std::string& sock_path,
             const std::string& sysctrl_sock_path,
             const std::string& wake_sock_path,
             bool wake_sock_explicit,
             bool enable_uinput,
             bool fn_lock_enabled = false)
        : sock_path_(sock_path),
          sysctrl_sock_path_(sysctrl_sock_path),
          wake_sock_path_(wake_sock_path),
          wake_sock_explicit_(wake_sock_explicit),
          enable_uinput_(enable_uinput),
          fn_lock_enabled_(fn_lock_enabled) {}

    ~InputMux() {
        cleanup();
    }

    bool init() {
        signal_efd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (signal_efd_ < 0) {
            perror("eventfd");
            return false;
        }
        g_signal_efd = signal_efd_;

        epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd_ < 0) {
            perror("epoll_create1");
            return false;
        }

        if (!add_epoll(signal_efd_, EPOLLIN, FD_SIGNAL_EFD)) {
            return false;
        }

        tap_timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (tap_timer_fd_ >= 0) {
            if (!add_epoll(tap_timer_fd_, EPOLLIN, FD_TAP_TIMER)) {
                close(tap_timer_fd_);
                tap_timer_fd_ = -1;
            }
        }

        motion_timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (motion_timer_fd_ >= 0) {
            if (!add_epoll(motion_timer_fd_, EPOLLIN, FD_MOTION_TIMER)) {
                close(motion_timer_fd_);
                motion_timer_fd_ = -1;
            }
        }

        if (!setup_socket()) {
            return false;
        }
        if constexpr (mojito_hwc::kTestSubdir[0] != '\0') {
            // This peer accepts synthetic input only. Never enumerate,
            // grab or create a device on the workstation's live seat.
            return true;
        }
        if (enable_uinput_ && !setup_uinput()) {
            fprintf(stderr, "mojito-input-mux: warning: failed to open /dev/uinput (%s)\n",
                    strerror(errno));
        }

        if (!setup_inotify()) {
            return false;
        }

        scan_input_devices();
        return true;
    }

    void run() {
        struct epoll_event events[64];
        while (!g_stop) {
            int timeout_ms = has_pending_grab() ? 15 : -1;
            int n = epoll_wait(epoll_fd_, events, 64, timeout_ms);
            if (n < 0) {
                if (errno == EINTR) continue;
                perror("epoll_wait");
                break;
            }
            for (int i = 0; i < n; ++i) {
                auto* tag = static_cast<EpollTag*>(events[i].data.ptr);
                if (!tag || !tag->alive) continue;
                uint32_t ev = events[i].events;
                switch (tag->kind) {
                    case FD_SIGNAL_EFD: {
                        uint64_t v = 0;
                        ssize_t r = read(signal_efd_, &v, sizeof(v));
                        (void)r;
                        break;
                    }
                    case FD_LISTEN:
                        accept_clients();
                        break;
                    case FD_INOTIFY:
                        handle_inotify();
                        break;
                    case FD_CLIENT_UNAUTH:
                        handle_unauth_client(tag->fd, ev);
                        break;
                    case FD_CLIENT_A:
                        handle_client_a(ev);
                        break;
                    case FD_CLIENT_K:
                        handle_client_k(ev);
                        break;
                    case FD_EVDEV:
                        handle_evdev(tag->fd, ev);
                        break;
                    case FD_SYSCTRL:
                        handle_sysctrl(ev);
                        break;
                    case FD_TAP_TIMER: {
                        uint64_t exp = 0;
                        ssize_t r = read(tap_timer_fd_, &exp, sizeof(exp));
                        (void)r;
                        process_tap_timers();
                        break;
                    }
                    case FD_MOTION_TIMER: {
                        uint64_t exp = 0;
                        ssize_t r = read(motion_timer_fd_, &exp, sizeof(exp));
                        (void)r;
                        flush_due_mouse_motion(monotonic_usec());
                        break;
                    }
                }
            }
            process_tap_timers();
            flush_due_mouse_motion(monotonic_usec());
            process_pending_grabs();
            reap_retired_tags();
        }
        ungrab_all_devices(true);
    }

    void cleanup() {
        ungrab_all_devices(true);
        for (auto* dev : devices_) {
            remove_epoll(dev->fd);
            close(dev->fd);
            delete dev;
        }
        devices_.clear();

        for (auto& uc : unauth_clients_) {
            remove_epoll(uc.fd);
            close(uc.fd);
        }
        unauth_clients_.clear();

        if (client_a_fd_ >= 0) {
            remove_epoll(client_a_fd_);
            close(client_a_fd_);
            client_a_fd_ = -1;
        }
        disconnect_client_k();
        disconnect_sysctrl();
        if (wake_fd_ >= 0) {
            close(wake_fd_);
            wake_fd_ = -1;
        }
        if (listener_.fd() >= 0) {
            remove_epoll(listener_.fd());
            listener_.close();
        }
        if (inotify_fd_ >= 0) {
            remove_epoll(inotify_fd_);
            close(inotify_fd_);
            inotify_fd_ = -1;
        }
        if (uinput_fd_ >= 0) {
            ioctl(uinput_fd_, UI_DEV_DESTROY);
            close(uinput_fd_);
            uinput_fd_ = -1;
        }
        if (tap_timer_fd_ >= 0) {
            remove_epoll(tap_timer_fd_);
            close(tap_timer_fd_);
            tap_timer_fd_ = -1;
        }
        if (motion_timer_fd_ >= 0) {
            remove_epoll(motion_timer_fd_);
            close(motion_timer_fd_);
            motion_timer_fd_ = -1;
        }
        if (epoll_fd_ >= 0) {
            close(epoll_fd_);
            epoll_fd_ = -1;
        }
        if (signal_efd_ >= 0) {
            if (g_signal_efd == signal_efd_) g_signal_efd = -1;
            close(signal_efd_);
            signal_efd_ = -1;
        }
        for (auto* t : tags_) {
            delete t;
        }
        tags_.clear();
        reap_retired_tags();
    }

private:
    struct UnauthClient {
        int fd;
    };

    std::string sock_path_;
    std::string sysctrl_sock_path_;
    std::string wake_sock_path_;
    bool wake_sock_explicit_ = false;
    bool enable_uinput_;
    bool fn_lock_enabled_ = false;
    int epoll_fd_ = -1;
    int signal_efd_ = -1;
    int tap_timer_fd_ = -1;
    int motion_timer_fd_ = -1;
    uint64_t motion_timer_deadline_us_ = 0;
    mojito_hwc::UnixListener listener_;
    int inotify_fd_ = -1;
    int inotify_wd_ = -1;
    int uinput_fd_ = -1;
    int wake_fd_ = -1;

    int client_a_fd_ = -1;
    int client_k_fd_ = -1;
    int sysctrl_fd_ = -1;
    uint64_t last_user_activity_ms_ = 0;
    uint64_t last_sysctrl_connect_try_ms_ = 0;
    uint64_t last_wake_usec_ = 0;
    uint64_t last_wake_err_ms_ = 0;
    bool in_synthetic_release_ = false;
    uint16_t button_source_[BTN_TASK - BTN_MOUSE + 1] {};
    uint8_t ctrl_buf_[4] {};
    size_t ctrl_buf_len_ = 0;
    bool grab_enable_ = false;
    bool has_display_mode_from_k_ = false;
    bool external_display_from_k_ = false;
    std::string linux_fg_path_ = mojito_hwc::kForegroundPath;
    uint8_t panel_rotation_ = 0;
    float mouse_density_scale_ = 1.0f;
    std::vector<uint8_t> k_tx_buf_;
    size_t k_tx_off_ = 0;
    std::vector<uint8_t> k_rx_buf_;
    uint32_t current_led_mask_ = 0;
    MuxInputConfig cfg_ {};
    bool in_evdev_batch_ = false;
    void (*uinput_test_hook_)(uint32_t code, int32_t value, void* ctx) = nullptr;
    void* uinput_test_ctx_ = nullptr;

    friend int run_filter_self_test();

    std::vector<UnauthClient> unauth_clients_;
    std::vector<InputDev*> devices_;
    std::vector<EpollTag*> tags_;
    std::vector<EpollTag*> retired_tags_;

    void reap_retired_tags() {
        for (auto* t : retired_tags_) {
            delete t;
        }
        retired_tags_.clear();
    }

    bool add_epoll(int fd, uint32_t events, FdKind kind) {
        auto* tag = new EpollTag{kind, fd, true};
        struct epoll_event ev {};
        ev.events = events;
        ev.data.ptr = tag;
        if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
            delete tag;
            return false;
        }
        tags_.push_back(tag);
        return true;
    }

    bool update_epoll_kind(int fd, uint32_t events, FdKind new_kind) {
        EpollTag* tag = nullptr;
        for (auto* t : tags_) {
            if (t->alive && t->fd == fd) {
                tag = t;
                break;
            }
        }
        if (!tag) return false;
        tag->kind = new_kind;
        struct epoll_event ev {};
        ev.events = events;
        ev.data.ptr = tag;
        return epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) == 0;
    }

    void remove_epoll(int fd) {
        if (fd < 0 || epoll_fd_ < 0) return;
        epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
        for (auto it = tags_.begin(); it != tags_.end(); ++it) {
            if ((*it)->fd == fd) {
                (*it)->alive = false;
                (*it)->fd = -1;
                retired_tags_.push_back(*it);
                tags_.erase(it);
                break;
            }
        }
    }

    bool setup_uinput() {
        int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        ioctl(fd, UI_SET_EVBIT, EV_KEY);
        ioctl(fd, UI_SET_EVBIT, EV_SYN);

        static constexpr int kPassKeys[] = {
            KEY_LEFTMETA, KEY_P,
            KEY_MUTE, KEY_SLEEP,
            KEY_F16, KEY_F17, KEY_F20, KEY_F21, KEY_MICMUTE, KEY_KBDILLUMTOGGLE,
            KEY_KBDILLUMDOWN, KEY_KBDILLUMUP, KEY_NEXTSONG, KEY_PLAYPAUSE,
            KEY_PREVIOUSSONG, KEY_STOPCD, KEY_RECORD, KEY_REWIND, KEY_PLAY,
            KEY_PAUSE, KEY_PLAYCD, KEY_PAUSECD, KEY_FASTFORWARD, KEY_STOP,
            KEY_MEDIA,
        };
        for (int k : kPassKeys) {
            ioctl(fd, UI_SET_KEYBIT, k);
        }

        struct uinput_setup usetup {};
        snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "%s", kPassthroughName);
        usetup.id.bustype = BUS_VIRTUAL;
        usetup.id.vendor = 0x0000;
        usetup.id.product = 0x0000;
        usetup.id.version = 1;

        if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
            close(fd);
            return false;
        }
        uinput_fd_ = fd;
        return true;
    }

    void emit_uinput_key(uint32_t code, int32_t value) {
        if (uinput_test_hook_) {
            uinput_test_hook_(code, value, uinput_test_ctx_);
        }
        if (uinput_fd_ < 0) return;
        struct input_event evs[2] {};
        evs[0].type = EV_KEY;
        evs[0].code = static_cast<uint16_t>(code);
        evs[0].value = value;
        evs[1].type = EV_SYN;
        evs[1].code = SYN_REPORT;
        evs[1].value = 0;
        ssize_t r = write(uinput_fd_, evs, sizeof(evs));
        (void)r;
    }

    bool setup_socket() {
        size_t slash = sock_path_.find_last_of('/');
        if (slash != std::string::npos) {
            std::string dir = sock_path_.substr(0, slash);
            if (!dir.empty() && mkdir(dir.c_str(), 0777) == 0) {
                chmod(dir.c_str(), 0777);
            }
            if constexpr (mojito_hwc::kTestSubdir[0] != '\0') {
                struct stat info{};
                if (lstat(dir.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
                    fputs("Invalid HWC test socket directory\n", stderr);
                    return false;
                }
            }
        }
        if (!listener_.start(sock_path_.c_str(), 16)) {
            perror("listen");
            return false;
        }
        return add_epoll(listener_.fd(), EPOLLIN, FD_LISTEN);
    }

    bool setup_inotify() {
        int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd < 0) {
            perror("inotify_init1");
            return false;
        }
        int wd = inotify_add_watch(fd, kInputDir,
                                   IN_CREATE | IN_ATTRIB | IN_MOVED_TO | IN_DELETE | IN_MOVED_FROM);
        if (wd < 0) {
            perror("inotify_add_watch");
            close(fd);
            return false;
        }
        inotify_fd_ = fd;
        inotify_wd_ = wd;
        return add_epoll(inotify_fd_, EPOLLIN, FD_INOTIFY);
    }

    void scan_input_devices() {
        DIR* dir = opendir(kInputDir);
        if (!dir) return;
        struct dirent* ent;
        while ((ent = readdir(dir)) != nullptr) {
            if (strncmp(ent->d_name, "event", 5) == 0) {
                std::string path = std::string(kInputDir) + "/" + ent->d_name;
                try_add_evdev(path);
            }
        }
        closedir(dir);
    }

    void handle_inotify() {
        alignas(struct inotify_event) char buf[4096];
        for (;;) {
            ssize_t len = read(inotify_fd_, buf, sizeof(buf));
            if (len < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                break;
            }
            if (len == 0) break;
            ssize_t off = 0;
            while (off < len) {
                const auto* ev = reinterpret_cast<const struct inotify_event*>(buf + off);
                if (ev->len > 0 && strncmp(ev->name, "event", 5) == 0) {
                    std::string path = std::string(kInputDir) + "/" + ev->name;
                    if (ev->mask & (IN_DELETE | IN_MOVED_FROM)) {
                        remove_evdev_by_path(path);
                    } else if (ev->mask & (IN_CREATE | IN_ATTRIB | IN_MOVED_TO)) {
                        try_add_evdev(path);
                    }
                }
                off += static_cast<ssize_t>(sizeof(struct inotify_event)) + ev->len;
            }
        }
    }

    void try_add_evdev(const std::string& path) {
        struct stat path_st {};
        const bool has_path_st = (stat(path.c_str(), &path_st) == 0);
        for (const auto* dev : devices_) {
            if (dev->path != path) continue;
            struct stat fd_st {};
            char probe_name[8] {};
            const bool fd_ok = (dev->fd >= 0) &&
                (fstat(dev->fd, &fd_st) == 0) &&
                (ioctl(dev->fd, EVIOCGNAME(sizeof(probe_name) - 1), probe_name) >= 0) &&
                (!has_path_st || (fd_st.st_rdev == path_st.st_rdev && fd_st.st_ino == path_st.st_ino));
            if (fd_ok) {
                return;
            }
            // Fast dock replug reused /dev/input/eventN before IN_DELETE/EPOLLHUP:
            // drop the stale handle and reopen the new device immediately.
            remove_evdev_by_path(path);
            break;
        }

        bool opened_rw = true;
        int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            opened_rw = false;
            fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        }
        if (fd < 0) return;

        char name[256] {};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
            close(fd);
            return;
        }

        struct input_id id {};
        if (ioctl(fd, EVIOCGID, &id) < 0) {
            close(fd);
            return;
        }

        unsigned long ev_bits[NLONGS(EV_CNT)] {};
        unsigned long key_bits[NLONGS(KEY_CNT)] {};
        unsigned long rel_bits[NLONGS(REL_CNT)] {};
        unsigned long abs_bits[NLONGS(ABS_CNT)] {};
        unsigned long prop_bits[NLONGS(INPUT_PROP_CNT)] {};
        unsigned long led_bits[NLONGS(LED_CNT)] {};

        ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits);
        if (test_bit(ev_bits, EV_KEY)) {
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits);
        }
        if (test_bit(ev_bits, EV_REL)) {
            ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)), rel_bits);
        }
        if (test_bit(ev_bits, EV_ABS)) {
            ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits);
        }
        if (test_bit(ev_bits, EV_LED)) {
            ioctl(fd, EVIOCGBIT(EV_LED, sizeof(led_bits)), led_bits);
        }
        ioctl(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits);

        bool is_pogo_kbd = false;
        bool is_apple_hid = false;
        bool remap_back_to_esc = false;
        DeviceRole role = classify_device_caps(
            name, id, ev_bits, key_bits, rel_bits, abs_bits, prop_bits,
            &is_pogo_kbd, &is_apple_hid, &remap_back_to_esc);
        if (is_apple_hid) {
            tune_hid_apple_params();
        }
        if (strncmp(name, "T88", 3) == 0) {
            remap_t88_consumer_brightness_keys(path, fd, name);
        }
        if (role == ROLE_NONE) {
            close(fd);
            return;
        }

        auto* dev = new InputDev();
        dev->fd = fd;
        dev->path = path;
        dev->name = name;
        dev->id = id;
        dev->role = role;
        dev->is_pogo_kbd = is_pogo_kbd;
        dev->is_apple_hid = is_apple_hid;
        dev->remap_back_to_esc = remap_back_to_esc;
        dev->has_leds = opened_rw && test_bit(ev_bits, EV_LED) &&
            !is_mouse_dongle_virtual_kbd(name) &&
            (test_bit(led_bits, LED_CAPSL) || test_bit(led_bits, LED_NUML) || test_bit(led_bits, LED_SCROLLL));
        int mono_clk = CLOCK_MONOTONIC;
        dev->has_mono_clock = (ioctl(fd, EVIOCSCLOCKID, &mono_clk) == 0);

        if (role == ROLE_TOUCHPAD) {
            init_touchpad_axes(dev, abs_bits, key_bits, prop_bits);
        } else if (role == ROLE_STYLUS) {
            // USB and Bluetooth drawing tablets have their own orientation.
            dev->stylus.panel_mounted = test_bit(prop_bits, INPUT_PROP_DIRECT) &&
                id.bustype != BUS_USB && id.bustype != BUS_BLUETOOTH;
            init_stylus_axes(dev, abs_bits);
        }

        // Start evdev fds disarmed (events=0; EPOLLHUP|EPOLLERR are always delivered)
        // so ungrabbed high-rate mice (e.g. 8 kHz) incur zero wakeups when Android owns input.
        if (!add_epoll(fd, 0, FD_EVDEV)) {
            close(fd);
            delete dev;
            return;
        }
        dev->epoll_events = 0;
        devices_.push_back(dev);

        if (client_a_fd_ >= 0 && grab_enable_) {
            attempt_grab_device(dev);
        }
    }

    void init_touchpad_axes(InputDev* dev, const unsigned long* abs_bits,
                            const unsigned long* key_bits, const unsigned long* prop_bits) {
        struct input_absinfo info {};
        dev->tp.has_mt = test_bit(abs_bits, ABS_MT_POSITION_X) && test_bit(abs_bits, ABS_MT_POSITION_Y);
        dev->tp.is_buttonpad = test_bit(prop_bits, INPUT_PROP_BUTTONPAD) || !test_bit(key_bits, BTN_RIGHT);
        if (dev->tp.has_mt) {
            if (ioctl(dev->fd, EVIOCGABS(ABS_MT_POSITION_X), &info) == 0 && info.maximum > info.minimum) {
                dev->tp.x_min = info.minimum;
                dev->tp.x_max = info.maximum;
                dev->tp.x_res = info.resolution;
            }
            if (ioctl(dev->fd, EVIOCGABS(ABS_MT_POSITION_Y), &info) == 0 && info.maximum > info.minimum) {
                dev->tp.y_min = info.minimum;
                dev->tp.y_max = info.maximum;
                dev->tp.y_res = info.resolution;
            }
        } else {
            if (ioctl(dev->fd, EVIOCGABS(ABS_X), &info) == 0 && info.maximum > info.minimum) {
                dev->tp.x_min = info.minimum;
                dev->tp.x_max = info.maximum;
                dev->tp.x_res = info.resolution;
            }
            if (ioctl(dev->fd, EVIOCGABS(ABS_Y), &info) == 0 && info.maximum > info.minimum) {
                dev->tp.y_min = info.minimum;
                dev->tp.y_max = info.maximum;
                dev->tp.y_res = info.resolution;
            }
        }
    }

    void init_stylus_axes(InputDev* dev, const unsigned long* abs_bits) {
        struct input_absinfo info {};
        if (test_bit(abs_bits, ABS_X) && ioctl(dev->fd, EVIOCGABS(ABS_X), &info) == 0 && info.maximum > info.minimum) {
            dev->stylus.x_min = info.minimum;
            dev->stylus.x_max = info.maximum;
        }
        if (test_bit(abs_bits, ABS_Y) && ioctl(dev->fd, EVIOCGABS(ABS_Y), &info) == 0 && info.maximum > info.minimum) {
            dev->stylus.y_min = info.minimum;
            dev->stylus.y_max = info.maximum;
        }
        if (test_bit(abs_bits, ABS_PRESSURE) && ioctl(dev->fd, EVIOCGABS(ABS_PRESSURE), &info) == 0 && info.maximum > info.minimum) {
            dev->stylus.p_min = info.minimum;
            dev->stylus.p_max = info.maximum;
        }
        // Preserve the previous mapping for older Android clients and external tablets.
        int32_t span_x = dev->stylus.x_max - dev->stylus.x_min;
        int32_t span_y = dev->stylus.y_max - dev->stylus.y_min;
        if (span_x < span_y) {
            const char* e = getenv("MOJITO_STYLUS_ROTATION");
            dev->stylus.default_rotation = (e && strcmp(e, "90") == 0) ? 3 : 1;
        }
    }

    void remove_evdev_by_path(const std::string& path) {
        for (size_t i = 0; i < devices_.size(); ++i) {
            if (devices_[i]->path == path) {
                remove_evdev_at(i);
                return;
            }
        }
    }

    void remove_evdev_at(size_t idx) {
        InputDev* dev = devices_[idx];
        release_dev_held_to_k(dev);
        release_dev_passthrough_keys(dev);
        if (dev->grabbed) {
            restore_host_leds(dev);
            ioctl(dev->fd, EVIOCGRAB, 0);
            dev->grabbed = false;
        }
        remove_epoll(dev->fd);
        close(dev->fd);
        delete dev;
        devices_.erase(devices_.begin() + static_cast<ptrdiff_t>(idx));
        arm_motion_timer();
    }

    void accept_clients() {
        for (;;) {
            int cfd = accept4(listener_.fd(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (cfd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                break;
            }
            if (!add_epoll(cfd, EPOLLIN, FD_CLIENT_UNAUTH)) {
                close(cfd);
                continue;
            }
            unauth_clients_.push_back(UnauthClient{cfd});
        }
    }

    void handle_unauth_client(int fd, uint32_t ev) {
        if (ev & (EPOLLHUP | EPOLLERR)) {
            close_unauth_client(fd);
            return;
        }
        char role = 0;
        ssize_t r = recv(fd, &role, 1, 0);
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            close_unauth_client(fd);
            return;
        }
        if (r < 0) return;

        erase_unauth_entry(fd);
        if (role == 'A') {
            if (client_a_fd_ >= 0) {
                ungrab_all_devices(true);
                remove_epoll(client_a_fd_);
                close(client_a_fd_);
            }
            client_a_fd_ = fd;
            ctrl_buf_len_ = 0;
            grab_enable_ = false;
            update_epoll_kind(fd, EPOLLIN, FD_CLIENT_A);
        } else if (role == 'K') {
            disconnect_client_k();
            int sndbuf = 262144;
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
            client_k_fd_ = fd;
            update_epoll_kind(fd, EPOLLIN, FD_CLIENT_K);
        } else {
            remove_epoll(fd);
            close(fd);
        }
    }

    void close_unauth_client(int fd) {
        erase_unauth_entry(fd);
        remove_epoll(fd);
        close(fd);
    }

    void erase_unauth_entry(int fd) {
        for (size_t i = 0; i < unauth_clients_.size(); ++i) {
            if (unauth_clients_[i].fd == fd) {
                unauth_clients_.erase(unauth_clients_.begin() + static_cast<ptrdiff_t>(i));
                return;
            }
        }
    }

    void handle_client_a(uint32_t ev) {
        if (ev & (EPOLLHUP | EPOLLERR)) {
            disconnect_client_a();
            return;
        }
        for (;;) {
            ssize_t r = recv(client_a_fd_, ctrl_buf_ + ctrl_buf_len_,
                             sizeof(MuxControlMsg) - ctrl_buf_len_, 0);
            if (r == 0) {
                disconnect_client_a();
                return;
            }
            if (r < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                disconnect_client_a();
                return;
            }
            ctrl_buf_len_ += static_cast<size_t>(r);
            if (ctrl_buf_len_ == sizeof(MuxControlMsg)) {
                MuxControlMsg msg {};
                memcpy(&msg, ctrl_buf_, sizeof(msg));
                ctrl_buf_len_ = 0;
                if (msg.fn_lock == 1) {
                    fn_lock_enabled_ = true;
                } else if (msg.fn_lock == 2) {
                    fn_lock_enabled_ = false;
                }
                set_panel_rotation(msg.panel_rotation);
                const float density = msg.density_div_4 ? msg.density_div_4 / 80.f : 1.f;
                if (mouse_density_scale_ != density) {
                    mouse_density_scale_ = density;
                    for (auto *dev : devices_) dev->mouse_velocity.reset();
                }
                apply_grab_enable(msg.grab_enable != 0);
            }
        }
    }

    void disconnect_client_a() {
        ungrab_all_devices(true);
        grab_enable_ = false;
        ctrl_buf_len_ = 0;
        if (client_a_fd_ >= 0) {
            remove_epoll(client_a_fd_);
            close(client_a_fd_);
            client_a_fd_ = -1;
        }
    }

    static uint32_t lock_led_mask(const unsigned long* bits) {
        return (test_bit(bits, LED_CAPSL) ? 1u : 0u) |
               (test_bit(bits, LED_NUML) ? 2u : 0u) |
               (test_bit(bits, LED_SCROLLL) ? 4u : 0u);
    }

    void sync_evdev_epoll_mask(InputDev* dev) {
        if (!dev || dev->fd < 0 || epoll_fd_ < 0) return;
        const uint32_t want = (dev->grabbed || dev->pending_grab) ? EPOLLIN : 0u;
        if (dev->epoll_events == want) return;
        if (update_epoll_kind(dev->fd, want, FD_EVDEV)) {
            dev->epoll_events = want;
        }
    }

    void restore_host_leds(InputDev* dev) {
        if (dev->host_led_mask < 0) return;
        write_leds_to_dev(dev, static_cast<uint32_t>(dev->host_led_mask));
        dev->host_led_mask = -1;
    }

    void write_leds_to_dev(InputDev* dev, uint32_t led_mask) {
        if (!dev || !dev->has_leds || dev->fd < 0) return;
        const uint32_t norm = led_mask & 0x7u;
        if (dev->last_written_led_mask == static_cast<int>(norm)) {
            return;
        }
        struct input_event evs[4] {};
        evs[0].type = EV_LED;
        evs[0].code = LED_CAPSL;
        evs[0].value = (norm & 0x1u) ? 1 : 0;
        evs[1].type = EV_LED;
        evs[1].code = LED_NUML;
        evs[1].value = (norm & 0x2u) ? 1 : 0;
        evs[2].type = EV_LED;
        evs[2].code = LED_SCROLLL;
        evs[2].value = (norm & 0x4u) ? 1 : 0;
        evs[3].type = EV_SYN;
        evs[3].code = SYN_REPORT;
        evs[3].value = 0;
        ssize_t r;
        do {
            r = write(dev->fd, evs, sizeof(evs));
        } while (r < 0 && errno == EINTR);
        if (r == static_cast<ssize_t>(sizeof(evs))) {
            dev->last_written_led_mask = static_cast<int>(norm);
            ++dev->led_write_count;
        }
    }

    void apply_leds(uint32_t led_mask) {
        current_led_mask_ = led_mask & 0x7u;
        for (auto* dev : devices_) {
            if (dev->grabbed && dev->has_leds) {
                write_leds_to_dev(dev, current_led_mask_);
            }
        }
    }

    void apply_input_config(const ShwcKmuxPacket& pkt) {
        const bool new_tap_to_click = (pkt.touchpad_tap_to_click != 0);
        const bool new_tap_and_drag = (pkt.flags & kKmuxFlagHasTapAndDrag)
            ? (pkt.touchpad_tap_and_drag != 0)
            : cfg_.touchpad_tap_and_drag;
        if (!pkt.touchpad_enabled || !pkt.touchpad_two_finger_scroll || !pkt.mouse_enabled ||
            !new_tap_to_click || !new_tap_and_drag) {
            const uint64_t now = monotonic_usec();
            for (auto* dev : devices_) {
                if (!pkt.touchpad_enabled || !pkt.touchpad_two_finger_scroll) {
                    stop_touchpad_scroll(dev->tp, now);
                }
                const bool pad = dev->role == ROLE_TOUCHPAD;
                if (pad && (!pkt.touchpad_enabled || !new_tap_to_click ||
                            (!new_tap_and_drag && dev->tp.tap_drag_active))) {
                    cancel_pending_tap_release(dev, now);
                }
                if ((pad && !pkt.touchpad_enabled) || (!pad && !pkt.mouse_enabled)) {
                    dev->tp.physical_btn_down = false;
                    dev->tp.physical_btn_mask = 0;
                    dev->tp.pending_phys_click_valid = false;
                    for (uint32_t btn = BTN_MOUSE; btn <= BTN_TASK; ++btn) {
                        dev->btn_mapped_code[btn] = 0;
                        set_pointer_button(dev, btn, false, now);
                    }
                }
                if (!pkt.mouse_enabled) {
                    dev->wheel_remainder_v = dev->wheel_remainder_h = 0;
                    dev->mouse_velocity.reset();
                    dev->rel = {};
                }
            }
        }
        if (std::isfinite(pkt.mouse_speed)) {
            cfg_.mouse_speed = clampf(pkt.mouse_speed, -1.0f, 1.0f);
        }
        if (std::isfinite(pkt.touchpad_speed)) {
            cfg_.touchpad_speed = clampf(pkt.touchpad_speed, -1.0f, 1.0f);
        }
        if (std::isfinite(pkt.mouse_scroll_factor) && pkt.mouse_scroll_factor > 0.05f) {
            cfg_.mouse_scroll_factor = clampf(pkt.mouse_scroll_factor, 0.1f, 10.0f);
        }
        if (std::isfinite(pkt.touchpad_scroll_factor) && pkt.touchpad_scroll_factor > 0.05f) {
            cfg_.touchpad_scroll_factor = clampf(pkt.touchpad_scroll_factor, 0.1f, 10.0f);
        }
        cfg_.mouse_accel_adaptive = (pkt.mouse_accel_adaptive != 0);
        cfg_.mouse_natural_scroll = (pkt.mouse_natural_scroll != 0);
        cfg_.mouse_left_handed = (pkt.mouse_left_handed != 0);
        cfg_.mouse_enabled = (pkt.mouse_enabled != 0);
        cfg_.touchpad_enabled = (pkt.touchpad_enabled != 0);
        cfg_.touchpad_accel_adaptive = (pkt.touchpad_accel_adaptive != 0);
        cfg_.touchpad_natural_scroll = (pkt.touchpad_natural_scroll != 0);
        cfg_.touchpad_tap_to_click = new_tap_to_click;
        cfg_.touchpad_right_click_zone = (pkt.touchpad_right_click_zone != 0);
        cfg_.touchpad_two_finger_scroll = (pkt.touchpad_two_finger_scroll != 0);
        cfg_.touchpad_left_handed = (pkt.touchpad_left_handed != 0);
        cfg_.touchpad_tap_and_drag = new_tap_and_drag;
        if (pkt.flags & kKmuxFlagHasDisplayMode) {
            has_display_mode_from_k_ = true;
            external_display_from_k_ = (pkt.flags & kKmuxFlagExternalDisplay) != 0;
            sync_panel_stylus_grabs();
        }
    }

    bool is_external_display_active() const {
        if (has_display_mode_from_k_) {
            return external_display_from_k_;
        }
        if (linux_fg_path_.empty()) {
            return false;
        }
        FILE* fp = fopen(linux_fg_path_.c_str(), "r");
        if (!fp) {
            return false;
        }
        int fg = 0;
        int disp_id = -1;
        char line[128] {};
        while (fgets(line, sizeof(line), fp) != nullptr) {
            if (strncmp(line, "foreground=", 11) == 0) {
                fg = atoi(line + 11);
            } else if (strncmp(line, "display_id=", 11) == 0) {
                disp_id = atoi(line + 11);
            }
        }
        fclose(fp);
        return fg != 0 && disp_id > 0;
    }

    bool should_skip_grab_for_device(const InputDev* dev) const {
        // Internal panel-mounted stylus (NVTCapacitivePen) belongs strictly to
        // the tablet's internal Display 0; never grab or project it onto an
        // external DP display.
        return dev && dev->role == ROLE_STYLUS && dev->stylus.panel_mounted &&
            is_external_display_active();
    }

    void sync_panel_stylus_grabs() {
        const bool ext = is_external_display_active();
        const uint64_t ts = monotonic_usec();
        for (auto* dev : devices_) {
            if (dev->role != ROLE_STYLUS || !dev->stylus.panel_mounted) {
                continue;
            }
            if (ext) {
                if (dev->grabbed || dev->pending_grab) {
                    release_stylus(dev->stylus, ts);
                    if (dev->fd >= 0 && dev->grabbed) {
                        ioctl(dev->fd, EVIOCGRAB, 0);
                    }
                    dev->grabbed = false;
                    dev->pending_grab = false;
                    dev->sync_lost = false;
                    sync_evdev_epoll_mask(dev);
                }
            } else if (grab_enable_ && client_a_fd_ >= 0 && !dev->grabbed) {
                attempt_grab_device(dev);
            }
        }
    }

    void handle_client_k(uint32_t ev) {
        if (ev & (EPOLLHUP | EPOLLERR)) {
            disconnect_client_k();
            return;
        }
        if (ev & EPOLLOUT) {
            flush_client_k_tx();
            if (client_k_fd_ < 0) return;
        }
        uint8_t buf[512];
        for (;;) {
            ssize_t r = recv(client_k_fd_, buf, sizeof(buf), 0);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                disconnect_client_k();
                return;
            }
            if (r < 0) break;
            if (k_rx_buf_.size() + static_cast<size_t>(r) > 4096) {
                k_rx_buf_.clear();
            }
            k_rx_buf_.insert(k_rx_buf_.end(), buf, buf + r);
        }
        size_t off = 0;
        while (k_rx_buf_.size() - off >= sizeof(ShwcKmuxPacket)) {
            uint32_t magic = 0;
            memcpy(&magic, k_rx_buf_.data() + off, sizeof(magic));
            if (magic != kKmuxMagic) {
                off += 1;
                continue;
            }
            ShwcKmuxPacket pkt {};
            memcpy(&pkt, k_rx_buf_.data() + off, sizeof(pkt));
            off += sizeof(ShwcKmuxPacket);
            if (pkt.type == SHWC_KMUX_SET_LEDS) {
                apply_leds(pkt.led_mask);
            } else if (pkt.type == SHWC_KMUX_SET_INPUT_CONFIG) {
                apply_input_config(pkt);
                if (client_k_fd_ < 0) return; // failed stop packet cleared k_rx_buf_
            }
        }
        if (off > 0) {
            k_rx_buf_.erase(k_rx_buf_.begin(), k_rx_buf_.begin() + static_cast<ptrdiff_t>(off));
        }
    }

    void disconnect_client_k() {
        for (auto* dev : devices_) {
            dev->tp.scroll_sent_h = dev->tp.scroll_sent_v = false;
            dev->tp.scroll_accum_h = dev->tp.scroll_accum_v = 0;
            dev->tp.pending_scroll_h = dev->tp.pending_scroll_v = 0;
            dev->tp.pending_scroll_ts = 0;
            dev->tp.scroll_axis_lock = 0;
            dev->tp.scroll_opp_accum = 0.0f;
            dev->tp.tap_btn_pending_release = false;
            dev->tp.tap_release_deadline_us = 0;
            dev->tp.tap_drag_active = false;
            dev->wheel_remainder_v = dev->wheel_remainder_h = 0;
            dev->rel = RelAccumulator{};
            dev->last_mouse_flush_us = 0;
            memset(dev->sent_raw_down, 0, sizeof(dev->sent_raw_down));
            memset(dev->translated_key_down, 0, sizeof(dev->translated_key_down));
            memset(dev->sent_key_refs, 0, sizeof(dev->sent_key_refs));
            memset(dev->btn_down, 0, sizeof(dev->btn_down));
            memset(dev->btn_mapped_code, 0, sizeof(dev->btn_mapped_code));
        }
        arm_tap_timer();
        arm_motion_timer();
        k_tx_buf_.clear();
        k_tx_off_ = 0;
        k_rx_buf_.clear();
        has_display_mode_from_k_ = false;
        external_display_from_k_ = false;
        if (client_k_fd_ >= 0) {
            remove_epoll(client_k_fd_);
            close(client_k_fd_);
            client_k_fd_ = -1;
        }
    }

    void apply_grab_enable(bool enable) {
        grab_enable_ = enable;
        if (enable && client_a_fd_ >= 0) {
            for (auto* dev : devices_) {
                if (should_skip_grab_for_device(dev)) {
                    if (dev->grabbed || dev->pending_grab) {
                        release_stylus(dev->stylus, monotonic_usec());
                        if (dev->fd >= 0 && dev->grabbed) {
                            ioctl(dev->fd, EVIOCGRAB, 0);
                        }
                        dev->grabbed = false;
                        dev->pending_grab = false;
                        sync_evdev_epoll_mask(dev);
                    }
                    continue;
                }
                if (!dev->grabbed) {
                    attempt_grab_device(dev);
                }
            }
        } else {
            ungrab_all_devices(true);
        }
    }

    static uint32_t normalize_key_code(const InputDev* dev, uint32_t raw_code) {
        if ((dev->remap_back_to_esc || dev->is_pogo_kbd) && raw_code == KEY_BACK) {
            return KEY_ESC;
        }
        return raw_code;
    }

    bool device_has_phys_keys_down(int fd) {
        if (fd < 0) return false;
        unsigned long keys[NLONGS(KEY_CNT)] {};
        if (ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) < 0) {
            return false;
        }
        for (size_t i = 0; i < NLONGS(KEY_CNT); ++i) {
            if (keys[i] != 0) return true;
        }
        return false;
    }

    bool populate_pending_grab_wait_keys(InputDev* dev) {
        memset(dev->pending_grab_wait_keys, 0, sizeof(dev->pending_grab_wait_keys));
        dev->pending_grab_wait_count = 0;
        if (dev->fd < 0) return false;
        unsigned long keys[NLONGS(KEY_CNT)] {};
        if (ioctl(dev->fd, EVIOCGKEY(sizeof(keys)), keys) < 0) {
            return false;
        }
        for (int k = 0; k < KEY_CNT; ++k) {
            if (test_bit(keys, static_cast<unsigned int>(k))) {
                dev->pending_grab_wait_keys[k] = true;
                ++dev->pending_grab_wait_count;
            }
        }
        return dev->pending_grab_wait_count > 0;
    }

    static void drain_evdev_fd(int fd) {
        if (fd < 0) return;
        struct input_event discard[64];
        for (int iter = 0; iter < 64; ++iter) {
            ssize_t r = read(fd, discard, sizeof(discard));
            if (r <= 0) break;
        }
    }

    void sync_phys_keys_from_kernel(InputDev* dev, const unsigned long* keys_override = nullptr) {
        unsigned long keys[NLONGS(KEY_CNT)] {};
        if (keys_override) {
            memcpy(keys, keys_override, sizeof(keys));
        } else {
            if (dev->fd < 0 || ioctl(dev->fd, EVIOCGKEY(sizeof(keys)), keys) < 0) {
                memset(dev->phys_key_down, 0, sizeof(dev->phys_key_down));
                return;
            }
        }
        memset(dev->phys_key_down, 0, sizeof(dev->phys_key_down));
        for (int k = 0; k < KEY_CNT; ++k) {
            if (!test_bit(keys, static_cast<unsigned int>(k))) continue;
            if (is_pointer_button(static_cast<uint32_t>(k))) continue;
            if (k >= BTN_MISC && k < KEY_OK) continue;
            uint32_t norm = normalize_key_code(dev, static_cast<uint32_t>(k));
            if (norm < KEY_CNT) {
                dev->phys_key_down[norm] = true;
            }
        }
    }

    void attempt_grab_device(InputDev* dev) {
        if (!grab_enable_ || client_a_fd_ < 0 || dev->grabbed) return;
        if (should_skip_grab_for_device(dev)) {
            dev->pending_grab = false;
            sync_evdev_epoll_mask(dev);
            return;
        }
        // Discard stale events queued while ungrabbed/disarmed before checking EVIOCGKEY
        // so pending_grab_wait_keys cannot be cleared by old pre-grab UP events.
        if (!dev->pending_grab && dev->fd >= 0) {
            drain_evdev_fd(dev->fd);
        }
        // Defer grab briefly if a key (e.g. Win+` or Ctrl+Alt+G trigger key) is still physically
        // held, so Android receives the UP event instead of sticking modifier state.
        if ((dev->role == ROLE_KEYBOARD || dev->role == ROLE_MOUSE ||
             dev->role == ROLE_GENERIC_HID || dev->role == ROLE_VOLUME_KEYS) &&
            populate_pending_grab_wait_keys(dev)) {
            if (!dev->pending_grab) {
                dev->pending_grab = true;
                dev->pending_grab_deadline_ms = monotonic_msec() + 450;
            }
            sync_evdev_epoll_mask(dev);
            return;
        }
        do_grab_device(dev, /*drain_existing=*/true);
    }

    void do_grab_device(InputDev* dev, bool drain_existing = true) {
        dev->sync_lost = false;
        dev->pending_grab = false;
        dev->last_mouse_flush_us = 0;
        memset(dev->pending_grab_wait_keys, 0, sizeof(dev->pending_grab_wait_keys));
        dev->pending_grab_wait_count = 0;
        if (drain_existing && dev->fd >= 0) {
            drain_evdev_fd(dev->fd);
            dev->grab_mono_usec = dev->has_mono_clock ? monotonic_usec() : 0;
        } else {
            dev->grab_mono_usec = 0;
        }
        if (dev->fd < 0 || ioctl(dev->fd, EVIOCGRAB, 1) == 0) {
            dev->grabbed = true;
            sync_evdev_epoll_mask(dev);
            if (dev->fd >= 0) {
                unsigned long kkeys[NLONGS(KEY_CNT)] {};
                const bool have_kkeys = (ioctl(dev->fd, EVIOCGKEY(sizeof(kkeys)), kkeys) == 0);
                sync_phys_keys_from_kernel(dev, have_kkeys ? kkeys : nullptr);
                if (dev->role == ROLE_TOUCHPAD) {
                    sync_touchpad_from_kernel(dev, have_kkeys && test_bit(kkeys, BTN_TOUCH));
                }
                if (dev->has_leds) {
                    unsigned long bits[NLONGS(LED_CNT)] {};
                    int res;
                    do {
                        res = ioctl(dev->fd, EVIOCGLED(sizeof(bits)), bits);
                    } while (res < 0 && errno == EINTR);
                    if (res >= 0) {
                        dev->host_led_mask = static_cast<int>(lock_led_mask(bits));
                        dev->last_written_led_mask = dev->host_led_mask;
                    } else {
                        dev->last_written_led_mask = -1;
                    }
                    write_leds_to_dev(dev, current_led_mask_);
                }
            }
        } else {
            sync_evdev_epoll_mask(dev);
        }
    }

    bool has_pending_grab() const {
        for (const auto* dev : devices_) {
            if (dev->pending_grab) return true;
        }
        return false;
    }

    void process_pending_grabs() {
        if (!grab_enable_ || client_a_fd_ < 0) return;
        uint64_t now = monotonic_msec();
        for (auto* dev : devices_) {
            if (!dev->pending_grab || dev->grabbed) continue;
            if (!device_has_phys_keys_down(dev->fd) || now >= dev->pending_grab_deadline_ms) {
                do_grab_device(dev, /*drain_existing=*/true);
            }
        }
    }

    void release_dev_passthrough_keys(InputDev* dev) {
        for (int k = 0; k < KEY_CNT; ++k) {
            if (dev->passthrough_key_down[k]) {
                emit_uinput_key(static_cast<uint32_t>(k), 0);
                dev->passthrough_key_down[k] = false;
            }
        }
    }

    void ungrab_all_devices(bool release_to_k) {
        if (release_to_k) {
            ScopedSyntheticRelease synth_guard(in_synthetic_release_);
            uint64_t ts = monotonic_usec();
            // Pass 1: release all non-modifier keys and pointer buttons across ALL devices first,
            // so chords (e.g. Ctrl on kbd8 + F9 on con11) never release modifiers before the key.
            bool had_non_mod_key = false;
            for (auto* dev : devices_) {
                stop_touchpad_scroll(dev->tp, ts);
                release_stylus(dev->stylus, ts);
                for (int k = 0; k < KEY_CNT; ++k) {
                    uint32_t uk = static_cast<uint32_t>(k);
                    if (dev->sent_key_refs[k] > 0 && !is_modifier_key(uk)) {
                        had_non_mod_key = true;
                        dev->sent_key_refs[k] = 0;
                        if (total_sent_key_refs(uk) == 0) {
                            send_packet_to_k(SHWC_INPUT_KEY, 0, uk, 0, 0, 0, 0, 0, 0, ts);
                        }
                    }
                    if (dev->btn_down[k]) set_pointer_button(dev, uk, false, ts);
                }
            }
            // If solo Meta is held (e.g. Win+` or Win+P focus loss), tap LeftCtrl before releasing
            // Meta so KWin's modifier-only Meta shortcut (Kickoff) does not trigger spuriously.
            bool meta_sent = (total_sent_key_refs(KEY_LEFTMETA) > 0 ||
                              total_sent_key_refs(KEY_RIGHTMETA) > 0);
            bool other_mod_sent = (total_sent_key_refs(KEY_LEFTCTRL) > 0 ||
                                   total_sent_key_refs(KEY_RIGHTCTRL) > 0 ||
                                   total_sent_key_refs(KEY_LEFTALT) > 0 ||
                                   total_sent_key_refs(KEY_RIGHTALT) > 0 ||
                                   total_sent_key_refs(KEY_LEFTSHIFT) > 0 ||
                                   total_sent_key_refs(KEY_RIGHTSHIFT) > 0);
            if (meta_sent && !had_non_mod_key && !other_mod_sent) {
                send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_LEFTCTRL, 1, 0, 0, 0, 0, 0, ts);
                send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_LEFTCTRL, 0, 0, 0, 0, 0, 0, ts);
            }
            // Pass 2: release all held modifier keys across all devices.
            for (auto* dev : devices_) {
                memset(dev->sent_raw_down, 0, sizeof(dev->sent_raw_down));
                memset(dev->translated_key_down, 0, sizeof(dev->translated_key_down));
                for (int k = 0; k < KEY_CNT; ++k) {
                    uint32_t uk = static_cast<uint32_t>(k);
                    if (dev->sent_key_refs[k] > 0) {
                        dev->sent_key_refs[k] = 0;
                        if (total_sent_key_refs(uk) == 0) {
                            send_packet_to_k(SHWC_INPUT_KEY, 0, uk, 0, 0, 0, 0, 0, 0, ts);
                        }
                    }
                }
            }
        }
        for (auto* dev : devices_) {
            dev->pending_grab = false;
            memset(dev->pending_grab_wait_keys, 0, sizeof(dev->pending_grab_wait_keys));
            dev->pending_grab_wait_count = 0;
            dev->grab_mono_usec = 0;
            memset(dev->btn_mapped_code, 0, sizeof(dev->btn_mapped_code));
            if (!release_to_k) {
                memset(dev->sent_raw_down, 0, sizeof(dev->sent_raw_down));
                memset(dev->translated_key_down, 0, sizeof(dev->translated_key_down));
                memset(dev->sent_key_refs, 0, sizeof(dev->sent_key_refs));
                memset(dev->btn_down, 0, sizeof(dev->btn_down));
            }
            if (dev->grabbed) {
                if (dev->fd >= 0) {
                    restore_host_leds(dev);
                    ioctl(dev->fd, EVIOCGRAB, 0);
                }
                dev->grabbed = false;
            }
            dev->last_written_led_mask = -1;
            dev->last_mouse_flush_us = 0;
            sync_evdev_epoll_mask(dev);
            memset(dev->phys_key_down, 0, sizeof(dev->phys_key_down));
            memset(dev->swallowed_key_down, 0, sizeof(dev->swallowed_key_down));
            release_dev_passthrough_keys(dev);
            reset_dev_gesture_state(dev);
        }
        arm_motion_timer();
    }

    void reset_dev_gesture_state(InputDev* dev) {
        dev->sync_lost = false;
        dev->rel = RelAccumulator{};
        for (int i = 0; i < kMaxSlots; ++i) {
            dev->tp.slots[i].active = false;
            dev->tp.slots[i].is_palm = false;
            dev->tp.slots[i].tracking_id = -1;
            dev->tp.slots[i].has_prev = false;
        }
        dev->tp.prev_active_count = 0;
        dev->tp.tap_candidate = false;
        dev->tp.tap_max_fingers = 0;
        dev->tp.tap_btn_pending_release = false;
        dev->tp.tap_release_deadline_us = 0;
        dev->tp.tap_drag_active = false;
        dev->tp.two_finger_scroll = false;
        dev->tp.scroll_sent_h = dev->tp.scroll_sent_v = false;
        dev->tp.scroll_axis_lock = 0;
        dev->tp.scroll_opp_accum = 0.0f;
        dev->wheel_remainder_v = dev->wheel_remainder_h = 0;
        dev->tp.physical_btn_down = false;
        dev->tp.physical_btn_mask = 0;
        dev->tp.pending_phys_click_valid = false;
        dev->tp.pending_phys_click_down = false;
        dev->tp.phys_click_down_usec = 0;
        dev->tp.velocity = {};
        dev->tp.scroll_accum_v = 0.0f;
        dev->tp.scroll_accum_h = 0.0f;
        dev->tp.pending_scroll_v = 0.0f;
        dev->tp.pending_scroll_h = 0.0f;
        dev->tp.pending_scroll_ts = 0;
        dev->tp.pending_rel_x = 0.0f;
        dev->tp.pending_rel_y = 0.0f;
        dev->tp.pending_rel_ts = 0;
        dev->tp.st_touch_down = false;
        dev->tp.dirty = false;
        dev->last_msc_scan = 0;
        dev->unknown_key_code = 0;
        dev->mouse_velocity.reset();
        arm_tap_timer();

        dev->stylus.tool_pen = false;
        dev->stylus.tip_down = false;
        dev->stylus.btn1_down = false;
        dev->stylus.btn2_down = false;
        dev->stylus.last_in_proximity = false;
        dev->stylus.dirty = false;
    }

    void disconnect_sysctrl() {
        if (sysctrl_fd_ >= 0) {
            remove_epoll(sysctrl_fd_);
            close(sysctrl_fd_);
            sysctrl_fd_ = -1;
        }
    }

    void handle_sysctrl(uint32_t ev) {
        if (ev & (EPOLLHUP | EPOLLERR)) {
            disconnect_sysctrl();
            return;
        }
        char drain[256];
        for (;;) {
            ssize_t r = recv(sysctrl_fd_, drain, sizeof(drain), 0);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                disconnect_sysctrl();
                return;
            }
            if (r < 0) break;
        }
    }

    bool ensure_sysctrl_connected(uint64_t now_ms, bool force_retry) {
        if (sysctrl_fd_ >= 0) {
            return true;
        }
        if (!force_retry && last_sysctrl_connect_try_ms_ != 0 &&
            (now_ms - last_sysctrl_connect_try_ms_) < 1000) {
            return false;
        }
        last_sysctrl_connect_try_ms_ = now_ms;
        if (sysctrl_sock_path_.size() >= sizeof(sockaddr_un::sun_path)) {
            return false;
        }
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return false;
        }
        struct sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sysctrl_sock_path_.c_str());
        if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
            if (errno != EINPROGRESS) {
                close(fd);
                return false;
            }
        }
        if (!add_epoll(fd, EPOLLIN, FD_SYSCTRL)) {
            close(fd);
            return false;
        }
        sysctrl_fd_ = fd;
        return true;
    }

    void notify_android_user_activity() {
        if (in_synthetic_release_ || !grab_enable_ || sysctrl_sock_path_.empty()) {
            return;
        }
        uint64_t now_ms = monotonic_msec();
        if (last_user_activity_ms_ != 0 && (now_ms - last_user_activity_ms_) < 300) {
            return;
        }
        const bool was_connected = (sysctrl_fd_ >= 0);
        if (!ensure_sysctrl_connected(now_ms, false)) {
            return;
        }
        static constexpr char kActMsg[] = "{\"method\":\"user_activity\",\"quiet\":true}\n";
        ssize_t sent = send(sysctrl_fd_, kActMsg, sizeof(kActMsg) - 1, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent == static_cast<ssize_t>(sizeof(kActMsg) - 1)) {
            last_user_activity_ms_ = now_ms;
            return;
        }
        if (sent >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOTCONN)) {
            disconnect_sysctrl();
            if (was_connected && ensure_sysctrl_connected(now_ms, true)) {
                sent = send(sysctrl_fd_, kActMsg, sizeof(kActMsg) - 1, MSG_DONTWAIT | MSG_NOSIGNAL);
                if (sent == static_cast<ssize_t>(sizeof(kActMsg) - 1)) {
                    last_user_activity_ms_ = now_ms;
                } else if (sent >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOTCONN)) {
                    disconnect_sysctrl();
                }
            }
        }
    }

    uint32_t total_sent_key_refs(uint32_t code) const {
        if (code >= KEY_CNT) return 0;
        uint32_t total = 0;
        for (const auto* d : devices_) {
            total += d->sent_key_refs[code];
        }
        return total;
    }

    uint32_t total_btn_down_count(uint32_t code) const {
        if (code >= KEY_CNT) return 0;
        uint32_t total = 0;
        for (const auto* d : devices_) {
            if (d->btn_down[code]) ++total;
        }
        return total;
    }

    // KWin tracks a single pressed set for all devices on input.sock.
    // Preserve the initial source through the last device's release.
    void set_pointer_button(InputDev* dev, uint32_t code, bool down, uint64_t ts) {
        if (!is_pointer_button(code) || dev->btn_down[code] == down) return;
        dev->btn_down[code] = down;
        if (total_btn_down_count(code) != (down ? 1u : 0u)) return;
        auto& source = button_source_[code - BTN_MOUSE];
        if (down) source = dev->role == ROLE_TOUCHPAD ? kInputFlagTouchpad : 0;
        send_packet_to_k(SHWC_INPUT_POINTER_BTN, source, code, down ? 1 : 0,
                         0, 0, 0, 0, 0, ts);
    }

    void emit_key_down_to_k(InputDev* dev, uint32_t code, uint64_t ts) {
        if (code >= KEY_CNT) return;
        bool was_down = (total_sent_key_refs(code) > 0);
        if (dev->sent_key_refs[code] < 0xffffu) {
            ++dev->sent_key_refs[code];
        }
        if (!was_down) {
            send_packet_to_k(SHWC_INPUT_KEY, 0, code, 1, 0, 0, 0, 0, 0, ts);
        }
    }

    void emit_key_up_to_k(InputDev* dev, uint32_t code, uint64_t ts) {
        if (code >= KEY_CNT || dev->sent_key_refs[code] == 0) return;
        --dev->sent_key_refs[code];
        if (total_sent_key_refs(code) == 0) {
            send_packet_to_k(SHWC_INPUT_KEY, 0, code, 0, 0, 0, 0, 0, 0, ts);
        }
    }

    void notify_hwc_wake(uint16_t pkt_type) {
        if (in_synthetic_release_ || !grab_enable_ || wake_sock_path_.empty()) {
            return;
        }
        const uint64_t now_us = monotonic_usec();
        const bool urgent = (pkt_type == SHWC_INPUT_KEY || pkt_type == SHWC_INPUT_POINTER_BTN);
        if (!urgent && last_wake_usec_ != 0 && (now_us - last_wake_usec_) < 4000ULL) {
            return;
        }
        const uint64_t now_ms = now_us / 1000ULL;
        if (last_wake_err_ms_ != 0 && (now_ms - last_wake_err_ms_) < 500ULL) {
            return;
        }
        if (wake_fd_ < 0) {
            wake_fd_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (wake_fd_ < 0) {
                last_wake_err_ms_ = now_ms;
                return;
            }
        }
        auto try_send_wake = [&](const std::string& path) -> int {
            if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
                return EINVAL;
            }
            struct sockaddr_un addr {};
            addr.sun_family = AF_UNIX;
            snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
            static constexpr char kWakeByte = 'I';
            ssize_t r = sendto(wake_fd_, &kWakeByte, 1, MSG_DONTWAIT | MSG_NOSIGNAL,
                               reinterpret_cast<const struct sockaddr*>(&addr),
                               sizeof(addr));
            if (r == 1) {
                return 0;
            }
            return errno;
        };

        int err = try_send_wake(wake_sock_path_);
        if (err == ENOENT && !wake_sock_explicit_ && wake_sock_path_ != kFallbackWakeSockPath) {
            err = try_send_wake(kFallbackWakeSockPath);
        }
        if (err == 0 || err == EAGAIN || err == EWOULDBLOCK) {
            last_wake_usec_ = now_us;
            last_wake_err_ms_ = 0;
        } else {
            last_wake_err_ms_ = now_ms;
        }
    }

    void flush_client_k_tx() {
        if (client_k_fd_ < 0) return;
        while (k_tx_off_ < k_tx_buf_.size()) {
            const size_t rem = k_tx_buf_.size() - k_tx_off_;
            ssize_t sent = send(client_k_fd_, k_tx_buf_.data() + k_tx_off_, rem,
                                MSG_DONTWAIT | MSG_NOSIGNAL);
            if (sent > 0) {
                k_tx_off_ += static_cast<size_t>(sent);
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                update_epoll_kind(client_k_fd_, EPOLLIN | EPOLLOUT, FD_CLIENT_K);
                return;
            }
            disconnect_client_k();
            return;
        }
        k_tx_buf_.clear();
        k_tx_off_ = 0;
        update_epoll_kind(client_k_fd_, EPOLLIN, FD_CLIENT_K);
    }

    void release_dev_held_to_k(InputDev* dev) {
        ScopedSyntheticRelease synth_guard(in_synthetic_release_);
        uint64_t ts = monotonic_usec();
        stop_touchpad_scroll(dev->tp, ts);
        release_stylus(dev->stylus, ts);
        memset(dev->sent_raw_down, 0, sizeof(dev->sent_raw_down));
        memset(dev->translated_key_down, 0, sizeof(dev->translated_key_down));
        // Pass 1: release non-modifier keys and pointer buttons first.
        for (int k = 0; k < KEY_CNT; ++k) {
            uint32_t uk = static_cast<uint32_t>(k);
            if (dev->sent_key_refs[k] > 0 && !is_modifier_key(uk)) {
                dev->sent_key_refs[k] = 0;
                if (total_sent_key_refs(uk) == 0) {
                    send_packet_to_k(SHWC_INPUT_KEY, 0, uk, 0, 0, 0, 0, 0, 0, ts);
                }
            }
            if (dev->btn_down[k]) set_pointer_button(dev, uk, false, ts);
        }
        // Pass 2: release held modifiers last.
        for (int k = 0; k < KEY_CNT; ++k) {
            uint32_t uk = static_cast<uint32_t>(k);
            if (dev->sent_key_refs[k] > 0) {
                dev->sent_key_refs[k] = 0;
                if (total_sent_key_refs(uk) == 0) {
                    send_packet_to_k(SHWC_INPUT_KEY, 0, uk, 0, 0, 0, 0, 0, 0, ts);
                }
            }
        }
    }

    // Input devices only send changed fields. A finger held across an
    // overrun won't send another tracking ID until it is lifted. Restore
    // contacts without arming tap-to-click or moving by the lost distance.
    template <typename Query>
    static void recover_touchpad_contacts(TouchpadState& tp, bool touch, Query query) {
        if (!tp.has_mt) {
            input_absinfo x {}, y {};
            if (!query(EVIOCGABS(ABS_X), &x) || !query(EVIOCGABS(ABS_Y), &y)) return;
            tp.st_touch_down = tp.slots[0].active = touch;
            tp.st_x = tp.slots[0].x = x.value;
            tp.st_y = tp.slots[0].y = y.value;
        } else {
            input_absinfo slot {};
            int32_t ids[kMaxSlots + 1] {ABS_MT_TRACKING_ID};
            int32_t x[kMaxSlots + 1] {ABS_MT_POSITION_X};
            int32_t y[kMaxSlots + 1] {ABS_MT_POSITION_Y};
            int32_t tools[kMaxSlots + 1] {ABS_MT_TOOL_TYPE};
            std::fill(ids + 1, ids + kMaxSlots + 1, -1);
            std::fill(tools + 1, tools + kMaxSlots + 1, MT_TOOL_FINGER);
            if (!query(EVIOCGABS(ABS_MT_SLOT), &slot) ||
                slot.value < 0 || slot.value > slot.maximum || slot.value >= kMaxSlots ||
                !query(EVIOCGMTSLOTS(sizeof(ids)), ids) ||
                !query(EVIOCGMTSLOTS(sizeof(x)), x) || !query(EVIOCGMTSLOTS(sizeof(y)), y)) {
                return;
            }
            const bool have_tools = query(EVIOCGMTSLOTS(sizeof(tools)), tools);
            tp.cur_slot = slot.value;
            for (int i = 0; i <= slot.maximum && i < kMaxSlots; ++i) {
                // Inactive slots retain their coordinates. A new finger
                // at the same position can arrive with only a tracking ID.
                TouchSlot& s = tp.slots[i];
                s.active = ids[i + 1] >= 0;
                s.is_palm = s.active && have_tools && (tools[i + 1] == MT_TOOL_PALM);
                s.tracking_id = ids[i + 1];
                s.x = x[i + 1];
                s.y = y[i + 1];
            }
        }
        // reset_dev_gesture_state left has_prev false on all slots. The
        // next report establishes the baseline even if ioctl raced a move.
        tp.prev_active_count = tp.tap_max_fingers = count_active_slots(tp);
    }

    static void sync_touchpad_from_kernel(InputDev* dev, bool touch) {
        recover_touchpad_contacts(dev->tp, touch, [dev](unsigned long request, void* data) {
            int result;
            do {
                result = ioctl(dev->fd, request, data);
            } while (result < 0 && errno == EINTR);
            return result >= 0;
        });
    }

    void handle_syn_dropped(InputDev* dev, const unsigned long* kernel_keys_override = nullptr) {
        unsigned long kkeys[NLONGS(KEY_CNT)] {};
        bool have_kkeys = false;
        if (kernel_keys_override) {
            memcpy(kkeys, kernel_keys_override, sizeof(kkeys));
            have_kkeys = true;
        } else if (dev->fd >= 0 && ioctl(dev->fd, EVIOCGKEY(sizeof(kkeys)), kkeys) == 0) {
            have_kkeys = true;
        }

        ScopedSyntheticRelease synth_guard(in_synthetic_release_);
        uint64_t ts = monotonic_usec();
        const auto key_still_down = [&](uint32_t raw) {
            return have_kkeys && raw < KEY_CNT && test_bit(kkeys, raw);
        };
        uint32_t held_tp_mask = 0;
        if (dev->role == ROLE_TOUCHPAD) {
            constexpr uint32_t kLeftBit = 1u << (BTN_LEFT - BTN_MOUSE);
            constexpr uint32_t kRightBit = 1u << (BTN_RIGHT - BTN_MOUSE);
            constexpr uint32_t kMiddleBit = 1u << (BTN_MIDDLE - BTN_MOUSE);
            if ((dev->tp.physical_btn_mask & kLeftBit) && key_still_down(BTN_LEFT)) {
                held_tp_mask |= kLeftBit;
            }
            if ((dev->tp.physical_btn_mask & kRightBit) && key_still_down(BTN_RIGHT)) {
                held_tp_mask |= kRightBit;
            }
            if ((dev->tp.physical_btn_mask & kMiddleBit) && key_still_down(BTN_MIDDLE)) {
                held_tp_mask |= kMiddleBit;
            }
        }
        const bool clickHeld = (held_tp_mask & (1u << (BTN_LEFT - BTN_MOUSE))) != 0;
        if (dev->role == ROLE_TOUCHPAD || dev->role == ROLE_STYLUS) {
            stop_touchpad_scroll(dev->tp, ts);
            release_stylus(dev->stylus, ts);
            reset_dev_gesture_state(dev);
            // Forget lost contacts, but remember any physical buttons still held.
            // BTN_LEFT up is deferred to the next complete touchpad report.
            dev->tp.physical_btn_mask = held_tp_mask;
            dev->tp.physical_btn_down = (held_tp_mask != 0);
            if (dev->role == ROLE_TOUCHPAD && dev->fd >= 0) {
                sync_touchpad_from_kernel(dev, key_still_down(BTN_TOUCH));
            }
        } else {
            dev->rel = RelAccumulator{};
            dev->last_mouse_flush_us = 0;
            dev->mouse_velocity.reset();
            dev->wheel_remainder_v = dev->wheel_remainder_h = 0;
            dev->last_msc_scan = 0;
        }

        // EVIOCGKEY reports physical buttons. btn_down is indexed by logical
        // buttons after handedness and clickpad-zone translation.
        bool held[BTN_TASK - BTN_MOUSE + 1] {};
        for (uint32_t raw = BTN_MOUSE; raw <= BTN_TASK; ++raw) {
            if (!key_still_down(raw)) {
                dev->btn_mapped_code[raw] = 0;
                continue;
            }
            uint32_t code = dev->btn_mapped_code[raw] ? dev->btn_mapped_code[raw] : raw;
            if (raw == BTN_LEFT && dev->role == ROLE_TOUCHPAD) {
                if (!clickHeld) continue;
                code = dev->tp.physical_btn_code;
            }
            if (is_pointer_button(code)) held[code - BTN_MOUSE] = true;
        }

        // Pass 1: release any non-modifier keys, translated keys, passthrough keys,
        // swallowed keys, and pointer buttons that are no longer physically down.
        for (int k = 0; k < KEY_CNT; ++k) {
            uint32_t raw = static_cast<uint32_t>(k);
            if (is_pointer_button(raw)) {
                if (held[raw - BTN_MOUSE]) continue;
            } else if (key_still_down(raw)) {
                continue;
            }

            if (dev->swallowed_key_down[raw]) {
                dev->swallowed_key_down[raw] = false;
            }
            if (dev->passthrough_key_down[raw]) {
                dev->passthrough_key_down[raw] = false;
                emit_uinput_key(normalize_key_code(dev, raw), 0);
            }
            if (dev->translated_key_down[raw] != 0) {
                uint32_t out_code = dev->translated_key_down[raw];
                dev->translated_key_down[raw] = 0;
                emit_key_up_to_k(dev, out_code, ts);
            }
            if (dev->sent_raw_down[raw]) {
                uint32_t norm = normalize_key_code(dev, raw);
                if (!is_modifier_key(norm)) {
                    dev->sent_raw_down[raw] = false;
                    emit_key_up_to_k(dev, norm, ts);
                }
            }
            if (dev->btn_down[raw]) set_pointer_button(dev, raw, false, ts);
        }
        // Pass 2: release modifiers no longer physically down.
        for (int k = 0; k < KEY_CNT; ++k) {
            uint32_t raw = static_cast<uint32_t>(k);
            if (key_still_down(raw)) continue;
            if (dev->sent_raw_down[raw]) {
                uint32_t norm = normalize_key_code(dev, raw);
                dev->sent_raw_down[raw] = false;
                emit_key_up_to_k(dev, norm, ts);
            }
        }

        if (have_kkeys) {
            sync_phys_keys_from_kernel(dev, kkeys);
        } else {
            memset(dev->phys_key_down, 0, sizeof(dev->phys_key_down));
        }
    }

    void release_modifiers_to_k() {
        ScopedSyntheticRelease synth_guard(in_synthetic_release_);
        uint64_t ts = monotonic_usec();
        static constexpr uint32_t kMods[] = {
            KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTALT, KEY_RIGHTALT,
            KEY_LEFTMETA, KEY_RIGHTMETA, KEY_LEFTSHIFT, KEY_RIGHTSHIFT,
        };
        for (uint32_t m : kMods) {
            bool any_held = false;
            for (auto* dev : devices_) {
                if (dev->sent_key_refs[m] > 0) {
                    dev->sent_key_refs[m] = 0;
                    dev->sent_raw_down[m] = false;
                    any_held = true;
                }
            }
            if (any_held) {
                send_packet_to_k(SHWC_INPUT_KEY, 0, m, 0, 0, 0, 0, 0, 0, ts);
            }
        }
    }

    bool any_phys_key_down(uint32_t code) const {
        if (code >= KEY_CNT) return false;
        for (const auto* dev : devices_) {
            if (dev->phys_key_down[code]) return true;
        }
        return false;
    }

    void send_packet_to_k(
        uint16_t type,
        uint16_t flags,
        uint32_t code,
        int32_t value,
        float x,
        float y,
        float pressure,
        float tilt_x,
        float tilt_y,
        uint64_t time_usec) {
        if (!in_synthetic_release_) {
            notify_android_user_activity();
            notify_hwc_wake(type);
        }
        if (client_k_fd_ < 0) return;
        ShwcInputPacket pkt {};
        pkt.magic = kShwcInputMagic;
        pkt.type = type;
        pkt.flags = flags;
        pkt.code = code;
        pkt.value = value;
        pkt.x = x;
        pkt.y = y;
        pkt.pressure = pressure;
        pkt.tilt_x = tilt_x;
        pkt.tilt_y = tilt_y;
        pkt.time_usec = time_usec;

        if (k_tx_off_ < k_tx_buf_.size()) {
            if (k_tx_off_ > 0) {
                k_tx_buf_.erase(k_tx_buf_.begin(),
                                k_tx_buf_.begin() + static_cast<ptrdiff_t>(k_tx_off_));
                k_tx_off_ = 0;
            }
            // Coalesce consecutive relative motion packets in place inside the TX queue
            // so 8 kHz mouse bursts never fill k_tx_buf_ or trigger disconnect_client_k().
            if (type == SHWC_INPUT_REL_MOTION && code == 0 &&
                k_tx_buf_.size() >= sizeof(ShwcInputPacket)) {
                ShwcInputPacket tail {};
                const size_t tail_off = k_tx_buf_.size() - sizeof(ShwcInputPacket);
                memcpy(&tail, k_tx_buf_.data() + tail_off, sizeof(tail));
                if (tail.magic == kShwcInputMagic &&
                    tail.type == SHWC_INPUT_REL_MOTION &&
                    tail.flags == flags &&
                    tail.code == 0) {
                    tail.x += x;
                    tail.y += y;
                    tail.time_usec = time_usec;
                    memcpy(k_tx_buf_.data() + tail_off, &tail, sizeof(tail));
                    flush_client_k_tx();
                    return;
                }
            }
            const bool is_replaceable_motion =
                (type == SHWC_INPUT_REL_MOTION || type == SHWC_INPUT_ABS_MOTION);
            const size_t motion_soft_cap = (kMaxClientKTxBytes * 3) / 4;
            if (is_replaceable_motion && k_tx_buf_.size() + sizeof(pkt) > motion_soft_cap) {
                // Shed replaceable pointer motion under congestion so key/button packets never drop.
                flush_client_k_tx();
                return;
            }
            if (k_tx_buf_.size() + sizeof(pkt) > kMaxClientKTxBytes) {
                if (is_replaceable_motion) {
                    return;
                }
                // Never silently drop key/button state changes; disconnect K so KWin cleanly
                // releases all held mux keys and reconnects in sync.
                disconnect_client_k();
                return;
            }
            const auto* raw = reinterpret_cast<const uint8_t*>(&pkt);
            k_tx_buf_.insert(k_tx_buf_.end(), raw, raw + sizeof(pkt));
            flush_client_k_tx();
            return;
        }

        ssize_t sent = send(client_k_fd_, &pkt, sizeof(pkt), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent == static_cast<ssize_t>(sizeof(pkt))) {
            return;
        }
        if (sent > 0 || (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
            size_t already = (sent > 0) ? static_cast<size_t>(sent) : 0;
            const auto* raw = reinterpret_cast<const uint8_t*>(&pkt);
            k_tx_buf_.insert(k_tx_buf_.end(), raw + already, raw + sizeof(pkt));
            update_epoll_kind(client_k_fd_, EPOLLIN | EPOLLOUT, FD_CLIENT_K);
            return;
        }
        disconnect_client_k();
    }

    void send_hotkey_to_a(uint32_t hotkey_id) {
        if (hotkey_id != HOTKEY_OS_SWITCH_TO_ANDROID) {
            notify_android_user_activity();
        }
        if (client_a_fd_ < 0) return;
        MuxHotkeyEvent ev{hotkey_id};
        ssize_t sent = send(client_a_fd_, &ev, sizeof(ev), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            disconnect_client_a();
        }
    }

    void process_evdev_batch(InputDev* dev, const struct input_event* events, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            const struct input_event& ev = events[i];
            // A kernel overrun invalidates everything up to and including
            // the next report, which may arrive in a different read().
            if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                dev->sync_lost = dev->grabbed || dev->pending_grab;
                continue;
            }
            if (dev->sync_lost) {
                if (ev.type != EV_SYN || ev.code != SYN_REPORT) continue;
                dev->sync_lost = false;
                if (dev->grabbed) {
                    handle_syn_dropped(dev);
                } else if (dev->pending_grab) {
                    if (!populate_pending_grab_wait_keys(dev)) {
                        do_grab_device(dev, /*drain_existing=*/false);
                    }
                }
                continue;
            }
            if (dev->pending_grab && !dev->grabbed) {
                if (ev.type == EV_KEY && ev.code < KEY_CNT && ev.value == 0) {
                    if (dev->pending_grab_wait_keys[ev.code]) {
                        dev->pending_grab_wait_keys[ev.code] = false;
                        if (dev->pending_grab_wait_count > 0) {
                            --dev->pending_grab_wait_count;
                        }
                        if (dev->pending_grab_wait_count == 0) {
                            // All initial held trigger keys have released to Android; grab
                            // immediately so any subsequent key in this batch is not dropped.
                            do_grab_device(dev, /*drain_existing=*/false);
                        }
                    }
                }
                // This event belonged to the pre-grab drain window (Android owned it).
                continue;
            }
            if (!dev->grabbed) {
                continue;
            }
            if (dev->has_mono_clock && dev->grab_mono_usec != 0 &&
                (ev.time.tv_sec != 0 || ev.time.tv_usec != 0)) {
                const uint64_t ev_us =
                    static_cast<uint64_t>(ev.time.tv_sec) * 1000000ULL +
                    static_cast<uint64_t>(ev.time.tv_usec);
                if (ev_us < dev->grab_mono_usec) {
                    // Discard stale pre-grab event already delivered to Android's evdev client.
                    continue;
                }
                dev->grab_mono_usec = 0;
            }
            process_input_event(dev, ev);
            if (!dev->grabbed) {
                // Hotkey triggered immediate ungrab; stop forwarding remaining events in batch.
                break;
            }
        }
    }

    void handle_evdev(int fd, uint32_t ev) {
        size_t idx = SIZE_MAX;
        for (size_t i = 0; i < devices_.size(); ++i) {
            if (devices_[i]->fd == fd) {
                idx = i;
                break;
            }
        }
        if (idx == SIZE_MAX) return;
        if (ev & (EPOLLHUP | EPOLLERR)) {
            remove_evdev_at(idx);
            return;
        }

        InputDev* dev = devices_[idx];
        struct input_event events[64];
        in_evdev_batch_ = true;
        for (int iter = 0; iter < kMaxEvdevReadsPerTurn; ++iter) {
            ssize_t r = read(fd, events, sizeof(events));
            if (r < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                in_evdev_batch_ = false;
                remove_evdev_at(idx);
                return;
            }
            if (r == 0) {
                in_evdev_batch_ = false;
                remove_evdev_at(idx);
                return;
            }
            size_t count = static_cast<size_t>(r) / sizeof(struct input_event);
            const bool was_grabbed = dev->grabbed;
            process_evdev_batch(dev, events, count);
            if (was_grabbed && !dev->grabbed) {
                // Hotkey ungrabbed mid-batch; stop draining immediately.
                break;
            }
        }
        in_evdev_batch_ = false;
        // Don't flush partial pointer motion or change ownership mid-report.
        if (dev->sync_lost) return;
        if (dev->grabbed && dev->role == ROLE_TOUCHPAD) {
            flush_tp_rel_accumulator(dev);
            flush_tp_scroll_accumulator(dev->tp);
        } else if (dev->grabbed && dev->role != ROLE_STYLUS) {
            maybe_flush_mouse_pixels(dev, monotonic_usec(), /*force=*/false);
        }
        if (dev->pending_grab && !dev->grabbed && !device_has_phys_keys_down(dev->fd)) {
            do_grab_device(dev, /*drain_existing=*/false);
        }
    }

    void flush_tp_rel_accumulator(InputDev* dev) {
        TouchpadState& tp = dev->tp;
        if (fabsf(tp.pending_rel_x) > 0.005f || fabsf(tp.pending_rel_y) > 0.005f) {
            const uint64_t ts = (tp.pending_rel_ts != 0) ? tp.pending_rel_ts : monotonic_usec();
            send_packet_to_k(SHWC_INPUT_REL_MOTION, kInputFlagTouchpad | kInputFlagPanelPixels, 0, 0,
                             tp.pending_rel_x, tp.pending_rel_y, 0, 0, 0, ts);
            tp.pending_rel_x = 0.0f;
            tp.pending_rel_y = 0.0f;
            tp.pending_rel_ts = 0;
        }
    }

    uint16_t touchpad_scroll_flags() const {
        return kTouchpadScrollFlags | (cfg_.touchpad_natural_scroll ? kInputFlagScrollInverted : 0u);
    }

    void flush_tp_scroll_accumulator(TouchpadState& tp) {
        const uint16_t flags = touchpad_scroll_flags();
        const uint64_t ts = (tp.pending_scroll_ts != 0) ? tp.pending_scroll_ts : monotonic_usec();
        if (fabsf(tp.pending_scroll_v) > 0.001f) {
            const float scroll_v = tp.pending_scroll_v;
            tp.pending_scroll_v = 0.0f;
            tp.scroll_sent_v = client_k_fd_ >= 0;
            send_packet_to_k(SHWC_INPUT_SCROLL, flags, kScrollAxisVertical,
                             0, 0.0f, scroll_v, 0, 0, 0, ts);
        }
        if (fabsf(tp.pending_scroll_h) > 0.001f) {
            const float scroll_h = tp.pending_scroll_h;
            tp.pending_scroll_h = 0.0f;
            tp.scroll_sent_h = client_k_fd_ >= 0;
            send_packet_to_k(SHWC_INPUT_SCROLL, flags, kScrollAxisHorizontal,
                             0, scroll_h, 0.0f, 0, 0, 0, ts);
        }
        tp.pending_scroll_ts = 0;
    }

    void arm_tap_timer() {
        if (tap_timer_fd_ < 0) return;
        uint64_t earliest = 0;
        for (const auto* dev : devices_) {
            if (dev->tp.tap_btn_pending_release && dev->tp.tap_release_deadline_us > 0) {
                if (earliest == 0 || dev->tp.tap_release_deadline_us < earliest) {
                    earliest = dev->tp.tap_release_deadline_us;
                }
            }
        }
        struct itimerspec its {};
        if (earliest > 0) {
            its.it_value.tv_sec = static_cast<time_t>(earliest / 1000000ULL);
            its.it_value.tv_nsec = static_cast<long>((earliest % 1000000ULL) * 1000ULL);
            if (its.it_value.tv_sec == 0 && its.it_value.tv_nsec == 0) {
                its.it_value.tv_nsec = 1;
            }
        }
        timerfd_settime(tap_timer_fd_, TFD_TIMER_ABSTIME, &its, nullptr);
    }

    void cancel_pending_tap_release(InputDev* dev, uint64_t now_us) {
        TouchpadState& tp = dev->tp;
        if (tp.tap_btn_pending_release || tp.tap_drag_active) {
            const uint32_t code = tp.tap_btn_code;
            tp.tap_btn_pending_release = false;
            tp.tap_release_deadline_us = 0;
            tp.tap_drag_active = false;
            set_pointer_button(dev, code, false, now_us);
            arm_tap_timer();
        }
    }

    void process_tap_timers(uint64_t now_us = 0) {
        if (now_us == 0) now_us = monotonic_usec();
        bool changed = false;
        for (auto* dev : devices_) {
            TouchpadState& tp = dev->tp;
            if (tp.tap_btn_pending_release && now_us >= tp.tap_release_deadline_us) {
                const uint32_t code = tp.tap_btn_code;
                tp.tap_btn_pending_release = false;
                tp.tap_release_deadline_us = 0;
                set_pointer_button(dev, code, false, now_us);
                changed = true;
            }
        }
        if (changed) {
            arm_tap_timer();
        }
    }

    void send_projection_shortcut() {
        notify_android_user_activity();
        emit_uinput_key(KEY_LEFTMETA, 1);
        emit_uinput_key(KEY_P, 1);
        emit_uinput_key(KEY_P, 0);
        emit_uinput_key(KEY_LEFTMETA, 0);
    }

    // The firmware already distinguishes the function row from the icon
    // row. Only translate consumer usages from the Lenovo keyboard.
    static uint32_t decode_lenovo_pogo_msc_scan(uint32_t msc_scan) {
        switch (msc_scan) {
            // The Lenovo driver emits KEY_UNKNOWN for consumer-page usages.
            // Preserve standard key codes all the way to KWin or the uinput relay.
            case 0x0c0070u: return KEY_BRIGHTNESSDOWN;
            case 0x0c006fu: return KEY_BRIGHTNESSUP;
            case 0x0c0079u: return KEY_KBDILLUMUP; // Fn+Space
            case 0x0c007au: return KEY_KBDILLUMDOWN;
            case 0x0c007cu: return KEY_KBDILLUMTOGGLE;
            case 0x0c038eu: return KEY_SLEEP; // F12
            case 0x0c0391u: return KEY_MICMUTE; // F4 Microphone Mute
            case 0x0c0392u: return KEY_F21;     // Touchpad toggle
            case 0x0c0393u: return KEY_SEARCH;
            case 0x0c0394u: return KEY_FULL_SCREEN; // F9
            case 0x0c0395u: return KEY_SCALE;  // F10
            case 0x0c0397u: return KEY_SWITCHVIDEOMODE; // F11
            case 0x0c039au: return KEY_F16;     // Fn-Lock toggle
            case 0x0c039bu: return KEY_CONFIG;
            case 0x0c039du: return KEY_F17;     // Fn+Q performance/custom key
            default:        return 0;
        }
    }

    static uint64_t report_usec(const InputDev* dev, const struct input_event& ev) {
        if (dev->has_mono_clock && (ev.time.tv_sec || ev.time.tv_usec)) {
            return static_cast<uint64_t>(ev.time.tv_sec) * 1000000ULL + ev.time.tv_usec;
        }
        return monotonic_usec();
    }

    void process_input_event(InputDev* dev, const struct input_event& ev) {
        if (dev->role == ROLE_STYLUS) {
            process_stylus_event(dev, ev);
            return;
        }
        if (dev->role == ROLE_TOUCHPAD) {
            process_touchpad_event(dev, ev);
            return;
        }

        if (ev.type == EV_MSC && ev.code == MSC_SCAN) {
            dev->last_msc_scan = static_cast<uint32_t>(ev.value);
            return;
        }

        if (ev.type == EV_KEY) {
            // Preserve exact cursor-before-click/key ordering across ALL grabbed mice
            // when coalescing high-rate EV_REL batches (zero click/key latency).
            const uint64_t ev_ts = report_usec(dev, ev);
            if (dev->rel.time_us || dev->rel.dx != 0 || dev->rel.dy != 0 || dev->rel.wheel_v != 0 ||
                dev->rel.wheel_hi_v != 0 || dev->rel.wheel_h != 0 || dev->rel.wheel_hi_h != 0) {
                flush_rel_accumulator(dev, ev_ts);
            }
            flush_all_pending_mouse_pixels(ev_ts);
            uint32_t eff_code = ev.code;
            if (ev.code == KEY_UNKNOWN && dev->id.vendor == 0x17ef && dev->id.product == 0x62da) {
                if (ev.value == 1) {
                    const uint32_t mapped = decode_lenovo_pogo_msc_scan(dev->last_msc_scan);
                    // These are one-shot actions. Do not feed unbalanced
                    // key events or firmware repeat into the focused app.
                    switch (mapped) {
                        case KEY_FULL_SCREEN:
                        case KEY_SCALE:
                        case KEY_SEARCH:
                        case KEY_CONFIG:
                            send_packet_to_k(SHWC_INPUT_KEY, kInputFlagPogoAction, mapped,
                                             1, 0, 0, 0, 0, 0, monotonic_usec());
                            return;
                        case KEY_SWITCHVIDEOMODE:
                            send_projection_shortcut();
                            return;
                        case 0:
                            return;
                    }
                    dev->unknown_key_code = mapped;
                    eff_code = mapped;
                } else if (dev->unknown_key_code != 0) {
                    eff_code = dev->unknown_key_code;
                    if (ev.value == 0) {
                        dev->unknown_key_code = 0;
                    }
                } else {
                    return;
                }
            }
            process_key_or_btn_event(dev, eff_code, ev.value);
        } else if (ev.type == EV_REL) {
            switch (ev.code) {
                case REL_X:
                    dev->rel.dx += ev.value;
                    break;
                case REL_Y:
                    dev->rel.dy += ev.value;
                    break;
                case REL_WHEEL:
                    dev->rel.wheel_v += ev.value;
                    break;
                case REL_WHEEL_HI_RES:
                    dev->rel.wheel_hi_v += ev.value;
                    dev->rel.has_hi_v = true;
                    break;
                case REL_HWHEEL:
                    dev->rel.wheel_h += ev.value;
                    break;
                case REL_HWHEEL_HI_RES:
                    dev->rel.wheel_hi_h += ev.value;
                    dev->rel.has_hi_h = true;
                    break;
                default:
                    break;
            }
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            dev->last_msc_scan = 0;
            // Evaluate each report before coalescing. Otherwise the same
            // mouse changes speed depending on scheduling and read size.
            const uint64_t ts = report_usec(dev, ev);
            accumulate_mouse_report(dev, ts);
            if (dev->rel.wheel_v != 0 || dev->rel.wheel_hi_v != 0 ||
                dev->rel.wheel_h != 0 || dev->rel.wheel_hi_h != 0) {
                flush_rel_accumulator(dev, ts);
            }
        }
    }

    void accumulate_mouse_report(InputDev* dev, uint64_t ts) {
        auto& rel = dev->rel;
        if (!rel.dx && !rel.dy) return;
        const double x = rel.dx * static_cast<double>(mouse_density_scale_);
        const double y = rel.dy * static_cast<double>(mouse_density_scale_);
        rel.dx = rel.dy = 0;
        if (!cfg_.mouse_enabled) return;
        const double speed = dev->mouse_velocity.speed(ts, x, y);
        const double gain = mojito::pointer::gain(cfg_.mouse_speed, cfg_.mouse_accel_adaptive, speed);
        rel.pixels_x += static_cast<float>(x * gain);
        rel.pixels_y += static_cast<float>(y * gain);
        rel.time_us = ts;
    }

    void flush_mouse_pixels(InputDev* dev, uint64_t now_us = 0) {
        auto& rel = dev->rel;
        if (cfg_.mouse_enabled && (rel.pixels_x || rel.pixels_y)) {
            const uint64_t pkt_ts = rel.time_us ? rel.time_us : (now_us ? now_us : monotonic_usec());
            send_packet_to_k(SHWC_INPUT_REL_MOTION, kInputFlagPanelPixels, 0, 0,
                             rel.pixels_x, rel.pixels_y, 0, 0, 0, pkt_ts);
            dev->last_mouse_flush_us = now_us ? now_us : pkt_ts;
        }
        rel.pixels_x = rel.pixels_y = 0;
        rel.time_us = 0;
    }

    void arm_motion_timer() {
        if (motion_timer_fd_ < 0) return;
        uint64_t earliest = 0;
        for (const auto* dev : devices_) {
            if (!dev->grabbed || dev->role == ROLE_TOUCHPAD || dev->role == ROLE_STYLUS) continue;
            if (dev->rel.pixels_x != 0.0f || dev->rel.pixels_y != 0.0f) {
                const uint64_t due = dev->last_mouse_flush_us + kMouseMotionCoalesceUs;
                if (earliest == 0 || due < earliest) {
                    earliest = due;
                }
            }
        }
        if (earliest == motion_timer_deadline_us_) return;
        motion_timer_deadline_us_ = earliest;
        struct itimerspec its {};
        if (earliest > 0) {
            its.it_value.tv_sec = static_cast<time_t>(earliest / 1000000ULL);
            its.it_value.tv_nsec = static_cast<long>((earliest % 1000000ULL) * 1000ULL);
            if (its.it_value.tv_sec == 0 && its.it_value.tv_nsec == 0) {
                its.it_value.tv_nsec = 1;
            }
        }
        timerfd_settime(motion_timer_fd_, TFD_TIMER_ABSTIME, &its, nullptr);
    }

    void maybe_flush_mouse_pixels(InputDev* dev, uint64_t now_us, bool force) {
        if (!dev) return;
        auto& rel = dev->rel;
        if (!cfg_.mouse_enabled || (rel.pixels_x == 0.0f && rel.pixels_y == 0.0f)) {
            rel.pixels_x = rel.pixels_y = 0.0f;
            rel.time_us = 0;
            return;
        }
        if (force || dev->last_mouse_flush_us == 0 || now_us < dev->last_mouse_flush_us ||
            (now_us - dev->last_mouse_flush_us) >= kMouseMotionCoalesceUs) {
            flush_mouse_pixels(dev, now_us);
        }
        arm_motion_timer();
    }

    void flush_due_mouse_motion(uint64_t now_us) {
        bool any_flushed = false;
        for (auto* dev : devices_) {
            if (!dev->grabbed || dev->role == ROLE_TOUCHPAD || dev->role == ROLE_STYLUS) continue;
            if (dev->rel.pixels_x == 0.0f && dev->rel.pixels_y == 0.0f) continue;
            if (dev->last_mouse_flush_us == 0 || now_us < dev->last_mouse_flush_us ||
                (now_us - dev->last_mouse_flush_us) >= kMouseMotionCoalesceUs) {
                flush_mouse_pixels(dev, now_us);
                any_flushed = true;
            }
        }
        if (any_flushed || motion_timer_deadline_us_ != 0) {
            arm_motion_timer();
        }
    }

    void flush_all_pending_mouse_pixels(uint64_t now_us) {
        bool any = false;
        for (auto* dev : devices_) {
            if (!dev->grabbed || dev->role == ROLE_TOUCHPAD || dev->role == ROLE_STYLUS) continue;
            if (dev->rel.pixels_x != 0.0f || dev->rel.pixels_y != 0.0f) {
                flush_mouse_pixels(dev, now_us);
                any = true;
            }
        }
        if (any) {
            arm_motion_timer();
        }
    }

    void flush_rel_accumulator(InputDev* dev, uint64_t ts = 0) {
        if (!cfg_.mouse_enabled) {
            dev->rel = {};
            return;
        }
        if (!ts) ts = monotonic_usec();
        accumulate_mouse_report(dev, ts);
        flush_mouse_pixels(dev, ts);
        arm_motion_timer();
        const float scroll_sign = cfg_.mouse_natural_scroll ? -1.0f : 1.0f;
        const float scroll_mult = scroll_sign * cfg_.mouse_scroll_factor;
        // Preserve fractional high-resolution wheel units across reports.
        // Rounding every tick independently would lose motion at low speed
        // and send false axis stops for the discarded units.
        auto wheel = [&](uint32_t axis, float ticks, float& remainder) {
            if (!ticks) return;
            const float sum = ticks * scroll_mult + remainder;
            const int32_t v120 = static_cast<int32_t>(lroundf(sum));
            remainder = sum - static_cast<float>(v120);
            if (!v120) return;
            const float delta = static_cast<float>(v120) / 8.0f;
            const uint16_t flags = kScrollSourceWheel |
                (cfg_.mouse_natural_scroll ? kInputFlagScrollInverted : 0u);
            send_packet_to_k(SHWC_INPUT_SCROLL, flags, axis, v120,
                             axis == kScrollAxisHorizontal ? delta : 0.0f,
                             axis == kScrollAxisVertical ? delta : 0.0f, 0, 0, 0, ts);
        };
        wheel(kScrollAxisVertical, dev->rel.has_hi_v ? -static_cast<float>(dev->rel.wheel_hi_v)
                                                      : -120.0f * dev->rel.wheel_v,
              dev->wheel_remainder_v);
        wheel(kScrollAxisHorizontal, dev->rel.has_hi_h ? static_cast<float>(dev->rel.wheel_hi_h)
                                                       : 120.0f * dev->rel.wheel_h,
              dev->wheel_remainder_h);
        dev->rel = RelAccumulator{};
    }

    void process_key_or_btn_event(InputDev* dev, uint32_t raw_code, int32_t value) {
        if (raw_code >= KEY_CNT) return;

        if (is_pointer_button(raw_code)) {
            int32_t st = value ? 1 : 0;
            if (st) {
                if (!cfg_.mouse_enabled) return;
                uint32_t eff_btn = raw_code;
                if (cfg_.mouse_left_handed) {
                    if (raw_code == BTN_LEFT) eff_btn = BTN_RIGHT;
                    else if (raw_code == BTN_RIGHT) eff_btn = BTN_LEFT;
                }
                if (!dev->btn_down[eff_btn]) {
                    dev->btn_mapped_code[raw_code] = eff_btn;
                    set_pointer_button(dev, eff_btn, true, monotonic_usec());
                }
            } else {
                uint32_t eff_btn = (dev->btn_mapped_code[raw_code] != 0)
                    ? dev->btn_mapped_code[raw_code]
                    : raw_code;
                dev->btn_mapped_code[raw_code] = 0;
                set_pointer_button(dev, eff_btn, false, monotonic_usec());
            }
            return;
        }

        // Ignore other BTN_* tool/misc bits on non-touchpad/non-stylus devices.
        if (raw_code >= BTN_MISC && raw_code < KEY_OK) {
            return;
        }

        uint32_t code = normalize_key_code(dev, raw_code);

        // Track physical state for modifier chord evaluation across all devices.
        if (value == 1) {
            dev->phys_key_down[code] = true;
        } else if (value == 0) {
            dev->phys_key_down[code] = false;
        }

        // Preserve press-time routing on repeats/releases even if modifiers release
        // or Fn-lock toggles before the consumer/hotkey key is released.
        if (value != 1 && dev->swallowed_key_down[raw_code]) {
            if (value == 0) {
                dev->swallowed_key_down[raw_code] = false;
            }
            return;
        }

        if (dev->translated_key_down[raw_code] != 0) {
            if (value == 2) {
                notify_android_user_activity();
                return;
            }
            uint32_t out_code = dev->translated_key_down[raw_code];
            dev->translated_key_down[raw_code] = 0;
            emit_key_up_to_k(dev, out_code, monotonic_usec());
            if (value == 0) {
                return;
            }
        }

        if (dev->passthrough_key_down[raw_code]) {
            if (value == 2) {
                notify_android_user_activity();
                emit_uinput_key(code, 2);
                return;
            }
            dev->passthrough_key_down[raw_code] = false;
            emit_uinput_key(code, 0);
            if (value == 0) {
                return;
            }
        }

        bool ctrl_held = any_phys_key_down(KEY_LEFTCTRL) || any_phys_key_down(KEY_RIGHTCTRL);
        bool alt_held = any_phys_key_down(KEY_LEFTALT) || any_phys_key_down(KEY_RIGHTALT);
        bool meta_held = any_phys_key_down(KEY_LEFTMETA) || any_phys_key_down(KEY_RIGHTMETA);
        bool shift_held = any_phys_key_down(KEY_LEFTSHIFT) || any_phys_key_down(KEY_RIGHTSHIFT);
        bool any_mod_held = ctrl_held || alt_held || meta_held || shift_held;
        const bool is_lenovo_pogo = dev->id.vendor == 0x17ef && dev->id.product == 0x62da;
        if (is_lenovo_pogo && code == KEY_FN) return;

        if (value == 1) {
            // Bare F8 is KEY_SYSRQ on this keyboard. Preserve modified
            // PrintScreen and all external keyboards' configured shortcuts.
            if (is_lenovo_pogo && code == KEY_SYSRQ && !any_mod_held) {
                dev->swallowed_key_down[raw_code] = true;
                send_packet_to_k(SHWC_INPUT_KEY, kInputFlagPogoAction, KEY_SELECTIVE_SCREENSHOT,
                                 1, 0, 0, 0, 0, 0, monotonic_usec());
                return;
            }
            if (is_lenovo_pogo && dev->phys_key_down[KEY_FN] &&
                (code == KEY_SPACE || code == KEY_ESC)) {
                dev->swallowed_key_down[raw_code] = true;
                const uint32_t action = code == KEY_SPACE ? KEY_KBDILLUMUP : KEY_F16;
                notify_android_user_activity();
                emit_uinput_key(action, 1);
                emit_uinput_key(action, 0);
                return;
            }
            // Win + ` : suppress Kickoff (Ctrl tap while Meta held), release Meta, ungrab, switch to Android
            if (code == KEY_GRAVE && meta_held && !ctrl_held && !alt_held && !shift_held) {
                dev->swallowed_key_down[raw_code] = true;
                ungrab_all_devices(true);
                grab_enable_ = false;
                send_hotkey_to_a(HOTKEY_OS_SWITCH_TO_ANDROID);
                return;
            }

            // Win + P : suppress KWin Kickoff, release Meta to KWin, and forward Win+P
            // over Mojito-Hotkey-Passthrough so Android mojito-hotkey opens WinPActivity.
            if (code == KEY_P && meta_held && !ctrl_held && !alt_held && !shift_held) {
                dev->swallowed_key_down[raw_code] = true;
                bool meta_sent = (total_sent_key_refs(KEY_LEFTMETA) > 0 ||
                                  total_sent_key_refs(KEY_RIGHTMETA) > 0);
                if (meta_sent) {
                    ScopedSyntheticRelease synth_guard(in_synthetic_release_);
                    uint64_t ts = monotonic_usec();
                    send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_LEFTCTRL, 1, 0, 0, 0, 0, 0, ts);
                    send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_LEFTCTRL, 0, 0, 0, 0, 0, 0, ts);
                }
                release_modifiers_to_k();
                send_projection_shortcut();
                return;
            }

            // Ctrl + Alt + G : release held modifiers, ungrab immediately, toggle key lock
            if (code == KEY_G && ctrl_held && alt_held && !meta_held && !shift_held) {
                dev->swallowed_key_down[raw_code] = true;
                ungrab_all_devices(true);
                grab_enable_ = false;
                send_hotkey_to_a(HOTKEY_TOGGLE_KEY_LOCK);
                return;
            }

            // Ctrl + Alt + F : release held modifiers to 'K', toggle toolbar (stay grabbed)
            if (code == KEY_F && ctrl_held && alt_held && !meta_held && !shift_held) {
                dev->swallowed_key_down[raw_code] = true;
                release_modifiers_to_k();
                send_hotkey_to_a(HOTKEY_TOGGLE_TOOLBAR);
                return;
            }

            // External USB/BT display-switch key (KEY_SWITCHVIDEOMODE=227):
            // route to Android's Win+P external display mode switcher instead of
            // leaking to single-output KWin/KScreen.
            if (code == KEY_SWITCHVIDEOMODE) {
                dev->swallowed_key_down[raw_code] = true;
                release_modifiers_to_k();
                send_projection_shortcut();
                return;
            }

            // Ctrl + Meta + Esc : toggle software Fn-lock for top-row F1..F12 translation
            if (code == KEY_ESC && ctrl_held && meta_held && !alt_held && !shift_held) {
                dev->swallowed_key_down[raw_code] = true;
                fn_lock_enabled_ = !fn_lock_enabled_;
                fprintf(stderr, "mojito-input-mux: fn_lock=%s\n", fn_lock_enabled_ ? "on" : "off");
                return;
            }

            // Bug 6: Translate modified (or Fn-lock) top-row consumer/action keys to F1..F12
            // BEFORE is_passthrough_key() sends them to Android (never translate physical tablet side rockers).
            // Preserve Shift-only + Brightness/Volume (without Ctrl/Alt/Meta/Fn-lock) so KDE Plasma's
            // native 1% fine-step shortcuts (Shift+Monitor Brightness / Shift+Volume) reach KWin intact.
            // Lenovo 17EF:62DA F1 Vol Mute (KEY_MUTE=113): pass bare press directly to Android
            // uinput so PhoneWindowManager (isLinuxLockKeepActiveKey KEYCODE_VOLUME_MUTE) toggles
            // STREAM_MUSIC mute, KeyboardLedController updates the hardware F1 mute LED live,
            // and mojito_sysctrl -> mojito-dbus-bridge keeps PipeWire sink mute 100% synced.
            if (is_lenovo_pogo && ((code == KEY_MUTE && !any_mod_held) || code == KEY_SLEEP)) {
                notify_android_user_activity();
                dev->passthrough_key_down[raw_code] = true;
                emit_uinput_key(code, 1);
                return;
            }
            const bool shift_only_osd_fine =
                shift_held && !ctrl_held && !alt_held && !meta_held && !fn_lock_enabled_ &&
                (code == KEY_BRIGHTNESSDOWN || code == KEY_BRIGHTNESSUP ||
                 code == KEY_VOLUMEDOWN || code == KEY_VOLUMEUP);
            if (!is_lenovo_pogo && dev->role != ROLE_VOLUME_KEYS && !shift_only_osd_fine && (any_mod_held || fn_lock_enabled_)) {
                uint32_t f_code = translate_action_key_to_f_row(
                    dev->role, dev->is_pogo_kbd, code, dev->is_apple_hid);
                if (f_code != 0) {
                    dev->translated_key_down[raw_code] = static_cast<uint16_t>(f_code);
                    emit_key_down_to_k(dev, f_code, monotonic_usec());
                    return;
                }
            }
        }

        if (is_passthrough_key(dev->role, code)) {
            if (value == 1) {
                notify_android_user_activity();
                dev->passthrough_key_down[raw_code] = true;
                emit_uinput_key(code, 1);
            }
            // Unmatched value==0 / value==2 (not pressed via passthrough) must not be injected.
            return;
        }

        // Forward press (1) / release (0); ignore hardware repeat (2) since KWin generates Wayland repeat,
        // but still refresh Android user activity while holding a key.
        if (value == 2) {
            notify_android_user_activity();
            return;
        }
        if (value == 1) {
            if (!dev->sent_raw_down[raw_code]) {
                dev->sent_raw_down[raw_code] = true;
                emit_key_down_to_k(dev, code, monotonic_usec());
            }
        } else {
            if (!dev->sent_raw_down[raw_code]) {
                return;
            }
            dev->sent_raw_down[raw_code] = false;
            emit_key_up_to_k(dev, code, monotonic_usec());
        }
    }

    uint32_t apply_tp_left_handed(uint32_t btn) const {
        if (!cfg_.touchpad_left_handed) return btn;
        if (btn == BTN_LEFT) return BTN_RIGHT;
        if (btn == BTN_RIGHT) return BTN_LEFT;
        return btn;
    }

    static bool is_slot_finger(const TouchSlot& s) {
        return s.active && !s.is_palm;
    }

    void process_touchpad_event(InputDev* dev, const struct input_event& ev) {
        TouchpadState& tp = dev->tp;
        if (ev.type == EV_ABS) {
            if (tp.has_mt) {
                switch (ev.code) {
                    case ABS_MT_SLOT:
                        tp.cur_slot = std::max(0, std::min(kMaxSlots - 1, ev.value));
                        break;
                    case ABS_MT_TRACKING_ID:
                        if (ev.value >= 0) {
                            tp.slots[tp.cur_slot].active = true;
                            tp.slots[tp.cur_slot].is_palm = false;
                            tp.slots[tp.cur_slot].tracking_id = ev.value;
                            tp.slots[tp.cur_slot].has_prev = false;
                            tp.slots[tp.cur_slot].anchor_x = tp.slots[tp.cur_slot].x;
                            tp.slots[tp.cur_slot].anchor_y = tp.slots[tp.cur_slot].y;
                        } else {
                            tp.slots[tp.cur_slot].active = false;
                            tp.slots[tp.cur_slot].is_palm = false;
                            tp.slots[tp.cur_slot].tracking_id = -1;
                            tp.slots[tp.cur_slot].has_prev = false;
                        }
                        tp.dirty = true;
                        break;
                    case ABS_MT_TOOL_TYPE:
                        tp.slots[tp.cur_slot].is_palm = (ev.value == MT_TOOL_PALM);
                        if (tp.slots[tp.cur_slot].is_palm) {
                            tp.slots[tp.cur_slot].has_prev = false;
                        }
                        tp.dirty = true;
                        break;
                    case ABS_MT_POSITION_X:
                        if (!tp.slots[tp.cur_slot].has_prev) {
                            tp.slots[tp.cur_slot].anchor_x = ev.value;
                        }
                        tp.slots[tp.cur_slot].x = ev.value;
                        tp.dirty = true;
                        break;
                    case ABS_MT_POSITION_Y:
                        if (!tp.slots[tp.cur_slot].has_prev) {
                            tp.slots[tp.cur_slot].anchor_y = ev.value;
                        }
                        tp.slots[tp.cur_slot].y = ev.value;
                        tp.dirty = true;
                        break;
                    default:
                        break;
                }
            } else {
                if (ev.code == ABS_X) {
                    tp.st_x = ev.value;
                    tp.slots[0].x = ev.value;
                    tp.dirty = true;
                } else if (ev.code == ABS_Y) {
                    tp.st_y = ev.value;
                    tp.slots[0].y = ev.value;
                    tp.dirty = true;
                }
            }
        } else if (ev.type == EV_KEY) {
            if (!tp.has_mt && ev.code == BTN_TOUCH) {
                tp.st_touch_down = (ev.value != 0);
                tp.slots[0].active = tp.st_touch_down;
                tp.slots[0].is_palm = false;
                if (!tp.st_touch_down) tp.slots[0].has_prev = false;
                else {
                    tp.slots[0].anchor_x = tp.st_x;
                    tp.slots[0].anchor_y = tp.st_y;
                }
                tp.dirty = true;
            } else if (ev.code == BTN_LEFT || ev.code == BTN_MOUSE) {
                // Defer clickpad button evaluation until EV_SYN SYN_REPORT so all MT slots
                // updated in the same HID frame are applied before choosing BTN_LEFT vs BTN_RIGHT.
                tp.pending_phys_click_valid = true;
                tp.pending_phys_click_down = (ev.value != 0);
                tp.dirty = true;
            } else if (ev.code == BTN_RIGHT || ev.code == BTN_MIDDLE) {
                const uint32_t btn_bit = 1u << (ev.code - BTN_MOUSE);
                const uint64_t ts = report_usec(dev, ev);
                if (ev.value != 0) {
                    if (!cfg_.touchpad_enabled) return;
                    flush_tp_rel_accumulator(dev);
                    stop_touchpad_scroll(tp, ts);
                    cancel_pending_tap_release(dev, ts);
                    const uint32_t eff_btn = apply_tp_left_handed(ev.code);
                    tp.physical_btn_mask |= btn_bit;
                    tp.physical_btn_down = (tp.physical_btn_mask != 0);
                    tp.tap_candidate = false;
                    tp.two_finger_scroll = false;
                    dev->btn_mapped_code[ev.code] = eff_btn;
                    set_pointer_button(dev, eff_btn, true, ts);
                } else {
                    flush_tp_rel_accumulator(dev);
                    tp.physical_btn_mask &= ~btn_bit;
                    tp.physical_btn_down = (tp.physical_btn_mask != 0);
                    const uint32_t eff_btn = (dev->btn_mapped_code[ev.code] != 0)
                        ? dev->btn_mapped_code[ev.code]
                        : ev.code;
                    dev->btn_mapped_code[ev.code] = 0;
                    set_pointer_button(dev, eff_btn, false, ts);
                    if (!tp.physical_btn_down) {
                        for (int i = 0; i < kMaxSlots; ++i) {
                            if (is_slot_finger(tp.slots[i])) {
                                tp.slots[i].anchor_x = tp.slots[i].x;
                                tp.slots[i].anchor_y = tp.slots[i].y;
                                tp.slots[i].prev_x = tp.slots[i].x;
                                tp.slots[i].prev_y = tp.slots[i].y;
                            }
                        }
                    }
                }
            }
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            flush_touchpad_frame(dev, report_usec(dev, ev));
        }
    }

    static int count_active_slots(const TouchpadState& tp) {
        int c = 0;
        for (int i = 0; i < kMaxSlots; ++i) {
            if (is_slot_finger(tp.slots[i])) ++c;
        }
        return c;
    }

    // KWin maps a zero finger delta to wl_pointer.axis_stop. Terminate each
    // axis exactly once, even for a staggered lift or loss of the input grab.
    // Keep two_finger_scroll latched until all fingers lift to avoid jumps.
    void stop_touchpad_scroll(TouchpadState& tp, uint64_t now_us) {
        flush_tp_scroll_accumulator(tp);
        const uint16_t flags = touchpad_scroll_flags();
        if (tp.scroll_sent_v) {
            tp.scroll_sent_v = false;
            send_packet_to_k(SHWC_INPUT_SCROLL, flags, kScrollAxisVertical,
                             0, 0, 0, 0, 0, 0, now_us);
        }
        if (tp.scroll_sent_h) {
            tp.scroll_sent_h = false;
            send_packet_to_k(SHWC_INPUT_SCROLL, flags, kScrollAxisHorizontal,
                             0, 0, 0, 0, 0, 0, now_us);
        }
        tp.scroll_accum_v = tp.scroll_accum_h = 0.0f;
        tp.scroll_axis_lock = 0;
        tp.scroll_opp_accum = 0.0f;
    }

    void flush_touchpad_frame(InputDev* dev, uint64_t now_us = 0) {
        TouchpadState& tp = dev->tp;
        if (!tp.dirty) return;
        tp.dirty = false;

        if (now_us == 0) {
            now_us = monotonic_usec();
        }
        if (tp.tap_btn_pending_release && now_us >= tp.tap_release_deadline_us) {
            cancel_pending_tap_release(dev, now_us);
        }

        const int active_count = count_active_slots(tp);
        if (active_count != 2 || !cfg_.touchpad_enabled || !cfg_.touchpad_two_finger_scroll ||
            (tp.pending_phys_click_valid && tp.pending_phys_click_down)) {
            stop_touchpad_scroll(tp, now_us);
        }
        if (!cfg_.touchpad_enabled) {
            cancel_pending_tap_release(dev, now_us);
            if (tp.physical_btn_down || tp.physical_btn_mask != 0) {
                tp.physical_btn_down = false;
                tp.physical_btn_mask = 0;
                for (uint32_t raw : {static_cast<uint32_t>(BTN_LEFT),
                                     static_cast<uint32_t>(BTN_RIGHT),
                                     static_cast<uint32_t>(BTN_MIDDLE)}) {
                    uint32_t mapped = dev->btn_mapped_code[raw] ? dev->btn_mapped_code[raw] : raw;
                    dev->btn_mapped_code[raw] = 0;
                    set_pointer_button(dev, mapped, false, now_us);
                }
            }
            tp.pending_phys_click_valid = false;
            tp.tap_candidate = false;
            tp.two_finger_scroll = false;
            tp.prev_active_count = active_count;
            return;
        }
        if (active_count > 0 && !in_synthetic_release_) {
            notify_android_user_activity();
            // A pan must wait for real displacement before reporting scroll.
            // Use the contact report to wake the display in parallel, without
            // changing gesture recognition, timestamps or the first delta.
            if (active_count == 2 && tp.prev_active_count < 2 &&
                cfg_.touchpad_two_finger_scroll && !tp.physical_btn_down &&
                !tp.pending_phys_click_valid && !tp.tap_drag_active &&
                !tp.tap_btn_pending_release) {
                notify_hwc_wake(SHWC_INPUT_SCROLL);
            }
        }

        const float span_x = static_cast<float>(std::max(1, tp.x_max - tp.x_min));
        const float span_y = static_cast<float>(std::max(1, tp.y_max - tp.y_min));
        // The Lenovo .idc supplies 26.8 counts/mm for BOTH zero-resolution axes.
        const bool lenovo = dev->id.vendor == 0x17ef && dev->id.product == 0x62da;
        const float res_x = tp.x_res > 0 ? tp.x_res : (lenovo ? 26.8f : span_x / 120.f);
        const float res_y = tp.y_res > 0 ? tp.y_res : (lenovo ? 26.8f : res_x);
        const float y_scale = (tp.x_res > 0 && tp.y_res > 0)
            ? (static_cast<float>(tp.x_res) / static_cast<float>(tp.y_res))
            : (lenovo ? res_x / res_y : clampf((span_x / span_y) / 1.6f, 0.5f, 2.0f));
        // Allow ~1.1 mm of finger drift on Lenovo 1-finger taps (real taps drift 0.7-0.9 mm)
        // while keeping pointer jitter suppression tight (~0.55 mm) for instant glide response.
        const float tap_move_thresh = lenovo
                ? (active_count > 1 || tp.tap_max_fingers > 1 ? 2.f : 1.1f) * res_x
                : std::max(40.0f, span_x * 0.04f);
        const uint64_t tap_timeout_us = lenovo ? 200000ULL : 300000ULL;

        float sum_dx = 0.0f;
        float sum_dy = 0.0f;
        float sum_anchor_dx = 0.0f;
        float sum_anchor_dy = 0.0f;
        float slot_dx[kMaxSlots] {};
        float slot_dy[kMaxSlots] {};
        bool slot_moved[kMaxSlots] {};
        int moved_count = 0;
        float max_anchor_dist = 0.0f;
        float first_dx = 0.0f, first_dy = 0.0f;
        int seen_fingers = 0;
        bool parallel_scroll = false;

        for (int i = 0; i < kMaxSlots; ++i) {
            TouchSlot& s = tp.slots[i];
            if (!is_slot_finger(s)) continue;
            if (!s.has_prev) {
                s.prev_x = s.x;
                s.prev_y = s.y;
                s.anchor_x = s.x;
                s.anchor_y = s.y;
                s.has_prev = true;
            } else {
                const float dx = static_cast<float>(s.x - s.prev_x);
                const float dy = static_cast<float>(s.y - s.prev_y);
                slot_dx[i] = dx;
                slot_dy[i] = dy;
                slot_moved[i] = true;
                sum_dx += dx;
                sum_dy += dy;
                s.prev_x = s.x;
                s.prev_y = s.y;
                ++moved_count;
            }
            const float raw_adx = static_cast<float>(s.x - s.anchor_x);
            const float raw_ady = static_cast<float>(s.y - s.anchor_y);
            sum_anchor_dx += raw_adx;
            sum_anchor_dy += raw_ady;
            const float ady_scaled = raw_ady * y_scale;
            max_anchor_dist = std::max(max_anchor_dist, hypotf(raw_adx, ady_scaled));
            if (active_count == 2 && !tp.two_finger_scroll && !tp.physical_btn_down) {
                const float threshold = std::max(14.0f, res_x * 0.85f);
                auto aligned = [threshold](float a, float b) {
                    return (a > threshold && b > threshold) ||
                           (a < -threshold && b < -threshold);
                };
                if (seen_fingers == 1) {
                    parallel_scroll = aligned(first_dx, raw_adx) || aligned(first_dy, ady_scaled);
                } else {
                    first_dx = raw_adx;
                    first_dy = ady_scaled;
                }
            }
            ++seen_fingers;
        }

        if (tp.pending_phys_click_valid) {
            constexpr uint32_t kLeftBit = 1u << (BTN_LEFT - BTN_MOUSE);
            const bool click_down = tp.pending_phys_click_down;
            tp.pending_phys_click_valid = false;
            flush_tp_rel_accumulator(dev);
            flush_tp_scroll_accumulator(tp);
            if (click_down && !(tp.physical_btn_mask & kLeftBit)) {
                cancel_pending_tap_release(dev, now_us);
                uint32_t btn = BTN_LEFT;
                float click_ax = 0.0f;
                float click_ay = 0.0f;
                int bottom_idx = -1;
                for (int i = 0; i < kMaxSlots; ++i) {
                    if (!is_slot_finger(tp.slots[i])) continue;
                    if (bottom_idx < 0 || tp.slots[i].y > tp.slots[bottom_idx].y ||
                        (tp.slots[i].y == tp.slots[bottom_idx].y &&
                         tp.slots[i].x > tp.slots[bottom_idx].x)) {
                        bottom_idx = i;
                    }
                }
                if (bottom_idx >= 0) {
                    click_ax = static_cast<float>(tp.slots[bottom_idx].x);
                    click_ay = static_cast<float>(tp.slots[bottom_idx].y);
                }
                if (tp.is_buttonpad) {
                    if (cfg_.touchpad_right_click_zone) {
                        // ClickMethodAreas: bottom-most non-palm finger decides bottom-right zone;
                        // 2-finger click-and-drag (thumb in bottom-left + finger dragging) stays BTN_LEFT.
                        if (bottom_idx >= 0) {
                            const float nx = static_cast<float>(tp.slots[bottom_idx].x - tp.x_min) / span_x;
                            const float ny = static_cast<float>(tp.slots[bottom_idx].y - tp.y_min) / span_y;
                            if (nx >= 0.55f && ny >= 0.60f) {
                                btn = BTN_RIGHT;
                            }
                        }
                    } else {
                        // ClickMethodClickfinger: finger count decides button (1=left, 2=right, 3+=middle).
                        if (active_count >= 3) {
                            btn = BTN_MIDDLE;
                        } else if (active_count == 2) {
                            btn = BTN_RIGHT;
                        }
                    }
                }
                btn = apply_tp_left_handed(btn);
                tp.physical_btn_mask |= kLeftBit;
                tp.physical_btn_down = (tp.physical_btn_mask != 0);
                tp.tap_candidate = false;
                tp.two_finger_scroll = false;
                tp.physical_btn_code = btn;
                dev->btn_mapped_code[BTN_LEFT] = btn;
                tp.phys_click_down_usec = now_us;
                tp.phys_click_anchor_x = click_ax;
                tp.phys_click_anchor_y = click_ay;
                set_pointer_button(dev, btn, true, now_us);
            } else if (!click_down && (tp.physical_btn_mask & kLeftBit)) {
                tp.physical_btn_mask &= ~kLeftBit;
                tp.physical_btn_down = (tp.physical_btn_mask != 0);
                const uint32_t mapped = dev->btn_mapped_code[BTN_LEFT]
                    ? dev->btn_mapped_code[BTN_LEFT]
                    : tp.physical_btn_code;
                dev->btn_mapped_code[BTN_LEFT] = 0;
                set_pointer_button(dev, mapped, false, now_us);
                // Re-anchor contacts after finishing a physical click-and-drag so the
                // completed drag displacement never turns into a spurious scroll on release.
                if (!tp.physical_btn_down) {
                    for (int i = 0; i < kMaxSlots; ++i) {
                        if (is_slot_finger(tp.slots[i])) {
                            tp.slots[i].anchor_x = tp.slots[i].x;
                            tp.slots[i].anchor_y = tp.slots[i].y;
                            tp.slots[i].prev_x = tp.slots[i].x;
                            tp.slots[i].prev_y = tp.slots[i].y;
                        }
                    }
                    moved_count = 0;
                    max_anchor_dist = 0.0f;
                    parallel_scroll = false;
                }
            }
        }

        bool reanchored = false;
        if (tp.prev_active_count == 0 && active_count > 0) {
            if (tp.tap_btn_pending_release) {
                if (cfg_.touchpad_tap_and_drag && active_count == 1 && !tp.physical_btn_down &&
                    tp.tap_btn_code == apply_tp_left_handed(BTN_LEFT)) {
                    // Second touch within TapAndDrag window keeps BTN_LEFT held while dragging
                    // (and if lifted quickly without moving, fires a clean double-click).
                    tp.tap_drag_active = true;
                    tp.tap_btn_pending_release = false;
                    tp.tap_release_deadline_us = 0;
                    arm_tap_timer();
                } else {
                    cancel_pending_tap_release(dev, now_us);
                }
            }
            tp.tap_candidate = !tp.physical_btn_down;
            tp.tap_max_fingers = active_count;
            tp.tap_start_usec = now_us;
            tp.two_finger_scroll = false;
            tp.scroll_axis_lock = 0;
            tp.scroll_opp_accum = 0.0f;
            tp.velocity = {};
            tp.scroll_accum_v = 0.0f;
            tp.scroll_accum_h = 0.0f;
            tp.last_motion_usec = now_us;
            reanchored = true;
        } else if (active_count > tp.prev_active_count) {
            if (active_count >= 2 && (tp.tap_btn_pending_release || tp.tap_drag_active)) {
                cancel_pending_tap_release(dev, now_us);
            }
            if (tp.tap_candidate && (now_us - tp.tap_start_usec) <= 220000ULL) {
                tp.tap_max_fingers = std::max(tp.tap_max_fingers, active_count);
            } else {
                tp.tap_candidate = false;
            }
            // Re-anchor remaining slots on finger count change to avoid cursor jump.
            for (int i = 0; i < kMaxSlots; ++i) {
                if (is_slot_finger(tp.slots[i])) {
                    tp.slots[i].prev_x = tp.slots[i].x;
                    tp.slots[i].prev_y = tp.slots[i].y;
                }
            }
            moved_count = 0;
            reanchored = true;
        } else if (active_count < tp.prev_active_count && active_count > 0) {
            // Finger lifted during multi-finger gesture: re-anchor remaining slot to prevent jump.
            for (int i = 0; i < kMaxSlots; ++i) {
                if (is_slot_finger(tp.slots[i])) {
                    tp.slots[i].prev_x = tp.slots[i].x;
                    tp.slots[i].prev_y = tp.slots[i].y;
                }
            }
            moved_count = 0;
            reanchored = true;
        }

        if (tp.last_motion_usec == 0 || reanchored) {
            tp.last_motion_usec = now_us;
        }

        const bool scroll_intent = active_count == 2 && cfg_.touchpad_two_finger_scroll &&
                                   (!cfg_.touchpad_tap_to_click || parallel_scroll);
        if (active_count > 0 && (max_anchor_dist > tap_move_thresh || scroll_intent)) {
            tp.tap_candidate = false;
        }
        if (tp.tap_candidate && (now_us - tp.tap_start_usec) > tap_timeout_us) {
            tp.tap_candidate = false;
        }

        bool emitted_or_tracked_motion = false;
        if (moved_count > 0) {
            float avg_dx = sum_dx / static_cast<float>(moved_count);
            float avg_dy = sum_dy / static_cast<float>(moved_count);

            const bool pointer_move_mode =
                (active_count == 1 && !tp.two_finger_scroll) ||
                ((tp.physical_btn_down || tp.tap_drag_active) && active_count >= 1);

            if (pointer_move_mode) {
                flush_tp_scroll_accumulator(tp);
                float move_dx = avg_dx;
                float move_dy = avg_dy;
                // Keep micro-jitter suppression tight (0.55 mm) while allowing up to 1.1 mm
                // tap drift so pointer glides start immediately without sluggish deadzone.
                bool suppress_click_jitter = lenovo && active_count == 1 &&
                        !tp.physical_btn_down && (max_anchor_dist < 0.15f * res_x ||
                            (cfg_.touchpad_tap_to_click && tp.tap_candidate &&
                             max_anchor_dist < 0.55f * res_x));
                if (tp.physical_btn_down && active_count >= 2) {
                    // ClickPad 2-finger click-and-drag (Item 3A): thumb holds button while second
                    // finger drags. Prefer an active finger outside the bottom click zone (or the
                    // finger with largest delta in this frame) instead of averaging with the thumb.
                    int best_idx = -1;
                    float best_score = -1.0f;
                    for (int i = 0; i < kMaxSlots; ++i) {
                        if (!is_slot_finger(tp.slots[i]) || !slot_moved[i]) continue;
                        const float ny = static_cast<float>(tp.slots[i].y - tp.y_min) / span_y;
                        const float mag = fabsf(slot_dx[i]) + fabsf(slot_dy[i]);
                        const float score = mag + ((ny < 0.72f) ? 1000.0f : 0.0f);
                        if (score > best_score) {
                            best_score = score;
                            best_idx = i;
                        }
                    }
                    if (best_idx >= 0) {
                        move_dx = slot_dx[best_idx];
                        move_dy = slot_dy[best_idx];
                    }
                } else if (tp.physical_btn_down && active_count == 1 &&
                           tp.phys_click_down_usec != 0 &&
                           now_us >= tp.phys_click_down_usec &&
                           (now_us - tp.phys_click_down_usec) < 35000ULL) {
                    // Suppress brief micro-jitter on the clicking finger right at physical switch press.
                    for (int i = 0; i < kMaxSlots; ++i) {
                        if (is_slot_finger(tp.slots[i])) {
                            const float jdx = static_cast<float>(tp.slots[i].x) - tp.phys_click_anchor_x;
                            const float jdy = (static_cast<float>(tp.slots[i].y) - tp.phys_click_anchor_y) * y_scale;
                            if (hypotf(jdx, jdy) < std::max(12.0f, span_x * 0.012f)) {
                                suppress_click_jitter = true;
                            }
                            break;
                        }
                    }
                }
                if (move_dx != 0.0f || move_dy != 0.0f) {
                    emitted_or_tracked_motion = true;
                }
                if (!suppress_click_jitter && (move_dx != 0.0f || move_dy != 0.0f)) {
                    const uint64_t raw_dt_us =
                        (now_us > tp.last_motion_usec) ? (now_us - tp.last_motion_usec) : 0ULL;
                    const float mm_x = move_dx / res_x;
                    const float mm_y = move_dy / res_y;
                    const float gain = tp.velocity.pixelsPerMm(cfg_.touchpad_speed,
                            cfg_.touchpad_accel_adaptive, mm_x, mm_y, raw_dt_us);
                    const float out_dx = mm_x * gain;
                    const float out_dy = mm_y * gain;
                    if (fabsf(out_dx) > 0.005f || fabsf(out_dy) > 0.005f) {
                        if (in_evdev_batch_) {
                            tp.pending_rel_x += out_dx;
                            tp.pending_rel_y += out_dy;
                            tp.pending_rel_ts = now_us;
                        } else {
                            send_packet_to_k(SHWC_INPUT_REL_MOTION,
                                             kInputFlagTouchpad | kInputFlagPanelPixels, 0, 0,
                                             out_dx, out_dy, 0, 0, 0, now_us);
                        }
                    }
                }
            } else if (active_count == 2 && !tp.physical_btn_down && !tp.tap_drag_active &&
                       cfg_.touchpad_two_finger_scroll && !tp.tap_candidate &&
                       (sum_dx != 0.0f || sum_dy != 0.0f) &&
                       (tp.two_finger_scroll || scroll_intent || max_anchor_dist > tap_move_thresh ||
                        (now_us - tp.tap_start_usec) > 300000ULL)) {
                flush_tp_rel_accumulator(dev);
                const bool entering_scroll = !tp.two_finger_scroll;
                tp.two_finger_scroll = true;
                // Preserve initial entry travel on the first scroll frame instead of discarding
                // the ~0.85 mm threshold displacement (eliminates scroll-start hitch).
                float use_dx = entering_scroll ? (sum_anchor_dx / 2.0f) : avg_dx;
                float use_dy = entering_scroll ? (sum_anchor_dy / 2.0f) : avg_dy;

                // Dominant-axis lock eliminates sideways wobble during vertical 2-finger scroll
                // while still allowing diagonal pans and deliberate axis switches (> 3.5 mm).
                const float abs_mm_x = fabsf(use_dx) / res_x;
                const float abs_mm_y = fabsf(use_dy) / res_y;
                if (tp.scroll_axis_lock == 0) {
                    if (abs_mm_y >= 0.4f && abs_mm_y >= abs_mm_x * 2.0f) {
                        tp.scroll_axis_lock = 1;
                        tp.scroll_opp_accum = 0.0f;
                        use_dx = 0.0f;
                    } else if (abs_mm_x >= 0.4f && abs_mm_x >= abs_mm_y * 2.0f) {
                        tp.scroll_axis_lock = 2;
                        tp.scroll_opp_accum = 0.0f;
                        use_dy = 0.0f;
                    }
                } else if (tp.scroll_axis_lock == 1) {
                    tp.scroll_opp_accum += use_dx / res_x;
                    if (fabsf(tp.scroll_opp_accum) >= 3.5f && abs_mm_x > abs_mm_y * 1.5f) {
                        tp.scroll_axis_lock = 0;
                        tp.scroll_opp_accum = 0.0f;
                    } else {
                        if (abs_mm_y > abs_mm_x * 2.0f) {
                            tp.scroll_opp_accum *= 0.85f;
                        }
                        use_dx = 0.0f;
                    }
                } else if (tp.scroll_axis_lock == 2) {
                    tp.scroll_opp_accum += use_dy / res_y;
                    if (fabsf(tp.scroll_opp_accum) >= 3.5f && abs_mm_y > abs_mm_x * 1.5f) {
                        tp.scroll_axis_lock = 0;
                        tp.scroll_opp_accum = 0.0f;
                    } else {
                        if (abs_mm_x > abs_mm_y * 2.0f) {
                            tp.scroll_opp_accum *= 0.85f;
                        }
                        use_dy = 0.0f;
                    }
                }

                const float scroll_sign = cfg_.touchpad_natural_scroll ? -1.0f : 1.0f;
                const float scroll_mult = scroll_sign * cfg_.touchpad_scroll_factor;
                tp.scroll_accum_v += use_dy * (520.0f / span_y) * scroll_mult;
                tp.scroll_accum_h += use_dx * (520.0f / span_x) * scroll_mult;
                const uint16_t flags = touchpad_scroll_flags();
                // deltaV120 is for wheel notches only. With a nonzero v120 KWin
                // rounds or defers small deltas for wl_pointer versions < 8.
                // Use a fine 0.02 threshold so slow 1-count 120 Hz frames emit smoothly
                // on every frame instead of halving cadence to 60 Hz.
                if (fabsf(tp.scroll_accum_v) >= 0.02f) {
                    const float scroll_v = tp.scroll_accum_v;
                    tp.scroll_accum_v = 0.0f;
                    if (in_evdev_batch_) {
                        tp.pending_scroll_v += scroll_v;
                        tp.pending_scroll_ts = now_us;
                    } else {
                        tp.scroll_sent_v = client_k_fd_ >= 0;
                        send_packet_to_k(SHWC_INPUT_SCROLL, flags, kScrollAxisVertical,
                                         0, 0.0f, scroll_v, 0, 0, 0, now_us);
                    }
                }
                if (fabsf(tp.scroll_accum_h) >= 0.02f) {
                    const float scroll_h = tp.scroll_accum_h;
                    tp.scroll_accum_h = 0.0f;
                    if (in_evdev_batch_) {
                        tp.pending_scroll_h += scroll_h;
                        tp.pending_scroll_ts = now_us;
                    } else {
                        tp.scroll_sent_h = client_k_fd_ >= 0;
                        send_packet_to_k(SHWC_INPUT_SCROLL, flags, kScrollAxisHorizontal,
                                         0, scroll_h, 0.0f, 0, 0, 0, now_us);
                    }
                }
                if (sum_dx != 0.0f || sum_dy != 0.0f) {
                    emitted_or_tracked_motion = true;
                }
            }
        }

        if (active_count > 0 && emitted_or_tracked_motion) {
            tp.last_motion_usec = now_us;
        }

        if (tp.prev_active_count > 0 && active_count == 0) {
            const bool clean_tap = cfg_.touchpad_tap_to_click && tp.tap_candidate &&
                                   !tp.physical_btn_down &&
                                   (now_us - tp.tap_start_usec) <= tap_timeout_us;
            if (clean_tap) {
                flush_tp_rel_accumulator(dev);
                flush_tp_scroll_accumulator(tp);
                if (tp.tap_drag_active) {
                    // Quick second tap inside TapAndDrag -> finish first click before firing second.
                    const uint32_t prev_code = tp.tap_btn_code;
                    tp.tap_drag_active = false;
                    set_pointer_button(dev, prev_code, false, now_us);
                }
                const uint32_t raw_btn = (tp.tap_max_fingers >= 3)
                    ? BTN_MIDDLE
                    : ((tp.tap_max_fingers == 2) ? BTN_RIGHT : BTN_LEFT);
                const uint32_t btn = apply_tp_left_handed(raw_btn);
                if (!dev->btn_down[btn]) {
                    set_pointer_button(dev, btn, true, now_us);
                    tp.tap_btn_pending_release = true;
                    tp.tap_btn_code = btn;
                    const bool allow_drag_window = cfg_.touchpad_tap_and_drag &&
                        (btn == apply_tp_left_handed(BTN_LEFT));
                    tp.tap_release_deadline_us = now_us + (allow_drag_window ? 130000ULL : 35000ULL);
                    arm_tap_timer();
                }
            } else if (tp.tap_drag_active) {
                flush_tp_rel_accumulator(dev);
                cancel_pending_tap_release(dev, now_us);
            }
            tp.tap_candidate = false;
            tp.tap_max_fingers = 0;
            tp.two_finger_scroll = false;
            tp.scroll_axis_lock = 0;
            tp.scroll_opp_accum = 0.0f;
            tp.velocity = {};
            tp.scroll_accum_v = 0.0f;
            tp.scroll_accum_h = 0.0f;
        }

        tp.prev_active_count = active_count;
    }

    void release_stylus(StylusState& st, uint64_t ts) {
        if (!st.last_in_proximity) return;
        st.last_in_proximity = false;
        send_packet_to_k(SHWC_INPUT_TABLET_TOOL, 0, BTN_TOOL_PEN, 0,
                         st.last_x, st.last_y, 0, 0, 0, ts);
    }

    void set_panel_rotation(uint8_t value) {
        if (value > 4) value = 0;
        if (value == panel_rotation_) return;
        // Finish an in-flight stroke at its last posted position before changing coordinates.
        ScopedSyntheticRelease synth_guard(in_synthetic_release_);
        const uint64_t ts = monotonic_usec();
        for (auto* dev : devices_) {
            if (dev->stylus.panel_mounted) release_stylus(dev->stylus, ts);
        }
        panel_rotation_ = value;
    }

    void process_stylus_event(InputDev* dev, const struct input_event& ev) {
        StylusState& st = dev->stylus;
        if (ev.type == EV_ABS) {
            switch (ev.code) {
                case ABS_X:
                    st.raw_x = ev.value;
                    st.dirty = true;
                    break;
                case ABS_Y:
                    st.raw_y = ev.value;
                    st.dirty = true;
                    break;
                case ABS_PRESSURE:
                    st.raw_pressure = ev.value;
                    st.dirty = true;
                    break;
                case ABS_TILT_X:
                    st.raw_tilt_x = ev.value;
                    st.dirty = true;
                    break;
                case ABS_TILT_Y:
                    st.raw_tilt_y = ev.value;
                    st.dirty = true;
                    break;
                default:
                    break;
            }
        } else if (ev.type == EV_KEY) {
            if (ev.code == BTN_TOOL_PEN) {
                st.tool_pen = (ev.value != 0);
                st.dirty = true;
            } else if (ev.code == BTN_TOUCH) {
                st.tip_down = (ev.value != 0);
                st.dirty = true;
            } else if (ev.code == BTN_STYLUS) {
                st.btn1_down = (ev.value != 0);
                st.dirty = true;
            } else if (ev.code == BTN_STYLUS2) {
                st.btn2_down = (ev.value != 0);
                st.dirty = true;
            }
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            if (!st.dirty) return;
            st.dirty = false;

            if (!st.tool_pen && !st.tip_down) {
                st.btn1_down = st.btn2_down = false;
                release_stylus(st, monotonic_usec());
                return;
            }
            st.last_in_proximity = true;

            float span_x = static_cast<float>(std::max(1, st.x_max - st.x_min));
            float span_y = static_cast<float>(std::max(1, st.y_max - st.y_min));
            float nx = clampf(static_cast<float>(st.raw_x - st.x_min) / span_x, 0.0f, 1.0f);
            float ny = clampf(static_cast<float>(st.raw_y - st.y_min) / span_y, 0.0f, 1.0f);

            // Match InputDispatcher's physical-to-logical transform. Tilt is a vector.
            const int rotation = st.panel_mounted && panel_rotation_ != 0
                ? panel_rotation_ - 1 : st.default_rotation;
            float tx = static_cast<float>(st.raw_tilt_x);
            float ty = static_cast<float>(st.raw_tilt_y);
            if (rotation & 1) {
                std::swap(nx, ny);
                std::swap(tx, ty);
            }
            if (rotation == 2 || rotation == 3) {
                nx = 1.0f - nx;
                tx = -tx;
            }
            if (rotation == 1 || rotation == 2) {
                ny = 1.0f - ny;
                ty = -ty;
            }
            st.last_x = nx;
            st.last_y = ny;

            float span_p = static_cast<float>(std::max(1, st.p_max - st.p_min));
            float pressure = st.tip_down
                ? clampf(static_cast<float>(st.raw_pressure - st.p_min) / span_p, 0.0f, 1.0f)
                : 0.0f;

            uint16_t flags = kTabletFlagInProximity;
            if (st.tip_down) flags |= kTabletFlagTipDown;
            if (st.btn1_down) flags |= kTabletFlagBtn1;
            if (st.btn2_down) flags |= kTabletFlagBtn2;

            send_packet_to_k(SHWC_INPUT_TABLET_TOOL, flags, BTN_TOOL_PEN, 1,
                             nx, ny, pressure, tx, ty, monotonic_usec());
        }
    }
};

int run_filter_self_test() {
    struct Case {
        const char* name;
        uint16_t bus;
        uint16_t vid;
        uint16_t pid;
        bool expect_never_grab;
    };
    static constexpr Case kCases[] = {
        {"pmic_pwrkey", 0, 0, 0, true},
        {"pmic_pwrkey_bark", 0, 0, 0, true},
        {"pmic_pwrkey_resin_bark", 0, 0, 0, true},
        {"xiaomi-hall", BUS_HOST, 0x0efa, 0x0001, true},
        {"NVTCapacitiveTouchScreen", BUS_I2C, 0, 0, true},
        {"xiaomi keyboard WakeUp", 0, 0x0827, 0x0094, true},
        {"kalama-mtp-snd-card Headset Jack", 0, 0, 0, true},
        {"kalama-mtp-snd-card Button Jack", 0, 0, 0, true},
        {"uinput-fpc", BUS_VIRTUAL, 0x0666, 0x0888, true},
        {"Mojito-Hotkey-Passthrough", BUS_VIRTUAL, 0, 0, true},
        {"gpio-keys", BUS_HOST, 0x0001, 0x0001, false},
        {"pmic_resin", 0, 0, 0, false},
        {"NVTCapacitivePen", BUS_I2C, 0, 0, false},
        {"Lenovo Pogo Keyboard", BUS_VIRTUAL, 0x17ef, 0x62da, false},
        {"Lenovo Pogo Mouse", BUS_VIRTUAL, 0x17ef, 0x62da, false},
        {"Lenovo Pogo Touchpad", BUS_VIRTUAL, 0x17ef, 0x62da, false},
        {"Lenovo Pogo Consumer", BUS_VIRTUAL, 0x17ef, 0x62da, false},
        {"VerifyHID-Kbd", BUS_USB, 0x1234, 0x5678, false},
    };
    for (const auto& c : kCases) {
        bool got = is_never_grab_device(c.name, c.bus, c.vid, c.pid);
        if (got != c.expect_never_grab) {
            fprintf(stderr, "FILTER_TEST_FAIL: %s got=%d expected=%d\n",
                    c.name, got ? 1 : 0, c.expect_never_grab ? 1 : 0);
            return 1;
        }
    }

    // Verify classification on capabilities
    unsigned long ev_bits[NLONGS(EV_CNT)] {};
    unsigned long key_bits[NLONGS(KEY_CNT)] {};
    unsigned long rel_bits[NLONGS(REL_CNT)] {};
    unsigned long abs_bits[NLONGS(ABS_CNT)] {};
    unsigned long prop_bits[NLONGS(INPUT_PROP_CNT)] {};
    ev_bits[EV_KEY / BITS_PER_LONG] |= (1UL << (EV_KEY % BITS_PER_LONG));
    key_bits[KEY_A / BITS_PER_LONG] |= (1UL << (KEY_A % BITS_PER_LONG));
    struct input_id ext_usb {BUS_USB, 0x046d, 0xc52b, 1};
    bool is_xm = false;
    if (classify_device_caps("Logitech USB Keyboard", ext_usb, ev_bits, key_bits,
                             rel_bits, abs_bits, prop_bits, &is_xm) != ROLE_GENERIC_HID) {
        fprintf(stderr, "CLASSIFY_TEST_FAIL: external USB keyboard\n");
        return 1;
    }
    struct input_id bt_hid {BUS_BLUETOOTH, 0x05ac, 0x0255, 1};
    if (classify_device_caps("Magic Keyboard", bt_hid, ev_bits, key_bits,
                             rel_bits, abs_bits, prop_bits, &is_xm) != ROLE_GENERIC_HID) {
        fprintf(stderr, "CLASSIFY_TEST_FAIL: external BT keyboard\n");
        return 1;
    }
    struct input_id internal_misc {BUS_VIRTUAL, 0x9999, 0x1111, 1};
    if (classify_device_caps("AVRCP-Virtual", internal_misc, ev_bits, key_bits,
                             rel_bits, abs_bits, prop_bits, &is_xm) != ROLE_NONE) {
        fprintf(stderr, "CLASSIFY_TEST_FAIL: virtual non-VerifyHID device should not grab\n");
        return 1;
    }
    // Verify top-row F1..F12 translation table
    struct TransCase {
        DeviceRole role;
        bool is_pogo_kbd;
        uint32_t in_code;
        uint32_t expect_f;
    };
    static constexpr TransCase kTransCases[] = {
        {ROLE_CONSUMER, false, KEY_BRIGHTNESSDOWN, KEY_F1},
        {ROLE_CONSUMER, false, KEY_BRIGHTNESSUP, KEY_F2},
        {ROLE_GENERIC_HID, false, KEY_HOMEPAGE, KEY_F1},
        {ROLE_KEYBOARD, true, KEY_F20, KEY_F3},
        {ROLE_CONSUMER, false, KEY_MICMUTE, KEY_F3},
        {ROLE_GENERIC_HID, false, KEY_SEARCH, KEY_F3},
        {ROLE_CONSUMER, false, KEY_PRINT, KEY_F4},
        {ROLE_CONSUMER, false, KEY_SCALE, KEY_F4},
        {ROLE_KEYBOARD, true, KEY_SYSRQ, KEY_F4},
        {ROLE_GENERIC_HID, false, KEY_SYSRQ, 0}, // preserve PrintScreen on external PC kbd
        {ROLE_CONSUMER, false, KEY_DO_NOT_DISTURB, KEY_F5},
        {ROLE_KEYBOARD, true, KEY_F23, KEY_F5},
        {ROLE_CONSUMER, false, KEY_PREVIOUSSONG, KEY_F6},
        {ROLE_CONSUMER, false, KEY_PLAYPAUSE, KEY_F7},
        {ROLE_CONSUMER, false, KEY_NEXTSONG, KEY_F8},
        {ROLE_CONSUMER, false, KEY_MUTE, KEY_F9},
        {ROLE_CONSUMER, false, KEY_VOLUMEDOWN, KEY_F10},
        {ROLE_CONSUMER, false, KEY_VOLUMEUP, KEY_F11},
        {ROLE_CONSUMER, false, KEY_COFFEE, KEY_F12},
        {ROLE_KEYBOARD, true, KEY_F21, KEY_F12},
        {ROLE_CONSUMER, false, KEY_CALC, KEY_F12},
        {ROLE_KEYBOARD, true, KEY_A, 0},
    };
    for (const auto& tc : kTransCases) {
        uint32_t got = translate_action_key_to_f_row(tc.role, tc.is_pogo_kbd, tc.in_code);
        if (got != tc.expect_f) {
            fprintf(stderr, "TRANS_TEST_FAIL: role=%d kbd=%d in=%u got=%u expected=%u\n",
                    tc.role, tc.is_pogo_kbd ? 1 : 0, tc.in_code, got, tc.expect_f);
            return 1;
        }
    }

    // End-to-end key routing, release-order symmetry, Fn-lock, multi-kbd refcounting,
    // touchpad accel/last_motion_usec, wake.sock DGRAM, and input.sock partial-write buffering.
    int k_sv[2] {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, k_sv) != 0) {
        perror("socketpair");
        return 1;
    }

    char wake_tmpl[] = "/tmp/sheng_mux_wake_test_XXXXXX";
    int wake_tmp_fd = mkstemp(wake_tmpl);
    if (wake_tmp_fd < 0) {
        perror("mkstemp");
        close(k_sv[0]);
        close(k_sv[1]);
        return 1;
    }
    close(wake_tmp_fd);
    unlink(wake_tmpl);

    int wake_rx_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    struct sockaddr_un wake_addr {};
    wake_addr.sun_family = AF_UNIX;
    snprintf(wake_addr.sun_path, sizeof(wake_addr.sun_path), "%s", wake_tmpl);
    if (wake_rx_fd < 0 ||
        bind(wake_rx_fd, reinterpret_cast<struct sockaddr*>(&wake_addr), sizeof(wake_addr)) != 0) {
        perror("bind wake_rx_fd");
        close(k_sv[0]);
        close(k_sv[1]);
        if (wake_rx_fd >= 0) close(wake_rx_fd);
        return 1;
    }

    struct PassEv {
        uint32_t code;
        int32_t value;
    };
    std::vector<PassEv> pass_evs;
    auto record_pass = [](uint32_t code, int32_t value, void* ctx) {
        auto* vec = static_cast<std::vector<PassEv>*>(ctx);
        vec->push_back(PassEv{code, value});
    };

    auto drain_k = [&](std::vector<ShwcInputPacket>* out) {
        out->clear();
        std::vector<uint8_t> raw;
        uint8_t buf[4096];
        for (;;) {
            ssize_t r = recv(k_sv[0], buf, sizeof(buf), MSG_DONTWAIT);
            if (r > 0) {
                raw.insert(raw.end(), buf, buf + r);
            } else {
                break;
            }
        }
        if (raw.size() % sizeof(ShwcInputPacket) != 0) {
            fprintf(stderr, "K_STREAM_UNALIGNED: bytes=%zu\n", raw.size());
            return false;
        }
        for (size_t off = 0; off < raw.size(); off += sizeof(ShwcInputPacket)) {
            ShwcInputPacket p {};
            memcpy(&p, raw.data() + off, sizeof(p));
            if (p.magic != kShwcInputMagic) {
                fprintf(stderr, "K_STREAM_BAD_MAGIC: 0x%x\n", p.magic);
                return false;
            }
            out->push_back(p);
        }
        return true;
    };

    InputMux mux("", "", wake_tmpl, true, false, false);
    mux.client_k_fd_ = k_sv[1];
    mux.grab_enable_ = true;
    mux.uinput_test_hook_ = record_pass;
    mux.uinput_test_ctx_ = &pass_evs;

    auto* kbd8 = new InputDev();
    kbd8->path = "/dev/input/event8";
    kbd8->name = "Lenovo Pogo Keyboard";
    kbd8->role = ROLE_KEYBOARD;
    kbd8->is_pogo_kbd = true;
    kbd8->grabbed = true;

    auto* con11 = new InputDev();
    con11->path = "/dev/input/event11";
    con11->name = "Xiaomi Consumer";
    con11->role = ROLE_CONSUMER;
    con11->grabbed = true;

    auto* bt17 = new InputDev();
    bt17->path = "/dev/input/event17";
    bt17->name = "ATK A9 ULTRA MAX 2.0 Keyboard";
    bt17->role = ROLE_GENERIC_HID;
    bt17->grabbed = true;

    auto* tp10 = new InputDev();
    tp10->path = "/dev/input/event10";
    tp10->name = "Xiaomi Touch";
    tp10->role = ROLE_TOUCHPAD;
    tp10->grabbed = true;
    tp10->tp.x_min = 0;
    tp10->tp.x_max = 3047;
    tp10->tp.y_min = 0;
    tp10->tp.y_max = 2031;

    mux.devices_.push_back(kbd8);
    mux.devices_.push_back(con11);
    mux.devices_.push_back(bt17);
    mux.devices_.push_back(tp10);

    std::vector<ShwcInputPacket> pkts;

    // Case 1: Ctrl+Fn+F9 across event8 + event11, releasing Ctrl BEFORE F9 (no stuck KEY_F9!)
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 0);
    if (!drain_k(&pkts) || pkts.size() != 4 ||
        pkts[0].code != KEY_LEFTCTRL || pkts[0].value != 1 ||
        pkts[1].code != KEY_F9 || pkts[1].value != 1 ||
        pkts[2].code != KEY_LEFTCTRL || pkts[2].value != 0 ||
        pkts[3].code != KEY_F9 || pkts[3].value != 0 ||
        !pass_evs.empty()) {
        fprintf(stderr, "BUG6_CTRL_F9_TEST_FAIL: pkts=%zu pass=%zu\n", pkts.size(), pass_evs.size());
        return 1;
    }

    // Verify wake.sock received 'I' input-wake datagram
    char wake_byte = 0;
    if (recv(wake_rx_fd, &wake_byte, 1, MSG_DONTWAIT) != 1 || wake_byte != 'I') {
        fprintf(stderr, "WAKE_SOCK_TEST_FAIL\n");
        return 1;
    }

    // Case 2: Alt+Fn+F4 (KEY_SYSRQ on Xiaomi kbd / KEY_PRINT on consumer) -> Alt+F4
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 1);
    mux.process_key_or_btn_event(kbd8, KEY_SYSRQ, 1);
    mux.process_key_or_btn_event(kbd8, KEY_SYSRQ, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 0);
    if (!drain_k(&pkts) || pkts.size() != 4 ||
        pkts[0].code != KEY_LEFTALT || pkts[1].code != KEY_F4 ||
        pkts[2].code != KEY_F4 || pkts[2].value != 0 ||
        pkts[3].code != KEY_LEFTALT || !pass_evs.empty()) {
        fprintf(stderr, "BUG6_ALT_F4_TEST_FAIL\n");
        return 1;
    }

    // Case 3: Bare Volume/Brightness routes to Linux (KWin/KDE native OSD, ZERO Android uinput),
    // reverse press-mod order (press bare Mute -> press Ctrl -> release Mute) emits clean Mute/Ctrl
    // symmetry with no stray KEY_F9 release, while media transport / mic-mute still pass to uinput.
    mux.process_key_or_btn_event(con11, KEY_VOLUMEUP, 1);
    mux.process_key_or_btn_event(con11, KEY_VOLUMEUP, 0);
    mux.process_key_or_btn_event(con11, KEY_VOLUMEDOWN, 1);
    mux.process_key_or_btn_event(con11, KEY_VOLUMEDOWN, 0);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSUP, 1);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSUP, 0);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSDOWN, 1);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSDOWN, 0);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    mux.process_key_or_btn_event(con11, KEY_PLAYPAUSE, 1);
    mux.process_key_or_btn_event(con11, KEY_PLAYPAUSE, 0);
    mux.process_key_or_btn_event(con11, KEY_MICMUTE, 1);
    mux.process_key_or_btn_event(con11, KEY_MICMUTE, 0);
    if (!drain_k(&pkts) || pkts.size() != 12 ||
        pkts[0].code != KEY_VOLUMEUP || pkts[0].value != 1 ||
        pkts[1].code != KEY_VOLUMEUP || pkts[1].value != 0 ||
        pkts[2].code != KEY_VOLUMEDOWN || pkts[2].value != 1 ||
        pkts[3].code != KEY_VOLUMEDOWN || pkts[3].value != 0 ||
        pkts[4].code != KEY_BRIGHTNESSUP || pkts[4].value != 1 ||
        pkts[5].code != KEY_BRIGHTNESSUP || pkts[5].value != 0 ||
        pkts[6].code != KEY_BRIGHTNESSDOWN || pkts[6].value != 1 ||
        pkts[7].code != KEY_BRIGHTNESSDOWN || pkts[7].value != 0 ||
        pkts[8].code != KEY_MUTE || pkts[8].value != 1 ||
        pkts[9].code != KEY_LEFTCTRL || pkts[9].value != 1 ||
        pkts[10].code != KEY_MUTE || pkts[10].value != 0 ||
        pkts[11].code != KEY_LEFTCTRL || pkts[11].value != 0 ||
        pass_evs.size() != 4 ||
        pass_evs[0].code != KEY_PLAYPAUSE || pass_evs[0].value != 1 ||
        pass_evs[1].code != KEY_PLAYPAUSE || pass_evs[1].value != 0 ||
        pass_evs[2].code != KEY_MICMUTE || pass_evs[2].value != 1 ||
        pass_evs[3].code != KEY_MICMUTE || pass_evs[3].value != 0) {
        fprintf(stderr, "LINUX_OSD_ROUTING_TEST_FAIL: pkts=%zu pass=%zu\n", pkts.size(), pass_evs.size());
        return 1;
    }
    pass_evs.clear();

    // Case 4: Fn-lock toggle (Ctrl+Meta+Esc) translates bare top-row keys to F1..F12
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 1);
    mux.process_key_or_btn_event(kbd8, KEY_ESC, 1);
    mux.process_key_or_btn_event(kbd8, KEY_ESC, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    drain_k(&pkts);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSDOWN, 1);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSDOWN, 0);
    if (!drain_k(&pkts) || pkts.size() != 2 ||
        pkts[0].code != KEY_F1 || pkts[0].value != 1 ||
        pkts[1].code != KEY_F1 || pkts[1].value != 0 ||
        !pass_evs.empty()) {
        fprintf(stderr, "FN_LOCK_TEST_FAIL\n");
        return 1;
    }
    // Toggle Fn-lock back off
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 1);
    mux.process_key_or_btn_event(kbd8, KEY_ESC, 1);
    mux.process_key_or_btn_event(kbd8, KEY_ESC, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    drain_k(&pkts);

    // Case 5: Multi-keyboard modifier refcounting + clean release on ungrab/disconnect
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(bt17, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 1);
    mux.release_dev_held_to_k(bt17); // bt17 disconnects -> Ctrl must remain held via kbd8!
    if (!drain_k(&pkts) || pkts.size() != 2 ||
        pkts[0].code != KEY_LEFTCTRL || pkts[1].code != KEY_F9) {
        fprintf(stderr, "MULTI_KBD_DISCONNECT_TEST_FAIL\n");
        return 1;
    }
    mux.ungrab_all_devices(true); // releasing everything emits F9=0 and LEFTCTRL=0
    if (!drain_k(&pkts) || pkts.size() != 2) {
        fprintf(stderr, "UNGRAB_RELEASE_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Re-enable grab for touchpad & tx tests
    mux.grab_enable_ = true;
    tp10->grabbed = true;

    // The second contact can pre-wake the display, but must never create a
    // pointer or axis event. Remove the time debounce between reports so a
    // repeated notification on a stationary contact would be visible here.
    while (recv(wake_rx_fd, &wake_byte, 1, MSG_DONTWAIT) > 0) {}
    auto check_contact_wake = [&](int fingers, bool expect_wake) {
        for (int i = 0; i < fingers; ++i) {
            auto& slot = tp10->tp.slots[i];
            slot.active = true;
            slot.tracking_id = i + 1;
            slot.x = 500 + i * 200;
            slot.y = 500;
        }
        mux.last_wake_usec_ = 0;
        tp10->tp.dirty = true;
        mux.flush_touchpad_frame(tp10);
        if (expect_wake && (recv(wake_rx_fd, &wake_byte, 1, MSG_DONTWAIT) != 1 ||
                            wake_byte != 'I')) return false;
        return recv(wake_rx_fd, &wake_byte, 1, MSG_DONTWAIT) == -1 &&
               (errno == EAGAIN || errno == EWOULDBLOCK) &&
               drain_k(&pkts) && pkts.empty() && !tp10->tp.two_finger_scroll;
    };
    mux.reset_dev_gesture_state(tp10);
    if (!check_contact_wake(1, false) || !check_contact_wake(2, true) ||
        !check_contact_wake(2, false)) {
        fprintf(stderr, "TP_SECOND_CONTACT_WAKE_FAIL\n");
        return 1;
    }
    mux.reset_dev_gesture_state(tp10);
    if (!check_contact_wake(2, true)) {
        fprintf(stderr, "TP_INITIAL_CONTACT_WAKE_FAIL\n");
        return 1;
    }
    mux.reset_dev_gesture_state(tp10);
    mux.cfg_.touchpad_two_finger_scroll = false;
    if (!check_contact_wake(2, false)) {
        fprintf(stderr, "TP_DISABLED_SCROLL_WAKE_FAIL\n");
        return 1;
    }
    mux.cfg_.touchpad_two_finger_scroll = true;
    mux.reset_dev_gesture_state(tp10);
    tp10->tp.physical_btn_down = true;
    if (!check_contact_wake(2, false)) {
        fprintf(stderr, "TP_DRAG_CONTACT_WAKE_FAIL\n");
        return 1;
    }
    mux.reset_dev_gesture_state(tp10);
    tp10->tp.slots[1].is_palm = true;
    if (!check_contact_wake(2, false)) {
        fprintf(stderr, "TP_PALM_CONTACT_WAKE_FAIL\n");
        return 1;
    }
    mux.reset_dev_gesture_state(tp10);
    {
        ScopedSyntheticRelease synthetic(mux.in_synthetic_release_);
        if (!check_contact_wake(2, false)) {
            fprintf(stderr, "TP_SYNTHETIC_CONTACT_WAKE_FAIL\n");
            return 1;
        }
    }
    mux.reset_dev_gesture_state(tp10);

    // Case 6: Touchpad last_motion_usec update + non-clamped velocity after long rest + scroll accum
    uint64_t t_us = 1000000ULL;
    tp10->tp.slots[0].active = true;
    tp10->tp.slots[0].tracking_id = 1;
    tp10->tp.slots[0].x = 500;
    tp10->tp.slots[0].y = 500;
    tp10->tp.slots[0].has_prev = false;
    tp10->tp.dirty = true;
    mux.flush_touchpad_frame(tp10, t_us);

    // Simulate stationary rest for 2 seconds, then rapid 144Hz swipe (dt = 7ms frames)
    t_us += 2000000ULL;
    tp10->tp.slots[0].x = 530;
    tp10->tp.dirty = true;
    mux.flush_touchpad_frame(tp10, t_us);
    if (tp10->tp.last_motion_usec != t_us) {
        fprintf(stderr, "TP_LAST_MOTION_UPDATE_FAIL\n");
        return 1;
    }
    t_us += 7000ULL;
    tp10->tp.slots[0].x = 560;
    tp10->tp.dirty = true;
    mux.flush_touchpad_frame(tp10, t_us);
    if (!drain_k(&pkts) || pkts.size() != 2) {
        fprintf(stderr, "TP_MOTION_PKT_COUNT_FAIL: %zu\n", pkts.size());
        return 1;
    }
    // 30 counts on a 3047/120 counts/mm pad at sensitivity 0. The
    // recovered frame uses 50 ms, the next frame uses its real 7 ms.
    if (fabsf(pkts[0].x - 12.6304f) > 0.01f ||
        fabsf(pkts[1].x - 33.5678f) > 0.01f) {
        fprintf(stderr, "TP_ACCEL_TEST_FAIL: p0=%.2f p1=%.2f\n", pkts[0].x, pkts[1].x);
        return 1;
    }
    // Two-finger tiny scroll ticks (dx=0, dy=1 per 7ms) must accumulate instead of dropping forever
    mux.reset_dev_gesture_state(tp10);
    t_us += 10000ULL;
    tp10->tp.slots[0].active = true;
    tp10->tp.slots[0].x = 500;
    tp10->tp.slots[0].y = 500;
    tp10->tp.slots[0].has_prev = true;
    tp10->tp.slots[0].prev_x = 500;
    tp10->tp.slots[0].prev_y = 500;
    tp10->tp.slots[1].active = true;
    tp10->tp.slots[1].x = 700;
    tp10->tp.slots[1].y = 500;
    tp10->tp.slots[1].has_prev = true;
    tp10->tp.slots[1].prev_x = 700;
    tp10->tp.slots[1].prev_y = 500;
    tp10->tp.prev_active_count = 2;
    tp10->tp.tap_candidate = false;
    for (int step = 1; step <= 4; ++step) {
        t_us += 7000ULL;
        tp10->tp.slots[0].y += 1;
        tp10->tp.slots[1].y += 1;
        tp10->tp.dirty = true;
        mux.flush_touchpad_frame(tp10, t_us);
    }
    if (!drain_k(&pkts) || pkts.empty() || pkts[0].type != SHWC_INPUT_SCROLL ||
        pkts[0].value != 0 || pkts[0].y == 0 || pkts[0].flags != kTouchpadScrollFlags) {
        fprintf(stderr, "TP_SCROLL_ACCUM_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }
    // Diagonal gesture with a staggered lift: one stop per active axis.
    tp10->tp.slots[0].x += 10;
    tp10->tp.slots[1].x += 10;
    tp10->tp.dirty = true;
    mux.flush_touchpad_frame(tp10, t_us += 7000);
    if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].code != kScrollAxisHorizontal ||
        pkts[0].value != 0 || pkts[0].x == 0) {
        fprintf(stderr, "TP_HORIZONTAL_SCROLL_TEST_FAIL\n");
        return 1;
    }
    tp10->tp.slots[1].active = false;
    tp10->tp.dirty = true;
    mux.flush_touchpad_frame(tp10, t_us += 7000);
    const uint64_t lifted = t_us;
    tp10->tp.slots[0].x += 40;
    tp10->tp.dirty = true;
    mux.flush_touchpad_frame(tp10, t_us += 7000);
    tp10->tp.slots[0].active = false;
    tp10->tp.dirty = true;
    mux.flush_touchpad_frame(tp10, t_us += 7000);
    if (!drain_k(&pkts) || pkts.size() != 2 || pkts[0].code != kScrollAxisVertical ||
        pkts[1].code != kScrollAxisHorizontal) {
        fprintf(stderr, "TP_AXIS_STOP_COUNT_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }
    for (const auto& p : pkts) {
        if (p.time_usec != lifted || p.type != SHWC_INPUT_SCROLL ||
            p.flags != kTouchpadScrollFlags || p.value || p.x || p.y) {
            fprintf(stderr, "TP_AXIS_STOP_EVENT_FAIL\n");
            return 1;
        }
    }
    tp10->tp.scroll_sent_v = true;
    mux.release_dev_held_to_k(tp10);
    mux.release_dev_held_to_k(tp10);
    if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].code != kScrollAxisVertical ||
        pkts[0].flags != kTouchpadScrollFlags || pkts[0].y) {
        fprintf(stderr, "TP_AXIS_RELEASE_FAIL\n");
        return 1;
    }

    // Case 7: input.sock non-blocking TX queue (zero corrupt/dropped packets when socket saturates)
    int tiny_buf = 1024;
    setsockopt(k_sv[1], SOL_SOCKET, SO_SNDBUF, &tiny_buf, sizeof(tiny_buf));
    setsockopt(k_sv[0], SOL_SOCKET, SO_RCVBUF, &tiny_buf, sizeof(tiny_buf));
    constexpr int kBurstPkts = 300;
    for (int i = 0; i < kBurstPkts; ++i) {
        mux.send_packet_to_k(SHWC_INPUT_REL_MOTION, 0, static_cast<uint32_t>(i), 0,
                             1.0f, 0.0f, 0, 0, 0, t_us + static_cast<uint64_t>(i));
    }
    std::vector<uint8_t> stream_raw;
    const size_t expect_bytes = static_cast<size_t>(kBurstPkts) * sizeof(ShwcInputPacket);
    for (int pass = 0; pass < 128 && stream_raw.size() < expect_bytes; ++pass) {
        uint8_t buf[4096];
        for (;;) {
            ssize_t r = recv(k_sv[0], buf, sizeof(buf), MSG_DONTWAIT);
            if (r > 0) {
                stream_raw.insert(stream_raw.end(), buf, buf + r);
            } else {
                break;
            }
        }
        mux.flush_client_k_tx();
    }
    if (stream_raw.size() != expect_bytes) {
        fprintf(stderr, "TX_BUFFER_COUNT_FAIL: got_bytes=%zu expected=%zu rem_tx=%zu\n",
                stream_raw.size(), expect_bytes, mux.k_tx_buf_.size() - mux.k_tx_off_);
        return 1;
    }
    for (int i = 0; i < kBurstPkts; ++i) {
        ShwcInputPacket p {};
        memcpy(&p, stream_raw.data() + static_cast<size_t>(i) * sizeof(p), sizeof(p));
        if (p.magic != kShwcInputMagic || p.code != static_cast<uint32_t>(i)) {
            fprintf(stderr, "TX_BUFFER_ORDER_FAIL at %d: magic=0x%x code=%u\n",
                    i, p.magic, p.code);
            return 1;
        }
    }
    if (!mux.k_tx_buf_.empty() || mux.k_tx_off_ != 0) {
        fprintf(stderr, "TX_BUFFER_NOT_DRAINED: size=%zu off=%zu\n",
                mux.k_tx_buf_.size(), mux.k_tx_off_);
        return 1;
    }

    // Case 8: High-rate (8KHz) mouse EV_REL batch coalescing + pre-click flush order
    auto* mouse26 = new InputDev();
    mouse26->path = "/dev/input/event26";
    mouse26->name = "Compx Wireless mouse 8k NANO dongle-L Mouse";
    mouse26->role = ROLE_GENERIC_HID;
    mouse26->grabbed = true;
    mouse26->has_mono_clock = true;
    mux.devices_.push_back(mouse26);

    for (int i = 0; i < 5; ++i) {
        struct input_event ex {};
        ex.type = EV_REL;
        ex.code = REL_X;
        ex.value = 3;
        struct input_event ey {};
        ey.type = EV_REL;
        ey.code = REL_Y;
        ey.value = -2;
        struct input_event es {};
        es.type = EV_SYN;
        es.code = SYN_REPORT;
        es.time.tv_sec = 3;
        es.time.tv_usec = i * 8000;
        mux.process_input_event(mouse26, ex);
        mux.process_input_event(mouse26, ey);
        mux.process_input_event(mouse26, es);
    }
    struct input_event btn_dn {};
    btn_dn.type = EV_KEY;
    btn_dn.code = BTN_LEFT;
    btn_dn.value = 1;
    mux.process_input_event(mouse26, btn_dn);
    struct input_event btn_up {};
    btn_up.type = EV_KEY;
    btn_up.code = BTN_LEFT;
    btn_up.value = 0;
    mux.process_input_event(mouse26, btn_up);
    mux.flush_rel_accumulator(mouse26);

    if (!drain_k(&pkts) || pkts.size() != 3 ||
        pkts[0].type != SHWC_INPUT_REL_MOTION ||
        fabsf(pkts[0].x - 30.624f) > 0.001f || fabsf(pkts[0].y + 20.416f) > 0.001f ||
        pkts[1].type != SHWC_INPUT_POINTER_BTN || pkts[1].code != BTN_LEFT || pkts[1].value != 1 ||
        pkts[2].type != SHWC_INPUT_POINTER_BTN || pkts[2].code != BTN_LEFT || pkts[2].value != 0) {
        fprintf(stderr, "MOUSE_8K_COALESCE_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    int normal_buf = 65536;
    setsockopt(k_sv[1], SOL_SOCKET, SO_SNDBUF, &normal_buf, sizeof(normal_buf));
    setsockopt(k_sv[0], SOL_SOCKET, SO_RCVBUF, &normal_buf, sizeof(normal_buf));

    // Case 9: T88-2.4G (05ac:024f Apple HID) F1..F12 fallback translation (no Xiaomi off-by-one!)
    // + uniform KEY_BACK (158) -> KEY_ESC (1) on Lenovo Pogo Keyboard, Lenovo Pogo Consumer, and T88-2.4G,
    // while mouse-only consumer nodes do NOT remap KEY_BACK -> KEY_ESC.
    {
        struct input_id t88_id {BUS_USB, 0x05ac, 0x024f, 0x0100};
        bool t88_xm = false, t88_apple = false, t88_remap = false;
        if (classify_device_caps("T88-2.4G", t88_id, ev_bits, key_bits, rel_bits, abs_bits,
                                 prop_bits, &t88_xm, &t88_apple, &t88_remap) != ROLE_GENERIC_HID ||
            t88_xm || !t88_apple || !t88_remap) {
            fprintf(stderr, "T88_CLASSIFY_TEST_FAIL: xm=%d apple=%d remap=%d\n",
                    t88_xm ? 1 : 0, t88_apple ? 1 : 0, t88_remap ? 1 : 0);
            return 1;
        }
        struct input_id xm_con_id {BUS_VIRTUAL, 0x17ef, 0x62da, 0};
        unsigned long pogo_con_keys[NLONGS(KEY_CNT)] {};
        pogo_con_keys[KEY_VOLUMEUP / BITS_PER_LONG] |= (1UL << (KEY_VOLUMEUP % BITS_PER_LONG));
        pogo_con_keys[KEY_BACK / BITS_PER_LONG] |= (1UL << (KEY_BACK % BITS_PER_LONG));
        bool con_xm = false, con_apple = false, con_remap = false;
        if (classify_device_caps("Lenovo Consumer", xm_con_id, ev_bits, pogo_con_keys, rel_bits,
                                 abs_bits, prop_bits, &con_xm, &con_apple, &con_remap) != ROLE_CONSUMER ||
            !con_remap) {
            fprintf(stderr, "XIAOMI_CONSUMER_REMAP_TEST_FAIL\n");
            return 1;
        }
        // Pure consumer mouse/dock node (only KEY_VOLUMEUP, no keyboard modifiers or pointer)
        // must NOT be hijacked (ROLE_NONE) and must NOT remap KEY_BACK.
        unsigned long mouse_con_keys[NLONGS(KEY_CNT)] {};
        mouse_con_keys[KEY_VOLUMEUP / BITS_PER_LONG] |= (1UL << (KEY_VOLUMEUP % BITS_PER_LONG));
        struct input_id compx_id {BUS_USB, 0x373b, 0x11fe, 0x0111};
        bool mc_xm = false, mc_apple = false, mc_remap = false;
        if (classify_device_caps("Compx Consumer Control", compx_id, ev_bits, mouse_con_keys,
                                 rel_bits, abs_bits, prop_bits, &mc_xm, &mc_apple, &mc_remap) != ROLE_NONE ||
            mc_remap) {
            fprintf(stderr, "MOUSE_CONSUMER_REMAP_TEST_FAIL: remap=%d\n", mc_remap ? 1 : 0);
            return 1;
        }

        // Verify all 12 Apple HID fnmode=1 -> F1..F12 codes
        static constexpr struct { uint32_t in_c; uint32_t exp_f; } kAppleF[] = {
            {KEY_BRIGHTNESSDOWN, KEY_F1}, {KEY_BRIGHTNESSUP, KEY_F2},
            {KEY_SCALE, KEY_F3},          {KEY_DASHBOARD, KEY_F4},
            {KEY_KBDILLUMDOWN, KEY_F5},   {KEY_KBDILLUMUP, KEY_F6},
            {KEY_PREVIOUSSONG, KEY_F7},   {KEY_PLAYPAUSE, KEY_F8},
            {KEY_NEXTSONG, KEY_F9},       {KEY_MUTE, KEY_F10},
            {KEY_VOLUMEDOWN, KEY_F11},    {KEY_VOLUMEUP, KEY_F12},
        };
        for (const auto& af : kAppleF) {
            uint32_t got = translate_action_key_to_f_row(ROLE_GENERIC_HID, false, af.in_c, true);
            if (got != af.exp_f) {
                fprintf(stderr, "APPLE_F_ROW_TEST_FAIL: in=%u got=%u exp=%u\n",
                        af.in_c, got, af.exp_f);
                return 1;
            }
        }
    }

    auto* t88 = new InputDev();
    t88->path = "/dev/input/event16";
    t88->name = "T88-2.4G";
    t88->id = {BUS_USB, 0x05ac, 0x024f, 0x0100};
    t88->role = ROLE_GENERIC_HID;
    t88->is_apple_hid = true;
    t88->remap_back_to_esc = true;
    t88->grabbed = true;
    mux.devices_.push_back(t88);

    kbd8->remap_back_to_esc = true;
    kbd8->grabbed = true;
    con11->remap_back_to_esc = true;
    con11->grabbed = true;
    pass_evs.clear();

    // T88 Alt+F4 (KEY_DASHBOARD under fnmode=1) -> Alt+KEY_F4; T88 KEY_BACK -> KEY_ESC;
    // Xiaomi Consumer KEY_BACK -> KEY_ESC
    mux.process_key_or_btn_event(t88, KEY_LEFTALT, 1);
    mux.process_key_or_btn_event(t88, KEY_DASHBOARD, 1);
    mux.process_key_or_btn_event(t88, KEY_LEFTALT, 0); // release mod BEFORE key
    mux.process_key_or_btn_event(t88, KEY_DASHBOARD, 0);
    mux.process_key_or_btn_event(t88, KEY_BACK, 1);
    mux.process_key_or_btn_event(t88, KEY_BACK, 0);
    mux.process_key_or_btn_event(con11, KEY_BACK, 1);
    mux.process_key_or_btn_event(con11, KEY_BACK, 0);
    if (!drain_k(&pkts) || pkts.size() != 8 ||
        pkts[0].code != KEY_LEFTALT || pkts[0].value != 1 ||
        pkts[1].code != KEY_F4 || pkts[1].value != 1 ||
        pkts[2].code != KEY_LEFTALT || pkts[2].value != 0 ||
        pkts[3].code != KEY_F4 || pkts[3].value != 0 ||
        pkts[4].code != KEY_ESC || pkts[4].value != 1 ||
        pkts[5].code != KEY_ESC || pkts[5].value != 0 ||
        pkts[6].code != KEY_ESC || pkts[6].value != 1 ||
        pkts[7].code != KEY_ESC || pkts[7].value != 0) {
        fprintf(stderr, "T88_AND_BACK_ESC_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Case 10: Release ordering (non-modifiers strictly BEFORE modifiers across devices)
    // + Ctrl+Alt+F modifier release symmetry + solo Meta ungrab Kickoff suppression.
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 1);
    mux.process_key_or_btn_event(kbd8, KEY_F, 1); // Ctrl+Alt+F -> releases Ctrl & Alt, swallows F
    mux.process_key_or_btn_event(kbd8, KEY_F, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    if (!drain_k(&pkts) || pkts.size() != 4 ||
        pkts[0].code != KEY_LEFTCTRL || pkts[0].value != 1 ||
        pkts[1].code != KEY_LEFTALT || pkts[1].value != 1 ||
        pkts[2].code != KEY_LEFTCTRL || pkts[2].value != 0 ||
        pkts[3].code != KEY_LEFTALT || pkts[3].value != 0 ||
        kbd8->sent_raw_down[KEY_LEFTCTRL] || kbd8->sent_raw_down[KEY_LEFTALT] ||
        kbd8->swallowed_key_down[KEY_F]) {
        fprintf(stderr, "CTRL_ALT_F_SYMMETRY_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Cross-device ungrab ordering: Ctrl on kbd8 (earlier in devices_) + A on t88 -> A MUST release before Ctrl!
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(t88, KEY_A, 1);
    drain_k(&pkts);
    mux.ungrab_all_devices(true);
    if (!drain_k(&pkts) || pkts.size() != 2 ||
        pkts[0].code != KEY_A || pkts[0].value != 0 ||
        pkts[1].code != KEY_LEFTCTRL || pkts[1].value != 0) {
        fprintf(stderr, "UNGRAB_ORDER_TEST_FAIL: pkts=%zu p0=%u p1=%u\n",
                pkts.size(), pkts.size() > 0 ? pkts[0].code : 0,
                pkts.size() > 1 ? pkts[1].code : 0);
        return 1;
    }

    // Solo Meta held on ungrab (e.g. Win+` or Win+P focus loss) emits LeftCtrl tap before Meta UP
    mux.grab_enable_ = true;
    t88->grabbed = true;
    kbd8->grabbed = true;
    con11->grabbed = true;
    mux.process_key_or_btn_event(t88, KEY_LEFTMETA, 1);
    drain_k(&pkts);
    mux.process_key_or_btn_event(t88, KEY_GRAVE, 1); // Win+` triggers ungrab_all_devices(true)
    if (!drain_k(&pkts) || pkts.size() != 3 ||
        pkts[0].code != KEY_LEFTCTRL || pkts[0].value != 1 ||
        pkts[1].code != KEY_LEFTCTRL || pkts[1].value != 0 ||
        pkts[2].code != KEY_LEFTMETA || pkts[2].value != 0 ||
        t88->grabbed) {
        fprintf(stderr, "WIN_GRAVE_KICKOFF_SUPPRESS_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Case 11: SYN_DROPPED recovery releases dropped modifiers/keys/translated/buttons/passthrough
    // while keeping still-held keys active!
    mux.grab_enable_ = true;
    kbd8->grabbed = true;
    con11->grabbed = true;
    t88->grabbed = true;
    pass_evs.clear();
    mux.process_key_or_btn_event(kbd8, KEY_LEFTSHIFT, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 1);
    mux.process_key_or_btn_event(kbd8, KEY_A, 1);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 1); // translated -> KEY_F9 while mods held
    drain_k(&pkts);
    // Simulate kernel SYN_DROPPED where Shift & A & Mute already released, only LeftAlt still down
    unsigned long kbd8_kkeys[NLONGS(KEY_CNT)] {};
    kbd8_kkeys[KEY_LEFTALT / BITS_PER_LONG] |= (1UL << (KEY_LEFTALT % BITS_PER_LONG));
    unsigned long empty_kkeys[NLONGS(KEY_CNT)] {};
    mux.handle_syn_dropped(kbd8, kbd8_kkeys);
    mux.handle_syn_dropped(con11, empty_kkeys);
    if (!drain_k(&pkts) || pkts.size() != 3 ||
        pkts[0].code != KEY_A || pkts[0].value != 0 ||
        pkts[1].code != KEY_LEFTSHIFT || pkts[1].value != 0 ||
        pkts[2].code != KEY_F9 || pkts[2].value != 0 ||
        !kbd8->phys_key_down[KEY_LEFTALT] || kbd8->phys_key_down[KEY_LEFTSHIFT] ||
        !kbd8->sent_raw_down[KEY_LEFTALT] || kbd8->sent_raw_down[KEY_LEFTSHIFT]) {
        fprintf(stderr, "SYN_DROPPED_RECOVERY_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 0);
    drain_k(&pkts);

    // The corrupted tail can be split over two reads. Deliver only the
    // events after SYN_REPORT. Keyboard and mouse reports are independent.
    {
        input_event lost[5] {};
        lost[0].type = EV_SYN; lost[0].code = SYN_DROPPED;
        lost[1].type = EV_KEY; lost[1].code = KEY_B; lost[1].value = 1;
        lost[2].type = EV_SYN; lost[2].code = SYN_REPORT;
        lost[3].type = EV_KEY; lost[3].code = KEY_A; lost[3].value = 1;
        lost[4].type = EV_KEY; lost[4].code = KEY_A; lost[4].value = 0;
        mux.process_evdev_batch(kbd8, lost, 1);
        mux.process_evdev_batch(t88, lost + 3, 2);
        mux.process_evdev_batch(kbd8, lost + 1, 4);
        if (!drain_k(&pkts) || pkts.size() != 4 ||
            pkts[0].code != KEY_A || pkts[1].code != KEY_A ||
            pkts[2].code != KEY_A || pkts[3].code != KEY_A ||
            kbd8->sent_raw_down[KEY_B]) {
            fprintf(stderr, "CORRUPT_EVDEV_TAIL_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }
    }
    {
        const auto old = mux.cfg_.mouse_left_handed;
        mux.cfg_.mouse_left_handed = true;
        unsigned long left[NLONGS(KEY_CNT)] {};
        left[BTN_LEFT / BITS_PER_LONG] |= 1UL << (BTN_LEFT % BITS_PER_LONG);
        mux.process_key_or_btn_event(mouse26, BTN_LEFT, 1);
        mux.handle_syn_dropped(mouse26, left);
        if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].code != BTN_RIGHT ||
            pkts[0].value != 1 || !mouse26->btn_down[BTN_RIGHT]) {
            fprintf(stderr, "MOUSE_HELD_AFTER_LOSS_FAIL\n");
            return 1;
        }
        mux.handle_syn_dropped(mouse26, empty_kkeys);
        mux.process_key_or_btn_event(mouse26, BTN_LEFT, 0);
        if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].code != BTN_RIGHT ||
            pkts[0].value || mouse26->btn_down[BTN_RIGHT]) {
            fprintf(stderr, "MOUSE_RELEASE_AFTER_LOSS_FAIL\n");
            return 1;
        }
        mux.cfg_.mouse_left_handed = old;
    }

    // Case 12: Per-event pending_grab_wait_keys clears mid-batch (zero dropped keys after trigger UP)
    // + stale pre-grab timestamp filtering discards pre-grab replay.
    t88->grabbed = false;
    t88->pending_grab = true;
    memset(t88->pending_grab_wait_keys, 0, sizeof(t88->pending_grab_wait_keys));
    t88->pending_grab_wait_keys[KEY_LEFTCTRL] = true;
    t88->pending_grab_wait_keys[KEY_G] = true;
    t88->pending_grab_wait_count = 2;
    struct input_event batch[4] {};
    batch[0].type = EV_KEY; batch[0].code = KEY_G;        batch[0].value = 0; // trigger UP
    batch[1].type = EV_KEY; batch[1].code = KEY_LEFTCTRL; batch[1].value = 0; // last trigger UP -> immediate grab!
    batch[2].type = EV_KEY; batch[2].code = KEY_A;        batch[2].value = 1; // must NOT be dropped!
    batch[3].type = EV_KEY; batch[3].code = KEY_A;        batch[3].value = 0;
    mux.process_evdev_batch(t88, batch, 4);
    if (!t88->grabbed || t88->pending_grab ||
        !drain_k(&pkts) || pkts.size() != 2 ||
        pkts[0].code != KEY_A || pkts[0].value != 1 ||
        pkts[1].code != KEY_A || pkts[1].value != 0) {
        fprintf(stderr, "PENDING_GRAB_MIDBATCH_TEST_FAIL: grabbed=%d pkts=%zu\n",
                t88->grabbed ? 1 : 0, pkts.size());
        return 1;
    }

    // Stale pre-grab event timestamp filter (ev_us < grab_mono_usec discarded; >= forwarded)
    t88->has_mono_clock = true;
    t88->grab_mono_usec = 5000000ULL;
    struct input_event ts_batch[3] {};
    ts_batch[0].time.tv_sec = 4; ts_batch[0].time.tv_usec = 999000;
    ts_batch[0].type = EV_KEY; ts_batch[0].code = KEY_Z; ts_batch[0].value = 1; // stale!
    ts_batch[1].time.tv_sec = 5; ts_batch[1].time.tv_usec = 1000;
    ts_batch[1].type = EV_KEY; ts_batch[1].code = KEY_B; ts_batch[1].value = 1; // fresh!
    ts_batch[2].time.tv_sec = 5; ts_batch[2].time.tv_usec = 2000;
    ts_batch[2].type = EV_KEY; ts_batch[2].code = KEY_B; ts_batch[2].value = 0;
    mux.process_evdev_batch(t88, ts_batch, 3);
    if (!drain_k(&pkts) || pkts.size() != 2 ||
        pkts[0].code != KEY_B || pkts[0].value != 1 ||
        pkts[1].code != KEY_B || pkts[1].value != 0) {
        fprintf(stderr, "STALE_PREGRAB_TS_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Case 13: swallowed_key_down indexed by raw_code for Xiaomi KEY_BACK (158) in Ctrl+Meta+Esc
    // + unmatched passthrough UP never injected into uinput
    pass_evs.clear();
    mux.process_key_or_btn_event(con11, KEY_PLAYPAUSE, 0); // unmatched UP -> must not emit uinput!
    if (!pass_evs.empty()) {
        fprintf(stderr, "UNMATCHED_PASSTHROUGH_UP_TEST_FAIL: pass=%zu\n", pass_evs.size());
        return 1;
    }
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 1);
    mux.process_key_or_btn_event(kbd8, KEY_BACK, 1); // remaps to KEY_ESC -> toggles fn_lock & swallows raw_code=158
    mux.process_key_or_btn_event(kbd8, KEY_BACK, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    if (!mux.fn_lock_enabled_ || kbd8->swallowed_key_down[KEY_BACK] ||
        !drain_k(&pkts) || pkts.size() != 4) {
        fprintf(stderr, "SWALLOWED_RAW_CODE_TEST_FAIL: fn_lock=%d pkts=%zu\n",
                mux.fn_lock_enabled_ ? 1 : 0, pkts.size());
        return 1;
    }
    mux.fn_lock_enabled_ = false;

    // Case 14: TX queue sheds replaceable REL_MOTION under congestion while preserving KEY releases!
    {
        const size_t fill_pkts = ((kMaxClientKTxBytes * 3) / 4) / sizeof(ShwcInputPacket) + 2;
        ShwcInputPacket dummy {};
        dummy.magic = kShwcInputMagic;
        dummy.type = SHWC_INPUT_REL_MOTION;
        const auto* raw_dummy = reinterpret_cast<const uint8_t*>(&dummy);
        mux.k_tx_buf_.clear();
        mux.k_tx_off_ = 0;
        for (size_t i = 0; i < fill_pkts; ++i) {
            mux.k_tx_buf_.insert(mux.k_tx_buf_.end(), raw_dummy, raw_dummy + sizeof(dummy));
        }
        // Temporarily detach socket recv drain by blocking with tiny sndbuf or checking queue directly
        int saved_k = mux.client_k_fd_;
        // Use a full non-blocking pipe/socket pair to force queue append without draining
        int full_sv[2] {-1, -1};
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, full_sv) != 0) {
            return 1;
        }
        int tiny = 1024;
        setsockopt(full_sv[1], SOL_SOCKET, SO_SNDBUF, &tiny, sizeof(tiny));
        setsockopt(full_sv[0], SOL_SOCKET, SO_RCVBUF, &tiny, sizeof(tiny));
        // Fill kernel buffer so send() returns EAGAIN
        char junk[4096] {};
        while (send(full_sv[1], junk, sizeof(junk), MSG_DONTWAIT) > 0) {}
        mux.client_k_fd_ = full_sv[1];

        size_t before_motion = mux.k_tx_buf_.size();
        mux.send_packet_to_k(SHWC_INPUT_REL_MOTION, 0, 0, 0, 5.0f, 5.0f, 0, 0, 0, t_us);
        size_t after_motion = mux.k_tx_buf_.size();
        mux.send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_LEFTSHIFT, 0, 0, 0, 0, 0, 0, t_us);
        size_t after_key = mux.k_tx_buf_.size();

        mux.k_tx_buf_.clear();
        mux.k_tx_off_ = 0;
        mux.client_k_fd_ = saved_k;
        close(full_sv[0]);
        close(full_sv[1]);

        if (after_motion != before_motion || after_key != before_motion + sizeof(ShwcInputPacket)) {
            fprintf(stderr, "TX_KEY_PRIORITY_TEST_FAIL: before=%zu after_m=%zu after_k=%zu\n",
                    before_motion, after_motion, after_key);
            return 1;
        }
    }

    // Case 15: Strict ROLE_VOLUME_KEYS guard (gpio-keys/pmic_resin with ONLY volume keys -> ROLE_VOLUME_KEYS;
    // any KEY_POWER or non-volume key -> ROLE_NONE) + direct KWin routing even with Fn-lock ON!
    {
        unsigned long vol_ev[NLONGS(EV_CNT)] {};
        unsigned long vol_up_keys[NLONGS(KEY_CNT)] {};
        unsigned long vol_dn_keys[NLONGS(KEY_CNT)] {};
        unsigned long vol_pwr_keys[NLONGS(KEY_CNT)] {};
        vol_ev[EV_KEY / BITS_PER_LONG] |= (1UL << (EV_KEY % BITS_PER_LONG));
        vol_up_keys[KEY_VOLUMEUP / BITS_PER_LONG] |= (1UL << (KEY_VOLUMEUP % BITS_PER_LONG));
        vol_dn_keys[KEY_VOLUMEDOWN / BITS_PER_LONG] |= (1UL << (KEY_VOLUMEDOWN % BITS_PER_LONG));
        vol_pwr_keys[KEY_VOLUMEUP / BITS_PER_LONG] |= (1UL << (KEY_VOLUMEUP % BITS_PER_LONG));
        vol_pwr_keys[KEY_POWER / BITS_PER_LONG] |= (1UL << (KEY_POWER % BITS_PER_LONG));

        struct input_id host_id {BUS_HOST, 0x0001, 0x0001, 0x0100};
        if (classify_device_caps("gpio-keys", host_id, vol_ev, vol_up_keys, rel_bits, abs_bits,
                                 prop_bits, &is_xm) != ROLE_VOLUME_KEYS ||
            classify_device_caps("pmic_resin", host_id, vol_ev, vol_dn_keys, rel_bits, abs_bits,
                                 prop_bits, &is_xm) != ROLE_VOLUME_KEYS ||
            classify_device_caps("gpio-keys", host_id, vol_ev, vol_pwr_keys, rel_bits, abs_bits,
                                 prop_bits, &is_xm) != ROLE_NONE ||
            classify_device_caps("pmic_pwrkey", host_id, vol_ev, vol_pwr_keys, rel_bits, abs_bits,
                                 prop_bits, &is_xm) != ROLE_NONE) {
            fprintf(stderr, "VOLUME_KEYS_CLASSIFY_TEST_FAIL\n");
            return 1;
        }

        auto* gpio0 = new InputDev();
        gpio0->path = "/dev/input/event0";
        gpio0->name = "gpio-keys";
        gpio0->role = ROLE_VOLUME_KEYS;
        gpio0->grabbed = true;
        mux.devices_.push_back(gpio0);

        mux.fn_lock_enabled_ = true;
        pass_evs.clear();
        drain_k(&pkts);
        mux.process_key_or_btn_event(gpio0, KEY_VOLUMEUP, 1);
        mux.process_key_or_btn_event(gpio0, KEY_VOLUMEUP, 0);
        mux.fn_lock_enabled_ = false;
        if (!drain_k(&pkts) || pkts.size() != 2 ||
            pkts[0].code != KEY_VOLUMEUP || pkts[0].value != 1 ||
            pkts[1].code != KEY_VOLUMEUP || pkts[1].value != 0 ||
            !pass_evs.empty()) {
            fprintf(stderr, "VOLUME_KEYS_ROUTE_TEST_FAIL: pkts=%zu pass=%zu\n", pkts.size(), pass_evs.size());
            return 1;
        }
    }

    // Case 16: Win+P while Linux is foreground suppresses KWin Kickoff, swallows KEY_P from KWin,
    // and emits clean KEY_LEFTMETA + KEY_P on Mojito-Hotkey-Passthrough!
    {
        pass_evs.clear();
        drain_k(&pkts);
        mux.grab_enable_ = true;
        t88->grabbed = true;
        mux.process_key_or_btn_event(t88, KEY_LEFTMETA, 1);
        drain_k(&pkts);
        mux.process_key_or_btn_event(t88, KEY_P, 1);
        mux.process_key_or_btn_event(t88, KEY_P, 0);
        mux.process_key_or_btn_event(t88, KEY_LEFTMETA, 0);
        if (!drain_k(&pkts) || pkts.size() != 3 ||
            pkts[0].code != KEY_LEFTCTRL || pkts[0].value != 1 ||
            pkts[1].code != KEY_LEFTCTRL || pkts[1].value != 0 ||
            pkts[2].code != KEY_LEFTMETA || pkts[2].value != 0 ||
            pass_evs.size() != 4 ||
            pass_evs[0].code != KEY_LEFTMETA || pass_evs[0].value != 1 ||
            pass_evs[1].code != KEY_P || pass_evs[1].value != 1 ||
            pass_evs[2].code != KEY_P || pass_evs[2].value != 0 ||
            pass_evs[3].code != KEY_LEFTMETA || pass_evs[3].value != 0) {
            fprintf(stderr, "WIN_P_PASSTHROUGH_TEST_FAIL: pkts=%zu pass=%zu\n", pkts.size(), pass_evs.size());
            return 1;
        }
    }

    // Case 17: Shift+BrightnessUp/Down and Shift+VolumeUp/Down (Shift-only, !fn_lock_enabled_)
    // must pass through untranslated for KDE 1% fine-step shortcuts, while Ctrl/Alt+Brightness
    // and fn_lock_enabled_+Shift+Brightness still translate to F-keys.
    {
        pass_evs.clear();
        drain_k(&pkts);
        mux.fn_lock_enabled_ = false;
        mux.grab_enable_ = true;
        t88->grabbed = true;

        // 17a: Shift + KEY_BRIGHTNESSDOWN -> stays KEY_BRIGHTNESSDOWN
        mux.process_key_or_btn_event(t88, KEY_LEFTSHIFT, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSDOWN, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSDOWN, 0);
        mux.process_key_or_btn_event(t88, KEY_VOLUMEUP, 1);
        mux.process_key_or_btn_event(t88, KEY_VOLUMEUP, 0);
        mux.process_key_or_btn_event(t88, KEY_LEFTSHIFT, 0);
        if (!drain_k(&pkts) || pkts.size() != 6 ||
            pkts[1].code != KEY_BRIGHTNESSDOWN || pkts[2].code != KEY_BRIGHTNESSDOWN ||
            pkts[3].code != KEY_VOLUMEUP || pkts[4].code != KEY_VOLUMEUP) {
            fprintf(stderr, "SHIFT_OSD_FINE_TEST_FAIL: pkts=%zu c1=%u c3=%u\n",
                    pkts.size(), pkts.size() > 1 ? pkts[1].code : 0,
                    pkts.size() > 3 ? pkts[3].code : 0);
            return 1;
        }

        // 17b: Ctrl + KEY_BRIGHTNESSDOWN -> translates to Ctrl + KEY_F1
        mux.process_key_or_btn_event(t88, KEY_LEFTCTRL, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSDOWN, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSDOWN, 0);
        mux.process_key_or_btn_event(t88, KEY_LEFTCTRL, 0);
        if (!drain_k(&pkts) || pkts.size() != 4 ||
            pkts[1].code != KEY_F1 || pkts[2].code != KEY_F1) {
            fprintf(stderr, "CTRL_BRIGHTNESS_TO_F1_TEST_FAIL: pkts=%zu c1=%u\n",
                    pkts.size(), pkts.size() > 1 ? pkts[1].code : 0);
            return 1;
        }

        // 17c: fn_lock_enabled_=true + Shift + KEY_BRIGHTNESSUP -> translates to Shift + KEY_F2
        mux.fn_lock_enabled_ = true;
        mux.process_key_or_btn_event(t88, KEY_LEFTSHIFT, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSUP, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSUP, 0);
        mux.process_key_or_btn_event(t88, KEY_LEFTSHIFT, 0);
        mux.fn_lock_enabled_ = false;
        if (!drain_k(&pkts) || pkts.size() != 4 ||
            pkts[1].code != KEY_F2 || pkts[2].code != KEY_F2) {
            fprintf(stderr, "FNLOCK_SHIFT_BRIGHTNESS_TO_F2_TEST_FAIL: pkts=%zu c1=%u\n",
                    pkts.size(), pkts.size() > 1 ? pkts[1].code : 0);
            return 1;
        }
    }

    // Case 18: Clickpad right-click fixes (B1 bottom-right zone, B2 deferred 2-finger SYN_REPORT race,
    // B3 relaxed 2-finger tap threshold vs scroll deadzone on 17EF:62DA 3211x1879 geometry).
    {
        auto* pad = new InputDev();
        pad->path = "/dev/input/event10";
        pad->name = "Lenovo Keyboard Pack For Yoga Tab Touchpad";
        pad->role = ROLE_TOUCHPAD;
        pad->grabbed = true;
        pad->tp.has_mt = true;
        pad->tp.is_buttonpad = true;
        pad->tp.x_min = 0;
        pad->tp.x_max = 3211;
        pad->tp.y_min = 0;
        pad->tp.y_max = 1879;
        mux.devices_.push_back(pad);

        auto send_ev = [&](uint16_t type, uint16_t code, int32_t value) {
            struct input_event ev {};
            ev.type = type;
            ev.code = code;
            ev.value = value;
            mux.process_touchpad_event(pad, ev);
        };

        // A lost evdev packet must not leave a drag latched, or change a
        // right-zone click to a left click when its contact data is lost.
        unsigned long held[NLONGS(KEY_CNT)] {};
        held[BTN_LEFT / BITS_PER_LONG] |= 1UL << (BTN_LEFT % BITS_PER_LONG);
        for (int button : {BTN_LEFT, BTN_RIGHT}) {
            for (bool still_down : {true, false}) {
                mux.reset_dev_gesture_state(pad);
                send_ev(EV_ABS, ABS_MT_SLOT, 0);
                send_ev(EV_ABS, ABS_MT_TRACKING_ID, 91);
                send_ev(EV_ABS, ABS_MT_POSITION_X, button == BTN_RIGHT ? 2500 : 900);
                send_ev(EV_ABS, ABS_MT_POSITION_Y, 1500);
                send_ev(EV_KEY, BTN_LEFT, 1);
                send_ev(EV_SYN, SYN_REPORT, 0);
                mux.handle_syn_dropped(pad, still_down ? held : empty_kkeys);
                if (!drain_k(&pkts) || pkts.size() != (still_down ? 1u : 2u) ||
                    pkts[0].code != static_cast<uint32_t>(button) || pkts[0].value != 1 ||
                    (!still_down && (pkts[1].code != pkts[0].code || pkts[1].value))) {
                    fprintf(stderr, "TP_SYN_LOSS_PRESS_FAIL btn=%d held=%d\n", button, still_down);
                    return 1;
                }
                send_ev(EV_KEY, BTN_LEFT, 0);
                send_ev(EV_SYN, SYN_REPORT, 0);
                if (!drain_k(&pkts) || pkts.size() != (still_down ? 1u : 0u) ||
                    (still_down && (pkts[0].code != static_cast<uint32_t>(button) ||
                                    pkts[0].value)) || pad->btn_down[button]) {
                    fprintf(stderr, "TP_SYN_LOSS_RELEASE_FAIL btn=%d held=%d\n", button, still_down);
                    return 1;
                }
            }
        }
        mux.reset_dev_gesture_state(pad);

        // Contact still active in slot 3. The next two reports only
        // change X, with no SLOT or TRACKING_ID. No jump or phantom tap.
        auto slot_query = [](unsigned long request, void* data) {
            if (request == EVIOCGABS(ABS_MT_SLOT)) {
                auto* slot = static_cast<input_absinfo*>(data);
                slot->maximum = 4;
                slot->value = 3;
                return true;
            }
            auto* values = static_cast<int32_t*>(data);
            std::fill(values + 1, values + 6, -1);
            values[4] = values[0] == ABS_MT_TRACKING_ID ? 99 :
                        values[0] == ABS_MT_POSITION_X ? 800 : 500;
            return true;
        };
        mux.recover_touchpad_contacts(pad->tp, false, slot_query);
        send_ev(EV_ABS, ABS_MT_POSITION_X, 1800);
        send_ev(EV_SYN, SYN_REPORT, 0);
        if (!drain_k(&pkts) || !pkts.empty() || pad->tp.tap_candidate ||
            pad->tp.prev_active_count != 1 || pad->tp.slots[3].tracking_id != 99) {
            fprintf(stderr, "TP_RECOVER_ANCHOR_FAIL\n");
            return 1;
        }
        send_ev(EV_ABS, ABS_MT_POSITION_X, 1824);
        send_ev(EV_SYN, SYN_REPORT, 0);
        send_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
        send_ev(EV_SYN, SYN_REPORT, 0);
        if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].type != SHWC_INPUT_REL_MOTION ||
            pkts[0].x <= 0 || pkts[0].y != 0) {
            fprintf(stderr, "TP_RECOVER_MOTION_FAIL\n");
            return 1;
        }
        mux.reset_dev_gesture_state(pad);

        // The kernel suppresses unchanged axes even when a new tracking
        // id follows a lift. This includes contacts last seen by Android.
        mux.recover_touchpad_contacts(pad->tp, false,
                [&](unsigned long request, void* data) {
                    if (!slot_query(request, data)) return false;
                    if (request != EVIOCGABS(ABS_MT_SLOT)) {
                        auto* values = static_cast<int32_t*>(data);
                        if (values[0] == ABS_MT_TRACKING_ID) values[4] = -1;
                    }
                    return true;
                });
        send_ev(EV_ABS, ABS_MT_TRACKING_ID, 101);
        send_ev(EV_SYN, SYN_REPORT, 0);
        send_ev(EV_ABS, ABS_MT_POSITION_X, 824);
        send_ev(EV_SYN, SYN_REPORT, 0);
        if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].type != SHWC_INPUT_REL_MOTION ||
            pkts[0].x <= 0 || pkts[0].x > 64 || pkts[0].y != 0 ||
            pad->tp.slots[3].anchor_y != 500) {
            fprintf(stderr, "TP_INACTIVE_SLOT_JUMP_FAIL\n");
            return 1;
        }
        mux.reset_dev_gesture_state(pad);

        // No partially restored slots after a failed ioctl. A single-
        // touch pad can resume only when BTN_TOUCH is still held.
        mux.recover_touchpad_contacts(pad->tp, false,
                [&](unsigned long request, void* data) {
                    return (request == EVIOCGABS(ABS_MT_SLOT) ||
                            *static_cast<int32_t*>(data) != ABS_MT_POSITION_Y) &&
                           slot_query(request, data);
                });
        if (mux.count_active_slots(pad->tp) || pad->tp.prev_active_count) {
            fprintf(stderr, "TP_PARTIAL_RECOVERY_FAIL\n");
            return 1;
        }
        TouchpadState single {};
        auto axis_query = [](unsigned long request, void* data) {
            static_cast<input_absinfo*>(data)->value = request == EVIOCGABS(ABS_X) ? 500 : 800;
            return true;
        };
        mux.recover_touchpad_contacts(single, false, axis_query);
        if (single.st_touch_down || single.prev_active_count) return 1;
        mux.recover_touchpad_contacts(single, true, axis_query);
        if (!single.st_touch_down || single.prev_active_count != 1 ||
            single.slots[0].x != 500 || single.slots[0].y != 800 || single.tap_candidate) {
            fprintf(stderr, "TP_SINGLE_RECOVERY_FAIL\n");
            return 1;
        }

        // KWin has one button state for the mux. A second device must
        // neither end the first drag nor leave the button pressed forever.
        for (bool pad_first : {true, false}) {
            const auto pad_btn = [&](int down) {
                send_ev(EV_KEY, BTN_LEFT, down);
                send_ev(EV_SYN, SYN_REPORT, 0);
            };
            if (pad_first) pad_btn(1);
            mux.process_key_or_btn_event(mouse26, BTN_LEFT, 1);
            if (!pad_first) pad_btn(1);
            pad_btn(0);
            if (!drain_k(&pkts) || pkts.size() != 1 ||
                pkts[0].code != BTN_LEFT || !pkts[0].value) {
                fprintf(stderr, "TP_OVERLAP_FAIL: first=%d pkts=%zu\n", pad_first, pkts.size());
                return 1;
            }
            const uint16_t source = pkts[0].flags;
            mux.process_key_or_btn_event(mouse26, BTN_LEFT, 0);
            if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].code != BTN_LEFT ||
                pkts[0].value || pkts[0].flags != source) {
                fprintf(stderr, "TP_OVERLAP_RELEASE_FAIL\n");
                return 1;
            }
        }

        {
            const auto old = mux.cfg_;
            mux.process_key_or_btn_event(mouse26, BTN_LEFT, 1);
            send_ev(EV_KEY, BTN_MIDDLE, 1);
            ShwcKmuxPacket disabled {};
            mux.apply_input_config(disabled);
            send_ev(EV_KEY, BTN_MIDDLE, 1);
            send_ev(EV_KEY, BTN_MIDDLE, 0);
            mux.process_key_or_btn_event(mouse26, BTN_LEFT, 0);
            mux.cfg_ = old;
            if (!drain_k(&pkts) || pkts.size() != 4 || !pkts[0].value || !pkts[1].value ||
                pkts[2].value || pkts[3].value || pkts[2].code == pkts[3].code ||
                mouse26->btn_down[BTN_LEFT] || pad->btn_down[BTN_MIDDLE]) {
                fprintf(stderr, "POINTER_DISABLE_RELEASE_FAIL\n");
                return 1;
            }
        }

        // 18a (B1): 1-finger physical click in bottom-right zone (nx=0.78, ny=0.80) -> BTN_RIGHT
        send_ev(EV_ABS, ABS_MT_SLOT, 0);
        send_ev(EV_ABS, ABS_MT_TRACKING_ID, 100);
        send_ev(EV_ABS, ABS_MT_POSITION_X, 2500);
        send_ev(EV_ABS, ABS_MT_POSITION_Y, 1500);
        send_ev(EV_KEY, BTN_LEFT, 1);
        send_ev(EV_SYN, SYN_REPORT, 0);
        send_ev(EV_KEY, BTN_LEFT, 0);
        send_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
        send_ev(EV_SYN, SYN_REPORT, 0);
        if (!drain_k(&pkts) || pkts.size() != 2 ||
            pkts[0].type != SHWC_INPUT_POINTER_BTN || pkts[0].code != BTN_RIGHT || pkts[0].value != 1 ||
            pkts[1].type != SHWC_INPUT_POINTER_BTN || pkts[1].code != BTN_RIGHT || pkts[1].value != 0) {
            fprintf(stderr, "TP_B1_BOTTOM_RIGHT_CLICK_FAIL: pkts=%zu c0=%u v0=%d\n",
                    pkts.size(), pkts.empty() ? 0 : pkts[0].code, pkts.empty() ? -1 : pkts[0].value);
            return 1;
        }

        // 18b (B1 negative): 1-finger physical click in center-left (nx=0.30, ny=0.40) -> BTN_LEFT
        send_ev(EV_ABS, ABS_MT_SLOT, 0);
        send_ev(EV_ABS, ABS_MT_TRACKING_ID, 101);
        send_ev(EV_ABS, ABS_MT_POSITION_X, 960);
        send_ev(EV_ABS, ABS_MT_POSITION_Y, 750);
        send_ev(EV_KEY, BTN_LEFT, 1);
        send_ev(EV_SYN, SYN_REPORT, 0);
        send_ev(EV_KEY, BTN_LEFT, 0);
        send_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
        send_ev(EV_SYN, SYN_REPORT, 0);
        if (!drain_k(&pkts) || pkts.size() != 2 ||
            pkts[0].type != SHWC_INPUT_POINTER_BTN || pkts[0].code != BTN_LEFT || pkts[0].value != 1 ||
            pkts[1].type != SHWC_INPUT_POINTER_BTN || pkts[1].code != BTN_LEFT || pkts[1].value != 0) {
            fprintf(stderr, "TP_B1_CENTER_LEFT_CLICK_FAIL: pkts=%zu c0=%u\n",
                    pkts.size(), pkts.empty() ? 0 : pkts[0].code);
            return 1;
        }

        // 18c (B2 + T4): Under ClickMethodAreas (default), 2 fingers in upper-left emit BTN_LEFT
        // (supports 2-finger click-and-drag). Under ClickMethodClickfinger (right_click_zone=false),
        // 2-finger physical click where EV_KEY BTN_LEFT=1 arrives BEFORE ABS_MT_SLOT 1 in the same
        // SYN_REPORT frame must emit BTN_RIGHT.
        for (bool areas_mode : {true, false}) {
            mux.cfg_.touchpad_right_click_zone = areas_mode;
            send_ev(EV_ABS, ABS_MT_SLOT, 0);
            send_ev(EV_ABS, ABS_MT_TRACKING_ID, 102);
            send_ev(EV_ABS, ABS_MT_POSITION_X, 600);
            send_ev(EV_ABS, ABS_MT_POSITION_Y, 400);
            send_ev(EV_KEY, BTN_LEFT, 1);
            send_ev(EV_ABS, ABS_MT_SLOT, 1);
            send_ev(EV_ABS, ABS_MT_TRACKING_ID, 103);
            send_ev(EV_ABS, ABS_MT_POSITION_X, 900);
            send_ev(EV_ABS, ABS_MT_POSITION_Y, 420);
            send_ev(EV_SYN, SYN_REPORT, 0);
            send_ev(EV_KEY, BTN_LEFT, 0);
            send_ev(EV_ABS, ABS_MT_SLOT, 0);
            send_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
            send_ev(EV_ABS, ABS_MT_SLOT, 1);
            send_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
            send_ev(EV_SYN, SYN_REPORT, 0);
            const uint32_t expect_btn = areas_mode ? BTN_LEFT : BTN_RIGHT;
            if (!drain_k(&pkts) || pkts.size() != 2 ||
                pkts[0].type != SHWC_INPUT_POINTER_BTN || pkts[0].code != expect_btn || pkts[0].value != 1 ||
                pkts[1].type != SHWC_INPUT_POINTER_BTN || pkts[1].code != expect_btn || pkts[1].value != 0) {
                fprintf(stderr, "TP_B2_TWO_FINGER_DEFER_CLICK_FAIL: areas=%d pkts=%zu c0=%u\n",
                        areas_mode ? 1 : 0, pkts.size(), pkts.empty() ? 0 : pkts[0].code);
                return 1;
            }
        }
        mux.cfg_.touchpad_right_click_zone = true;

        // 18d (B3 + T7): 2-finger tap with non-parallel wobble and 200ms 2nd-finger delay ->
        // BTN_RIGHT pressed on lift and released after 35ms timerfd dwell.
        mux.reset_dev_gesture_state(pad);
        uint64_t t2 = 5000000ULL;
        pad->tp.slots[0].active = true;
        pad->tp.slots[0].x = 1200;
        pad->tp.slots[0].y = 800;
        pad->tp.dirty = true;
        mux.flush_touchpad_frame(pad, t2);
        // Second finger lands 200ms later
        t2 += 200000ULL;
        pad->tp.slots[1].active = true;
        pad->tp.slots[1].x = 1600;
        pad->tp.slots[1].y = 820;
        pad->tp.dirty = true;
        mux.flush_touchpad_frame(pad, t2);
        // Non-parallel finger wobble (within tap threshold, not a parallel scroll)
        t2 += 30000ULL;
        pad->tp.slots[0].x += 40;
        pad->tp.slots[0].y += 20;
        pad->tp.slots[1].x -= 35;
        pad->tp.slots[1].y -= 15;
        pad->tp.dirty = true;
        mux.flush_touchpad_frame(pad, t2);
        // Both fingers lift at 260ms total (<= 300ms) -> BTN_RIGHT DOWN immediately
        t2 += 30000ULL;
        pad->tp.slots[0].active = false;
        pad->tp.slots[0].has_prev = false;
        pad->tp.slots[1].active = false;
        pad->tp.slots[1].has_prev = false;
        pad->tp.dirty = true;
        mux.flush_touchpad_frame(pad, t2);
        if (!drain_k(&pkts) || pkts.size() != 1 ||
            pkts[0].type != SHWC_INPUT_POINTER_BTN || pkts[0].code != BTN_RIGHT || pkts[0].value != 1) {
            fprintf(stderr, "TP_B3_TWO_FINGER_TAP_DOWN_FAIL: pkts=%zu t0=%u c0=%u\n",
                    pkts.size(), pkts.empty() ? 0 : pkts[0].type, pkts.empty() ? 0 : pkts[0].code);
            return 1;
        }
        // Release arrives after 35ms dwell via process_tap_timers
        mux.process_tap_timers(t2 + 40000ULL);
        if (!drain_k(&pkts) || pkts.size() != 1 ||
            pkts[0].type != SHWC_INPUT_POINTER_BTN || pkts[0].code != BTN_RIGHT || pkts[0].value != 0) {
            fprintf(stderr, "TP_B3_TWO_FINGER_TAP_UP_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }

        // Short, parallel two-finger movement must not turn into a right click.
        // With lowered 0.85mm threshold, taps=true enters scroll smoothly on the first ~1.1mm step.
        for (bool taps : {true, false}) {
            mux.reset_dev_gesture_state(pad);
            mux.cfg_.touchpad_tap_to_click = taps;
            for (int i = 0; i < 2; ++i) {
                pad->tp.slots[i].active = true;
                pad->tp.slots[i].x = 1200 + 400 * i;
                pad->tp.slots[i].y = 800;
            }
            pad->tp.dirty = true;
            mux.flush_touchpad_frame(pad, t2 += 20000);
            for (int step = 0; step < 3; ++step) {
                for (int i = 0; i < 2; ++i) pad->tp.slots[i].y += taps ? 30 : 2;
                pad->tp.dirty = true;
                mux.flush_touchpad_frame(pad, t2 += 7000);
            }
            pad->tp.slots[0].active = pad->tp.slots[1].active = false;
            pad->tp.dirty = true;
            mux.flush_touchpad_frame(pad, t2 += 7000);
            if (!drain_k(&pkts) || pkts.size() != 4u ||
                pkts.front().type != SHWC_INPUT_SCROLL || pkts.front().y == 0 ||
                pkts.back().type != SHWC_INPUT_SCROLL || pkts.back().y != 0) {
                fprintf(stderr, "TP_SHORT_SCROLL_TEST_FAIL: taps=%d pkts=%zu\n", taps, pkts.size());
                return 1;
            }
        }
        mux.cfg_.touchpad_tap_to_click = true;

        // Case 19 (Item 3A): ClickPad 2-finger click-and-drag (thumb holds BTN_LEFT in bottom-left,
        // 2nd finger drags across upper area -> MUST emit SHWC_INPUT_REL_MOTION, NEVER SCROLL!)
        mux.reset_dev_gesture_state(pad);
        uint64_t td = 6000000ULL;
        pad->tp.slots[0].active = true;
        pad->tp.slots[0].x = 700;
        pad->tp.slots[0].y = 1650; // thumb in bottom-left click area (ny=0.88)
        pad->tp.pending_phys_click_valid = true;
        pad->tp.pending_phys_click_down = true;
        pad->tp.dirty = true;
        mux.flush_touchpad_frame(pad, td);
        // 2nd finger lands in upper pad area (ny=0.35)
        td += 50000ULL;
        pad->tp.slots[1].active = true;
        pad->tp.slots[1].x = 1400;
        pad->tp.slots[1].y = 650;
        pad->tp.dirty = true;
        mux.flush_touchpad_frame(pad, td);
        // 2nd finger drags +200 in X, +200 in Y while thumb stays still & holds BTN_LEFT
        td += 16000ULL;
        pad->tp.slots[1].x += 200;
        pad->tp.slots[1].y += 200;
        pad->tp.dirty = true;
        mux.flush_touchpad_frame(pad, td);
        // Release physical button
        td += 16000ULL;
        pad->tp.pending_phys_click_valid = true;
        pad->tp.pending_phys_click_down = false;
        pad->tp.dirty = true;
        mux.flush_touchpad_frame(pad, td);
        if (!drain_k(&pkts)) return 1;
        bool saw_drag_motion = false;
        bool saw_spurious_scroll = false;
        float drag_x = 0.0f, drag_y = 0.0f;
        for (const auto& p : pkts) {
            if (p.type == SHWC_INPUT_REL_MOTION) {
                saw_drag_motion = true;
                drag_x += p.x;
                drag_y += p.y;
            } else if (p.type == SHWC_INPUT_SCROLL) {
                saw_spurious_scroll = true;
            }
        }
        if (!saw_drag_motion || saw_spurious_scroll || fabsf(drag_x - drag_y) > 0.5f) {
            fprintf(stderr, "TP_3A_2F_CLICK_DRAG_ISOTROPIC_FAIL: motion=%d scroll=%d dx=%.2f dy=%.2f\n",
                    saw_drag_motion ? 1 : 0, saw_spurious_scroll ? 1 : 0, drag_x, drag_y);
            return 1;
        }
    }

    // Android gain breakpoints, speed in mm/s, timestamped report
    // coalescing and the quiet interval before a fresh stroke.
    {
        using namespace mojito::pointer;
        if (fabs(gain(0, true, 0) - 2.0416) > 1e-6 ||
            fabs(gain(0, true, 40) - 2.245536) > 1e-6 ||
            fabs(gain(0, true, 75) - 3.09984427) > 1e-6 ||
            fabs(gain(0, true, 200) - 6.0814208) > 1e-6 ||
            fabs(gain(-1, false, 100) - 1.) > 1e-6 ||
            fabs(gain(1, false, 100) - 3.5) > 1e-6) {
            fprintf(stderr, "ANDROID_POINTER_GAIN_FAIL\n");
            return 1;
        }
        MouseVelocity velocity;
        for (unsigned i = 0; i < 100; ++i) {
            // x = t^2 counts, 1 ms per sample. LSQ2 derivative is 2*t.
            double speed = velocity.speed(10000 + i * 1000, i ? 2*i-1 : 0, 0);
            double expected = (i == 1 ? 1 : 2*i) * 31.75;
            if (fabs(speed - expected) > 1e-4) return 1;
        }
        if (velocity.speed(150000, 3, 0) != 0 || velocity.speed(150000, 5, 0) != 0 ||
            fabs(velocity.speed(151000, 3, 4) - 158.75) > 1e-5) return 1;

        auto* pad = new InputDev();
        mux.devices_.push_back(pad);
        pad->role = ROLE_TOUCHPAD;
        pad->id = {BUS_HOST, 0x17ef, 0x62da, 1};
        pad->grabbed = true;
        pad->tp.x_max = 3211;
        pad->tp.y_max = 1879;
        auto& slot = pad->tp.slots[0];
        slot.active = true;
        slot.x = 1600;
        slot.y = 900;
        auto report = [&](uint64_t t) {
            pad->tp.dirty = true;
            mux.flush_touchpad_frame(pad, t);
        };
        report(1000000);
        slot.x += 3;
        report(1008000);
        if (!drain_k(&pkts) || !pkts.empty()) {
            fprintf(stderr, "LENOVO_NOISE_FLOOR_FAIL\n");
            return 1;
        }
        slot.x += 24;
        report(1016000);
        slot.x += 32;
        report(1024000);
        slot.active = false;
        report(1032000);
        // Sample 1: 24/26.8 mm in 8ms -> 111.94 mm/s -> ~16.95 px.
        // Sample 2 (smoothed over 2 samples = 56/26.8 mm in 16ms -> 130.60 mm/s) -> ~26.25 px.
        if (!drain_k(&pkts) || pkts.size() != 2 || pkts[0].type != SHWC_INPUT_REL_MOTION ||
            !(pkts[0].flags & kInputFlagPanelPixels) ||
            fabsf(pkts[0].x - 16.94862f) > 0.02f || fabsf(pkts[1].x - 26.2464f) > 0.02f) {
            fprintf(stderr, "LENOVO_SHORT_MOVE_OR_SPURIOUS_CLICK_FAIL: %zu x0=%.4f x1=%.4f\n",
                    pkts.size(), pkts.size() > 0 ? pkts[0].x : 0.f, pkts.size() > 1 ? pkts[1].x : 0.f);
            return 1;
        }
        // T6 + T7: Real Lenovo taps drift 0.5-0.9mm (~13-24 counts); micro-jitter <= 0.55mm
        // (~14 counts) stays suppressed, taps <= 1.1mm (~29.5 counts) fire deferred clicks,
        // and deliberate moves > 1.1mm (e.g. 35 counts) move without clicking.
        const auto previous = mux.cfg_;
        const auto stroke = [&](uint64_t t, int dx, bool tap) {
            mux.cfg_.touchpad_tap_to_click = tap;
            mux.cfg_.touchpad_tap_and_drag = false;
            slot.has_prev = false;
            slot.active = true;
            report(t);
            slot.x += dx;
            report(t + 8000);
            slot.active = false;
            report(t + 16000);
            mux.process_tap_timers(t + 60000);
            return drain_k(&pkts);
        };
        if (!stroke(2000000, 13, true) || pkts.size() != 2 ||
            pkts[0].type != SHWC_INPUT_POINTER_BTN || pkts[0].code != BTN_LEFT ||
            pkts[0].value != 1 || pkts[1].type != SHWC_INPUT_POINTER_BTN || pkts[1].value) {
            fprintf(stderr, "LENOVO_TAP_DRIFT_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }
        // 20 counts (~0.75 mm real tap drift on TB522FU): must still produce BTN_LEFT tap click!
        if (!stroke(2500000, 20, true)) {
            fprintf(stderr, "LENOVO_TAP_075MM_DRAIN_FAIL\n");
            return 1;
        }
        bool saw_t6_down = false, saw_t6_up = false;
        for (const auto& p : pkts) {
            if (p.type == SHWC_INPUT_POINTER_BTN && p.code == BTN_LEFT && p.value == 1) saw_t6_down = true;
            if (p.type == SHWC_INPUT_POINTER_BTN && p.code == BTN_LEFT && p.value == 0) saw_t6_up = true;
        }
        if (!saw_t6_down || !saw_t6_up) {
            fprintf(stderr, "LENOVO_TAP_075MM_T6_FAIL: pkts=%zu down=%d up=%d\n",
                    pkts.size(), saw_t6_down ? 1 : 0, saw_t6_up ? 1 : 0);
            return 1;
        }
        // 35 counts (~1.3 mm deliberate move): must move without clicking!
        if (!stroke(3000000, 35, true) || pkts.size() != 1 ||
            pkts[0].type != SHWC_INPUT_REL_MOTION ||
            !stroke(4000000, 5, false) || pkts.size() != 1 ||
            pkts[0].type != SHWC_INPUT_REL_MOTION) {
            fprintf(stderr, "LENOVO_MOVE_CLICK_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }
        mux.cfg_ = previous;
    }

    // Case 20 (Item 5): Lenovo 17EF:62DA EV_MSC MSC_SCAN + KEY_UNKNOWN vendor consumer keys
    {
        auto* lenovo_kbd = new InputDev();
        lenovo_kbd->path = "/dev/input/event9";
        lenovo_kbd->name = "Lenovo Keyboard Pack For Yoga Tab Keyboard";
        lenovo_kbd->id = {BUS_VIRTUAL, 0x17ef, 0x62da, 1};
        lenovo_kbd->role = ROLE_KEYBOARD;
        lenovo_kbd->is_pogo_kbd = true;
        lenovo_kbd->grabbed = true;
        mux.devices_.push_back(lenovo_kbd);

        pass_evs.clear();
        struct ScanExpect { uint32_t scan; uint32_t expect_key; };
        static constexpr ScanExpect kVendorScans[] = {
            {0x0c0391u, KEY_MICMUTE},
            {0x0c039au, KEY_F16},
            {0x0c0392u, KEY_F21},
            {0x0c039du, KEY_F17},
            {0x0c0079u, KEY_KBDILLUMUP},
            {0x0c007au, KEY_KBDILLUMDOWN},
            {0x0c007cu, KEY_KBDILLUMTOGGLE},
            {0x0c038eu, KEY_SLEEP},
        };
        for (const auto& sc : kVendorScans) {
            struct input_event em {}; em.type = EV_MSC; em.code = MSC_SCAN; em.value = static_cast<int32_t>(sc.scan);
            struct input_event ek1 {}; ek1.type = EV_KEY; ek1.code = KEY_UNKNOWN; ek1.value = 1;
            struct input_event es {}; es.type = EV_SYN; es.code = SYN_REPORT; es.value = 0;
            struct input_event ek0 {}; ek0.type = EV_KEY; ek0.code = KEY_UNKNOWN; ek0.value = 0;
            mux.process_input_event(lenovo_kbd, em);
            mux.process_input_event(lenovo_kbd, ek1);
            mux.process_input_event(lenovo_kbd, es);
            mux.process_input_event(lenovo_kbd, em);
            mux.process_input_event(lenovo_kbd, ek0);
            mux.process_input_event(lenovo_kbd, es);
        }
        if (pass_evs.size() != 2 * std::size(kVendorScans)) {
            fprintf(stderr, "LENOVO_MSC_SCAN_VENDOR_KEYS_FAIL: pass_evs=%zu\n", pass_evs.size());
            return 1;
        }
        for (size_t i = 0; i < std::size(kVendorScans); ++i) {
            const auto& down = pass_evs[2*i];
            const auto& up = pass_evs[2*i+1];
            if (down.code != kVendorScans[i].expect_key || down.value != 1 ||
                up.code != down.code || up.value != 0) {
                fprintf(stderr, "LENOVO_MSC_SCAN_PAIR_FAIL: scan=%x\n", kVendorScans[i].scan);
                return 1;
            }
        }
        auto key = [&](uint16_t code, int value, int scan = 0) {
            struct input_event ev {};
            if (scan) {
                ev.type = EV_MSC;
                ev.code = MSC_SCAN;
                ev.value = scan;
                mux.process_input_event(lenovo_kbd, ev);
            }
            ev.type = EV_KEY;
            ev.code = code;
            ev.value = value;
            mux.process_input_event(lenovo_kbd, ev);
            ev = {};
            mux.process_input_event(lenovo_kbd, ev); // SYN_REPORT
        };
        pass_evs.clear();
        if (!drain_k(&pkts) || !pkts.empty()) return 1;
        // Some firmware reports Fn as a modifier. Release Fn first and
        // repeat the chord key to exercise press-time routing.
        for (auto code : {KEY_SPACE, KEY_ESC}) {
            key(KEY_FN, 1);
            key(code, 1);
            key(KEY_FN, 0);
            key(code, 2);
            key(code, 0);
        }
        if (pass_evs.size() != 4 || pass_evs[0].code != KEY_KBDILLUMUP ||
            pass_evs[2].code != KEY_F16 || !drain_k(&pkts) || !pkts.empty()) {
            fprintf(stderr, "LENOVO_FN_CHORD_FAIL\n");
            return 1;
        }
        pass_evs.clear();
        // TB522FU: bare icon F8 reports KEY_SYSRQ (99). Fn+F8..F11
        // report KEY_FN around ordinary keycodes 66, 67, 68 and 87.
        key(KEY_SYSRQ, 1);
        key(KEY_SYSRQ, 2);
        key(KEY_SYSRQ, 0);
        if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].type != SHWC_INPUT_KEY ||
            pkts[0].flags != kInputFlagPogoAction || pkts[0].code != KEY_SELECTIVE_SCREENSHOT ||
            !pass_evs.empty()) {
            fprintf(stderr, "LENOVO_F8_SYSRQ_FAIL\n");
            return 1;
        }
        key(KEY_FN, 1);
        for (auto code : {KEY_F8, KEY_F9, KEY_F10, KEY_F11}) {
            key(code, 1);
            key(code, 0);
            if (!drain_k(&pkts) || pkts.size() != 2 || pkts[0].code != static_cast<unsigned>(code) ||
                pkts[0].flags || pkts[1].code != pkts[0].code || pkts[1].value) return 1;
        }
        key(KEY_FN, 0);
        for (auto code : {KEY_ESC, KEY_SPACE, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
                          KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12, KEY_F13, KEY_F14}) {
            key(code, 1);
            key(code, 0);
            if (!drain_k(&pkts) || pkts.size() != 2 || !pass_evs.empty() ||
                pkts[0].code != static_cast<unsigned>(code) || pkts[0].flags || !pkts[0].value ||
                pkts[1].code != pkts[0].code || pkts[1].flags || pkts[1].value) {
                fprintf(stderr, "LENOVO_RAW_KEY_FAIL: %d\n", code);
                return 1;
            }
        }
        static constexpr ScanExpect kActions[] = {
            {0x0c0394u, KEY_FULL_SCREEN},
            {0x0c0395u, KEY_SCALE}, {0x0c0393u, KEY_SEARCH}, {0x0c039bu, KEY_CONFIG},
        };
        for (const auto& sc : kActions) {
            key(KEY_UNKNOWN, 1, sc.scan);
            key(KEY_UNKNOWN, 2);
            key(KEY_UNKNOWN, 0);
            if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].type != SHWC_INPUT_KEY ||
                pkts[0].flags != kInputFlagPogoAction || pkts[0].code != sc.expect_key ||
                pkts[0].value != 1 || !pass_evs.empty()) {
                fprintf(stderr, "LENOVO_DESKTOP_ACTION_FAIL: %x\n", sc.scan);
                return 1;
            }
        }
        for (auto code : {KEY_BRIGHTNESSDOWN, KEY_BRIGHTNESSUP}) {
            key(KEY_UNKNOWN, 1, code == KEY_BRIGHTNESSDOWN ? 0x0c0070 : 0x0c006f);
            key(KEY_UNKNOWN, 0);
            if (!drain_k(&pkts) || pkts.size() != 2 || pkts[0].code != static_cast<unsigned>(code) ||
                pkts[0].flags || pkts[1].value || !pass_evs.empty()) return 1;
        }
        key(KEY_UNKNOWN, 1, 0x0c0397);
        key(KEY_UNKNOWN, 0);
        if (!drain_k(&pkts) || !pkts.empty() || pass_evs.size() != 4 ||
            pass_evs[0].code != KEY_LEFTMETA || pass_evs[1].code != KEY_P ||
            pass_evs[2].code != KEY_P || pass_evs[3].code != KEY_LEFTMETA ||
            pass_evs[2].value || pass_evs[3].value) return 1;
        pass_evs.clear();
    }

    // Separate Android and KWin locks. One handoff restores the snapshot
    // exactly once, including the all-off state.
    {
        int fds[2];
        if (pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) return 1;
        InputDev leds;
        leds.fd = fds[1];
        leds.has_leds = true;
        for (unsigned mask = 0; mask < 8; ++mask) {
            unsigned long bits[NLONGS(LED_CNT)] {};
            bits[0] = ((mask & 1u) ? 1ul << LED_CAPSL : 0ul) |
                      ((mask & 2u) ? 1ul << LED_NUML : 0ul) |
                      ((mask & 4u) ? 1ul << LED_SCROLLL : 0ul);
            leds.host_led_mask = mux.lock_led_mask(bits);
            mux.restore_host_leds(&leds);
            mux.restore_host_leds(&leds);
            input_event evs[8] {};
            if (read(fds[0], evs, sizeof(evs)) != 4 * sizeof(input_event) ||
                leds.host_led_mask != -1 || evs[0].type != EV_LED ||
                evs[0].code != LED_CAPSL || evs[0].value != !!(mask & 1u) ||
                evs[1].code != LED_NUML || evs[1].value != !!(mask & 2u) ||
                evs[2].code != LED_SCROLLL || evs[2].value != !!(mask & 4u) ||
                evs[3].type != EV_SYN) return 1;
        }
        close(fds[0]);
        close(fds[1]);
    }

    // Case 21 (Item 5 & Item 10): ShwcKmuxPacket SET_LEDS + SET_INPUT_CONFIG over K->mux socket
    {
        ShwcKmuxPacket led_pkt {};
        led_pkt.magic = kKmuxMagic;
        led_pkt.type = SHWC_KMUX_SET_LEDS;
        led_pkt.led_mask = 0x1u; // Caps Lock ON
        if (send(k_sv[0], &led_pkt, sizeof(led_pkt), 0) != static_cast<ssize_t>(sizeof(led_pkt))) {
            fprintf(stderr, "KMUX_SEND_LED_FAIL\n");
            return 1;
        }
        ShwcKmuxPacket cfg_pkt {};
        cfg_pkt.magic = kKmuxMagic;
        cfg_pkt.type = SHWC_KMUX_SET_INPUT_CONFIG;
        cfg_pkt.mouse_speed = 1.0f; // Android +7, flat gain 3.5
        cfg_pkt.touchpad_speed = 0.5f;
        cfg_pkt.mouse_scroll_factor = 1.0f;
        cfg_pkt.touchpad_scroll_factor = 1.0f;
        cfg_pkt.mouse_accel_adaptive = 0;
        cfg_pkt.mouse_enabled = 1;
        cfg_pkt.touchpad_enabled = 1;
        cfg_pkt.touchpad_accel_adaptive = 0;
        cfg_pkt.touchpad_tap_to_click = 1;
        cfg_pkt.touchpad_right_click_zone = 1;
        cfg_pkt.touchpad_two_finger_scroll = 1;
        if (send(k_sv[0], &cfg_pkt, sizeof(cfg_pkt), 0) != static_cast<ssize_t>(sizeof(cfg_pkt))) {
            fprintf(stderr, "KMUX_SEND_CFG_FAIL\n");
            return 1;
        }
        mux.handle_client_k(EPOLLIN);
        if (mux.current_led_mask_ != 0x1u || fabsf(mux.cfg_.mouse_speed - 1.0f) > 0.01f ||
            fabsf(mux.cfg_.touchpad_speed - 0.5f) > 0.01f || mux.cfg_.mouse_accel_adaptive) {
            fprintf(stderr, "KMUX_APPLY_FAIL: led=%u ms=%.2f ts=%.2f\n",
                    mux.current_led_mask_, mux.cfg_.mouse_speed, mux.cfg_.touchpad_speed);
            return 1;
        }
        // Flat profile is still affected by Android pointer sensitivity.
        mouse26->rel.dx = 10;
        mouse26->rel.dy = 0;
        mux.flush_rel_accumulator(mouse26);
        if (!drain_k(&pkts) || pkts.size() != 1 || fabsf(pkts[0].x - 35.0f) > 0.001f) {
            fprintf(stderr, "KMUX_MOUSE_DPI_SCALE_FAIL: pkts=%zu x=%.2f\n",
                    pkts.size(), pkts.empty() ? 0.0f : pkts[0].x);
            return 1;
        }
    }

    // Low scroll scale must preserve high-resolution ticks, without a zero
    // axis event or duplication of REL_WHEEL sent alongside REL_WHEEL_HI_RES.
    {
        mux.cfg_.mouse_scroll_factor = 0.25f;
        for (int i = 0; i < 8; ++i) {
            mouse26->rel.has_hi_v = mouse26->rel.has_hi_h = true;
            mouse26->rel.wheel_hi_v = mouse26->rel.wheel_hi_h = 1;
            mouse26->rel.wheel_v = 1;
            mux.flush_rel_accumulator(mouse26);
        }
        mux.cfg_.mouse_scroll_factor = 1.0f;
        if (!drain_k(&pkts) || pkts.size() != 4) {
            fprintf(stderr, "WHEEL_HI_RES_COUNT_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }
        int v = 0, h = 0;
        for (const auto& p : pkts) {
            if (p.type != SHWC_INPUT_SCROLL || p.flags != kScrollSourceWheel ||
                !p.value || (p.x + p.y) * 8 != p.value) return 1;
            (p.code == kScrollAxisVertical ? v : h) += p.value;
        }
        if (v != -2 || h != 2) {
            fprintf(stderr, "WHEEL_HI_RES_DIRECTION_FAIL: %d %d\n", v, h);
            return 1;
        }
    }

    // Case 22: Lenovo 17EF:62DA bare F1 Vol Mute (KEY_MUTE) passes through to uinput for Android
    // AudioManager + hardware F1 mute LED sync (leaving Xiaomi 0x2717 KWin routing intact).
    {
        auto* lenovo_kbd = new InputDev();
        lenovo_kbd->path = "/dev/input/event7";
        lenovo_kbd->name = "Lenovo Keyboard Pack For Yoga Tab Keyboard";
        lenovo_kbd->role = ROLE_KEYBOARD;
        lenovo_kbd->id.vendor = 0x17ef;
        lenovo_kbd->id.product = 0x62da;
        mux.devices_.push_back(lenovo_kbd);
        pass_evs.clear();
        drain_k(&pkts);

        mux.process_key_or_btn_event(lenovo_kbd, KEY_MUTE, 1);
        mux.process_key_or_btn_event(lenovo_kbd, KEY_MUTE, 0);
        drain_k(&pkts);
        if (!pkts.empty() || pass_evs.size() != 2 ||
            pass_evs[0].code != KEY_MUTE || pass_evs[0].value != 1 ||
            pass_evs[1].code != KEY_MUTE || pass_evs[1].value != 0) {
            fprintf(stderr, "LENOVO_KEY_MUTE_PASSTHROUGH_FAIL: pkts=%zu pass=%zu\n",
                    pkts.size(), pass_evs.size());
            return 1;
        }
        pass_evs.clear();
    }

    // Case 23: Panel pen rotations, external tablet isolation, and interrupted strokes.
    {
        mux.ungrab_all_devices(true);
        drain_k(&pkts);
        auto* pen = new InputDev();
        pen->role = ROLE_STYLUS;
        pen->stylus.panel_mounted = true;
        pen->stylus.default_rotation = 1;
        mux.devices_.push_back(pen);
        auto report = [&](uint16_t type, uint16_t code, int value) {
            struct input_event e{};
            e.type = type;
            e.code = code;
            e.value = value;
            mux.process_evdev_batch(pen, &e, 1);
        };
        struct Projection { float x, y, tx, ty; };
        const Projection expected[] = {
            {0.250f, 0.625f, 13, -21}, {0.625f, 0.750f, -21, -13},
            {0.750f, 0.375f, -13, 21}, {0.375f, 0.250f, 21, 13},
        };
        for (int i = 0; i < 7; ++i) {
            pen->grabbed = true;
            pen->stylus.panel_mounted = i != 6;
            mux.set_panel_rotation(i < 4 ? i + 1 : i == 4 ? 0 : i == 5 ? 255 : 3);
            const Projection& p = expected[i < 4 ? i : 1];
            report(EV_ABS, ABS_X, 6400);
            report(EV_ABS, ABS_Y, 24000);
            report(EV_ABS, ABS_PRESSURE, 4096);
            report(EV_ABS, ABS_TILT_X, 13);
            report(EV_ABS, ABS_TILT_Y, -21);
            report(EV_KEY, BTN_TOOL_PEN, 1);
            report(EV_KEY, BTN_TOUCH, 1);
            report(EV_KEY, BTN_STYLUS, 1);
            report(EV_SYN, SYN_REPORT, 0);
            if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].type != SHWC_INPUT_TABLET_TOOL ||
                pkts[0].flags != (kTabletFlagInProximity | kTabletFlagTipDown | kTabletFlagBtn1) ||
                pkts[0].x != p.x || pkts[0].y != p.y || pkts[0].tilt_x != p.tx ||
                pkts[0].tilt_y != p.ty || fabsf(pkts[0].pressure - 4096.f/8191) > 1e-6f) {
                fprintf(stderr, "PEN_PROJECTION_FAIL: case=%d\n", i);
                return 1;
            }

            report(EV_ABS, ABS_X, 0); // Incomplete motion must not move the release point.
            if (i == 0) {
                mux.set_panel_rotation(2);
            } else if (i == 1) {
                report(EV_SYN, SYN_DROPPED, 0);
                report(EV_SYN, SYN_REPORT, 0);
            } else if (i == 2) {
                mux.release_dev_held_to_k(pen);
            } else if (i == 3) {
                mux.ungrab_all_devices(true);
            } else {
                report(EV_KEY, BTN_TOOL_PEN, 0);
                report(EV_KEY, BTN_TOUCH, 0);
                report(EV_SYN, SYN_REPORT, 0);
            }
            mux.ungrab_all_devices(true);
            if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].type != SHWC_INPUT_TABLET_TOOL ||
                pkts[0].flags || pkts[0].pressure || pkts[0].x != p.x || pkts[0].y != p.y) {
                fprintf(stderr, "PEN_RELEASE_FAIL: case=%d\n", i);
                return 1;
            }
        }
    }

    // Case 24: Pogo 17EF:62DA touchpad fixes T3-T7, smooth 120Hz scroll, TouchpadVelocity
    // jitter smoothing, and uinput-folio / EV_SW-only exclusion.
    {
        // 24a: uinput-folio and EV_SW-only 17ef:62da must NEVER be grabbed.
        {
            unsigned long ev_sw[NLONGS(EV_CNT)] {};
            unsigned long zero_key[NLONGS(KEY_CNT)] {};
            unsigned long zero_rel[NLONGS(REL_CNT)] {};
            unsigned long zero_abs[NLONGS(ABS_CNT)] {};
            unsigned long zero_prop[NLONGS(INPUT_PROP_CNT)] {};
            ev_sw[EV_SW / BITS_PER_LONG] |= (1UL << (EV_SW % BITS_PER_LONG));
            bool is_pogo = false;
            struct input_id folio_id {BUS_VIRTUAL, 0x17ef, 0x62da, 1};
            if (classify_device_caps("uinput-folio", folio_id, ev_sw, zero_key, zero_rel,
                                     zero_abs, zero_prop, &is_pogo) != ROLE_NONE ||
                classify_device_caps("Lenovo Folio Switch", folio_id, ev_sw, zero_key, zero_rel,
                                     zero_abs, zero_prop, &is_pogo) != ROLE_NONE) {
                fprintf(stderr, "UINPUT_FOLIO_EXCLUSION_FAIL\n");
                return 1;
            }
        }

        // 24b: TouchpadVelocity smooths alternating UART 3.2ms/13.5ms jitter without spiking.
        {
            mojito::pointer::TouchpadVelocity vel;
            double gains[6] {};
            for (int i = 0; i < 6; ++i) {
                const uint64_t dt = (i % 2 == 0) ? 3200ULL : 13500ULL;
                gains[i] = vel.pixelsPerMm(0.0f, true, 0.5, 0.0, dt);
            }
            // After window fills (i >= 3), steady 60mm/s gain must stay tightly clustered (< 15% swing).
            const double ratio = std::max(gains[4], gains[5]) / std::min(gains[4], gains[5]);
            if (ratio > 1.15) {
                fprintf(stderr, "TP_VELOCITY_SMOOTH_FAIL: g4=%.3f g5=%.3f ratio=%.3f\n",
                        gains[4], gains[5], ratio);
                return 1;
            }
        }

        auto* lpad = new InputDev();
        lpad->role = ROLE_TOUCHPAD;
        lpad->id = {BUS_VIRTUAL, 0x17ef, 0x62da, 1};
        lpad->grabbed = true;
        lpad->has_mono_clock = true;
        lpad->tp.has_mt = true;
        lpad->tp.is_buttonpad = true;
        lpad->tp.x_min = 0;
        lpad->tp.x_max = 3211;
        lpad->tp.y_min = 0;
        lpad->tp.y_max = 1879;
        mux.devices_.push_back(lpad);
        const auto saved_cfg = mux.cfg_;
        mux.cfg_ = MuxInputConfig{};

        auto emit_tp = [&](uint16_t type, uint16_t code, int32_t value, uint64_t us) {
            struct input_event e {};
            e.time.tv_sec = static_cast<time_t>(us / 1000000ULL);
            e.time.tv_usec = static_cast<suseconds_t>(us % 1000000ULL);
            e.type = type;
            e.code = code;
            e.value = value;
            mux.process_touchpad_event(lpad, e);
        };

        // 24c (T3): Physical BTN_RIGHT + finger lift must NOT emit phantom BTN_LEFT tap,
        // and must honor left-handed mode + SYN_DROPPED recovery.
        uint64_t t = 10000000ULL;
        emit_tp(EV_ABS, ABS_MT_SLOT, 0, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 200, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 2500, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 1500, t);
        emit_tp(EV_KEY, BTN_RIGHT, 1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 40000ULL;
        emit_tp(EV_KEY, BTN_RIGHT, 0, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        mux.process_tap_timers(t + 200000ULL);
        if (!drain_k(&pkts) || pkts.size() != 2 ||
            pkts[0].type != SHWC_INPUT_POINTER_BTN || pkts[0].code != BTN_RIGHT || pkts[0].value != 1 ||
            pkts[1].type != SHWC_INPUT_POINTER_BTN || pkts[1].code != BTN_RIGHT || pkts[1].value != 0) {
            fprintf(stderr, "T3_BTN_RIGHT_NO_PHANTOM_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }

        // 24d (T4): ClickMethodAreas 2-finger click with bottom-most finger in bottom-left -> BTN_LEFT,
        // bottom-most in bottom-right -> BTN_RIGHT; ClickMethodClickfinger 3-finger -> BTN_MIDDLE.
        t += 300000ULL;
        mux.cfg_.touchpad_right_click_zone = true;
        emit_tp(EV_ABS, ABS_MT_SLOT, 0, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 201, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 700, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 1650, t); // bottom-left thumb
        emit_tp(EV_ABS, ABS_MT_SLOT, 1, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 202, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 2400, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 500, t); // upper-right index
        emit_tp(EV_KEY, BTN_LEFT, 1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 20000ULL;
        emit_tp(EV_KEY, BTN_LEFT, 0, t);
        emit_tp(EV_ABS, ABS_MT_SLOT, 0, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        emit_tp(EV_ABS, ABS_MT_SLOT, 1, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        if (!drain_k(&pkts) || pkts.size() != 2 || pkts[0].code != BTN_LEFT || pkts[1].code != BTN_LEFT) {
            fprintf(stderr, "T4_AREAS_2F_DRAG_CLICK_FAIL: pkts=%zu c0=%u\n",
                    pkts.size(), pkts.empty() ? 0 : pkts[0].code);
            return 1;
        }

        t += 300000ULL;
        mux.cfg_.touchpad_right_click_zone = false; // ClickMethodClickfinger
        for (int s = 0; s < 3; ++s) {
            emit_tp(EV_ABS, ABS_MT_SLOT, s, t);
            emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 210 + s, t);
            emit_tp(EV_ABS, ABS_MT_POSITION_X, 800 + 300 * s, t);
            emit_tp(EV_ABS, ABS_MT_POSITION_Y, 700, t);
        }
        emit_tp(EV_KEY, BTN_LEFT, 1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 20000ULL;
        emit_tp(EV_KEY, BTN_LEFT, 0, t);
        for (int s = 0; s < 3; ++s) {
            emit_tp(EV_ABS, ABS_MT_SLOT, s, t);
            emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        }
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        if (!drain_k(&pkts) || pkts.size() != 2 || pkts[0].code != BTN_MIDDLE || pkts[1].code != BTN_MIDDLE) {
            fprintf(stderr, "T4_CLICKFINGER_3F_MIDDLE_FAIL: pkts=%zu c0=%u\n",
                    pkts.size(), pkts.empty() ? 0 : pkts[0].code);
            return 1;
        }
        mux.cfg_.touchpad_right_click_zone = true;

        // 24e (T5): MT_TOOL_PALM contact must never move cursor, trigger tap, or affect click zone.
        t += 300000ULL;
        emit_tp(EV_ABS, ABS_MT_SLOT, 0, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 220, t);
        emit_tp(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 2600, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 1600, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 16000ULL;
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 2800, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 16000ULL;
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        mux.process_tap_timers(t + 200000ULL);
        if (!drain_k(&pkts) || !pkts.empty()) {
            fprintf(stderr, "T5_PALM_REJECTION_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }

        // 24f (T7): TapAndDrag hold+drag+release AND rapid double-tap -> 2 clicks.
        t += 400000ULL;
        mux.cfg_.touchpad_tap_and_drag = true;
        // Tap 1 down + up -> BTN_LEFT DOWN pending 130ms release
        emit_tp(EV_ABS, ABS_MT_SLOT, 0, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 230, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 1400, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 900, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 30000ULL;
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        // Second finger lands 60ms later (< 130ms window) and drags 120 counts -> holds BTN_LEFT
        t += 60000ULL;
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 231, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 1400, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 900, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 16000ULL;
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 1520, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 20000ULL;
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        if (!drain_k(&pkts) || pkts.size() != 3 ||
            pkts[0].type != SHWC_INPUT_POINTER_BTN || pkts[0].code != BTN_LEFT || pkts[0].value != 1 ||
            pkts[1].type != SHWC_INPUT_REL_MOTION || pkts[1].x <= 0.0f ||
            pkts[2].type != SHWC_INPUT_POINTER_BTN || pkts[2].code != BTN_LEFT || pkts[2].value != 0) {
            fprintf(stderr, "T7_TAP_AND_DRAG_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }
        // Double-tap within TapAndDrag window -> 2 distinct BTN_LEFT click pairs!
        t += 300000ULL;
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 232, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 1400, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 900, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 25000ULL;
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 50000ULL;
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 233, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 1402, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 902, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        t += 25000ULL;
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        mux.process_tap_timers(t + 200000ULL);
        if (!drain_k(&pkts) || pkts.size() != 4 ||
            pkts[0].value != 1 || pkts[1].value != 0 || pkts[2].value != 1 || pkts[3].value != 0 ||
            pkts[0].code != BTN_LEFT || pkts[2].code != BTN_LEFT) {
            fprintf(stderr, "T7_DOUBLE_TAP_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }

        // 24g: Smooth 1-count slow 120Hz scroll, dominant-axis lock, initial travel preservation,
        // batch coalescing, and kInputFlagScrollInverted when natural scroll is enabled.
        t += 300000ULL;
        mux.cfg_.touchpad_natural_scroll = true;
        mux.cfg_.touchpad_tap_to_click = false;
        emit_tp(EV_ABS, ABS_MT_SLOT, 0, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 240, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 1200, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 900, t);
        emit_tp(EV_ABS, ABS_MT_SLOT, 1, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, 241, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 1600, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 900, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        // Move vertically +20 with tiny sideways wobble (+2) -> locks vertical, zero horizontal packet!
        t += 8000ULL;
        emit_tp(EV_ABS, ABS_MT_SLOT, 0, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 1202, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 920, t);
        emit_tp(EV_ABS, ABS_MT_SLOT, 1, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_X, 1602, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 920, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        // Slow 1-count frame -> MUST emit immediately (>= 0.02f threshold, not dropped until 0.25f!)
        t += 8000ULL;
        emit_tp(EV_ABS, ABS_MT_SLOT, 0, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 921, t);
        emit_tp(EV_ABS, ABS_MT_SLOT, 1, t);
        emit_tp(EV_ABS, ABS_MT_POSITION_Y, 921, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        // Lift -> axis_stop
        t += 8000ULL;
        emit_tp(EV_ABS, ABS_MT_SLOT, 0, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        emit_tp(EV_ABS, ABS_MT_SLOT, 1, t);
        emit_tp(EV_ABS, ABS_MT_TRACKING_ID, -1, t);
        emit_tp(EV_SYN, SYN_REPORT, 0, t);
        if (!drain_k(&pkts) || pkts.size() != 3 ||
            pkts[0].type != SHWC_INPUT_SCROLL || pkts[0].code != kScrollAxisVertical ||
            !(pkts[0].flags & kInputFlagScrollInverted) || pkts[0].y >= 0.0f ||
            pkts[1].type != SHWC_INPUT_SCROLL || pkts[1].code != kScrollAxisVertical ||
            pkts[1].y >= 0.0f || pkts[2].type != SHWC_INPUT_SCROLL || pkts[2].y != 0.0f) {
            fprintf(stderr, "SMOOTH_SCROLL_AXIS_LOCK_INVERT_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }

        // 24h: ShwcKmuxPacket touchpad_tap_and_drag flag wiring.
        {
            ShwcKmuxPacket km {};
            km.magic = kKmuxMagic;
            km.type = SHWC_KMUX_SET_INPUT_CONFIG;
            km.flags = kKmuxFlagHasTapAndDrag;
            km.mouse_enabled = 1;
            km.touchpad_enabled = 1;
            km.touchpad_tap_to_click = 1;
            km.touchpad_two_finger_scroll = 1;
            km.touchpad_right_click_zone = 1;
            km.touchpad_tap_and_drag = 0;
            mux.apply_input_config(km);
            if (mux.cfg_.touchpad_tap_and_drag) {
                fprintf(stderr, "KMUX_TAP_AND_DRAG_OFF_FAIL\n");
                return 1;
            }
            km.touchpad_tap_and_drag = 1;
            mux.apply_input_config(km);
            if (!mux.cfg_.touchpad_tap_and_drag) {
                fprintf(stderr, "KMUX_TAP_AND_DRAG_ON_FAIL\n");
                return 1;
            }
        }
        mux.cfg_ = saved_cfg;
    }

    // Case 25: External DP dock HID filtering, mojito SM8750P blacklist, external USB
    // KEY_SWITCHVIDEOMODE -> Win+P, non-Apple volume non-remap, and panel stylus external guard.
    {
        // 25a: Mojito SM8750P sound/haptics nodes never grabbed
        if (!is_never_grab_device("sun-qrd-sku2-snd-card Headset Jack", 0, 0, 0) ||
            !is_never_grab_device("sun-qrd-sku2-snd-card Button Jack", 0, 0, 0) ||
            !is_never_grab_device("qcom-hv-haptics", 0, 0, 0)) {
            fprintf(stderr, "MOJITO_NEVER_GRAB_TEST_FAIL\n");
            return 1;
        }

        // 25b: Compx Consumer Control (KEY_VOLUMEUP + REL_HWHEEL only), Compx System Control
        // (KEY_POWER/SLEEP/WAKEUP), T88 Consumer (KEY_VOLUMEUP + KEY_A without modifiers),
        // and USB-C dock audio DAC must all return ROLE_NONE.
        unsigned long z_ev[NLONGS(EV_CNT)] {};
        unsigned long z_key[NLONGS(KEY_CNT)] {};
        unsigned long z_rel[NLONGS(REL_CNT)] {};
        unsigned long z_abs[NLONGS(ABS_CNT)] {};
        unsigned long z_prop[NLONGS(INPUT_PROP_CNT)] {};
        auto set_bit_u = [](unsigned long* bits, unsigned int bit) {
            bits[bit / BITS_PER_LONG] |= (1UL << (bit % BITS_PER_LONG));
        };
        bool dummy_pogo = false, dummy_apple = false, dummy_remap = false;

        unsigned long c_ev[NLONGS(EV_CNT)] {}, c_key[NLONGS(KEY_CNT)] {}, c_rel[NLONGS(REL_CNT)] {};
        set_bit_u(c_ev, EV_KEY);
        set_bit_u(c_ev, EV_REL);
        set_bit_u(c_key, KEY_VOLUMEUP);
        set_bit_u(c_key, KEY_VOLUMEDOWN);
        set_bit_u(c_key, KEY_MUTE);
        set_bit_u(c_rel, REL_HWHEEL);
        struct input_id compx_id {BUS_USB, 0x373b, 0x11fe, 0x0111};
        if (classify_device_caps("Compx Wireless mouse 8k NANO dongle-L Consumer Control", compx_id,
                                 c_ev, c_key, c_rel, z_abs, z_prop, &dummy_pogo, &dummy_apple,
                                 &dummy_remap) != ROLE_NONE) {
            fprintf(stderr, "COMPX_CONSUMER_HIJACK_FAIL\n");
            return 1;
        }

        unsigned long sys_ev[NLONGS(EV_CNT)] {}, sys_key[NLONGS(KEY_CNT)] {};
        set_bit_u(sys_ev, EV_KEY);
        set_bit_u(sys_key, KEY_POWER);
        set_bit_u(sys_key, KEY_SLEEP);
        set_bit_u(sys_key, KEY_WAKEUP);
        if (classify_device_caps("Compx Wireless mouse 8k NANO dongle-L System Control", compx_id,
                                 sys_ev, sys_key, z_rel, z_abs, z_prop, &dummy_pogo, &dummy_apple,
                                 &dummy_remap) != ROLE_NONE) {
            fprintf(stderr, "COMPX_SYSCTRL_HIJACK_FAIL\n");
            return 1;
        }

        // T88-2.4G input2 consumer descriptor exposes KEY_A + KEY_VOLUMEUP without modifiers
        unsigned long t88_con_key[NLONGS(KEY_CNT)] {};
        set_bit_u(t88_con_key, KEY_A);
        set_bit_u(t88_con_key, KEY_ENTER);
        set_bit_u(t88_con_key, KEY_VOLUMEUP);
        struct input_id t88_id {BUS_USB, 0x05ac, 0x024f, 0x0100};
        if (classify_device_caps("T88-2.4G", t88_id, c_ev, t88_con_key, c_rel, z_abs, z_prop,
                                 &dummy_pogo, &dummy_apple, &dummy_remap) != ROLE_NONE) {
            fprintf(stderr, "T88_CONSUMER_HIJACK_FAIL\n");
            return 1;
        }

        // Real T88-2.4G keyboard (has KEY_A + KEY_LEFTCTRL) MUST still classify as ROLE_GENERIC_HID
        unsigned long t88_kbd_key[NLONGS(KEY_CNT)] {};
        set_bit_u(t88_kbd_key, KEY_A);
        set_bit_u(t88_kbd_key, KEY_LEFTCTRL);
        set_bit_u(t88_kbd_key, KEY_VOLUMEUP);
        if (classify_device_caps("T88-2.4G", t88_id, sys_ev, t88_kbd_key, z_rel, z_abs, z_prop,
                                 &dummy_pogo, &dummy_apple, &dummy_remap) != ROLE_GENERIC_HID) {
            fprintf(stderr, "T88_REAL_KBD_CLASSIFY_FAIL\n");
            return 1;
        }

        // USB-C dock audio DAC HID must return ROLE_NONE
        struct input_id dac_id {BUS_USB, 0x0bda, 0x4c54, 0x0001};
        unsigned long dac_key[NLONGS(KEY_CNT)] {};
        set_bit_u(dac_key, KEY_VOLUMEUP);
        set_bit_u(dac_key, KEY_VOLUMEDOWN);
        set_bit_u(dac_key, KEY_MUTE);
        set_bit_u(dac_key, KEY_PLAYPAUSE);
        if (classify_device_caps("USB Audio Consumer Control", dac_id, sys_ev, dac_key, z_rel,
                                 z_abs, z_prop, &dummy_pogo, &dummy_apple, &dummy_remap) != ROLE_NONE) {
            fprintf(stderr, "USB_DAC_CONSUMER_HIJACK_FAIL\n");
            return 1;
        }
        (void)z_ev;
        (void)z_key;

        // 25c: Non-Apple USB keyboard volume keys never translate to F9..F11
        if (translate_action_key_to_f_row(ROLE_GENERIC_HID, false, KEY_VOLUMEUP, false) != 0 ||
            translate_action_key_to_f_row(ROLE_GENERIC_HID, false, KEY_VOLUMEDOWN, false) != 0 ||
            translate_action_key_to_f_row(ROLE_GENERIC_HID, false, KEY_MUTE, false) != 0) {
            fprintf(stderr, "GENERIC_USB_VOL_FKEY_REMAP_FAIL\n");
            return 1;
        }

        // 25d: External USB KEY_SWITCHVIDEOMODE (227) emits Win+P via uinput, zero packets to KWin
        pass_evs.clear();
        drain_k(&pkts);
        mux.process_key_or_btn_event(bt17, KEY_SWITCHVIDEOMODE, 1);
        mux.process_key_or_btn_event(bt17, KEY_SWITCHVIDEOMODE, 0);
        if (!drain_k(&pkts) || !pkts.empty() || pass_evs.size() != 4 ||
            pass_evs[0].code != KEY_LEFTMETA || pass_evs[0].value != 1 ||
            pass_evs[1].code != KEY_P || pass_evs[1].value != 1 ||
            pass_evs[2].code != KEY_P || pass_evs[2].value != 0 ||
            pass_evs[3].code != KEY_LEFTMETA || pass_evs[3].value != 0) {
            fprintf(stderr, "EXT_SWITCHVIDEOMODE_TEST_FAIL: pkts=%zu pass=%zu\n",
                    pkts.size(), pass_evs.size());
            return 1;
        }
        pass_evs.clear();

        // 25e: Panel-mounted NVTCapacitivePen ungrabs on external display and re-grabs on internal,
        // while external USB drawing tablet (panel_mounted=false) stays grabbed on external display.
        auto* pen_int = new InputDev();
        pen_int->path = "/dev/input/event5";
        pen_int->name = "NVTCapacitivePen";
        pen_int->role = ROLE_STYLUS;
        pen_int->stylus.panel_mounted = true;
        pen_int->stylus.last_in_proximity = true;
        pen_int->grabbed = true;

        auto* pen_usb = new InputDev();
        pen_usb->path = "/dev/input/event29";
        pen_usb->name = "Wacom USB Pen";
        pen_usb->role = ROLE_STYLUS;
        pen_usb->stylus.panel_mounted = false;
        pen_usb->grabbed = true;

        mux.devices_.push_back(pen_int);
        mux.devices_.push_back(pen_usb);
        mux.client_a_fd_ = 0; // non-negative stub for grab gating
        mux.grab_enable_ = true;

        ShwcKmuxPacket disp_pkt {};
        disp_pkt.magic = kKmuxMagic;
        disp_pkt.type = SHWC_KMUX_SET_INPUT_CONFIG;
        disp_pkt.flags = kKmuxFlagHasDisplayMode | kKmuxFlagExternalDisplay;
        disp_pkt.mouse_enabled = 1;
        disp_pkt.touchpad_enabled = 1;
        mux.apply_input_config(disp_pkt);
        if (pen_int->grabbed || !pen_usb->grabbed || pen_int->stylus.last_in_proximity) {
            fprintf(stderr, "EXT_STYLUS_UNGRAB_FAIL: int_grab=%d usb_grab=%d prox=%d\n",
                    pen_int->grabbed ? 1 : 0, pen_usb->grabbed ? 1 : 0,
                    pen_int->stylus.last_in_proximity ? 1 : 0);
            return 1;
        }
        // Re-attempting grab while external must remain skipped for panel_mounted pen
        mux.attempt_grab_device(pen_int);
        if (pen_int->grabbed) {
            fprintf(stderr, "EXT_STYLUS_REGRAB_GUARD_FAIL\n");
            return 1;
        }
        // Switching back to internal display re-grabs NVTCapacitivePen
        disp_pkt.flags = kKmuxFlagHasDisplayMode;
        mux.apply_input_config(disp_pkt);
        if (!pen_int->grabbed) {
            fprintf(stderr, "INT_STYLUS_REGRAB_FAIL\n");
            return 1;
        }
        mux.client_a_fd_ = -1;
        drain_k(&pkts);
    }

    // Case 26 (Dock Issue #4): 8 kHz MouseVelocity time-bucketing (>= 1 ms buckets, ~48 ms window),
    // 2 ms REL_MOTION coalescing with immediate flush before click/key, in-place k_tx_buf_
    // coalescing under EAGAIN, ungrabbed evdev EPOLLIN disarm, and EV_LED dedup / mouse-dongle skip.
    {
        using namespace mojito::pointer;
        // 26a: 8 kHz quantized reports (1 count every 375 us = 84.667 mm/s) must NOT collapse to 2.5 ms.
        MouseVelocity vel8k;
        double min_v = 1e9, max_v = 0.0;
        double steady_min = 1e9, steady_max = 0.0;
        for (unsigned i = 0; i < 320; ++i) {
            const uint64_t ts = 1000000ULL + i * 125ULL;
            const double dx = (i % 3 == 0) ? 1.0 : 0.0;
            const double spd = vel8k.speed(ts, dx, 0.0);
            if (i >= 40) {
                min_v = std::min(min_v, spd);
                max_v = std::max(max_v, spd);
            }
            if (i >= 160) {
                steady_min = std::min(steady_min, spd);
                steady_max = std::max(steady_max, spd);
            }
        }
        const double expected_v = (1000.0 / 0.375) * (25.4 / 800.0); // 84.6667 mm/s
        if (vel8k.window_us() < 35000ULL ||
            fabs(min_v - expected_v) > 9.0 || fabs(max_v - expected_v) > 9.0 ||
            fabs(steady_min - expected_v) > 3.0 || fabs(steady_max - expected_v) > 3.0) {
            fprintf(stderr, "VEL_8KHZ_BUCKET_FAIL: win=%llu min=%.3f max=%.3f smin=%.3f smax=%.3f exp=%.3f\n",
                    static_cast<unsigned long long>(vel8k.window_us()), min_v, max_v,
                    steady_min, steady_max, expected_v);
            return 1;
        }

        // 26b: 8 kHz REL_MOTION coalescing + immediate flush on click & cross-device key press
        auto* mouse8k = new InputDev();
        mouse8k->path = "/dev/input/event13";
        mouse8k->name = "Compx Wireless mouse 8k NANO dongle-L";
        mouse8k->id = {BUS_USB, 0x373b, 0x11fe, 0x0111};
        mouse8k->role = ROLE_GENERIC_HID;
        mouse8k->has_mono_clock = true;
        mouse8k->grabbed = true;
        mux.devices_.push_back(mouse8k);

        const auto saved_cfg = mux.cfg_;
        mux.cfg_.mouse_enabled = true;
        mux.cfg_.mouse_accel_adaptive = false;
        mux.cfg_.mouse_speed = -1.0f; // gain = 1.0 exactly
        mux.mouse_density_scale_ = 1.0f;
        drain_k(&pkts);

        auto send_rel_report = [&](InputDev* d, uint64_t ts_us, int32_t dx, int32_t dy) {
            struct input_event evs[3] {};
            for (int k = 0; k < 3; ++k) {
                evs[k].time.tv_sec = static_cast<time_t>(ts_us / 1000000ULL);
                evs[k].time.tv_usec = static_cast<suseconds_t>(ts_us % 1000000ULL);
            }
            evs[0].type = EV_REL; evs[0].code = REL_X; evs[0].value = dx;
            evs[1].type = EV_REL; evs[1].code = REL_Y; evs[1].value = dy;
            evs[2].type = EV_SYN; evs[2].code = SYN_REPORT; evs[2].value = 0;
            mux.process_evdev_batch(d, evs, 3);
            mux.maybe_flush_mouse_pixels(d, ts_us, /*force=*/false);
        };

        const uint64_t base_us = 20000000ULL;
        for (unsigned i = 0; i < 16; ++i) {
            send_rel_report(mouse8k, base_us + i * 125ULL, 2, -1);
        }
        // Only the very first report (0 ms initial response!) should have flushed; reports 1..15 coalesce!
        if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].type != SHWC_INPUT_REL_MOTION ||
            fabsf(pkts[0].x - 2.0f) > 0.01f || fabsf(pkts[0].y + 1.0f) > 0.01f) {
            fprintf(stderr, "COALESCE_8KHZ_INITIAL_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }
        // Advancing to +2000 us flushes ONE coalesced packet with the exact sum of reports 1..15 (30, -15)
        mux.flush_due_mouse_motion(base_us + kMouseMotionCoalesceUs);
        if (!drain_k(&pkts) || pkts.size() != 1 || pkts[0].type != SHWC_INPUT_REL_MOTION ||
            fabsf(pkts[0].x - 30.0f) > 0.01f || fabsf(pkts[0].y + 15.0f) > 0.01f) {
            fprintf(stderr, "COALESCE_8KHZ_TIMER_FAIL: pkts=%zu x=%.2f y=%.2f\n",
                    pkts.size(), pkts.empty() ? 0.f : pkts[0].x, pkts.empty() ? 0.f : pkts[0].y);
            return 1;
        }
        // Reports within <2 ms followed by BTN_LEFT must flush motion BEFORE click with 0 ms latency
        for (unsigned i = 1; i <= 4; ++i) {
            send_rel_report(mouse8k, base_us + kMouseMotionCoalesceUs + i * 125ULL, 3, 1);
        }
        struct input_event click_ev[2] {};
        click_ev[0].time.tv_sec = static_cast<time_t>((base_us + kMouseMotionCoalesceUs + 625ULL) / 1000000ULL);
        click_ev[0].time.tv_usec = static_cast<suseconds_t>((base_us + kMouseMotionCoalesceUs + 625ULL) % 1000000ULL);
        click_ev[0].type = EV_KEY; click_ev[0].code = BTN_LEFT; click_ev[0].value = 1;
        click_ev[1] = click_ev[0]; click_ev[1].type = EV_SYN; click_ev[1].code = SYN_REPORT; click_ev[1].value = 0;
        mux.process_evdev_batch(mouse8k, click_ev, 2);
        if (!drain_k(&pkts) || pkts.size() != 2 ||
            pkts[0].type != SHWC_INPUT_REL_MOTION || fabsf(pkts[0].x - 12.0f) > 0.01f ||
            pkts[1].type != SHWC_INPUT_POINTER_BTN || pkts[1].code != BTN_LEFT || pkts[1].value != 1) {
            fprintf(stderr, "COALESCE_CLICK_ORDER_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }
        click_ev[0].value = 0;
        mux.process_evdev_batch(mouse8k, click_ev, 2);
        drain_k(&pkts);

        // Cross-device flush: pending motion on mouse8k flushes BEFORE KEY_A on kbd8!
        kbd8->grabbed = true;
        for (unsigned i = 1; i <= 3; ++i) {
            send_rel_report(mouse8k, base_us + 2 * kMouseMotionCoalesceUs + i * 125ULL, 4, 0);
        }
        struct input_event key_ev[2] {};
        key_ev[0].type = EV_KEY; key_ev[0].code = KEY_A; key_ev[0].value = 1;
        key_ev[1].type = EV_SYN; key_ev[1].code = SYN_REPORT; key_ev[1].value = 0;
        mux.process_evdev_batch(kbd8, key_ev, 2);
        if (!drain_k(&pkts) || pkts.size() != 2 ||
            pkts[0].type != SHWC_INPUT_REL_MOTION || fabsf(pkts[0].x - 12.0f) > 0.01f ||
            pkts[1].type != SHWC_INPUT_KEY || pkts[1].code != KEY_A || pkts[1].value != 1) {
            fprintf(stderr, "COALESCE_CROSSDEV_KEY_ORDER_FAIL: pkts=%zu\n", pkts.size());
            return 1;
        }
        key_ev[0].value = 0;
        mux.process_evdev_batch(kbd8, key_ev, 2);
        drain_k(&pkts);
        mux.cfg_ = saved_cfg;

        // 26c: In-place k_tx_buf_ REL_MOTION coalescing under EAGAIN backpressure
        {
            int full_sv[2] {-1, -1};
            if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, full_sv) != 0) {
                return 1;
            }
            int tiny = 1024;
            setsockopt(full_sv[1], SOL_SOCKET, SO_SNDBUF, &tiny, sizeof(tiny));
            setsockopt(full_sv[0], SOL_SOCKET, SO_RCVBUF, &tiny, sizeof(tiny));
            char junk[4096] {};
            while (send(full_sv[1], junk, sizeof(junk), MSG_DONTWAIT) > 0) {}
            int saved_k = mux.client_k_fd_;
            mux.client_k_fd_ = full_sv[1];
            mux.k_tx_buf_.clear();
            mux.k_tx_off_ = 0;

            for (int i = 0; i < 100; ++i) {
                mux.send_packet_to_k(SHWC_INPUT_REL_MOTION, kInputFlagPanelPixels, 0, 0,
                                     2.0f, -1.0f, 0, 0, 0, base_us + static_cast<uint64_t>(i) * 125ULL);
            }
            const size_t after_100_rel = mux.k_tx_buf_.size();
            ShwcInputPacket coalesced {};
            if (after_100_rel == sizeof(ShwcInputPacket)) {
                memcpy(&coalesced, mux.k_tx_buf_.data(), sizeof(coalesced));
            }
            mux.send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_SPACE, 1, 0, 0, 0, 0, 0, base_us + 20000ULL);
            const size_t after_key = mux.k_tx_buf_.size();

            mux.k_tx_buf_.clear();
            mux.k_tx_off_ = 0;
            mux.client_k_fd_ = saved_k;
            close(full_sv[0]);
            close(full_sv[1]);

            if (after_100_rel != sizeof(ShwcInputPacket) ||
                fabsf(coalesced.x - 200.0f) > 0.01f || fabsf(coalesced.y + 100.0f) > 0.01f ||
                after_key != 2 * sizeof(ShwcInputPacket)) {
                fprintf(stderr, "TX_COALESCE_REL_FAIL: sz=%zu x=%.2f y=%.2f after_k=%zu\n",
                        after_100_rel, coalesced.x, coalesced.y, after_key);
                return 1;
            }
        }

        // 26d: Ungrabbed evdev fd has EPOLLIN disarmed (0 wakeups while ungrabbed, arms on grab)
        {
            int ep = epoll_create1(EPOLL_CLOEXEC);
            int pfd[2] {-1, -1};
            if (ep < 0 || pipe2(pfd, O_NONBLOCK | O_CLOEXEC) != 0) {
                if (ep >= 0) close(ep);
                return 1;
            }
            int saved_ep = mux.epoll_fd_;
            mux.epoll_fd_ = ep;
            auto* dummy_dev = new InputDev();
            dummy_dev->fd = pfd[0];
            dummy_dev->epoll_events = 0;
            mux.add_epoll(pfd[0], 0, FD_EVDEV);
            const char byte = 'x';
            ssize_t wr = write(pfd[1], &byte, 1);
            (void)wr;
            struct epoll_event ev_out[4] {};
            int n_ungrabbed = epoll_wait(ep, ev_out, 4, 0);
            dummy_dev->grabbed = true;
            mux.sync_evdev_epoll_mask(dummy_dev);
            int n_grabbed = epoll_wait(ep, ev_out, 4, 0);
            dummy_dev->grabbed = false;
            mux.sync_evdev_epoll_mask(dummy_dev);
            int n_disarmed_again = epoll_wait(ep, ev_out, 4, 0);
            mux.remove_epoll(pfd[0]);
            mux.reap_retired_tags();
            mux.epoll_fd_ = saved_ep;
            delete dummy_dev;
            close(pfd[0]);
            close(pfd[1]);
            close(ep);
            if (n_ungrabbed != 0 || n_grabbed != 1 || n_disarmed_again != 0) {
                fprintf(stderr, "EVDEV_EPOLL_DISARM_FAIL: ungrab=%d grab=%d disarm=%d\n",
                        n_ungrabbed, n_grabbed, n_disarmed_again);
                return 1;
            }
        }

        // 26e: Mouse-dongle virtual keyboard LED skip + unchanged EV_LED write dedup
        {
            if (!is_mouse_dongle_virtual_kbd("Compx Wireless mouse 8k NANO dongle-L") ||
                !is_mouse_dongle_virtual_kbd("Logitech Wireless Mouse") ||
                is_mouse_dongle_virtual_kbd("T88-2.4G") ||
                is_mouse_dongle_virtual_kbd("Lenovo Keyboard Pack For Yoga Tab Keyboard") ||
                is_mouse_dongle_virtual_kbd("ATK A9 ULTRA MAX 2.0 Keyboard")) {
                fprintf(stderr, "MOUSE_DONGLE_LED_CLASSIFY_FAIL\n");
                return 1;
            }
            int lfd[2] {-1, -1};
            if (pipe2(lfd, O_NONBLOCK | O_CLOEXEC) != 0) return 1;
            auto* led_dev = new InputDev();
            led_dev->fd = lfd[1];
            led_dev->has_leds = true;
            led_dev->host_led_mask = 0;
            led_dev->last_written_led_mask = 0;
            mux.write_leds_to_dev(led_dev, 0); // unchanged -> skipped!
            const uint32_t c0 = led_dev->led_write_count;
            mux.write_leds_to_dev(led_dev, 1); // Caps ON -> 1 write!
            const uint32_t c1 = led_dev->led_write_count;
            mux.write_leds_to_dev(led_dev, 1); // duplicate -> skipped!
            const uint32_t c2 = led_dev->led_write_count;
            led_dev->host_led_mask = 1;
            mux.restore_host_leds(led_dev);    // matches current -> skipped!
            const uint32_t c3 = led_dev->led_write_count;
            led_dev->host_led_mask = 0;
            mux.restore_host_leds(led_dev);    // differs -> 1 restore write!
            const uint32_t c4 = led_dev->led_write_count;
            delete led_dev;
            close(lfd[0]);
            close(lfd[1]);
            if (c0 != 0 || c1 != 1 || c2 != 1 || c3 != 1 || c4 != 2) {
                fprintf(stderr, "LED_DEDUP_TEST_FAIL: c0=%u c1=%u c2=%u c3=%u c4=%u\n",
                        c0, c1, c2, c3, c4);
                return 1;
            }
        }
    }

    mux.client_k_fd_ = -1;
    close(k_sv[0]);
    close(k_sv[1]);
    close(wake_rx_fd);
    unlink(wake_tmpl);
    for (auto* d : mux.devices_) delete d;
    mux.devices_.clear();

    printf("SELF_TEST_FILTER_OK\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "--print-hwc-sockets") == 0) {
        printf("%s\n%s\n%s\n", mojito_hwc::kDisplaySocketPath, kDefaultSockPath, kDefaultWakeSockPath);
        return 0;
    }
    if (!mojito_hwc::matchesHwcChannel(getenv("MOJITO_HWC_EXPECT_SUBDIR"))) {
        fputs("HWC test channel mismatch, refusing to start\n", stderr);
        return 2;
    }
    std::string sock_path = kDefaultSockPath;
    std::string sysctrl_sock_path;
    std::string wake_sock_path;
    bool wake_sock_explicit = false;
    bool enable_uinput = true;
    bool fn_lock_enabled = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--test-filter") == 0) {
            return run_filter_self_test();
        } else if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "--sysctrl-sock") == 0 && i + 1 < argc) {
            sysctrl_sock_path = argv[++i];
        } else if (strcmp(argv[i], "--wake-sock") == 0 && i + 1 < argc) {
            wake_sock_path = argv[++i];
            wake_sock_explicit = true;
        } else if (strcmp(argv[i], "--no-uinput") == 0) {
            enable_uinput = false;
        } else if (strcmp(argv[i], "--fn-lock") == 0) {
            fn_lock_enabled = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--sock PATH] [--sysctrl-sock PATH] [--wake-sock PATH] "
                   "[--no-uinput] [--fn-lock] [--test-filter]\n",
                   argv[0]);
            return 0;
        }
    }

    size_t slash = sock_path.find_last_of('/');
    std::string sock_dir = (slash != std::string::npos) ? sock_path.substr(0, slash + 1) : "";
    if (sysctrl_sock_path.empty()) {
        sysctrl_sock_path = sock_dir + "sysctrl.sock";
    }
    if (!wake_sock_explicit) {
        wake_sock_path = sock_dir.empty() ? std::string(kDefaultWakeSockPath)
                                          : (sock_dir + "wake.sock");
    }

    if constexpr (mojito_hwc::kTestSubdir[0] != '\0') {
        if (sock_path != kDefaultSockPath || wake_sock_path != kDefaultWakeSockPath ||
            sysctrl_sock_path != mojito_hwc::kSysctrlPath) {
            fputs("HWC test socket mismatch, refusing to start\n", stderr);
            return 2;
        }
        wake_sock_explicit = true;
        enable_uinput = false;
    }
    struct sigaction sa {};
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);

    InputMux mux(sock_path, sysctrl_sock_path, wake_sock_path, wake_sock_explicit,
                 enable_uinput, fn_lock_enabled);
    if (!mux.init()) {
        return 1;
    }
    mux.run();
    return 0;
}
