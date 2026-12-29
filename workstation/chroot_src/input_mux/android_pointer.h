// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

// The grab bypasses Android InputReader. Keep the same physical pointer
// travel on both desktops. Produce panel pixels, then let KWin convert to
// logical coordinates using its current (possibly fractional) output scale.
namespace mojito::pointer {

// frameworks/native/libs/input/AccelerationCurve.cpp. KWin's normalized
// setting encodes the 15 Android sensitivity steps, not a gain multiplier.
inline double gain(float setting, bool adaptive, double mmPerSecond) {
    static constexpr int factors[] = {1, 2, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 16, 18, 20};
    const int step = static_cast<int>(std::nearbyint(std::clamp(setting, -1.f, 1.f) * 7.f)) + 7;
    if (!adaptive) return 1.0 + step * (2.5 / 14.0);
    const double k = factors[step] * 0.064;
    if (mmPerSecond <= 32.002) return k * 3.19;
    if (mmPerSecond <= 52.83) return k * (4.79 - 51.254 / mmPerSecond);
    if (mmPerSecond <= 119.124) return k * (7.28 - 182.737 / mmPerSecond);
    return k * (15.04 - 1107.556 / mmPerSecond);
}

// VelocityTracker's unweighted LSQ2 on time-bucketed (>= 1 ms) samples within
// 100 ms. High-polling mice (2000-8000 Hz) fold sub-ms reports into >= 1 ms
// buckets so the LSQ2 window spans ~48 ms instead of collapsing to 2.5 ms.
// Fit X and Y together. Subtract the newest point before summing to avoid
// loss of precision during long strokes. No allocation per report.
class MouseVelocity {
    struct Sample {
        uint64_t us;
        double x, y;
    };
    static constexpr uint64_t kMinBucketUs = 1000;
    std::array<Sample, 48> samples_{};
    size_t head_ = 0;
    size_t count_ = 0;
    double pending_x_ = 0.0;
    double pending_y_ = 0.0;
    bool has_pending_ = false;
    uint64_t last_input_us_ = 0;
    double last_speed_ = 0.0;

    const Sample& back(size_t age = 0) const {
        return samples_[(head_ + samples_.size() - 1 - age) % samples_.size()];
    }

    Sample& newest() {
        return samples_[(head_ + samples_.size() - 1) % samples_.size()];
    }

public:
    void reset() {
        count_ = 0;
        pending_x_ = 0.0;
        pending_y_ = 0.0;
        has_pending_ = false;
        last_input_us_ = 0;
        last_speed_ = 0.0;
    }

    size_t sample_count() const { return count_; }

    uint64_t window_us() const {
        return (count_ >= 2) ? (back(0).us - back(count_ - 1).us) : 0;
    }

