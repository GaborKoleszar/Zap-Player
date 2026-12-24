#include "cpu_engine.h"
#include <immintrin.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace mcfi {

namespace {

inline int iabs(int v) { return v < 0 ? -v : v; }

// ---- SAD kernels ----
inline uint32_t sad16_sse2(const uint8_t* a, int as, const uint8_t* b, int bs) {
    __m128i acc = _mm_setzero_si128();
    for (int r = 0; r < 16; r++) {
        acc = _mm_add_epi64(acc, _mm_sad_epu8(_mm_loadu_si128((const __m128i*)(a + (size_t)r * as)),
                                              _mm_loadu_si128((const __m128i*)(b + (size_t)r * bs))));
    }
    return (uint32_t)(_mm_cvtsi128_si32(acc) + _mm_extract_epi16(acc, 4));
}

inline uint32_t sad16_avx2(const uint8_t* a, int as, const uint8_t* b, int bs) {
    __m256i acc = _mm256_setzero_si256();
    for (int r = 0; r < 16; r += 2) {
        __m256i va = _mm256_loadu2_m128i((const __m128i*)(a + (size_t)(r + 1) * as), (const __m128i*)(a + (size_t)r * as));
        __m256i vb = _mm256_loadu2_m128i((const __m128i*)(b + (size_t)(r + 1) * bs), (const __m128i*)(b + (size_t)r * bs));
        acc = _mm256_add_epi64(acc, _mm256_sad_epu8(va, vb));
    }
    __m128i s = _mm_add_epi64(_mm256_castsi256_si128(acc), _mm256_extracti128_si256(acc, 1));
    return (uint32_t)(_mm_cvtsi128_si32(s) + _mm_extract_epi16(s, 4));
}

inline __m128i load4x4(const uint8_t* p, int stride) {
    int r0, r1, r2, r3;
    std::memcpy(&r0, p, 4); std::memcpy(&r1, p + stride, 4);
    std::memcpy(&r2, p + 2 * stride, 4); std::memcpy(&r3, p + 3 * stride, 4);
    return _mm_setr_epi32(r0, r1, r2, r3);
}

// Two 8-byte rows in one register.
inline __m128i load8x2(const uint8_t* p, int stride) {
    return _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i*)p), _mm_loadl_epi64((const __m128i*)(p + stride)));
}

// SAD of a 16x16 luma block at A(ax,ay) against B(bx,by), edge-clamped.
uint32_t sad16_clamped(const Frame& A, int ax, int ay, const Frame& B, int bx, int by) {
    uint32_t s = 0;
    for (int j = 0; j < 16; j++) {
        const uint8_t* ra = &A.y[(size_t)std::clamp(ay + j, 0, A.H - 1) * A.W];
        const uint8_t* rb = &B.y[(size_t)std::clamp(by + j, 0, B.H - 1) * B.W];
        for (int i = 0; i < 16; i++) s += iabs((int)ra[std::clamp(ax + i, 0, A.W - 1)] - rb[std::clamp(bx + i, 0, B.W - 1)]);
    }
    return s;
}

enum Mode { BI = 0, A_ONLY = 1, B_ONLY = 2 };

// Most frequent vector within +-kHistRange (ties: lowest bin index); (0,0) if none.
MV mode_vector(const MV* v, size_t n) {
    constexpr int side = 2 * kHistRange + 1;
    std::vector<uint32_t> hist((size_t)side * side, 0);
    for (size_t i = 0; i < n; i++) {
        if (iabs(v[i].x) > kHistRange || iabs(v[i].y) > kHistRange) continue;
        hist[(size_t)(v[i].y + kHistRange) * side + (v[i].x + kHistRange)]++;
    }
    uint32_t best = 0; size_t bi = 0;
    for (size_t i = 0; i < hist.size(); i++) if (hist[i] > best) { best = hist[i]; bi = i; }
    if (!best) return MV{};
    return MV{(int16_t)((int)(bi % side) - kHistRange), (int16_t)((int)(bi / side) - kHistRange)};
}

}  // namespace

