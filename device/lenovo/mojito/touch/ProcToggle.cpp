/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ProcToggle.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>

namespace {

// Verified live procfs nodes on TB522FU (mojito, Novatek NT36536E):
constexpr char kGloveModeNode[] = "/proc/report_threshold";
constexpr char kHighTouchPollingRateNode[] = "/proc/HighReportRate";

// Public property declared in sepolicy/public/property.te (lenovo_pen_high_touch_polling_prop).
// When true, LenovoParts PenUtilsService is holding high touch polling disabled while the
// stylus is active so palm rejection & 8192-level pen reporting stay clean.
constexpr char kPenHighTouchPollingConstraintProperty[] =
        "persist.lenovo.pen.high_touch_polling";

ndk::ScopedAStatus readNode(const char* path, bool* enabled) {
    std::string value;
    if (!android::base::ReadFileToString(path, &value)) {
        LOG(ERROR) << "Unable to read " << path;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    const size_t state = value.find_last_of("01");
    if (state == std::string::npos) {
        LOG(ERROR) << "Invalid state returned by " << path << ": " << value;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    *enabled = value[state] == '1';
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus writeNode(const char* path, bool enabled) {
    if (!android::base::WriteStringToFile(enabled ? "1" : "0", path, true)) {
        LOG(ERROR) << "Unable to write " << path;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    return ndk::ScopedAStatus::ok();
}

}  // namespace

namespace aidl::vendor::lineage::touch {

ndk::ScopedAStatus GloveMode::getEnabled(bool* enabled) {
    return readNode(kGloveModeNode, enabled);
}

ndk::ScopedAStatus GloveMode::setEnabled(bool enabled) {
    return writeNode(kGloveModeNode, enabled);
}

ndk::ScopedAStatus HighTouchPollingRate::getEnabled(bool* enabled) {
    return readNode(kHighTouchPollingRateNode, enabled);
}

ndk::ScopedAStatus HighTouchPollingRate::setEnabled(bool enabled) {
    if (android::base::GetBoolProperty(kPenHighTouchPollingConstraintProperty, false)) {
        enabled = false;
    }
    return writeNode(kHighTouchPollingRateNode, enabled);
}

}  // namespace aidl::vendor::lineage::touch