    double speed(uint64_t us, double dx, double dy) {
        if (count_ && (us < last_input_us_ || us - last_input_us_ > 40000)) reset();
        last_input_us_ = us;

        if (count_ && us == back().us && !has_pending_) {
            // Multiple deltas stamped identically at the latest committed sample.
            Sample& cur = newest();
            cur.x += dx;
            cur.y += dy;
        } else if (count_ && us - back().us < kMinBucketUs) {
            // Sub-millisecond high-rate report (2-8 kHz): accumulate into open
            // >= 1 ms bucket and hold the smooth velocity until the bucket closes.
            pending_x_ += dx;
            pending_y_ += dy;
            has_pending_ = true;
            return last_speed_;
        } else {
            Sample p{us, dx + pending_x_, dy + pending_y_};
            pending_x_ = 0.0;
            pending_y_ = 0.0;
            has_pending_ = false;
            if (count_) {
                p.x += back().x;
                p.y += back().y;
            }
            samples_[head_] = p;
            head_ = (head_ + 1) % samples_.size();
            count_ = std::min(count_ + 1, samples_.size());
        }

        const Sample& p = back(0);
        while (count_ && us - back(count_ - 1).us > 100000) --count_;
        constexpr double mmPerCount = 25.4 / 800.0; // CurvedVelocityControl
        if (count_ < 2) {
            last_speed_ = 0.0;
            return 0.0;
        }
        if (count_ == 2) {
            last_speed_ = std::hypot(p.x - back(1).x, p.y - back(1).y) *
                    (1e6 * mmPerCount) / (us - back(1).us);
            return last_speed_;
        }

        double t1 = 0, t2 = 0, t3 = 0, t4 = 0;
        double x = 0, xt = 0, xt2 = 0, y = 0, yt = 0, yt2 = 0;
        for (size_t i = 1; i < count_; ++i) {
            const Sample& s = back(i);
            const double t = -static_cast<double>(us - s.us) / 1000.0;
            const double tt = t * t;
            const double u = s.x - p.x, v = s.y - p.y;
            t1 += t;
            t2 += tt;
            t3 += tt * t;
            t4 += tt * tt;
            x += u;
            xt += u * t;
            xt2 += u * tt;
            y += v;
            yt += v * t;
            yt2 += v * tt;
        }
        const double a = t2 - t1 * t1 / count_;
        const double b = t3 - t1 * t2 / count_;
        const double c = t4 - t2 * t2 / count_;
        const double det = a * c - b * b;
        if (det <= 0) {
            last_speed_ = 0.0;
            return 0.0;
        }
        const double vx = ((xt - t1 * x / count_) * c - (xt2 - t2 * x / count_) * b) / det;
        const double vy = ((yt - t1 * y / count_) * c - (yt2 - t2 * y / count_) * b) / det;
        last_speed_ = std::hypot(vx, vy) * (1000.0 * mmPerCount);
        return last_speed_;
    }
};

// TouchpadInputMapper and libchrome-gestures measure finger velocity in
// mm/s. Smooth speed across a short sliding window so UART/HID timestamp
// jitter does not bounce between acceleration segments during steady glides.
struct TouchpadVelocity {
    struct Sample {
        double dxMm = 0.0;
        double dyMm = 0.0;
        uint64_t dtUs = 0;
    };
    static constexpr size_t kMaxSamples = 4;
    static constexpr uint64_t kMaxWindowUs = 45000;

    uint64_t intervalUs = 50000;
    std::array<Sample, kMaxSamples> samples_{};
    size_t head_ = 0;
    size_t count_ = 0;

    void reset() {
        intervalUs = 50000;
        head_ = 0;
        count_ = 0;
    }

    double pixelsPerMm(float setting, bool adaptive, double dxMm, double dyMm, uint64_t dtUs) {
        if (dtUs > 50000) {
            count_ = 0;
            head_ = 0;
        } else if (dtUs >= 3000) {
            intervalUs = dtUs;
        }
        const uint64_t sampleDt = (dtUs >= 3000 && dtUs <= 50000) ? dtUs : intervalUs;
        if (count_ > 0) {
            const Sample& prev = samples_[(head_ + kMaxSamples - 1) % kMaxSamples];
            if (prev.dxMm * dxMm + prev.dyMm * dyMm < 0.0) {
                count_ = 0;
                head_ = 0;
            }
        }
        samples_[head_] = Sample{dxMm, dyMm, sampleDt};
        head_ = (head_ + 1) % kMaxSamples;
        if (count_ < kMaxSamples) {
            ++count_;
        }

        double sumDx = 0.0;
        double sumDy = 0.0;
        uint64_t sumDt = 0;
        for (size_t age = 0; age < count_; ++age) {
            const Sample& s = samples_[(head_ + kMaxSamples - 1 - age) % kMaxSamples];
            if (age > 0 && sumDt + s.dtUs > kMaxWindowUs) {
                break;
            }
            sumDx += s.dxMm;
            sumDy += s.dyMm;
            sumDt += s.dtUs;
        }
        const double speed = (sumDt > 0)
            ? (std::hypot(sumDx, sumDy) * 1e6 / static_cast<double>(sumDt))
            : 0.0;
        return (133.0 / 25.4) * gain(setting, adaptive, speed);
    }
};

} // namespace mojito::pointer
