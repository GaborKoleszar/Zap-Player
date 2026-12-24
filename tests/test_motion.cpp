#include <doctest.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include <vp/motion/gpu_engine.h>
#include <vp/motion/math.h>
#include <vp/motion/reference.h>

using namespace vp::motion;
using Microsoft::WRL::ComPtr;

namespace {

constexpr int64_t kMs = 1'000'000;

// Texture that depends only on (x, y), so shifting the origin is an exact translation.
uint8_t texel(int x, int y, int k) {
    uint32_t h = static_cast<uint32_t>(x) * 73856093u ^ static_cast<uint32_t>(y) * 19349663u ^ static_cast<uint32_t>(k) * 83492791u;
    h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
    int smooth = (x * 3 + y * 2 + k * 40) & 255;
    return static_cast<uint8_t>((smooth * 3 + (h & 255)) / 4);
}

// A background seen through a window at (ox, oy), with a square object at (sx, sy) on top.
Image scene(int w, int h, int ox, int oy, int sx, int sy, int size) {
    Image img(w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            bool obj = x >= sx && x < sx + size && y >= sy && y < sy + size;
            uint8_t* p = img.at(x, y);
            for (int k = 0; k < 3; ++k) p[k] = obj ? static_cast<uint8_t>(255 - texel(x - sx, y - sy, k + 5)) : texel(x + ox, y + oy, k);
            p[3] = 255;
        }
    return img;
}

// The same picture with a "subtitle" bar drawn over it.
Image with_subtitle(const Image& src) {
    Image out = src;
    for (int y = src.h - 20; y < src.h - 8; ++y)
        for (int x = 30; x < src.w - 30; ++x) {
            uint8_t* p = out.at(x, y);
            p[0] = p[1] = p[2] = ((x / 3) % 2) ? 250 : 20;
        }
    return out;
}

}  // namespace

TEST_CASE("motion: displacement rounds halves up, including for negative vectors") {
    CHECK(displacement(10, 0) == 0);
    CHECK(displacement(10, 256) == 10);
    CHECK(displacement(-10, 256) == -10);
    CHECK(displacement(3, 128) == 2);    // 1.5 -> 2
    CHECK(displacement(-3, 128) == -1);  // -1.5 -> -1
    CHECK(displacement(7, 64) == 2);     // 1.75 -> 2
    CHECK(displacement(-7, 64) == -2);   // -1.75 -> -2
    // The two halves of the path always add up to the whole vector.
    for (int v = -50; v <= 50; ++v)
        for (int t = 0; t <= 256; t += 7) {
            int d = displacement(v, t);
            CHECK(d + (v - d) == v);
            CHECK(std::abs(d * 256 - v * t) <= 128);
        }
}

TEST_CASE("motion: luma, padding, scene cut") {
    CHECK(luma(0, 0, 0) == 0);
    CHECK(luma(255, 255, 255) == 255);
    CHECK(luma(255, 0, 0) == 77);
    CHECK(luma(0, 255, 0) == 149);
    CHECK(padded(1) == 16);
    CHECK(padded(16) == 16);
    CHECK(padded(1080) == 1088);
    CHECK_FALSE(is_scene_cut(50, 100));
    CHECK(is_scene_cut(51, 100));
}

TEST_CASE("motion: occlusion picks the side that can explain the block") {
    CHECK(choose_mode(1000, 1000) == BlockMode::Both);
    CHECK(choose_mode(2 * 1000 + 1024, 1000) == BlockMode::Both);  // at the threshold: still both
    CHECK(choose_mode(2 * 1000 + 1025, 1000) == BlockMode::AOnly);  // only A has it: being covered
    CHECK(choose_mode(1000, 2 * 1000 + 1025) == BlockMode::BOnly);  // only B has it: being uncovered
    CHECK(fit_to_picture(BlockMode::Both, true, true) == BlockMode::Both);
    CHECK(fit_to_picture(BlockMode::Both, false, true) == BlockMode::BOnly);
    CHECK(fit_to_picture(BlockMode::Both, true, false) == BlockMode::AOnly);
    CHECK(fit_to_picture(BlockMode::Both, false, false) == BlockMode::Both);
    CHECK(fit_to_picture(BlockMode::AOnly, false, true) == BlockMode::AOnly);
}

TEST_CASE("motion: most common vector") {
    CHECK(most_common_vector(nullptr, 0) == Vec{});
    std::vector<Vec> v{{3, 1}, {3, 1}, {-2, 0}, {-2, 0}, {500, 0}, {500, 0}, {500, 0}};
    // (500,0) is out of range; of the two tied, the lower y wins, then the lower x.
    CHECK(most_common_vector(v.data(), v.size()) == Vec{-2, 0});
    v.push_back({3, 1});
    CHECK(most_common_vector(v.data(), v.size()) == Vec{3, 1});
}

