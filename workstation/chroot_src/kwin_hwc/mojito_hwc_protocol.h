#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mojito_hwc {

inline constexpr uint32_t kShwcMagic = 0x53485743u; // "SHWC"
inline constexpr uint32_t kInputMagic = 0x53494E50u; // "SINP"
inline constexpr uint32_t kKmuxMagic = 0x534B544Du; // "SKTM" (KWin -> mojito-input-mux)
inline constexpr uint16_t kInputFlagTouchpad = 0x0010u;
inline constexpr uint16_t kInputFlagPogoAction = 0x0020u;
inline constexpr uint16_t kInputFlagPanelPixels = 0x0040u;
inline constexpr uint16_t kInputFlagScrollInverted = 0x0080u;
inline constexpr uint16_t kKmuxFlagHasTapAndDrag = 0x0001u;
inline constexpr uint16_t kKmuxFlagHasDisplayMode = 0x0002u;
inline constexpr uint16_t kKmuxFlagExternalDisplay = 0x0004u;

enum ShwcKmuxType : uint16_t {
    SHWC_KMUX_SET_LEDS = 1,
    SHWC_KMUX_SET_INPUT_CONFIG = 2,
};

// All three endpoints are a single build choice. Never take a pathname
// from the environment or silently fall back to the desktop in a test.
#ifdef MOJITO_HWC_TEST_SUBDIR
#define MOJITO_HWC_DIR "/run/mojito-hwc/" MOJITO_HWC_TEST_SUBDIR
inline constexpr char kTestSubdir[] = MOJITO_HWC_TEST_SUBDIR;
static_assert(sizeof(kTestSubdir) >= 4 && sizeof(kTestSubdir) <= 33
              && std::string_view(kTestSubdir, 2) == "qa"
              && std::string_view(kTestSubdir, sizeof(kTestSubdir) - 1)
                  .find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") == std::string_view::npos,
              "Invalid HWC test channel");
#else
#define MOJITO_HWC_DIR "/run/mojito-hwc"
inline constexpr char kTestSubdir[] = "";
#endif
inline constexpr char kDisplaySocketDir[] = MOJITO_HWC_DIR;
inline constexpr char kDisplaySocketPath[] = MOJITO_HWC_DIR "/display.sock";
inline constexpr char kInputSocketPath[] = MOJITO_HWC_DIR "/input.sock";
inline constexpr char kWakeSocketPath[] = MOJITO_HWC_DIR "/wake.sock";
inline constexpr char kForegroundPath[] = MOJITO_HWC_DIR "/linux_foreground";
inline constexpr char kSysctrlPath[] = MOJITO_HWC_DIR "/sysctrl.sock";
#undef MOJITO_HWC_DIR

inline bool matchesHwcChannel(const char *expected)
{
    return std::string_view(expected ? expected : "") == kTestSubdir;
}

enum ShwcMsgType : uint16_t {
    SHWC_TYPE_SWAPCHAIN_INIT = 1,
    SHWC_TYPE_RELEASE_SLOT = 2,
    SHWC_TYPE_TOUCH_EVENT = 3,
    SHWC_TYPE_CLIPBOARD_SET = 4,
    SHWC_TYPE_IME_COMMIT = 5,
    SHWC_TYPE_UNLOCKED_KEY_MOUSE = 6,
    SHWC_TYPE_DIRECT_BUF_ACK = 7,
    SHWC_TYPE_RELEASE_DIRECT_BUF = 8,
    SHWC_TYPE_CURSOR_INIT = 9,
    SHWC_TYPE_CURSOR_RELEASE = 10,

