// Plain C++ version of the GPU interpolation, written for clarity rather than speed. The GPU
// engine must match it bit for bit; the tests compare the two.
#pragma once
#include <cstdint>
#include <vector>

#include "math.h"

namespace vp::motion {

struct Image {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;  // w * h * 4, row after row
    Image() = default;
    Image(int width, int height) : w(width), h(height), rgba(static_cast<size_t>(width) * height * 4, 0) {}
    uint8_t* at(int x, int y) { return &rgba[(static_cast<size_t>(y) * w + x) * 4]; }
    const uint8_t* at(int x, int y) const { return &rgba[(static_cast<size_t>(y) * w + x) * 4]; }
};

// Motion field from frame X to frame Y: X's block b is found in Y at b + v[b].
struct Field {
    std::vector<Vec> v;
    std::vector<uint32_t> cost;  // plain SAD of the chosen vector
};

class ReferenceEngine {
public:
    ReferenceEngine(int w, int h);
    // Adds the next frame. `full` is what is shown (with subtitles); `clean` is the same frame
    // without them, or null when there are none. `paired` false starts a new run (no history).
    void push(const Image& full, const Image* clean, bool paired = true);
    // The picture at phase t (1..255) between the last two frames.
    Image interpolate(int t256) const;
    bool scene_cut() const { return scene_cut_; }
    const Field& forward() const { return fwd_; }
    const Field& backward() const { return bwd_; }

private:
    struct Frame {
        Image full, clean;
        bool overlay = false;
        std::vector<uint8_t> luma, coarse;  // padded size, 1/4 of it
    };
    Field estimate(const Frame& x, const Frame& y, const Field& temporal) const;

    int w_, h_, pw_, ph_, bw_, bh_, cw_, ch_;
    std::vector<Frame> frames_;  // the last two
    Field fwd_, bwd_;
    bool have_fields_ = false;
    bool scene_cut_ = false;
};

}  // namespace vp::motion
