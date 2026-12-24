#include "vp/motion/reference.h"

#include <algorithm>
#include <cstdlib>
#include <iterator>

namespace vp::motion {

namespace {
int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
}  // namespace

ReferenceEngine::ReferenceEngine(int w, int h)
    : w_(w), h_(h), pw_(padded(w)), ph_(padded(h)), bw_(pw_ / MC_BLOCK), bh_(ph_ / MC_BLOCK),
      cw_(pw_ / MC_COARSE_DIV), ch_(ph_ / MC_COARSE_DIV) {
    size_t n = static_cast<size_t>(bw_) * bh_;
    fwd_.v.assign(n, {}); fwd_.cost.assign(n, 0);
    bwd_ = fwd_;
}

void ReferenceEngine::push(const Image& full, const Image* clean, bool paired) {
    Frame f;
    f.full = full;
    f.overlay = clean != nullptr;
    f.clean = clean ? *clean : full;
    // Luma of the clean picture over the padded area (edges repeated), then its 1/4 downsample.
    f.luma.resize(static_cast<size_t>(pw_) * ph_);
    for (int y = 0; y < ph_; ++y)
        for (int x = 0; x < pw_; ++x) {
            const uint8_t* p = f.clean.at(std::min(x, w_ - 1), std::min(y, h_ - 1));
            f.luma[static_cast<size_t>(y) * pw_ + x] = static_cast<uint8_t>(luma(p[0], p[1], p[2]));
        }
    f.coarse.resize(static_cast<size_t>(cw_) * ch_);
    for (int y = 0; y < ch_; ++y)
        for (int x = 0; x < cw_; ++x) {
            int s = 0;
            for (int j = 0; j < 4; ++j)
                for (int i = 0; i < 4; ++i) s += f.luma[static_cast<size_t>(y * 4 + j) * pw_ + x * 4 + i];
            f.coarse[static_cast<size_t>(y) * cw_ + x] = static_cast<uint8_t>((s + 8) >> 4);
        }

    if (!paired) {
        frames_.clear();
        have_fields_ = false;
    }
    frames_.push_back(std::move(f));
    if (frames_.size() > 2) frames_.erase(frames_.begin());
    if (frames_.size() < 2) return;

    // Temporal candidates come from the previous pair's fields when there was one.
    Field none;
    none.v.assign(fwd_.v.size(), {});
    none.cost.assign(fwd_.v.size(), 0);
    Field f_new = estimate(frames_[0], frames_[1], have_fields_ ? fwd_ : none);
    Field b_new = estimate(frames_[1], frames_[0], have_fields_ ? bwd_ : none);
    fwd_ = std::move(f_new);
    bwd_ = std::move(b_new);
    have_fields_ = true;
    int unmatched = 0;
    for (uint32_t c : fwd_.cost) unmatched += c > MC_SCENE_BLOCK_COST;
    scene_cut_ = is_scene_cut(unmatched, bw_ * bh_);
}

Field ReferenceEngine::estimate(const Frame& X, const Frame& Y, const Field& T) const {
    const int n = bw_ * bh_;
    std::vector<Vec> coarse(n);
    // Coarse full search with an 8x8 window around each block's 4x4 coarse footprint.
    for (int by = 0; by < bh_; ++by)
        for (int bx = 0; bx < bw_; ++bx) {
            int x0 = clampi(bx * 4 - 2, 0, cw_ - MC_COARSE_WIN), y0 = clampi(by * 4 - 2, 0, ch_ - MC_COARSE_WIN);
            uint32_t best = 0xFFFFFFFFu;
            for (int dy = -MC_COARSE_RANGE; dy <= MC_COARSE_RANGE; ++dy)
                for (int dx = -MC_COARSE_RANGE; dx <= MC_COARSE_RANGE; ++dx) {
                    int xx = x0 + dx, yy = y0 + dy;
                    if (xx < 0 || yy < 0 || xx > cw_ - MC_COARSE_WIN || yy > ch_ - MC_COARSE_WIN) continue;
                    uint32_t s = 0;
                    for (int j = 0; j < MC_COARSE_WIN; ++j)
                        for (int i = 0; i < MC_COARSE_WIN; ++i)
                            s += std::abs(X.coarse[static_cast<size_t>(y0 + j) * cw_ + x0 + i] -
                                          Y.coarse[static_cast<size_t>(yy + j) * cw_ + xx + i]);
                    uint32_t cost = s + MC_COARSE_LAMBDA * (std::abs(dx) + std::abs(dy));
                    uint32_t idx = (dy + MC_COARSE_RANGE) * (2 * MC_COARSE_RANGE + 1) + (dx + MC_COARSE_RANGE);
                    best = std::min(best, cost << 10 | idx);
                }
            int idx = static_cast<int>(best & 1023), side = 2 * MC_COARSE_RANGE + 1;
            coarse[by * bw_ + bx] = {(idx % side - MC_COARSE_RANGE) * MC_COARSE_DIV, (idx / side - MC_COARSE_RANGE) * MC_COARSE_DIV};
        }
    const Vec gc = most_common_vector(coarse.data(), coarse.size());
    const Vec gt = most_common_vector(T.v.data(), T.v.size());

    auto valid = [&](int x0, int y0, Vec v) {
        int x = x0 + v.x, y = y0 + v.y;
        return x >= 0 && y >= 0 && x <= pw_ - MC_BLOCK && y <= ph_ - MC_BLOCK;
    };
    auto sad = [&](int x0, int y0, Vec v) {
        uint32_t s = 0;
        for (int j = 0; j < MC_BLOCK; ++j)
            for (int i = 0; i < MC_BLOCK; ++i)
                s += std::abs(X.luma[static_cast<size_t>(y0 + j) * pw_ + x0 + i] -
                              Y.luma[static_cast<size_t>(y0 + v.y + j) * pw_ + x0 + v.x + i]);
        return s;
    };
    // Candidates in order, then one +-1 round around the winner; strict improvement only.
    auto search = [&](int x0, int y0, const std::vector<Vec>& cand, uint32_t* sad_out) {
        Vec best{};
        uint32_t best_cost = 0xFFFFFFFFu, best_sad = 0;
        auto test = [&](Vec v) {
            if (!valid(x0, y0, v)) return;
            uint32_t s = sad(x0, y0, v);
            uint32_t c = s + MC_LAMBDA * (std::abs(v.x) + std::abs(v.y));
            if (c < best_cost) { best_cost = c; best = v; best_sad = s; }
        };
        for (Vec v : cand) test(v);
        Vec c0 = best;
        static const int off[8][2] = {{-1, -1}, {0, -1}, {1, -1}, {-1, 0}, {1, 0}, {-1, 1}, {0, 1}, {1, 1}};
        for (auto& o : off) test({c0.x + o[0], c0.y + o[1]});
        *sad_out = best_sad;
        return best;
    };

    std::vector<Vec> p1(n);
    for (int by = 0; by < bh_; ++by)
        for (int bx = 0; bx < bw_; ++bx) {
            int b = by * bw_ + bx;
            std::vector<Vec> cand{{0, 0}, T.v[b], coarse[b]};
            if (bx + 1 < bw_) cand.push_back(T.v[b + 1]);
            if (by + 1 < bh_) cand.push_back(T.v[b + bw_]);
            if (bx > 0) cand.push_back(coarse[b - 1]);
            if (bx + 1 < bw_) cand.push_back(coarse[b + 1]);
            if (by > 0) cand.push_back(coarse[b - bw_]);
            if (by + 1 < bh_) cand.push_back(coarse[b + bw_]);
            cand.push_back(gc);
            cand.push_back(gt);
            uint32_t s;
            p1[b] = search(bx * MC_BLOCK, by * MC_BLOCK, cand, &s);
        }
    Field out;
    out.v.resize(n);
    out.cost.resize(n);
    for (int by = 0; by < bh_; ++by)
        for (int bx = 0; bx < bw_; ++bx) {
            int b = by * bw_ + bx;
            std::vector<Vec> cand{p1[b]};
            if (bx > 0) cand.push_back(p1[b - 1]);
            if (bx + 1 < bw_) cand.push_back(p1[b + 1]);
            if (by > 0) cand.push_back(p1[b - bw_]);
            if (by + 1 < bh_) cand.push_back(p1[b + bw_]);
            out.v[b] = search(bx * MC_BLOCK, by * MC_BLOCK, cand, &out.cost[b]);
        }
    return out;
}

Image ReferenceEngine::interpolate(int t) const {
    const Frame& A = frames_.front();
    const Frame& B = frames_.back();
    Image out(w_, h_);
    auto put = [&](int x, int y, const uint8_t* c) {
        uint8_t* o = out.at(x, y);
        o[0] = c[0]; o[1] = c[1]; o[2] = c[2]; o[3] = 255;
    };
    auto overlay_at = [&](int x, int y) {
        if (!A.overlay) return false;
        const uint8_t* f = A.full.at(x, y);
        const uint8_t* c = A.clean.at(x, y);
        return f[0] != c[0] || f[1] != c[1] || f[2] != c[2] || f[3] != c[3];
    };
    auto lum = [&](const Frame& f, int x, int y) {
        return static_cast<int>(f.luma[static_cast<size_t>(clampi(y, 0, ph_ - 1)) * pw_ + clampi(x, 0, pw_ - 1)]);
    };
    auto col = [&](const Frame& f, int x, int y) { return f.clean.at(clampi(x, 0, w_ - 1), clampi(y, 0, h_ - 1)); };

    if (scene_cut_) {
        for (int y = 0; y < h_; ++y)
            for (int x = 0; x < w_; ++x) {
                if (overlay_at(x, y)) { put(x, y, A.full.at(x, y)); continue; }
                const uint8_t* a = col(A, x, y);
                const uint8_t* b = col(B, x, y);
                uint8_t c[3];
                for (int k = 0; k < 3; ++k) c[k] = static_cast<uint8_t>((a[k] * (256 - t) + b[k] * t + 128) >> 8);
                put(x, y, c);
            }
        return out;
    }

    auto inside = [&](int x, int y) { return x >= 0 && y >= 0 && x <= pw_ - MC_BLOCK && y <= ph_ - MC_BLOCK; };
    // Block of the motion grid that contains pixel (x, y), clamped to the padded picture.
    auto blk = [&](int x, int y) { return clampi(y, 0, ph_ - 1) / MC_BLOCK * bw_ + clampi(x, 0, pw_ - 1) / MC_BLOCK; };

    // Vector and mode of each block of the picture being made. The fields live on the grids of A
    // (forward) and B (backward), not on this one, so a block also tries the vectors of the source
    // blocks it would fetch from and of its neighbours, keeps the one whose two fetches agree best,
    // and judges occlusion by the match costs of the source blocks that vector fetches from.
    struct Pick { Vec v; BlockMode mode; };
    std::vector<Pick> picks(static_cast<size_t>(bw_) * bh_);
    for (int by = 0; by < bh_; ++by)
        for (int bx = 0; bx < bw_; ++bx) {
            int b = by * bw_ + bx, x0 = bx * MC_BLOCK, y0 = by * MC_BLOCK;
            int cx = x0 + MC_BLOCK / 2, cy = y0 + MC_BLOCK / 2;
            auto from_a = [&](Vec u) { return fwd_.v[blk(cx - displacement(u.x, t), cy - displacement(u.y, t))]; };
            auto from_b = [&](Vec u) { return -bwd_.v[blk(cx + u.x - displacement(u.x, t), cy + u.y - displacement(u.y, t))]; };
            Vec u0 = fwd_.v[b], u1 = -bwd_.v[b];
            // Own vectors, those of the source blocks they fetch from, then the neighbours' (for blocks
            // whose own source blocks hold neither side's motion).
            const int nl = blk(cx - MC_BLOCK, cy), nr = blk(cx + MC_BLOCK, cy), nu = blk(cx, cy - MC_BLOCK), nd = blk(cx, cy + MC_BLOCK);
            const Vec cand[] = {u0, u1, from_a(u0), from_b(u0), from_a(u1), from_b(u1),
                                fwd_.v[nl], -bwd_.v[nl], fwd_.v[nr], -bwd_.v[nr],
                                fwd_.v[nu], -bwd_.v[nu], fwd_.v[nd], -bwd_.v[nd]};
            auto bilateral = [&](Vec v) {
                int dx = displacement(v.x, t), dy = displacement(v.y, t);
                uint32_t s = 0;
                for (int j = 0; j < MC_BLOCK; ++j)
                    for (int i = 0; i < MC_BLOCK; ++i)
                        s += std::abs(lum(A, x0 + i - dx, y0 + j - dy) - lum(B, x0 + i + v.x - dx, y0 + j + v.y - dy));
                return s;
            };
            Vec v = cand[0];
            uint32_t best = bilateral(v);
            for (size_t k = 1; k < std::size(cand); ++k)
                if (uint32_t s = bilateral(cand[k]); s < best) { best = s; v = cand[k]; }
            int dx = displacement(v.x, t), dy = displacement(v.y, t);
            uint32_t cf = fwd_.cost[blk(cx - dx, cy - dy)], cb = bwd_.cost[blk(cx + v.x - dx, cy + v.y - dy)];
            BlockMode mode = fit_to_picture(choose_mode(cf, cb), inside(x0 - dx, y0 - dy), inside(x0 + v.x - dx, y0 + v.y - dy));
            picks[b] = {v, mode};
        }

    // Overlapped blocks: every pixel blends the predictions of the four nearest block centres,
    // bilinearly, so neighbouring blocks with different vectors or modes meet without a seam.
    static_assert(MC_BLOCK == 16, "the weights below assume 16-pixel blocks (32 half pixels)");
    auto predict = [&](const Pick& p, int x, int y, int k) {
        int dx = displacement(p.v.x, t), dy = displacement(p.v.y, t);
        int a = col(A, x - dx, y - dy)[k], c = col(B, x + p.v.x - dx, y + p.v.y - dy)[k];
        return p.mode == BlockMode::Both ? (a + c + 1) >> 1 : p.mode == BlockMode::AOnly ? a : c;
    };
    for (int y = 0; y < h_; ++y)
        for (int x = 0; x < w_; ++x) {
            if (overlay_at(x, y)) { put(x, y, A.full.at(x, y)); continue; }
            // Position in half pixels relative to the first block centre (arithmetic shifts, as on the GPU).
            int gx = x * 2 + 1 - MC_BLOCK, gy = y * 2 + 1 - MC_BLOCK;
            int bx0 = gx >> 5, by0 = gy >> 5, wx = gx & 31, wy = gy & 31;
            int lx = clampi(bx0, 0, bw_ - 1), hx = clampi(bx0 + 1, 0, bw_ - 1);
            int ly = clampi(by0, 0, bh_ - 1), hy = clampi(by0 + 1, 0, bh_ - 1);
            const Pick& p00 = picks[ly * bw_ + lx];
            const Pick& p01 = picks[ly * bw_ + hx];
            const Pick& p10 = picks[hy * bw_ + lx];
            const Pick& p11 = picks[hy * bw_ + hx];
            uint8_t r[3];
            for (int k = 0; k < 3; ++k) {
                int s = predict(p00, x, y, k) * (32 - wx) * (32 - wy) + predict(p01, x, y, k) * wx * (32 - wy) +
                        predict(p10, x, y, k) * (32 - wx) * wy + predict(p11, x, y, k) * wx * wy;
                r[k] = static_cast<uint8_t>((s + 512) >> 10);
            }
            put(x, y, r);
        }
    return out;
}

}  // namespace vp::motion