    SHWC_TYPE_PRESENT_FRAME = 101,
    SHWC_TYPE_CLIPBOARD_NOTIFY = 102,
    SHWC_TYPE_REGISTER_DIRECT_BUF = 103,
    SHWC_TYPE_UNREGISTER_DIRECT_BUF = 104,
    SHWC_TYPE_PRESENT_DIRECT_BUF = 105,
    SHWC_TYPE_CURSOR_UPDATE = 106,
    SHWC_TYPE_PRESENT_LAYERS = 107,
    SHWC_TYPE_SET_NIGHT_LIGHT = 108,
    // First packet on a KGSL connection. Old Android bridges skip both
    // unknown header-only messages and continue using CPU shared memory.
    SHWC_TYPE_GPU_COPY_AVAILABLE = 109,
    SHWC_TYPE_GPU_COPY_FAILED = 110,
};

enum ShwcTouchAction : uint32_t {
    SHWC_TOUCH_DOWN = 0,
    SHWC_TOUCH_MOVE = 1,
    SHWC_TOUCH_UP = 2,
    SHWC_TOUCH_CANCEL = 3,
    SHWC_TOUCH_FRAME = 4,
};

enum ShwcUnlockedKind : uint32_t {
    SHWC_UNLOCKED_KEY = 1,
    SHWC_UNLOCKED_ABS_MOTION = 2,
    SHWC_UNLOCKED_BTN = 3,
    SHWC_UNLOCKED_SCROLL = 4,
    SHWC_UNLOCKED_REL_MOTION = 5,
};

enum ShwcInputType : uint16_t {
    SHWC_INPUT_KEY = 1,
    SHWC_INPUT_REL_MOTION = 2,
    SHWC_INPUT_POINTER_BTN = 3,
    SHWC_INPUT_SCROLL = 4,
    SHWC_INPUT_TABLET_TOOL = 5,
    SHWC_INPUT_ABS_MOTION = 6,
};

enum ShwcTabletFlags : uint16_t {
    SHWC_TABLET_IN_PROXIMITY = 0x01,
    SHWC_TABLET_TIP_DOWN = 0x02,
    SHWC_TABLET_BTN1 = 0x04,
    SHWC_TABLET_BTN2 = 0x08,
};

inline constexpr uint32_t kMaxSwapchainSlots = 4;
inline constexpr uint32_t kMaxCursorSlots = 3;
inline constexpr uint32_t kMaxDirectPlanes = 4;
inline constexpr uint32_t kCursorBufferSize = 128;

inline constexpr uint32_t kPlaneFlagOpaque = 1u << 0;
inline constexpr uint32_t kPlaneFlagReuseBuf = 1u << 1;

// Synthetic DRM modifier marking a CPU-SHM (memfd / ASharedMemory) linear RGBA/RGBX swapchain.
// Zero Gralloc dmabuf FDs cross SELinux domains and /dev/dri/renderD128 is never opened.
inline constexpr uint64_t kDrmModCpuShm = 0x53484D0000000001ULL;
// Wire tag only. Import as linear RGBA, never as a real DRM modifier.
inline constexpr uint64_t kDrmModGpuCopy = 0x53484D0000000002ULL;

struct ShwcMsgHeader {
    uint32_t magic;
    uint16_t type;
    uint16_t fd_count;
    uint32_t payload_len;
};
static_assert(sizeof(ShwcMsgHeader) == 12, "ShwcMsgHeader wire size must be 12");

struct ShwcSlotDesc {
    uint32_t stride_bytes;
    uint32_t offset_bytes;
    uint64_t drm_modifier;
};
static_assert(sizeof(ShwcSlotDesc) == 16, "ShwcSlotDesc wire size must be 16");

struct ShwcSwapchainInit {
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint32_t slot_count;
    uint32_t refresh_mhz;
    uint32_t scale_x1000;
    ShwcSlotDesc slot_descs[kMaxSwapchainSlots];
};
static_assert(sizeof(ShwcSwapchainInit) == 88, "ShwcSwapchainInit wire size must be 88");
inline constexpr size_t kLegacySwapchainInitSize3 = 72;

