/*
 * SPDX-FileCopyrightText: 2017 The Android Open Source Project
 * SPDX-FileCopyrightText: 2023-2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <algorithm>
#include <android/looper.h>
#include <android/sensor.h>
#include <cstdint>
#include <cutils/log.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lid_debounce.h"

// Verified live on TB522FU (mojito) dumpsys sensorservice:
//   bu52053nvx Hall Effect Sensor Wakeup | ROHM | type: qti.sensor.hall_effect(33171002)
#define HALL_SENSOR_TYPE 33171002

#define RETRY_LIMIT 120
#define MAX_RETRY_PERIOD 30      // seconds
#define WARN_PERIOD (time_t)300  // 5 minutes

namespace {

int64_t boottimeNowNs() {
    struct timespec ts = {};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
    }
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(ts.tv_nsec);
}

bool emitLidState(int uinputFd, int isClosed) {
    struct input_event event = {};
    event.type = EV_SW;
    event.code = SW_LID;
    event.value = isClosed;
    if (TEMP_FAILURE_RETRY(write(uinputFd, &event, sizeof(event))) < 0) {
        ALOGE("Write EV_SW to uinput node failed: %s", strerror(errno));
        return false;
    }

    event.type = EV_SYN;
    event.code = SYN_REPORT;
    event.value = 0;
    if (TEMP_FAILURE_RETRY(write(uinputFd, &event, sizeof(event))) < 0) {
        ALOGE("Write EV_SYN to uinput node failed: %s", strerror(errno));
        return false;
    }

    ALOGI("Sent SW_LID %s event", isClosed ? "closed" : "open");
    return true;
}

}  // namespace

/*
 * Listens for magnetic folio cover events from TB522FU's wakeup Hall-effect sensor
 * (qti.sensor.hall_effect, type 33171002) and emits standard EV_SW/SW_LID events
 * through /dev/uinput ("uinput-folio") so AOSP WindowManager sleeps/wakes cleanly.
 */
