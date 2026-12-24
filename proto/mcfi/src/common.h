// Shared pieces of the frame-interpolation prototype: frames, parameters, thread pool, timing.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mcfi {

// ---- Algorithm parameters. The GPU shaders receive the same values as macros. ----
constexpr int kBlock = 16;          // motion block, luma pixels
constexpr int kCoarseDiv = 4;       // coarse level is 1/4 resolution
constexpr int kCoarseRange = 12;    // full search +-12 coarse pixels (= +-48 luma pixels)
constexpr int kCoarseWin = 8;       // coarse match window 8x8 (the block's 4x4 plus a 2-pixel border)
constexpr int kCoarseLambda = 1;    // vector-length penalty per coarse pixel (8x8 SAD)
constexpr int kHistRange = 128;    // global-motion histogram covers +-128 luma pixels
constexpr int kLambda = 4;          // vector-length penalty per luma pixel (16x16 SAD)
constexpr int kOccMul = 2;          // occlusion: one side's cost > kOccMul * other + kOccAdd
constexpr int kOccAdd = 1024;
constexpr int kSceneBlockCost = 256 * 30;  // a block "does not match" above this SAD
// A scene cut is declared when more than half of the forward blocks do not match.

struct MV { int16_t x = 0, y = 0; };

// One NV12 frame, padded to a multiple of 16 in both directions by edge replication.
struct Frame {
    int w = 0, h = 0;   // visible size
    int W = 0, H = 0;   // padded size (multiple of kBlock)
    std::vector<uint8_t> y;   // W x H, stride W
    std::vector<uint8_t> uv;  // W x H/2 bytes (interleaved U,V), stride W
    void alloc(int vis_w, int vis_h);
    void pad();  // replicate the visible edge into the padding
};

// Reads raw NV12 frames written by `ffmpeg -f rawvideo -pix_fmt nv12`.
bool load_nv12(const std::string& path, int w, int h, int max_frames, int skip, std::vector<Frame>& out);
// Writes the visible part of a frame as raw NV12 (for turning into PNGs with ffmpeg).
void append_nv12(const std::string& path, const Frame& f);

// PSNR of the visible area, luma only and all planes weighted 4:1:1 (Y:U:V by sample count).
struct Psnr { double y = 0, yuv = 0; };
Psnr psnr(const Frame& a, const Frame& b);
int max_abs_diff(const Frame& a, const Frame& b);

// Persistent worker pool. parallel_for hands out indices dynamically; the calling thread works too.
class ThreadPool {
public:
    explicit ThreadPool(int threads);
    ~ThreadPool();
    void parallel_for(int count, const std::function<void(int)>& fn);
    int size() const { return (int)workers_.size() + 1; }
private:
    void run_items();
    std::vector<std::thread> workers_;
    std::mutex m_;
    std::condition_variable cv_;
    const std::function<void(int)>* fn_ = nullptr;
    std::atomic<int> next_{0};
    int count_ = 0;
    std::atomic<int> busy_{0};
    uint64_t generation_ = 0;
    bool quit_ = false;
};

inline double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// CPU time (user + kernel) used by this process so far, in milliseconds.
double process_cpu_ms();

}  // namespace mcfi
