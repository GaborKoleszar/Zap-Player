// Probe for the Zap integration:
//  1. start mpv on a window (wid), then switch vo to libmpv (D3D11 render API) mid-playback and back;
//  2. how far ahead of their target time frames arrive with BLOCK_FOR_TARGET_TIME = 0;
//  3. whether rendering a frame, setting sub-visibility=no and rendering again gives a sub-free copy.
#include <windows.h>
#include <d3d11.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

#pragma comment(lib, "d3d11.lib")

struct d3d11_init { void* device; };
struct d3d11_fbo { void* tex; };

static std::atomic<int> g_updates{0};
static HANDLE g_event;

static void pump(int ms) {
    DWORD end = GetTickCount() + ms;
    while ((int)(end - GetTickCount()) > 0) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
        Sleep(5);
    }
}

static void drain(mpv_handle* mpv) {
    for (;;) {
        mpv_event* e = mpv_wait_event(mpv, 0);
        if (e->event_id == MPV_EVENT_NONE) break;
        if (e->event_id == MPV_EVENT_LOG_MESSAGE) {
            auto* l = (mpv_event_log_message*)e->data;
            std::printf("  [mpv %s] %s", l->prefix, l->text);
        }
    }
}

int main(int argc, char** argv) {
    const char* file = argc > 1 ? argv[1] : "bench/media/sample.mkv";
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"probe2";
    RegisterClassW(&wc);
    HWND w = CreateWindowW(L"probe2", L"probe", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 960, 540, nullptr, nullptr, wc.hInstance, nullptr);

    mpv_handle* mpv = mpv_create();
    int64_t wid = (int64_t)(intptr_t)w;
    mpv_set_option(mpv, "wid", MPV_FORMAT_INT64, &wid);
    mpv_set_option_string(mpv, "hwdec", "auto-safe");
    mpv_set_option_string(mpv, "gpu-api", "d3d11");
    mpv_set_option_string(mpv, "config", "no");
    mpv_set_option_string(mpv, "keep-open", "yes");
    mpv_set_option_string(mpv, "osc", "no");
    mpv_initialize(mpv);
    mpv_request_log_messages(mpv, "warn");
    const char* cmd[] = {"loadfile", file, nullptr};
    mpv_command(mpv, cmd);
    pump(700);
    drain(mpv);
    char* vo = mpv_get_property_string(mpv, "current-vo");
    std::printf("1. started on wid, current-vo=%s\n", vo ? vo : "(none)"); mpv_free(vo);

    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    d3d11_init ip{dev};
    mpv_render_param cp[] = {{MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_D3D11}, {MPV_RENDER_PARAM_D3D11_INIT_PARAMS, &ip}, {MPV_RENDER_PARAM_INVALID, nullptr}};
    mpv_render_context* rc = nullptr;
    int err = mpv_render_context_create(&rc, mpv, cp);
    mpv_render_context_set_update_callback(rc, [](void*) { g_updates++; SetEvent(g_event); }, nullptr);
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    int r = mpv_set_property_string(mpv, "vo", "libmpv");
    std::printf("   render ctx create %d, set vo=libmpv -> %d\n", err, r);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 960; td.Height = 540; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *texC, *texV, *stage;
    dev->CreateTexture2D(&td, nullptr, &texC);
    dev->CreateTexture2D(&td, nullptr, &texV);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &stage);
    auto readback = [&](ID3D11Texture2D* t, std::vector<uint8_t>& out) {
        ctx->CopyResource(stage, t);
        D3D11_MAPPED_SUBRESOURCE m; ctx->Map(stage, 0, D3D11_MAP_READ, 0, &m);
        out.resize(960 * 540 * 4);
        for (int y = 0; y < 540; y++) std::memcpy(&out[y * 960 * 4], (uint8_t*)m.pData + y * m.RowPitch, 960 * 4);
        ctx->Unmap(stage, 0);
    };
    int block0 = 0;
    auto render = [&](ID3D11Texture2D* t) {
        d3d11_fbo fbo{t};
        mpv_render_param rp[] = {{MPV_RENDER_PARAM_D3D11_FBO, &fbo}, {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block0}, {MPV_RENDER_PARAM_INVALID, nullptr}};
        return mpv_render_context_render(rc, rp);
    };

    // 2. frame timing
    int frames = 0, redraws = 0;
    double lead_sum = 0, lead_min = 1e9, lead_max = -1e9;
    int64_t last_target = 0; std::vector<double> gaps;
    DWORD end = GetTickCount() + 1500;
    while ((int)(end - GetTickCount()) > 0) {
        WaitForSingleObject(g_event, 20);
        drain(mpv);
        uint64_t f = mpv_render_context_update(rc);
        if (!(f & MPV_RENDER_UPDATE_FRAME)) continue;
        mpv_render_frame_info fi{};
        mpv_render_param ip2[] = {{MPV_RENDER_PARAM_NEXT_FRAME_INFO, &fi}, {MPV_RENDER_PARAM_INVALID, nullptr}};
        int gi = mpv_render_context_get_info(rc, ip2[0]);
        int64_t now = mpv_get_time_ns(mpv);
        render(texC);
        if (gi >= 0 && (fi.flags & MPV_RENDER_FRAME_INFO_PRESENT) && !(fi.flags & MPV_RENDER_FRAME_INFO_REDRAW) && fi.target_time) {
            double lead = (fi.target_time - now) / 1e6;
            lead_sum += lead; lead_min = std::min(lead_min, lead); lead_max = std::max(lead_max, lead); frames++;
            if (last_target) gaps.push_back((fi.target_time - last_target) / 1e6);
            last_target = fi.target_time;
        } else redraws++;
    }
    std::printf("2. libmpv frames: %d new, %d other; target - arrival: avg %.2f ms, min %.2f, max %.2f; first gaps:", frames, redraws,
                frames ? lead_sum / frames : 0, lead_min, lead_max);
    for (size_t i = 0; i < gaps.size() && i < 8; i++) std::printf(" %.1f", gaps[i]);
    std::printf("\n");

    // 3. subtitle-free copy (sample.mkv has an embedded subtitle from 0.5 s to 4 s)
    const char* seek[] = {"seek", "1.5", "absolute+exact", nullptr};
    mpv_set_property_string(mpv, "pause", "yes");
    mpv_command(mpv, seek);
    end = GetTickCount() + 600;
    while ((int)(end - GetTickCount()) > 0) {
        WaitForSingleObject(g_event, 20); drain(mpv);
        if (mpv_render_context_update(rc) & MPV_RENDER_UPDATE_FRAME) render(texC);
    }
    int before = g_updates;
    render(texC);
    mpv_set_property_string(mpv, "sub-visibility", "no");
    render(texV);
    std::vector<uint8_t> c, v;
    readback(texC, c); readback(texV, v);
    size_t diff = 0;
    for (size_t i = 0; i < c.size(); i++) diff += c[i] != v[i];
    int after = g_updates;
    mpv_set_property_string(mpv, "sub-visibility", "yes");
    std::vector<uint8_t> c2; render(texV); readback(texV, c2);
    size_t diff2 = 0;
    for (size_t i = 0; i < c.size(); i++) diff2 += c[i] != c2[i];
    std::printf("3. subs on vs off (same frame): %zu bytes differ; back on vs first: %zu differ; update callbacks during toggle: %d\n",
                diff, diff2, after - before);

    // 4. does a client-API command draw OSD text? (Zap sends "cycle mute" and "seek" this way)
    {
        mpv_set_property_string(mpv, "sub-visibility", "no");
        Sleep(100); while (mpv_render_context_update(rc) & MPV_RENDER_UPDATE_FRAME) render(texC);
        render(texC); std::vector<uint8_t> a, b; readback(texC, a);
        const char* mute[] = {"cycle", "mute", nullptr};
        mpv_command(mpv, mute);
        Sleep(150); render(texC); readback(texC, b);
        size_t d = 0; for (size_t i = 0; i < a.size(); i++) d += a[i] != b[i];
        std::printf("4. cycle mute via client API changes %zu bytes of the picture (OSD message)\n", d);
        mpv_command(mpv, mute);
        mpv_set_property_string(mpv, "sub-visibility", "yes");
    }
    // 1b. switch back to wid rendering
    mpv_set_property_string(mpv, "pause", "no");
    r = mpv_set_property_string(mpv, "vo", "");
    mpv_render_context_free(rc);
    pump(800);
    drain(mpv);
    vo = mpv_get_property_string(mpv, "current-vo");
    double pos = 0; mpv_get_property(mpv, "time-pos", MPV_FORMAT_DOUBLE, &pos);
    std::printf("1b. set vo=\"\" -> %d, current-vo=%s, time-pos %.2f\n", r, vo ? vo : "(none)", pos); mpv_free(vo);
    // and once more to libmpv, to make sure repeated toggles work
    rc = nullptr;
    err = mpv_render_context_create(&rc, mpv, cp);
    r = mpv_set_property_string(mpv, "vo", "libmpv");
    int got = 0;
    end = GetTickCount() + 600;
    while ((int)(end - GetTickCount()) > 0) {
        WaitForSingleObject(g_event, 20); drain(mpv);
        if (mpv_render_context_update(rc) & MPV_RENDER_UPDATE_FRAME) { render(texC); got++; }
    }
    std::printf("1c. second switch to libmpv: create %d, vo %d, frames rendered in 0.6 s: %d\n", err, r, got);
    mpv_set_property_string(mpv, "vo", "gpu-next");
    mpv_render_context_free(rc);
    mpv_terminate_destroy(mpv);
    return 0;
}
