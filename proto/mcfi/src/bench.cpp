// Harness for the two interpolation engines.
//   mcfi_bench verify  <nv12> <w> <h> <frames>                 CPU vs GPU output, bit for bit
//   mcfi_bench quality <nv12> <w> <h> <frames> <still.nv12> <still_pair>
//        drops every other frame, interpolates it back at t=0.5, reports PSNR against the real frame
//   mcfi_bench speed   <nv12> <w> <h> <frames> <src_fps> <dst_fps> <threads> [seconds]
//        one simulated second (or more) of src_fps -> dst_fps conversion on each engine plus the
//        transfer costs the CPU engine pays when frames live on the GPU
#include "common.h"
#include "cpu_engine.h"
#include "gpu_engine.h"
#include <immintrin.h>
#include <intrin.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <map>

using namespace mcfi;

static bool has_avx2() {
    if (std::getenv("MCFI_NOAVX2")) return false;
    int r[4];
    __cpuidex(r, 7, 0);
    return (r[1] & (1 << 5)) != 0;
}

static void blend_frame(const Frame& a, const Frame& b, Frame& o) {
    for (size_t i = 0; i < a.y.size(); i++) o.y[i] = (uint8_t)((a.y[i] + b.y[i] + 1) >> 1);
    for (size_t i = 0; i < a.uv.size(); i++) o.uv[i] = (uint8_t)((a.uv[i] + b.uv[i] + 1) >> 1);
}

// ------------------------------------------------------------------ verify
static int cmd_verify(std::vector<Frame>& frames) {
    int W = frames[0].W, H = frames[0].H;
    CpuEngine cpu(W, H, 16, has_avx2());
    CpuEngine cpu_sse(W, H, 1, false);
    GpuEngine gpu(W, H);
    std::vector<GpuFrame> g(frames.size());
    for (size_t i = 0; i < frames.size(); i++) { gpu.create_frame(g[i]); gpu.upload(frames[i], g[i]); }
    GpuFrame gout; gpu.create_frame(gout);
    Frame oc = frames[0], os = frames[0], og = frames[0];
    int worst = 0, worst_sse = 0;
    for (size_t i = 0; i < frames.size(); i++) {
        cpu.push_frame(&frames[i]); cpu_sse.push_frame(&frames[i]); gpu.push_frame(&g[i]);
        if (i == 0) continue;
        for (int t : {1, 64, 103, 128, 200, 255}) {
            cpu.interpolate(t, oc); cpu_sse.interpolate(t, os); gpu.interpolate(t, gout); gpu.download(gout, og);
            int d = max_abs_diff(oc, og), d2 = max_abs_diff(oc, os);
            worst = std::max(worst, d); worst_sse = std::max(worst_sse, d2);
            if (d) std::printf("pair %zu t=%d: CPU vs GPU max diff %d\n", i, t, d);
        }
    }
    std::printf("verify: CPU(AVX2, 16 threads) vs GPU max abs diff %d; vs CPU(SSE2, 1 thread) %d; scene cut on last pair: %d\n",
                worst, worst_sse, (int)cpu.scene_cut());
    return worst || worst_sse ? 1 : 0;
}