// A compressed slot carries the real DRM modifier. It is also valid on
// DRM/KMS, where it must not change plane handling or presentation timing.
// Only the virtual KGSL connection advertises the GPU path to the viewer.
inline constexpr uint64_t kQcomCompressed = 0x0500000000000001ULL;
inline constexpr bool isCompressedDesktop(const ShwcSwapchainInit &init, bool advertised)
{
    return advertised && init.slot_count == kMaxSwapchainSlots && init.width == 3840
        && init.height == 2560 && init.drm_format == 0x34324241u // DRM_FORMAT_ABGR8888
        && init.slot_descs[0].drm_modifier == kQcomCompressed;
}

struct ShwcReleaseSlot {
    uint32_t slot_index;
};
static_assert(sizeof(ShwcReleaseSlot) == 4, "ShwcReleaseSlot wire size must be 4");

struct ShwcTouchEvent {
    uint32_t action;
    int32_t pointer_id;
    float x_norm;
    float y_norm;
    uint64_t time_ns;
};
static_assert(sizeof(ShwcTouchEvent) == 24, "ShwcTouchEvent wire size must be 24");

struct ShwcUnlockedKeyMouse {
    uint32_t kind;
    int32_t code_or_btn;
    int32_t state;
    float x_norm;
    float y_norm;
    float axis_v;
    float axis_h;
};
static_assert(sizeof(ShwcUnlockedKeyMouse) == 28, "ShwcUnlockedKeyMouse wire size must be 28");

struct ShwcPresentFrame {
    uint32_t slot_index;
    int32_t dmg_x;
    int32_t dmg_y;
    int32_t dmg_w;
    int32_t dmg_h;
};
static_assert(sizeof(ShwcPresentFrame) == 20, "ShwcPresentFrame wire size must be 20");

// Optional suffix for sparse CPU-SHM damage. The 20-byte prefix is a complete
// legacy message with the bounding box, including any slot repairs.
constexpr uint32_t kDamageLists = 1u;
constexpr uint32_t kMaxDamageRects = 8;
struct ShwcSparseFrame {
    ShwcPresentFrame frame;
    uint32_t count;
    struct {
        int32_t left, top, right, bottom;
    } rects[kMaxDamageRects];
};
static_assert(sizeof(ShwcSparseFrame) == 152);

struct ShwcRegisterDirectBuf {
    uint32_t buf_id;
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint32_t stride_bytes;
    uint32_t offset_bytes;
    uint64_t drm_modifier;
};
static_assert(sizeof(ShwcRegisterDirectBuf) == 32, "ShwcRegisterDirectBuf wire size must be 32");

struct ShwcUnregisterDirectBuf {
    uint32_t buf_id;
};
static_assert(sizeof(ShwcUnregisterDirectBuf) == 4, "ShwcUnregisterDirectBuf wire size must be 4");

struct ShwcPresentDirectBuf {
    uint32_t buf_id;
    int32_t dmg_x;
    int32_t dmg_y;
    int32_t dmg_w;
    int32_t dmg_h;
};
static_assert(sizeof(ShwcPresentDirectBuf) == 20, "ShwcPresentDirectBuf wire size must be 20");

struct ShwcDirectBufAck {
    uint32_t buf_id;
    uint32_t status;
};
static_assert(sizeof(ShwcDirectBufAck) == 8, "ShwcDirectBufAck wire size must be 8");

struct ShwcReleaseDirectBuf {
    uint32_t buf_id;
};
static_assert(sizeof(ShwcReleaseDirectBuf) == 4, "ShwcReleaseDirectBuf wire size must be 4");

struct ShwcCursorInit {
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint32_t slot_count;
    ShwcSlotDesc slot_descs[kMaxCursorSlots];
};
static_assert(sizeof(ShwcCursorInit) == 64, "ShwcCursorInit wire size must be 64");

struct ShwcCursorUpdate {
    uint32_t visible;
    int32_t x;
    int32_t y;
    uint32_t slot_index;
    uint32_t has_new_buffer;
};
static_assert(sizeof(ShwcCursorUpdate) == 20, "ShwcCursorUpdate wire size must be 20");

