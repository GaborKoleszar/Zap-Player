#include "common.h"
#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace mcfi {

void Frame::alloc(int vis_w, int vis_h) {
    w = vis_w; h = vis_h;
    W = (w + kBlock - 1) / kBlock * kBlock;
    H = (h + kBlock - 1) / kBlock * kBlock;
    y.assign((size_t)W * H, 0);
    uv.assign((size_t)W * (H / 2), 128);
}

void Frame::pad() {
    for (int r = 0; r < h; r++) {
        uint8_t* row = &y[(size_t)r * W];
        std::memset(row + w, row[w - 1], W - w);
    }
    for (int r = h; r < H; r++) std::memcpy(&y[(size_t)r * W], &y[(size_t)(h - 1) * W], W);
    int ch = h / 2, cH = H / 2;
    for (int r = 0; r < ch; r++) {
        uint8_t* row = &uv[(size_t)r * W];
        for (int x = w; x < W; x += 2) { row[x] = row[w - 2]; row[x + 1] = row[w - 1]; }
    }
    for (int r = ch; r < cH; r++) std::memcpy(&uv[(size_t)r * W], &uv[(size_t)(ch - 1) * W], W);
}

bool load_nv12(const std::string& path, int w, int h, int max_frames, int skip, std::vector<Frame>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    size_t frame_bytes = (size_t)w * h * 3 / 2;
    _fseeki64(f, (long long)frame_bytes * skip, SEEK_SET);
    std::vector<uint8_t> buf(frame_bytes);
    while ((int)out.size() < max_frames && std::fread(buf.data(), 1, frame_bytes, f) == frame_bytes) {
        Frame fr;
        fr.alloc(w, h);
        for (int r = 0; r < h; r++) std::memcpy(&fr.y[(size_t)r * fr.W], &buf[(size_t)r * w], w);
        for (int r = 0; r < h / 2; r++) std::memcpy(&fr.uv[(size_t)r * fr.W], &buf[(size_t)w * h + (size_t)r * w], w);
        fr.pad();
        out.push_back(std::move(fr));
    }
    std::fclose(f);
    return !out.empty();
}

void append_nv12(const std::string& path, const Frame& fr) {
    FILE* f = std::fopen(path.c_str(), "ab");
    for (int r = 0; r < fr.h; r++) std::fwrite(&fr.y[(size_t)r * fr.W], 1, fr.w, f);
    for (int r = 0; r < fr.h / 2; r++) std::fwrite(&fr.uv[(size_t)r * fr.W], 1, fr.w, f);
    std::fclose(f);
}

static double mse_to_psnr(double mse) { return mse <= 1e-10 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse); }

Psnr psnr(const Frame& a, const Frame& b) {
    double sy = 0, sc = 0;
    for (int r = 0; r < a.h; r++)
        for (int x = 0; x < a.w; x++) { double d = (double)a.y[(size_t)r * a.W + x] - b.y[(size_t)r * b.W + x]; sy += d * d; }
    for (int r = 0; r < a.h / 2; r++)
        for (int x = 0; x < a.w; x++) { double d = (double)a.uv[(size_t)r * a.W + x] - b.uv[(size_t)r * b.W + x]; sc += d * d; }
    double ny = (double)a.w * a.h, nc = (double)a.w * (a.h / 2);
    return {mse_to_psnr(sy / ny), mse_to_psnr((sy + sc) / (ny + nc))};
}

int max_abs_diff(const Frame& a, const Frame& b) {
    int m = 0;
    for (int r = 0; r < a.h; r++)
        for (int x = 0; x < a.w; x++) m = std::max(m, std::abs((int)a.y[(size_t)r * a.W + x] - b.y[(size_t)r * b.W + x]));
    for (int r = 0; r < a.h / 2; r++)
        for (int x = 0; x < a.w; x++) m = std::max(m, std::abs((int)a.uv[(size_t)r * a.W + x] - b.uv[(size_t)r * b.W + x]));
    return m;
}

// ---------------------------------------------------------------- thread pool
ThreadPool::ThreadPool(int threads) {
    for (int i = 1; i < threads; i++) {
        workers_.emplace_back([this] {
            uint64_t seen = 0;
            for (;;) {
                {
                    std::unique_lock lk(m_);
                    cv_.wait(lk, [&] { return quit_ || generation_ != seen; });
                    if (quit_) return;
                    seen = generation_;
                }
                run_items();
            }
        });
    }
}

ThreadPool::~ThreadPool() {
    { std::lock_guard lk(m_); quit_ = true; }
    cv_.notify_all();
    for (auto& t : workers_) t.join();
}

void ThreadPool::run_items() {
    busy_.fetch_add(1);
    for (;;) {
        int i = next_.fetch_add(1);
        if (i >= count_) break;
        (*fn_)(i);
    }
    busy_.fetch_sub(1);
}

void ThreadPool::parallel_for(int count, const std::function<void(int)>& fn) {
    if (workers_.empty() || count <= 1) { for (int i = 0; i < count; i++) fn(i); return; }
    {
        std::lock_guard lk(m_);
        fn_ = &fn; count_ = count; next_.store(0);
        generation_++;
    }
    cv_.notify_all();
    run_items();
    // Wait until every index has been handed out and every worker has left run_items().
    while (next_.load() < count_ || busy_.load() != 0) _mm_pause();
}

double process_cpu_ms() {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    auto t = [](FILETIME f) { return ((uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10000.0; };
    return t(k) + t(u);
}

}  // namespace mcfi