CpuEngine::CpuEngine(int W, int H, int threads, bool avx2)
    : W_(W), H_(H), bw_(W / kBlock), bh_(H / kBlock), cw_(W / kCoarseDiv), ch_(H / kCoarseDiv), avx2_(avx2), pool_(threads) {
    coarseA_.resize((size_t)cw_ * ch_);
    coarseB_.resize((size_t)cw_ * ch_);
    coarse_vec_.resize((size_t)bw_ * bh_);
    p1_.resize((size_t)bw_ * bh_);
    fwd_.alloc(bw_, bh_); bwd_.alloc(bw_, bh_); prev_fwd_.alloc(bw_, bh_); prev_bwd_.alloc(bw_, bh_);
}

void CpuEngine::downsample(const Frame& f, std::vector<uint8_t>& c) {
    // One task per 4 coarse rows (= one block row).
    pool_.parallel_for(ch_ / 4, [&](int task) {
        std::vector<uint16_t> acc(W_);
        for (int cy = task * 4; cy < task * 4 + 4; cy++) {
            std::fill(acc.begin(), acc.end(), (uint16_t)0);
            for (int j = 0; j < 4; j++) {
                const uint8_t* row = &f.y[(size_t)(cy * 4 + j) * W_];
                for (int x = 0; x < W_; x++) acc[x] = (uint16_t)(acc[x] + row[x]);
            }
            uint8_t* out = &c[(size_t)cy * cw_];
            for (int cx = 0; cx < cw_; cx++)
                out[cx] = (uint8_t)((acc[cx * 4] + acc[cx * 4 + 1] + acc[cx * 4 + 2] + acc[cx * 4 + 3] + 8) >> 4);
        }
    });
}

