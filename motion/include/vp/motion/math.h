// The arithmetic both interpolation engines share, kept free of graphics code so it can be tested.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "params.h"

namespace vp::motion {

struct Vec {
    int x = 0, y = 0;
    friend bool operator==(Vec a, Vec b) { return a.x == b.x && a.y == b.y; }
    friend Vec operator-(Vec v) { return {-v.x, -v.y}; }
};

// Part of a motion vector covered by phase t (0..256 = A..B): round(v * t / 256), halves rounded
// up (towards +infinity), computed as (v * t + 128) >> 8 with an arithmetic shift.
constexpr int displacement(int v, int t256) { return (v * t256 + 128) >> 8; }

// Luma of an 8-bit RGB pixel, BT.601 weights in 1/256 steps: used only for motion search.
constexpr int luma(int r, int g, int b) { return (77 * r + 150 * g + 29 * b + 128) >> 8; }

// Frame size rounded up to whole blocks.
constexpr int padded(int size) { return (size + MC_BLOCK - 1) / MC_BLOCK * MC_BLOCK; }

enum class BlockMode { Both, AOnly, BOnly };

// Forward cost: the A block's best match in B. Backward cost: the B block's best match in A.
// Content that only A can explain is being covered (take it from A), content that only B can
// explain is being uncovered (take it from B); otherwise blend both.
constexpr BlockMode choose_mode(uint32_t forward_cost, uint32_t backward_cost) {
    if (forward_cost > MC_OCC_MUL * backward_cost + MC_OCC_ADD) return BlockMode::AOnly;
    if (backward_cost > MC_OCC_MUL * forward_cost + MC_OCC_ADD) return BlockMode::BOnly;
    return BlockMode::Both;
}

// A one-sided fetch that would leave the picture falls back to the side that stays inside.
constexpr BlockMode fit_to_picture(BlockMode mode, bool a_inside, bool b_inside) {
    if (mode != BlockMode::Both) return mode;
    if (!a_inside && b_inside) return BlockMode::BOnly;
    if (a_inside && !b_inside) return BlockMode::AOnly;
    return mode;
}

constexpr bool is_scene_cut(int unmatched_blocks, int total_blocks) { return unmatched_blocks * 2 > total_blocks; }

// Most frequent vector within +-MC_HIST_RANGE; ties go to the lowest (y, then x); (0,0) if none.
Vec most_common_vector(const Vec* v, size_t n);

// Which frames to show at a given time. Frames arrive with the time mpv wants them on screen
// (they arrive about one frame early, so the next frame is normally already here).
class Timeline {
public:
    static constexpr int kSlots = 4;

    struct Pick {
        int a = -1, b = -1;  // slots; b == -1 when only a is shown
        int t256 = 0;        // phase between a and b, 1..255 when interpolating
        bool interpolate() const { return b >= 0; }
        friend bool operator==(const Pick& x, const Pick& y) { return x.a == y.a && x.b == y.b && x.t256 == y.t256; }
    };

    // Slot the next frame should be written to: a free one, else the oldest. With four slots and
    // display trailing arrival by about a frame, the oldest is never one being shown.
    int next_slot() const;
    // Adds a frame. Returns true when it continues the previous one (so the pair can be
    // interpolated), false when it starts a new run: first frame, a seek, or a long gap.
    bool push(int slot, int64_t target_ns);
    void clear();
    // Most recent frame in the current run, or -1.
    int newest() const;
    Pick pick(int64_t display_ns) const;
    // Median spacing of recent frames (0 until there are two).
    int64_t period_ns() const;

private:
    struct Entry { int slot; int64_t target; bool paired; };  // paired: follows the previous entry
    std::vector<Entry> frames_;  // oldest first, at most kSlots
    std::vector<int64_t> gaps_;  // recent spacings
};

}  // namespace vp::motion
