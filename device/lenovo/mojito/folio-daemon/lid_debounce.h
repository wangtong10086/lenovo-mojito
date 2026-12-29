/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <algorithm>
#include <climits>
#include <cstdint>
#include <optional>

namespace mojito {

// Close-only monotonic debounce for the ROHM bu52053nvx Hall-effect lid sensor.
// - First sample after daemon start emits immediately so WindowManager has accurate boot state.
// - Transitions to OPEN (0) cancel any pending close and emit immediately (0 ms wake latency,
//   avoiding any AP deep-suspend race on wake).
// - Transitions to CLOSED (1) wait close_debounce_ns before emitting SW_LID=1 so brief Hall
//   magnetic bounces (e.g. ~100 ms chatter while lifting/hinging the Pogo keyboard) never
//   trigger spurious sleeps.
class LidDebounce {
  public:
    static constexpr int64_t kDefaultCloseDebounceNs = 150LL * 1000LL * 1000LL;  // 150 ms

    explicit constexpr LidDebounce(int64_t close_debounce_ns = kDefaultCloseDebounceNs)
        : close_debounce_ns_(close_debounce_ns < 0 ? 0 : close_debounce_ns) {}

    std::optional<int> onHallSample(int is_closed, int64_t now_ns) {
        const int state = is_closed ? 1 : 0;

        if (emitted_state_ < 0) {
            pending_close_ = false;
            emitted_state_ = state;
            return state;
        }

        if (state == 0) {
            pending_close_ = false;
            if (emitted_state_ != 0) {
                emitted_state_ = 0;
                return 0;
            }
            return std::nullopt;
        }

        // state == 1 (CLOSED)
        if (emitted_state_ == 1) {
            pending_close_ = false;
            return std::nullopt;
        }

        if (!pending_close_) {
            pending_close_ = true;
            pending_close_deadline_ns_ = now_ns + close_debounce_ns_;
        }
        return std::nullopt;
    }

    int pollTimeoutMs(int64_t now_ns) const {
        if (!pending_close_) {
            return -1;
        }
        const int64_t rem_ns = pending_close_deadline_ns_ - now_ns;
        if (rem_ns <= 0) {
            return 0;
        }
        const int64_t rem_ms = (rem_ns + 999'999LL) / 1'000'000LL;
        return static_cast<int>(std::min<int64_t>(rem_ms, INT_MAX));
    }

    std::optional<int> onPollTick(int64_t now_ns) {
        if (pending_close_ && now_ns >= pending_close_deadline_ns_) {
            pending_close_ = false;
            if (emitted_state_ != 1) {
                emitted_state_ = 1;
                return 1;
            }
        }
        return std::nullopt;
    }

    bool hasPendingClose() const { return pending_close_; }
    int emittedState() const { return emitted_state_; }

  private:
    int64_t close_debounce_ns_;
    int emitted_state_ = -1;
    bool pending_close_ = false;
    int64_t pending_close_deadline_ns_ = 0;
};

}  // namespace mojito