// Field from X (blocks) to Y (search area): X(p) ~ Y(p + v).
void CpuEngine::estimate(const Frame& X, const Frame& Y, const std::vector<uint8_t>& Xc, const std::vector<uint8_t>& Yc,
                         const Field& T, Field& out) {
    const int bw = bw_, bh = bh_, W = W_, H = H_, cw = cw_, ch = ch_;
    auto sad16 = avx2_ ? sad16_avx2 : sad16_sse2;

    // Coarse level: full search with an 8x8 window around each block's 4x4 coarse footprint
    // (the window is shifted inwards at the picture edges).
    pool_.parallel_for(bh, [&](int by) {
        for (int bx = 0; bx < bw; bx++) {
            int x0 = std::clamp(bx * 4 - 2, 0, cw - kCoarseWin), y0 = std::clamp(by * 4 - 2, 0, ch - kCoarseWin);
            __m128i xr[4];
            for (int j = 0; j < 4; j++) xr[j] = load8x2(&Xc[(size_t)(y0 + 2 * j) * cw + x0], cw);
            uint32_t best = 0xFFFFFFFFu;
            for (int dy = -kCoarseRange; dy <= kCoarseRange; dy++) {
                int yy = y0 + dy;
                if (yy < 0 || yy > ch - kCoarseWin) continue;
                for (int dx = -kCoarseRange; dx <= kCoarseRange; dx++) {
                    int xx = x0 + dx;
                    if (xx < 0 || xx > cw - kCoarseWin) continue;
                    const uint8_t* p = &Yc[(size_t)yy * cw + xx];
                    __m128i s = _mm_sad_epu8(xr[0], load8x2(p, cw));
                    s = _mm_add_epi64(s, _mm_sad_epu8(xr[1], load8x2(p + 2 * (size_t)cw, cw)));
                    s = _mm_add_epi64(s, _mm_sad_epu8(xr[2], load8x2(p + 4 * (size_t)cw, cw)));
                    s = _mm_add_epi64(s, _mm_sad_epu8(xr[3], load8x2(p + 6 * (size_t)cw, cw)));
                    uint32_t sad = (uint32_t)(_mm_cvtsi128_si32(s) + _mm_extract_epi16(s, 4));
                    uint32_t cost = sad + kCoarseLambda * (iabs(dx) + iabs(dy));
                    uint32_t idx = (uint32_t)((dy + kCoarseRange) * (2 * kCoarseRange + 1) + (dx + kCoarseRange));
                    uint32_t key = cost << 10 | idx;
                    if (key < best) best = key;
                }
            }
            int idx = (int)(best & 1023), n = 2 * kCoarseRange + 1;
            coarse_vec_[(size_t)by * bw + bx] = MV{(int16_t)((idx % n - kCoarseRange) * kCoarseDiv), (int16_t)((idx / n - kCoarseRange) * kCoarseDiv)};
        }
    });

    const MV gc = mode_vector(coarse_vec_.data(), coarse_vec_.size());
    const MV gt = mode_vector(T.v.data(), T.v.size());

    auto valid = [&](int x0, int y0, MV v) {
        int x = x0 + v.x, y = y0 + v.y;
        return x >= 0 && y >= 0 && x <= W - kBlock && y <= H - kBlock;
    };
    // Evaluates the candidates in order, then one +-1 refinement round around the winner.
    auto search = [&](int x0, int y0, const MV* cand, int n, uint32_t* sad_out) {
        const uint8_t* xb = &X.y[(size_t)y0 * W + x0];
        MV best{}; uint32_t best_cost = 0xFFFFFFFFu, best_sad = 0;
        auto test = [&](MV v) {
            if (!valid(x0, y0, v)) return;
            uint32_t s = sad16(xb, W, &Y.y[(size_t)(y0 + v.y) * W + x0 + v.x], W);
            uint32_t c = s + kLambda * (iabs(v.x) + iabs(v.y));
            if (c < best_cost) { best_cost = c; best = v; best_sad = s; }
        };
        for (int i = 0; i < n; i++) test(cand[i]);
        MV c0 = best;
        static const int8_t off[8][2] = {{-1, -1}, {0, -1}, {1, -1}, {-1, 0}, {1, 0}, {-1, 1}, {0, 1}, {1, 1}};
        for (auto& o : off) test(MV{(int16_t)(c0.x + o[0]), (int16_t)(c0.y + o[1])});
        *sad_out = best_sad;
        return best;
    };

    // Pass 1: zero, temporal, coarse, temporal right/below, coarse of the 4 neighbours,
    // most common coarse vector, most common vector of the previous field.
    pool_.parallel_for(bh, [&](int by) {
        for (int bx = 0; bx < bw; bx++) {
            size_t b = (size_t)by * bw + bx;
            MV cand[11]; int n = 0;
            cand[n++] = MV{};
            cand[n++] = T.v[b];
            cand[n++] = coarse_vec_[b];
            if (bx + 1 < bw) cand[n++] = T.v[b + 1];
            if (by + 1 < bh) cand[n++] = T.v[b + bw];
            if (bx > 0) cand[n++] = coarse_vec_[b - 1];
            if (bx + 1 < bw) cand[n++] = coarse_vec_[b + 1];
            if (by > 0) cand[n++] = coarse_vec_[b - bw];
            if (by + 1 < bh) cand[n++] = coarse_vec_[b + bw];
            cand[n++] = gc;
            cand[n++] = gt;
            uint32_t s;
            p1_[b] = search(bx * kBlock, by * kBlock, cand, n, &s);
        }
    });
    // Pass 2: own and 4-neighbour pass-1 vectors.
    pool_.parallel_for(bh, [&](int by) {
        for (int bx = 0; bx < bw; bx++) {
            size_t b = (size_t)by * bw + bx;
            MV cand[5]; int n = 0;
            cand[n++] = p1_[b];
            if (bx > 0) cand[n++] = p1_[b - 1];
            if (bx + 1 < bw) cand[n++] = p1_[b + 1];
            if (by > 0) cand[n++] = p1_[b - bw];
            if (by + 1 < bh) cand[n++] = p1_[b + bw];
            uint32_t s;
            out.v[b] = search(bx * kBlock, by * kBlock, cand, n, &s);
            out.cost[b] = s;
        }
    });
}

