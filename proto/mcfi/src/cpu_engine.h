// Engine A: CPU, SSE2/AVX2, block rows spread over a thread pool. Works on NV12 in system memory.
#pragma once
#include "common.h"
#include <memory>

namespace mcfi {

struct Field {
    int bw = 0, bh = 0;
    std::vector<MV> v;
    std::vector<uint32_t> cost;  // plain SAD of the chosen vector
    void alloc(int w, int h) { bw = w; bh = h; v.assign((size_t)w * h, MV{}); cost.assign((size_t)w * h, 0); }
};

class CpuEngine {
public:
    CpuEngine(int W, int H, int threads, bool avx2);
    // The new frame becomes B, the old B becomes A; estimates both fields when A exists.
    void push_frame(const Frame* f);
    // Writes the frame at phase t/256 between A and B into out (padded size W x H).
    void interpolate(int t256, Frame& out);
    bool scene_cut() const { return scene_cut_; }
    const Field& forward() const { return fwd_; }
    const Field& backward() const { return bwd_; }
    int threads() const { return pool_.size(); }

private:
    void downsample(const Frame& f, std::vector<uint8_t>& c);
    void estimate(const Frame& X, const Frame& Y, const std::vector<uint8_t>& Xc, const std::vector<uint8_t>& Yc,
                  const Field& temporal, Field& out);
    int W_, H_, bw_, bh_, cw_, ch_;
    bool avx2_;
    ThreadPool pool_;
    const Frame* A_ = nullptr;
    const Frame* B_ = nullptr;
    std::vector<uint8_t> coarseA_, coarseB_;
    std::vector<MV> coarse_vec_, p1_;
    Field fwd_, bwd_, prev_fwd_, prev_bwd_;
    bool scene_cut_ = false;
};

}  // namespace mcfi