int main(void) {
    int uinputFd = -1;
    int err = 0;
    struct uinput_user_dev uidev;
    ASensorManager* sensorManager = nullptr;
    ASensorRef hallSensor = nullptr;
    ALooper* looper = nullptr;
    ASensorEventQueue* eventQueue = nullptr;
    time_t lastWarn = 0;
    int attemptCount = 0;
    int retryPeriod = 1;
    int pollEvents = 0;
    mojito::LidDebounce debounce;

    ALOGI("Started mojito folio-daemon");

    uinputFd = TEMP_FAILURE_RETRY(open("/dev/uinput", O_WRONLY | O_NONBLOCK));
    if (uinputFd < 0) {
        ALOGE("Unable to open /dev/uinput: %s", strerror(errno));
        goto out;
    }

    err = TEMP_FAILURE_RETRY(ioctl(uinputFd, UI_SET_EVBIT, EV_SW)) |
          TEMP_FAILURE_RETRY(ioctl(uinputFd, UI_SET_EVBIT, EV_SYN)) |
          TEMP_FAILURE_RETRY(ioctl(uinputFd, UI_SET_SWBIT, SW_LID));
    if (err != 0) {
        ALOGE("Unable to enable SW_LID events: %s", strerror(errno));
        goto out;
    }

    memset(&uidev, 0, sizeof(uidev));
    snprintf(uidev.name, UINPUT_MAX_NAME_SIZE, "uinput-folio");
    uidev.id.bustype = BUS_VIRTUAL;
    uidev.id.vendor = 0x17ef;
    uidev.id.product = 0x62da;
    uidev.id.version = 1;

    if (TEMP_FAILURE_RETRY(write(uinputFd, &uidev, sizeof(uidev))) < 0) {
        ALOGE("Write uinput_user_dev failed: %s", strerror(errno));
        goto out;
    }

    if (TEMP_FAILURE_RETRY(ioctl(uinputFd, UI_DEV_CREATE)) < 0) {
        ALOGE("UI_DEV_CREATE failed: %s", strerror(errno));
        goto out;
    }

    ALOGI("Registered uinput-folio for SW_LID events");

    sensorManager = ASensorManager_getInstanceForPackage(nullptr);
    if (sensorManager == nullptr) {
        ALOGE("Unable to get ASensorManager");
        goto out;
    }

    looper = ALooper_forThread();
    if (looper == nullptr) {
        looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    }

    eventQueue = ASensorManager_createEventQueue(sensorManager, looper, 0, nullptr, nullptr);
    if (eventQueue == nullptr) {
        ALOGE("Unable to create sensor event queue");
        goto out;
    }

    // Retry with exponential backoff while sensors MultiHAL initializes after zygote start.
    while (true) {
        time_t now = time(nullptr);
        hallSensor = ASensorManager_getDefaultSensorEx(sensorManager, HALL_SENSOR_TYPE, true);
        if (hallSensor == nullptr) {
            // Fall back to non-wakeup Hall sensor if wakeup handle is not exposed yet.
            hallSensor = ASensorManager_getDefaultSensorEx(sensorManager, HALL_SENSOR_TYPE, false);
        }
        if (hallSensor != nullptr) {
            ALOGI("Bound Hall sensor: %s (%s)", ASensor_getName(hallSensor),
                  ASensor_getVendor(hallSensor));
            break;
        }

        if (++attemptCount >= RETRY_LIMIT) {
            ALOGE("Hall sensor lookup retries exhausted; exiting");
            goto out;
        } else if (now > lastWarn + WARN_PERIOD) {
            ALOGW("Hall sensor type %d not ready yet (attempt %d)", HALL_SENSOR_TYPE, attemptCount);
            lastWarn = now;
        }

        sleep(retryPeriod);
        retryPeriod = std::min(retryPeriod * 2, MAX_RETRY_PERIOD);
    }

    if (ASensorEventQueue_registerSensor(eventQueue, hallSensor, 0, 0) < 0) {
        ALOGE("Unable to register for Hall sensor events");
        goto out;
    }

    ALOGI("Entering Hall sensor polling loop (close debounce=%lld ms)",
          static_cast<long long>(mojito::LidDebounce::kDefaultCloseDebounceNs / 1'000'000LL));

    while (true) {
        const int timeoutMs = debounce.pollTimeoutMs(boottimeNowNs());
        const int pollRes = ALooper_pollOnce(timeoutMs, nullptr, &pollEvents, nullptr);
        if (pollRes == ALOOPER_POLL_ERROR) {
            ALOGE("Sensor event looper error; exiting for init restart");
            goto out;
        }
        if (pollRes >= 0 &&
            (pollEvents & (ALOOPER_EVENT_HANGUP | ALOOPER_EVENT_ERROR | ALOOPER_EVENT_INVALID))) {
            ALOGE("Sensor event queue disconnected; exiting for init restart");
            goto out;
        }

        if (pollRes >= 0) {
            ASensorEvent sensorEvent;
            while (ASensorEventQueue_getEvents(eventQueue, &sensorEvent, 1) > 0) {
                // qti.sensor.hall_effect: 0.0f = magnetic cover closed, >0.0f = open
                const int isClosed = sensorEvent.data[0] > 0.0f ? 0 : 1;
                if (auto emitState = debounce.onHallSample(isClosed, boottimeNowNs())) {
                    if (!emitLidState(uinputFd, *emitState)) {
                        goto out;
                    }
                }
            }
        }

        if (auto emitState = debounce.onPollTick(boottimeNowNs())) {
            if (!emitLidState(uinputFd, *emitState)) {
                goto out;
            }
        }
    }

out:
    if (sensorManager != nullptr && eventQueue != nullptr) {
        ASensorManager_destroyEventQueue(sensorManager, eventQueue);
    }

    if (uinputFd >= 0) {
        TEMP_FAILURE_RETRY(ioctl(uinputFd, UI_DEV_DESTROY));
        close(uinputFd);
    }

    return 1;
}