void CpuEngine::push_frame(const Frame* f) {
    A_ = B_;
    B_ = f;
    std::swap(coarseA_, coarseB_);
    downsample(*B_, coarseB_);
    if (!A_) return;
    std::swap(prev_fwd_, fwd_);
    std::swap(prev_bwd_, bwd_);
    estimate(*A_, *B_, coarseA_, coarseB_, prev_fwd_, fwd_);
    estimate(*B_, *A_, coarseB_, coarseA_, prev_bwd_, bwd_);
    int bad = 0;
    for (uint32_t c : fwd_.cost) bad += c > (uint32_t)kSceneBlockCost;
    scene_cut_ = bad * 2 > bw_ * bh_;
}

void CpuEngine::interpolate(int t, Frame& out) {
    const Frame& A = *A_;
    const Frame& B = *B_;
    const int W = W_, H = H_, CW = W_ / 2, CH = H_ / 2, bw = bw_;
    auto sad16 = avx2_ ? sad16_avx2 : sad16_sse2;

    if (scene_cut_) {
        // Plain cross-fade, no motion.
        const __m128i wa = _mm_set1_epi16((short)(256 - t)), wb = _mm_set1_epi16((short)t), rnd = _mm_set1_epi16(128);
        auto blend_rows = [&](const uint8_t* pa, const uint8_t* pb, uint8_t* po, size_t n) {
            const __m128i z = _mm_setzero_si128();
            for (size_t i = 0; i < n; i += 16) {
                __m128i a = _mm_loadu_si128((const __m128i*)(pa + i)), b = _mm_loadu_si128((const __m128i*)(pb + i));
                __m128i lo = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(a, z), wa),
                                                                        _mm_mullo_epi16(_mm_unpacklo_epi8(b, z), wb)), rnd), 8);
                __m128i hi = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(a, z), wa),
                                                                        _mm_mullo_epi16(_mm_unpackhi_epi8(b, z), wb)), rnd), 8);
                _mm_storeu_si128((__m128i*)(po + i), _mm_packus_epi16(lo, hi));
            }
        };
        pool_.parallel_for(bh_, [&](int by) {
            size_t yo = (size_t)by * kBlock * W, yn = (size_t)kBlock * W;
            blend_rows(&A.y[yo], &B.y[yo], &out.y[yo], yn);
            size_t co = (size_t)by * (kBlock / 2) * W, cn = (size_t)(kBlock / 2) * W;
            blend_rows(&A.uv[co], &B.uv[co], &out.uv[co], cn);
        });
        return;
    }

    pool_.parallel_for(bh_, [&](int by) {
        for (int bx = 0; bx < bw; bx++) {
            size_t b = (size_t)by * bw + bx;
            const int x0 = bx * kBlock, y0 = by * kBlock;
            const MV vf = fwd_.v[b];
            const MV vr{(int16_t)-bwd_.v[b].x, (int16_t)-bwd_.v[b].y};
            const uint32_t cf = fwd_.cost[b], cb = bwd_.cost[b];

            auto disp = [&](MV v, int& ax, int& ay, int& bxp, int& byp) {
                int dx = (v.x * t + 128) >> 8, dy = (v.y * t + 128) >> 8;
                ax = x0 - dx; ay = y0 - dy; bxp = x0 + v.x - dx; byp = y0 + v.y - dy;
            };
            auto inside = [&](int x, int y) { return x >= 0 && y >= 0 && x <= W - kBlock && y <= H - kBlock; };
            auto bilateral = [&](MV v) {
                int ax, ay, bxp, byp;
                disp(v, ax, ay, bxp, byp);
                if (inside(ax, ay) && inside(bxp, byp))
                    return sad16(&A.y[(size_t)ay * W + ax], W, &B.y[(size_t)byp * W + bxp], W);
                return sad16_clamped(A, ax, ay, B, bxp, byp);
            };

            int mode; MV v;
            if (cf > (uint32_t)kOccMul * cb + kOccAdd) { mode = A_ONLY; v = vf; }       // A's content gets covered
            else if (cb > (uint32_t)kOccMul * cf + kOccAdd) { mode = B_ONLY; v = vr; }  // B's content is uncovered
            else { mode = BI; v = bilateral(vr) < bilateral(vf) ? vr : vf; }

            int ax, ay, bxp, byp;
            disp(v, ax, ay, bxp, byp);
            bool inA = inside(ax, ay), inB = inside(bxp, byp);
            if (mode == BI) {
                if (!inA && inB) mode = B_ONLY;
                else if (inA && !inB) mode = A_ONLY;
            }

            // Luma.
            uint8_t* o = &out.y[(size_t)y0 * W + x0];
            if (inA && inB) {
                const uint8_t* pa = &A.y[(size_t)ay * W + ax];
                const uint8_t* pb = &B.y[(size_t)byp * W + bxp];
                for (int j = 0; j < 16; j++) {
                    __m128i a = _mm_loadu_si128((const __m128i*)(pa + (size_t)j * W));
                    __m128i c = _mm_loadu_si128((const __m128i*)(pb + (size_t)j * W));
                    __m128i r = mode == BI ? _mm_avg_epu8(a, c) : mode == A_ONLY ? a : c;
                    _mm_storeu_si128((__m128i*)(o + (size_t)j * W), r);
                }
            } else {
                for (int j = 0; j < 16; j++)
                    for (int i = 0; i < 16; i++) {
                        int a = A.y[(size_t)std::clamp(ay + j, 0, H - 1) * W + std::clamp(ax + i, 0, W - 1)];
                        int c = B.y[(size_t)std::clamp(byp + j, 0, H - 1) * W + std::clamp(bxp + i, 0, W - 1)];
                        o[(size_t)j * W + i] = (uint8_t)(mode == BI ? (a + c + 1) >> 1 : mode == A_ONLY ? a : c);
                    }
            }

            // Chroma: 8x8 UV pairs, displacement halved (floor).
            int dx = (v.x * t + 128) >> 8, dy = (v.y * t + 128) >> 8;
            int cx0 = x0 / 2, cy0 = y0 / 2;
            int cax = cx0 - (dx >> 1), cay = cy0 - (dy >> 1);
            int cbx = cx0 + ((v.x - dx) >> 1), cby = cy0 + ((v.y - dy) >> 1);
            uint8_t* oc = &out.uv[(size_t)cy0 * W + cx0 * 2];
            bool cin = cax >= 0 && cay >= 0 && cax <= CW - 8 && cay <= CH - 8 && cbx >= 0 && cby >= 0 && cbx <= CW - 8 && cby <= CH - 8;
            if (cin) {
                const uint8_t* pa = &A.uv[(size_t)cay * W + cax * 2];
                const uint8_t* pb = &B.uv[(size_t)cby * W + cbx * 2];
                for (int j = 0; j < 8; j++) {
                    __m128i a = _mm_loadu_si128((const __m128i*)(pa + (size_t)j * W));
                    __m128i c = _mm_loadu_si128((const __m128i*)(pb + (size_t)j * W));
                    __m128i r = mode == BI ? _mm_avg_epu8(a, c) : mode == A_ONLY ? a : c;
                    _mm_storeu_si128((__m128i*)(oc + (size_t)j * W), r);
                }
            } else {
                for (int j = 0; j < 8; j++)
                    for (int i = 0; i < 8; i++) {
                        size_t ra = (size_t)std::clamp(cay + j, 0, CH - 1) * W + std::clamp(cax + i, 0, CW - 1) * 2;
                        size_t rb = (size_t)std::clamp(cby + j, 0, CH - 1) * W + std::clamp(cbx + i, 0, CW - 1) * 2;
                        for (int k = 0; k < 2; k++) {
                            int a = A.uv[ra + k], c = B.uv[rb + k];
                            oc[(size_t)j * W + i * 2 + k] = (uint8_t)(mode == BI ? (a + c + 1) >> 1 : mode == A_ONLY ? a : c);
                        }
                    }
            }
        }
    });
}

}  // namespace mcfi