struct ShwcLayerDesc {
    uint32_t buf_id;
    uint32_t flags;
    int32_t src_x;
    int32_t src_y;
    int32_t src_w;
    int32_t src_h;
    int32_t dst_x;
    int32_t dst_y;
    int32_t dst_w;
    int32_t dst_h;
    int32_t dmg_x;
    int32_t dmg_y;
    int32_t dmg_w;
    int32_t dmg_h;
    float alpha;
    uint32_t reserved;
};
static_assert(sizeof(ShwcLayerDesc) == 64, "ShwcLayerDesc wire size must be 64");

struct ShwcPresentLayers {
    uint32_t layer_count;
    uint32_t flags;
    ShwcLayerDesc layers[kMaxDirectPlanes];
};
static_assert(sizeof(ShwcPresentLayers) == 8 + 64 * kMaxDirectPlanes, "ShwcPresentLayers wire size mismatch");

struct ShwcSetNightLight {
    uint32_t active;
    uint32_t temperature;
    float r;
    float g;
    float b;
};
static_assert(sizeof(ShwcSetNightLight) == 20, "ShwcSetNightLight wire size must be 20");

struct ShwcVsyncShm {
    std::atomic<uint64_t> frame_time_ns;
    std::atomic<uint64_t> period_ns;
    std::atomic<uint64_t> seq;
    std::atomic<uint32_t> display_visible;
    std::atomic<uint32_t> capabilities;
};
static_assert(offsetof(ShwcVsyncShm, capabilities) == 28);
static_assert(std::atomic<uint64_t>::is_always_lock_free, "atomic<uint64_t> must be lock-free");
static_assert(std::atomic<uint32_t>::is_always_lock_free, "atomic<uint32_t> must be lock-free");
static_assert(sizeof(std::atomic<uint64_t>) == 8, "atomic<uint64_t> layout mismatch");
static_assert(sizeof(std::atomic<uint32_t>) == 4, "atomic<uint32_t> layout mismatch");
static_assert(offsetof(ShwcVsyncShm, display_visible) == 24, "ShwcVsyncShm layout mismatch");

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
static_assert(sizeof(ShwcInputPacket) == 48, "ShwcInputPacket wire size must be 48");
static_assert(offsetof(ShwcInputPacket, time_usec) == 40, "ShwcInputPacket alignment mismatch");

struct ShwcKmuxPacket {
    uint32_t magic;                  // kKmuxMagic ("SKTM")
    uint16_t type;                   // ShwcKmuxType
    uint16_t flags;                  // reserved
    uint32_t led_mask;               // bit0=Caps, bit1=Num, bit2=Scroll
    float mouse_speed;               // [-1.0, +1.0]
    float touchpad_speed;            // [-1.0, +1.0]
    float mouse_scroll_factor;       // default 1.0
    float touchpad_scroll_factor;    // default 1.0
    uint8_t mouse_accel_adaptive;    // 1=adaptive, 0=flat
    uint8_t mouse_natural_scroll;    // 0/1
    uint8_t mouse_left_handed;       // 0/1
    uint8_t mouse_enabled;           // 0/1
    uint8_t touchpad_enabled;        // 0/1
    uint8_t touchpad_accel_adaptive; // 1=adaptive, 0=flat
    uint8_t touchpad_natural_scroll; // 0/1
    uint8_t touchpad_tap_to_click;   // 0/1
    uint8_t touchpad_right_click_zone;  // 1=areas, 0=clickfinger-only
    uint8_t touchpad_two_finger_scroll; // 0/1
    uint8_t touchpad_left_handed;    // 0/1
    uint8_t touchpad_tap_and_drag;   // 0/1 (valid when flags & kKmuxFlagHasTapAndDrag)
    uint8_t reserved[8];
};
static_assert(sizeof(ShwcKmuxPacket) == 48, "ShwcKmuxPacket wire size must be 48");

} // namespace mojito_hwc