TEST_CASE("motion timeline: phase between frames, holding, and runs") {
    Timeline tl;
    CHECK(tl.pick(0).a == -1);
    const int64_t p = 41'708'333;  // 23.976 fps
    int64_t t0 = 1000 * kMs;
    CHECK_FALSE(tl.push(0, t0));  // first frame starts a run
    CHECK(tl.push(1, t0 + p));
    CHECK(tl.push(2, t0 + 2 * p));
    CHECK(tl.period_ns() == p);

    auto pk = tl.pick(t0 - 5 * kMs);  // before the first frame: show it
    CHECK(pk.a == 0);
    CHECK_FALSE(pk.interpolate());
    pk = tl.pick(t0);  // exactly on a frame: that frame, no interpolation
    CHECK(pk.a == 0);
    CHECK_FALSE(pk.interpolate());
    pk = tl.pick(t0 + p / 2);
    CHECK(pk.a == 0);
    CHECK(pk.b == 1);
    CHECK(pk.t256 == 128);
    pk = tl.pick(t0 + p + p / 4);
    CHECK(pk.a == 1);
    CHECK(pk.b == 2);
    CHECK(pk.t256 == 64);
    pk = tl.pick(t0 + p - 1000);  // rounds up to the next frame
    CHECK(pk.a == 1);
    CHECK_FALSE(pk.interpolate());
    pk = tl.pick(t0 + 10 * p);  // past the newest frame (paused, or late): hold it
    CHECK(pk.a == 2);
    CHECK_FALSE(pk.interpolate());

    // Slots: free ones first, then the oldest.
    CHECK(tl.next_slot() == 3);
    CHECK(tl.push(3, t0 + 3 * p));
    CHECK(tl.next_slot() == 0);
    CHECK(tl.push(0, t0 + 4 * p));
    CHECK(tl.pick(t0 + 3 * p + p / 2).b == 0);
    CHECK(tl.pick(t0 + p / 2).a == 1);  // the frame in slot 0 was replaced: earliest left is shown

    // A seek (time goes backwards) starts a new run: nothing to interpolate until the next frame.
    CHECK_FALSE(tl.push(tl.next_slot(), t0));
    CHECK(tl.newest() == 1);
    CHECK_FALSE(tl.pick(t0 + p / 2).interpolate());
    CHECK(tl.push(tl.next_slot(), t0 + p));
    CHECK(tl.pick(t0 + p / 2).interpolate());

    // A long gap keeps the frames but does not blend across it.
    Timeline g;
    g.push(0, t0);
    g.push(1, t0 + p);
    g.push(2, t0 + 2 * p);
    CHECK_FALSE(g.push(3, t0 + 6 * p));  // a stall of four frames
    CHECK_FALSE(g.pick(t0 + 4 * p).interpolate());
    CHECK(g.push(0, t0 + 7 * p));
    CHECK(g.pick(t0 + 6 * p + p / 2).interpolate());

    tl.clear();
    CHECK(tl.newest() == -1);
}

TEST_CASE("motion reference: a pan is rebuilt halfway") {
    const int w = 96, h = 64;
    ReferenceEngine eng(w, h);
    // Steps of whole coarse cells, which the coarse search finds exactly.
    for (int i = 0; i < 3; ++i) eng.push(scene(w, h, 8 * i, -4 * i, -100, -100, 0), nullptr);
    Image mid = eng.interpolate(128);
    Image truth = scene(w, h, 12, -6, -100, -100, 0);
    // Blocks on the border cannot point outside the picture, and overlapped blending reaches half a
    // block into their neighbours, so judge the pixels at least 1.5 blocks from the edge only.
    int wrong = 0;
    for (int y = 24; y < h - 24; ++y)
        for (int x = 24; x < w - 24; ++x)
            for (int k = 0; k < 3; ++k) wrong += mid.at(x, y)[k] != truth.at(x, y)[k];
    CHECK(wrong == 0);
    CHECK_FALSE(eng.scene_cut());
    const int bw = padded(w) / MC_BLOCK;
    for (int by = 1; by < padded(h) / MC_BLOCK - 1; ++by)
        for (int bx = 1; bx < bw - 1; ++bx) CHECK(eng.forward().v[by * bw + bx] == Vec{-8, 4});  // content moves left and down
}

TEST_CASE("motion reference: an object moving its own width per frame is rebuilt halfway") {
    // The fields sit on the grids of A and B. Halfway, the middle of the object is over
    // background in both, so taking the vectors stored at the output block's own index (instead
    // of those of the source blocks it fetches from) cuts the object into blocks.
    const int w = 192, h = 128, size = 48, sy = 32, mx = 64;  // halfway position on the block grid
    ReferenceEngine eng(w, h);
    for (int sx : {mx - 72, mx - 24, mx + 24}) eng.push(scene(w, h, 0, 0, sx, sy, size), nullptr);
    Image mid = eng.interpolate(128);
    Image truth = scene(w, h, 0, 0, mx, sy, size);
    // Pixels whose four nearest blocks are all inside the object.
    int wrong = 0;
    for (int y = sy + MC_BLOCK / 2; y < sy + size - MC_BLOCK / 2; ++y)
        for (int x = mx + MC_BLOCK / 2; x < mx + size - MC_BLOCK / 2; ++x)
            for (int k = 0; k < 3; ++k) wrong += mid.at(x, y)[k] != truth.at(x, y)[k];
    CHECK(wrong == 0);
}

