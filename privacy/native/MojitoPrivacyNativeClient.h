// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <binder/IBinder.h>
#include <binder/IPCThreadState.h>
#include <binder/IServiceManager.h>
#include <binder/Parcel.h>
#include <utils/String16.h>

#include <cstdint>
#include <string>

namespace mojito::privacy {

enum class Action : int32_t {
    kAllow = 0,
    kMock = 1,
    kDeny = 2,
    kAsk = 3,
};

// Matches IMojitoAppEnvironmentManager.aidl:
//   interface org.mojito.privacy.IMojitoAppEnvironmentManager
//   int evaluateAccess(int callingUid, String callingPackage,
//                      String resourceName, String operationName, String point) = 16;
// Verified via A17 host aidl compiler: explicit ID N generates (FIRST_CALL_TRANSACTION + N).
inline constexpr uint32_t kTxEvaluateAccess = android::IBinder::FIRST_CALL_TRANSACTION + 16;
inline constexpr char16_t kInterfaceDescriptor[] =
        u"org.mojito.privacy.IMojitoAppEnvironmentManager";
inline constexpr char16_t kServiceName[] = u"mojito_app_environment";

inline Action EvaluateAccess(
        int32_t callingUid,
        const std::string& callingPackage,
        const char* resourceName,
        const char* operationName,
        const char* point) {
    // System / vendor / root / shell UIDs across all users bypass per-app privacy rules.
    if (callingUid < 0 || (callingUid % 100000) < 10000) {
        return Action::kAllow;
    }

    android::sp<android::IServiceManager> sm = android::defaultServiceManager();
    if (sm == nullptr) {
        return Action::kAllow;
    }
    android::sp<android::IBinder> binder =
            sm->checkService(android::String16(kServiceName));
    if (binder == nullptr) {
        // Early boot before MojitoPrivacyService publishes.
        return Action::kAllow;
    }

    android::Parcel data;
    android::Parcel reply;
    if (data.writeInterfaceToken(android::String16(kInterfaceDescriptor)) != android::OK) {
        return Action::kDeny;
    }
    if (data.writeInt32(callingUid) != android::OK) return Action::kDeny;
    if (callingPackage.empty()) {
        if (data.writeString16(nullptr, 0) != android::OK) return Action::kDeny;
    } else {
        if (data.writeString16(android::String16(callingPackage.c_str())) != android::OK) {
            return Action::kDeny;
        }
    }
    if (data.writeString16(android::String16(resourceName)) != android::OK) return Action::kDeny;
    if (data.writeString16(android::String16(operationName)) != android::OK) return Action::kDeny;
    if (data.writeString16(android::String16(point)) != android::OK) return Action::kDeny;

    const int64_t ident = android::IPCThreadState::self()->clearCallingIdentity();
    const android::status_t st = binder->transact(kTxEvaluateAccess, data, &reply);
    android::IPCThreadState::self()->restoreCallingIdentity(ident);
    if (st != android::OK) {
        return Action::kDeny;
    }
    int32_t exceptionCode = 0;
    if (reply.readInt32(&exceptionCode) != android::OK || exceptionCode != 0) {
        return Action::kDeny;
    }
    int32_t result = static_cast<int32_t>(Action::kDeny);
    if (reply.readInt32(&result) != android::OK) {
        return Action::kDeny;
    }
    if (result < 0 || result > 3) {
        return Action::kDeny;
    }
    return static_cast<Action>(result);
}

}  // namespace mojito::privacy