// ------------------------------------------------------------------ quality
static int cmd_quality(std::vector<Frame>& frames, const std::string& still, int still_pair) {
    int W = frames[0].W, H = frames[0].H;
    CpuEngine cpu(W, H, 16, has_avx2());
    GpuEngine gpu(W, H);
    GpuFrame ga, gb, gout;
    gpu.create_frame(ga); gpu.create_frame(gb); gpu.create_frame(gout);
    Frame oc = frames[0], og = frames[0], ob = frames[0];
    double s_rep = 0, s_bl = 0, s_mc = 0, y_rep = 0, y_bl = 0, y_mc = 0, worst_mc = 99;
    int n = 0, maxdiff = 0, cuts = 0;
    GpuFrame* gcur = &ga; GpuFrame* gnext = &gb;
    for (size_t i = 0; i < frames.size(); i += 2) {
        gpu.upload(frames[i], *gcur);
        cpu.push_frame(&frames[i]); gpu.push_frame(gcur);
        std::swap(gcur, gnext);
        if (i == 0) continue;
        const Frame& A = frames[i - 2]; const Frame& truth = frames[i - 1]; const Frame& B = frames[i];
        cpu.interpolate(128, oc);
        gpu.interpolate(128, gout); gpu.download(gout, og);
        blend_frame(A, B, ob);
        maxdiff = std::max(maxdiff, max_abs_diff(oc, og));
        cuts += cpu.scene_cut();
        Psnr pr = psnr(A, truth), pb = psnr(ob, truth), pm = psnr(oc, truth);
        s_rep += pr.yuv; s_bl += pb.yuv; s_mc += pm.yuv; y_rep += pr.y; y_bl += pb.y; y_mc += pm.y; n++;
        worst_mc = std::min(worst_mc, pm.y);
        if (std::getenv("MCFI_VERBOSE")) std::printf("  pair %d (frame %zu): Y repeat %.2f blend %.2f mcfi %.2f\n", n, i - 1, pr.y, pb.y, pm.y);
        if (std::getenv("MCFI_FIELD") && n == still_pair) {
            const Field& f = cpu.forward();
            std::vector<std::pair<int, int>> hist;
            std::map<std::pair<int, int>, int> h;
            int good = 0;
            for (size_t b = 0; b < f.v.size(); b++) { h[{f.v[b].x, f.v[b].y}]++; good += f.cost[b] < 256 * 4; }
            std::vector<std::pair<int, std::pair<int, int>>> top;
            for (auto& [k, c] : h) top.push_back({c, k});
            std::sort(top.rbegin(), top.rend());
            std::printf("  field: %zu blocks, %d with SAD < 4/px; top vectors:", f.v.size(), good);
            for (size_t i = 0; i < std::min<size_t>(8, top.size()); i++) std::printf(" (%d,%d)x%d", top[i].second.first, top[i].second.second, top[i].first);
            std::printf("\n");
        }
        if (!still.empty() && n == still_pair) {
            append_nv12(still, truth); append_nv12(still, ob); append_nv12(still, oc); append_nv12(still, A);
            std::printf("still pair %d: truth / blend / mcfi / repeat written (Y PSNR blend %.2f, mcfi %.2f)\n", n, pb.y, pm.y);
        }
    }
    std::printf("quality over %d held-out frames (Y PSNR / YUV PSNR):\n", n);
    std::printf("  repeat   %6.2f / %6.2f\n", y_rep / n, s_rep / n);
    std::printf("  blend    %6.2f / %6.2f\n", y_bl / n, s_bl / n);
    std::printf("  mcfi     %6.2f / %6.2f   (worst frame Y %.2f)\n", y_mc / n, s_mc / n, worst_mc);
    std::printf("  CPU vs GPU max abs diff %d, scene cuts detected %d\n", maxdiff, cuts);
    std::printf("CSV,quality,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d\n", n, y_rep / n, y_bl / n, y_mc / n, s_rep / n, s_bl / n, s_mc / n, maxdiff);
    return 0;
}

// ------------------------------------------------------------------ speed
struct Schedule { int src_frames; std::vector<std::pair<int, int>> outs; };  // (pair index, t) with t in 1..255

static Schedule make_schedule(double src_fps, double dst_fps, double seconds) {
    Schedule s;
    s.src_frames = (int)(src_fps * seconds + 0.5);
    int n_out = (int)(dst_fps * seconds + 0.5);
    for (int k = 0; k < n_out; k++) {
        double p = k * src_fps / dst_fps;
        int i = (int)p;
        int t = (int)((p - i) * 256 + 0.5);
        if (t >= 256) { i++; t = 0; }
        s.outs.push_back({i, t});
    }
    return s;
}