TEST_CASE("motion reference: subtitles are copied, not interpolated; scene cuts cross-fade") {
    const int w = 96, h = 64;
    ReferenceEngine eng(w, h);
    Image a = scene(w, h, 0, 0, 10, 10, 20), b = scene(w, h, 8, 0, 16, 12, 20);
    Image a_sub = with_subtitle(a);
    eng.push(a_sub, &a);
    eng.push(b, nullptr);
    Image mid = eng.interpolate(100);
    for (int y = h - 20; y < h - 8; ++y)
        for (int x = 30; x < w - 30; ++x)
            if (std::memcmp(a_sub.at(x, y), a.at(x, y), 4) != 0) CHECK(std::memcmp(mid.at(x, y), a_sub.at(x, y), 4) == 0);

    ReferenceEngine cut(w, h);
    Image other(w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) { uint8_t* p = other.at(x, y); p[0] = p[1] = p[2] = static_cast<uint8_t>((x * 37 + y * 91) & 255) ; p[3] = 255; }
    cut.push(a, nullptr);
    cut.push(other, nullptr);
    REQUIRE(cut.scene_cut());
    Image fade = cut.interpolate(64);
    const uint8_t* pa = a.at(5, 5);
    const uint8_t* pb = other.at(5, 5);
    CHECK(fade.at(5, 5)[0] == ((pa[0] * 192 + pb[0] * 64 + 128) >> 8));
}

// ------------------------------------------------------------------ GPU engine vs reference
namespace {

void upload(ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, const Image& img) {
    ctx->UpdateSubresource(tex, 0, nullptr, img.rgba.data(), static_cast<UINT>(img.w * 4), 0);
}

Image download(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, int w, int h) {
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> stage;
    dev->CreateTexture2D(&td, nullptr, &stage);
    ctx->CopyResource(stage.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m{};
    ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m);
    Image out(w, h);
    for (int y = 0; y < h; ++y) std::memcpy(out.at(0, y), static_cast<uint8_t*>(m.pData) + y * m.RowPitch, static_cast<size_t>(w) * 4);
    ctx->Unmap(stage.Get(), 0);
    return out;
}

}  // namespace

TEST_CASE("motion GPU engine matches the reference bit for bit") {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        MESSAGE("no Direct3D 11 hardware device: GPU engine not tested");
        return;
    }
    GpuEngine gpu(dev.Get());
    REQUIRE_MESSAGE(gpu.ok(), gpu.error());
    const int w = 200, h = 120;  // not whole blocks, to cover the padding
    gpu.resize(w, h);
    ReferenceEngine ref(w, h);

    // A pan with a fast object, a subtitle on some frames, a run break and a scene cut.
    std::vector<Image> frames;
    for (int i = 0; i < 6; ++i) frames.push_back(scene(w, h, 5 * i, i, 20 + 13 * i, 30 - 3 * i, 40));
    Image cut(w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) { uint8_t* p = cut.at(x, y); for (int k = 0; k < 3; ++k) p[k] = static_cast<uint8_t>(texel(x * 7 + 3, y * 5 + 1, k + 11) * 37); p[3] = 255; }
    frames.push_back(cut);

    Timeline tl;
    int64_t time = 0;
    int prev = -1, compared = 0, mismatched = 0;
    for (size_t i = 0; i < frames.size(); ++i) {
        bool subtitle = i == 2 || i == 3;
        bool paired = i != 4;  // frame 4 starts a new run, as after a seek
        int slot = tl.next_slot();
        time += paired ? 40 * kMs : 1000 * kMs;
        tl.push(slot, time);
        Image full = subtitle ? with_subtitle(frames[i]) : frames[i];
        upload(ctx.Get(), gpu.full(slot), full);
        if (subtitle) upload(ctx.Get(), gpu.clean(slot), frames[i]);
        gpu.add_frame(slot, subtitle, paired ? prev : -1);
        ref.push(full, subtitle ? &frames[i] : nullptr, paired);
        if (paired && prev >= 0) {
            for (int t : {1, 64, 128, 200, 255}) {
                gpu.interpolate(prev, slot, t);
                Image g = download(dev.Get(), ctx.Get(), gpu.output(), w, h);
                Image r = ref.interpolate(t);
                ++compared;
                if (g.rgba != r.rgba) {
                    ++mismatched;
                    size_t first = 0;
                    while (g.rgba[first] == r.rgba[first]) ++first;
                    MESSAGE("frame " << i << " t=" << t << ": first difference at pixel " << first / 4 % w << "," << first / 4 / w);
                }
            }
        }
        prev = slot;
    }
    CHECK(ref.scene_cut());  // the last pair
    CHECK(compared == 25);
    CHECK(mismatched == 0);
}
