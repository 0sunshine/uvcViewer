#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace uvc {

class App;

// Rolling buffer of recent latency samples (in milliseconds) for percentile UI.
class LatencyRing {
public:
    static constexpr size_t kCap = 240;
    void push(double ms) {
        buf_[idx_] = ms;
        idx_ = (idx_ + 1) % kCap;
        if (filled_ < kCap) ++filled_;
    }
    void compute(double& p50, double& p95, double& last) const;
    size_t size() const { return filled_; }
    void clear() { idx_ = 0; filled_ = 0; }
private:
    std::array<double, kCap> buf_{};
    size_t idx_ = 0;
    size_t filled_ = 0;
};

class ControlsPanel {
public:
    void Render(App& app);
};

}  // namespace uvc