static int cmd_speed(std::vector<Frame>& frames, double src_fps, double dst_fps, int threads, double seconds) {
    int W = frames[0].W, H = frames[0].H, w = frames[0].w, h = frames[0].h;
    Schedule sch = make_schedule(src_fps, dst_fps, seconds);
    int interp_count = 0;
    for (auto& o : sch.outs) interp_count += o.second != 0;
    std::printf("%dx%d %.0f->%.0f fps, %.0f s: %d source frames, %zu output frames, %d interpolated\n", w, h, src_fps, dst_fps,
                seconds, sch.src_frames, sch.outs.size(), interp_count);
    auto src = [&](int i) -> Frame& { return frames[i % frames.size()]; };
    Frame out = frames[0];

    // ---- CPU engine, compute only.
    double cpu_me = 0, cpu_interp = 0, cpu_cpu_ms = 0, cpu_wall = 0;
    {
        CpuEngine cpu(W, H, threads, has_avx2());
        cpu.push_frame(&src(0)); cpu.push_frame(&src(1)); cpu.interpolate(100, out);  // warm-up
        CpuEngine eng(W, H, threads, has_avx2());
        double c0 = process_cpu_ms(), w0 = now_ms();
        size_t oi = 0;
        for (int i = 0; i < sch.src_frames; i++) {
            double t0 = now_ms();
            eng.push_frame(&src(i));
            cpu_me += now_ms() - t0;
            if (i == 0) continue;
            for (; oi < sch.outs.size() && sch.outs[oi].first < i; oi++) {
                if (sch.outs[oi].second == 0) continue;
                double t1 = now_ms();
                eng.interpolate(sch.outs[oi].second, out);
                cpu_interp += now_ms() - t1;
            }
        }
        cpu_wall = now_ms() - w0;
        cpu_cpu_ms = process_cpu_ms() - c0;
    }

    // ---- GPU engine: per-call GPU time (timestamps) and an unsynchronised throughput run.
    GpuEngine gpu(W, H);
    int ring = std::min((int)frames.size(), 32);
    std::vector<GpuFrame> g(ring);
    for (int i = 0; i < ring; i++) { gpu.create_frame(g[i]); gpu.upload(frames[i], g[i]); }
    GpuFrame gout; gpu.create_frame(gout);
    gpu.push_frame(&g[0]); gpu.push_frame(&g[1]); gpu.interpolate(100, gout); gpu.finish();
    // GPU time per operation from timestamp queries, read back only at the end so the GPU stays busy
    // (and clocked up) the whole time.
    double gpu_me = 0, gpu_interp = 0;
    {
        auto* dev = gpu.device(); auto* ctx = gpu.context();
        std::vector<ComPtr<ID3D11Query>> qs((size_t)2 * (sch.src_frames + interp_count) + 2);
        D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP};
        for (auto& q : qs) dev->CreateQuery(&qd, &q);
        ComPtr<ID3D11Query> dj; qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT; dev->CreateQuery(&qd, &dj);
        std::vector<int> kind;  // 0 = ME, 1 = interpolation, per query pair
        size_t k = 0, oi = 0;
        ctx->Begin(dj.Get());
        for (int i = 0; i < sch.src_frames; i++) {
            ctx->End(qs[k++].Get()); gpu.push_frame(&g[i % ring]); ctx->End(qs[k++].Get()); kind.push_back(0);
            if (i == 0) continue;
            for (; oi < sch.outs.size() && sch.outs[oi].first < i; oi++) {
                if (sch.outs[oi].second == 0) continue;
                ctx->End(qs[k++].Get()); gpu.interpolate(sch.outs[oi].second, gout); ctx->End(qs[k++].Get()); kind.push_back(1);
            }
        }
        ctx->End(dj.Get());
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
        while (ctx->GetData(dj.Get(), &d, sizeof d, 0) != S_OK) {}
        for (size_t j = 0; j < kind.size(); j++) {
            UINT64 a = 0, b = 0;
            while (ctx->GetData(qs[2 * j].Get(), &a, sizeof a, 0) != S_OK) {}
            while (ctx->GetData(qs[2 * j + 1].Get(), &b, sizeof b, 0) != S_OK) {}
            double ms = (double)(b - a) * 1000.0 / (double)d.Frequency;
            (kind[j] ? gpu_interp : gpu_me) += ms;
        }
        if (d.Disjoint) std::printf("warning: timestamps disjoint\n");
    }
    double gpu_wall = 0, gpu_cpu_ms = 0;
    {
        double c0 = process_cpu_ms(), w0 = now_ms();
        size_t oi = 0;
        for (int i = 0; i < sch.src_frames; i++) {
            gpu.push_frame(&g[i % ring]);
            if (i == 0) continue;
            for (; oi < sch.outs.size() && sch.outs[oi].first < i; oi++)
                if (sch.outs[oi].second) gpu.interpolate(sch.outs[oi].second, gout);
        }
        gpu.finish();
        gpu_wall = now_ms() - w0;
        gpu_cpu_ms = process_cpu_ms() - c0;
    }

    // ---- Transfers the CPU engine needs when frames are on the GPU.
    // NV12 planes (best case; the render API does not hand these out) and BGRA (what mpv_render_context_render produces).
    auto* dev = gpu.device(); auto* ctx = gpu.context();
    auto measure_transfer = [&](DXGI_FORMAT fmt, int tw, int th, int bpp, double& rb_ms, double& up_ms) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = tw; td.Height = th; td.MipLevels = 1; td.ArraySize = 1; td.Format = fmt; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> gtex, stage, dyn;
        dev->CreateTexture2D(&td, nullptr, &gtex);
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateTexture2D(&td, nullptr, &stage);
        td.Usage = D3D11_USAGE_DYNAMIC; td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        dev->CreateTexture2D(&td, nullptr, &dyn);
        std::vector<uint8_t> sys((size_t)tw * th * bpp, 77);
        const int reps = 20;
        // readback: copy to staging, wait, map, copy out
        double t0 = now_ms();
        for (int r = 0; r < reps; r++) {
            ctx->CopyResource(stage.Get(), gtex.Get());
            D3D11_MAPPED_SUBRESOURCE m;
            ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m);
            for (int y = 0; y < th; y++) std::memcpy(&sys[(size_t)y * tw * bpp], (uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)tw * bpp);
            ctx->Unmap(stage.Get(), 0);
        }
        rb_ms = (now_ms() - t0) / reps;
        // upload: map a dynamic texture (renamed by the driver), copy in, copy to the default texture used
        // for presentation; one wait at the end so the timer-tick granularity of a wait is not counted per frame
        gpu.finish();
        t0 = now_ms();
        for (int r = 0; r < reps; r++) {
            D3D11_MAPPED_SUBRESOURCE m;
            ctx->Map(dyn.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
            for (int y = 0; y < th; y++) std::memcpy((uint8_t*)m.pData + (size_t)y * m.RowPitch, &sys[(size_t)y * tw * bpp], (size_t)tw * bpp);
            ctx->Unmap(dyn.Get(), 0);
            ctx->CopyResource(gtex.Get(), dyn.Get());
        }
        gpu.finish();
        up_ms = (now_ms() - t0) / reps;
    };
    double rb_y, up_y, rb_uv, up_uv, rb_bgra, up_bgra;
    measure_transfer(DXGI_FORMAT_R8_UINT, W, H, 1, rb_y, up_y);
    measure_transfer(DXGI_FORMAT_R8G8_UINT, W / 2, H / 2, 2, rb_uv, up_uv);
    measure_transfer(DXGI_FORMAT_B8G8R8A8_UNORM, w, h, 4, rb_bgra, up_bgra);
    double rb_nv12 = rb_y + rb_uv, up_nv12 = up_y + up_uv;

    int nsrc = sch.src_frames, nout = (int)sch.outs.size();
    double me_per_src_cpu = cpu_me / (nsrc), interp_cpu = cpu_interp / std::max(1, interp_count);
    double me_per_src_gpu = gpu_me / (nsrc), interp_gpu = gpu_interp / std::max(1, interp_count);
    // per second of video
    double cpu_compute_s = (cpu_me + cpu_interp) / seconds;
    double xfer_nv12_s = (rb_nv12 * nsrc + up_nv12 * nout) / seconds;
    double xfer_bgra_s = (rb_bgra * nsrc + up_bgra * nout) / seconds;
    double gpu_compute_s = (gpu_me + gpu_interp) / seconds;
    int logical = (int)std::thread::hardware_concurrency();
    std::printf("CPU engine (%d threads): ME %.2f ms/source frame, interpolation %.2f ms/output; wall %.0f ms per video second "
                "(%.0f%% of real time); CPU time %.0f ms/s = %.1f%% of %d logical CPUs\n",
                threads, me_per_src_cpu, interp_cpu, cpu_compute_s, cpu_compute_s / 10, cpu_cpu_ms / seconds,
                cpu_cpu_ms / seconds / 10 / logical, logical);
    std::printf("  transfers per video second: NV12 %.0f ms (readback %.2f + upload %.2f ms/frame), BGRA %.0f ms (readback %.2f + upload %.2f ms/frame)\n",
                xfer_nv12_s, rb_nv12, up_nv12, xfer_bgra_s, rb_bgra, up_bgra);
    std::printf("GPU engine: ME %.3f ms/source frame, interpolation %.3f ms/output (GPU time); %.0f ms GPU per video second = %.1f%% GPU; "
                "unsynced wall %.0f ms, CPU time %.0f ms/s\n",
                me_per_src_gpu, interp_gpu, gpu_compute_s, gpu_compute_s / 10, gpu_wall / seconds, gpu_cpu_ms / seconds);
    std::printf("CSV,speed,%d,%d,%.0f,%.0f,%d,%d,%d,%.3f,%.3f,%.1f,%.1f,%.3f,%.3f,%.3f,%.3f,%.1f,%.1f,%.4f,%.4f,%.1f,%.1f,%.1f\n", w, h,
                src_fps, dst_fps, threads, nsrc, interp_count, me_per_src_cpu, interp_cpu, cpu_compute_s, cpu_cpu_ms / seconds,
                rb_nv12, up_nv12, rb_bgra, up_bgra, xfer_nv12_s, xfer_bgra_s, me_per_src_gpu, interp_gpu, gpu_compute_s,
                gpu_wall / seconds, gpu_cpu_ms / seconds);
    (void)cpu_wall;
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 6) { std::fprintf(stderr, "usage: see the comment at the top of bench.cpp\n"); return 2; }
    std::string cmd = argv[1];
    int w = std::atoi(argv[3]), h = std::atoi(argv[4]), n = std::atoi(argv[5]);
    std::vector<Frame> frames;
    if (!load_nv12(argv[2], w, h, n, 0, frames)) { std::fprintf(stderr, "cannot read %s\n", argv[2]); return 1; }
    std::printf("loaded %zu frames %dx%d (padded %dx%d), AVX2 %s\n", frames.size(), w, h, frames[0].W, frames[0].H, has_avx2() ? "yes" : "no");
    if (cmd == "verify") return cmd_verify(frames);
    if (cmd == "quality") return cmd_quality(frames, argc > 6 ? argv[6] : "", argc > 7 ? std::atoi(argv[7]) : 5);
    if (cmd == "speed")
        return cmd_speed(frames, std::atof(argv[6]), std::atof(argv[7]), std::atoi(argv[8]), argc > 9 ? std::atof(argv[9]) : 1.0);
    return 2;
}
