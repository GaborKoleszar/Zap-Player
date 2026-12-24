#include "vp/motion/math.h"

#include <algorithm>
#include <cstdlib>

namespace vp::motion {

Vec most_common_vector(const Vec* v, size_t n) {
    constexpr int side = 2 * MC_HIST_RANGE + 1;
    std::vector<uint32_t> hist(static_cast<size_t>(side) * side, 0);
    for (size_t i = 0; i < n; ++i) {
        if (std::abs(v[i].x) > MC_HIST_RANGE || std::abs(v[i].y) > MC_HIST_RANGE) continue;
        ++hist[static_cast<size_t>(v[i].y + MC_HIST_RANGE) * side + (v[i].x + MC_HIST_RANGE)];
    }
    uint32_t best = 0;
    size_t at = 0;
    for (size_t i = 0; i < hist.size(); ++i)
        if (hist[i] > best) { best = hist[i]; at = i; }
    if (best == 0) return {};
    return {static_cast<int>(at % side) - MC_HIST_RANGE, static_cast<int>(at / side) - MC_HIST_RANGE};
}

namespace {
// A gap this much longer than usual (or over 250 ms) is a stall or a seek: no interpolation across it.
constexpr int64_t kMaxGapNs = 250'000'000;
constexpr int kGapFactor = 3;
}  // namespace

int Timeline::next_slot() const {
    for (int s = 0; s < kSlots; ++s) {
        bool used = false;
        for (const Entry& e : frames_) used |= e.slot == s;
        if (!used) return s;
    }
    return frames_.front().slot;
}

int64_t Timeline::period_ns() const {
    if (gaps_.empty()) return 0;
    std::vector<int64_t> g = gaps_;
    std::nth_element(g.begin(), g.begin() + g.size() / 2, g.end());
    return g[g.size() / 2];
}

bool Timeline::push(int slot, int64_t target_ns) {
    // Reusing a slot drops the frame that was in it.
    frames_.erase(std::remove_if(frames_.begin(), frames_.end(), [&](const Entry& e) { return e.slot == slot; }),
                  frames_.end());
    bool paired = false;
    if (!frames_.empty()) {
        int64_t gap = target_ns - frames_.back().target;
        int64_t usual = period_ns();
        bool plausible = gap > 0 && gap <= kMaxGapNs && (usual == 0 || gap <= kGapFactor * usual);
        if (gap <= 0 || gap > kMaxGapNs) {
            frames_.clear();  // time went backwards or jumped: a seek, start over
        } else if (plausible) {
            paired = true;
            gaps_.push_back(gap);
            if (gaps_.size() > 16) gaps_.erase(gaps_.begin());
        }
    }
    frames_.push_back({slot, target_ns, paired});
    if (static_cast<int>(frames_.size()) > kSlots) frames_.erase(frames_.begin());
    return paired;
}

void Timeline::clear() { frames_.clear(); }

int Timeline::newest() const { return frames_.empty() ? -1 : frames_.back().slot; }

Timeline::Pick Timeline::pick(int64_t display_ns) const {
    Pick p;
    if (frames_.empty()) return p;
    // The last frame due by display time; before the first frame, the first frame.
    size_t i = 0;
    while (i + 1 < frames_.size() && frames_[i + 1].target <= display_ns) ++i;
    p.a = frames_[i].slot;
    if (i + 1 >= frames_.size() || display_ns < frames_[i].target) return p;  // newest, or not due yet
    const Entry& next = frames_[i + 1];
    if (!next.paired) return p;
    int64_t span = next.target - frames_[i].target;
    int t = static_cast<int>(((display_ns - frames_[i].target) * 256 + span / 2) / span);
    if (t <= 0) return p;
    if (t >= 256) { p.a = next.slot; return p; }
    p.b = next.slot;
    p.t256 = t;
    return p;
}

}  // namespace vp::motion
