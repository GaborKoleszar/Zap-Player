#include "motion_presenter.h"

#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <mpv/client.h>
#include <mpv/render.h>

#include <vp/motion/gpu_engine.h>

namespace win {
namespace {

using Microsoft::WRL::ComPtr;
using vp::motion::GpuEngine;
using vp::motion::Timeline;

// mpv's render_d3d11.h is not part of the libmpv package; these match its two structs.
struct D3D11InitParams { void* device; };  // mpv_d3d11_init_params
struct D3D11Fbo { void* tex; };            // mpv_d3d11_fbo

constexpr wchar_t kWindowClass[] = L"ZapMotionVideo";
// Turning subtitles off and on again for the subtitle-free copy makes mpv redraw; redraws that
// arrive this soon afterwards are taken to be those.
constexpr int64_t kOwnRedrawNs = 200'000'000;
constexpr DWORD kSwapChainFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

int64_t refresh_period_ns() {
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.qpcRefreshPeriod > 0)
        return static_cast<int64_t>(static_cast<double>(ti.qpcRefreshPeriod) * 1e9 / static_cast<double>(freq.QuadPart));
    return 16'666'667;
}

// Diagnostics: set VP_MOTION_LOG to a file path to get setup results and a line of counters
// every few seconds.
FILE* open_log() {
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"VP_MOTION_LOG", path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return nullptr;
    return _wfopen(path, L"a");
}

bool device_lost(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

// Everything that lives on the presenter thread.
class Loop {
public:
    Loop(HWND hwnd, HWND notify, LPARAM id, mpv_handle* mpv, HANDLE quit, HANDLE update,
         const std::atomic<bool>& subtitles, std::atomic<bool>& prime)
        : hwnd_(hwnd), notify_(notify), id_(id), mpv_(mpv), quit_(quit), update_(update), subtitles_(subtitles),
          prime_(prime), log_(open_log()) {}

    ~Loop() {
        // The render context goes first: it still uses the device.
        if (rc_) mpv_render_context_free(rc_);
        if (waitable_) CloseHandle(waitable_);  // the swap chain leaves closing it to its user
        if (log_) std::fclose(log_);
    }

    bool setup() {
        LARGE_INTEGER t0, t1, f;
        QueryPerformanceCounter(&t0);
        // Video support: mpv decodes into this device (d3d11va) and renders from it.
        const UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2, D3D11_SDK_VERSION,
                                       &dev_, nullptr, &ctx_);
        if (hr == E_INVALIDARG)
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels + 1, 1, D3D11_SDK_VERSION,
                                   &dev_, nullptr, &ctx_);
        if (FAILED(hr)) return fail("D3D11CreateDevice", hr);
        // mpv's decoder uses the device from its own thread.
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(dev_.As(&mt))) mt->SetMultithreadProtected(TRUE);

        ComPtr<IDXGIDevice1> dxgi_dev;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(hr = dev_.As(&dxgi_dev)) || FAILED(hr = dxgi_dev->GetAdapter(&adapter)) ||
            FAILED(hr = adapter->GetParent(IID_PPV_ARGS(&factory))))
            return fail("DXGI factory", hr);
        client_size(w_, h_);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = static_cast<UINT>(w_);
        sd.Height = static_cast<UINT>(h_);
        sd.Format = GpuEngine::kFormat;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        sd.Flags = kSwapChainFlags;
        ComPtr<IDXGISwapChain1> sc1;
        if (FAILED(hr = factory->CreateSwapChainForHwnd(dev_.Get(), hwnd_, &sd, nullptr, nullptr, &sc1)))
            return fail("CreateSwapChainForHwnd", hr);
        factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        if (FAILED(hr = sc1.As(&sc_))) return fail("IDXGISwapChain2", hr);
        sc_->SetMaximumFrameLatency(1);
        waitable_ = sc_->GetFrameLatencyWaitableObject();

        engine_ = std::make_unique<GpuEngine>(dev_.Get());
        if (!engine_->ok()) return fail(engine_->error().c_str(), S_OK);
        if (!resize_targets()) return false;

        D3D11InitParams init{dev_.Get()};
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_D3D11)},
            {MPV_RENDER_PARAM_D3D11_INIT_PARAMS, &init},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        int err = mpv_render_context_create(&rc_, mpv_, params);
        if (err < 0) {
            rc_ = nullptr;
            return fail((std::string("mpv_render_context_create: ") + mpv_error_string(err)).c_str(), S_OK);
        }
        mpv_render_context_set_update_callback(rc_, [](void* event) { SetEvent(static_cast<HANDLE>(event)); }, update_);
        period_ = refresh_period_ns();
        period_checked_ = GetTickCount64();
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&f);
        log("ready in %.1f ms, %dx%d, refresh %.3f ms", (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart, w_, h_,
            period_ / 1e6);
        return true;
    }

    // Runs until quit (true) or until the device is lost (false).
    bool run() {
        for (;;) {
            if (!check_resize()) return false;
            ULONGLONG now = GetTickCount64();
            if (now - period_checked_ > 2000) {
                period_ = refresh_period_ns();
                period_checked_ = now;
            }
            if (log_ && now - stats_logged_ > 5000) {
                if (frames_)
                    log("frames %d (%d new, lead %.1f ms avg, %.1f min), presents: %d interpolated, %d source, "
                        "%d without vsync signal",
                        frames_, new_frames_, new_frames_ ? lead_sum_ / 1e6 / new_frames_ : 0.0, lead_min_ / 1e6,
                        interpolated_, held_, unpaced_);
                stats_logged_ = now;
                frames_ = interpolated_ = held_ = new_frames_ = unpaced_ = 0;
                lead_sum_ = 0;
                lead_min_ = INT64_MAX;
            }
            // The swap chain's waitable object paces presents to the display; it is only waited
            // on while there is something new to show. Should it stay silent for several
            // refreshes, present anyway rather than freeze the picture.
            const DWORD stall_ms = static_cast<DWORD>(period_ * 4 / 1'000'000) + 1;
            if (!idle_ && GetTickCount64() - last_present_ > stall_ms) {
                ++unpaced_;
                if (!on_vsync()) return false;
            }
            HANDLE handles[3] = {quit_, update_, waitable_};
            DWORD r = WaitForMultipleObjects(idle_ ? 2 : 3, handles, FALSE, idle_ ? 500 : stall_ms);
            if (r == WAIT_OBJECT_0) return true;
            if (r == WAIT_OBJECT_0 + 1) {
                if (prime_.exchange(false)) {
                    if (!check_resize()) return false;
                    bool primed = present_snapshot();
                    PostMessageW(notify_, WM_APP_MOTION, primed ? kMotionPrimed : kMotionUnprimed, id_);
                }
                if (!on_update()) return false;
            } else if (r == WAIT_OBJECT_0 + 2) {
                if (!on_vsync()) return false;
            }
        }
    }

private:
    bool fail(const char* what, HRESULT hr) {
        log("failed: %s (0x%08lx)", what, static_cast<unsigned long>(hr));
        return false;
    }

    void log(const char* fmt, ...) {
        if (!log_) return;
        va_list args;
        va_start(args, fmt);
        std::vfprintf(log_, fmt, args);
        va_end(args);
        std::fputc('\n', log_);
        std::fflush(log_);
    }

    void client_size(int& w, int& h) const {
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        w = std::max<int>(rc.right, 16);
        h = std::max<int>(rc.bottom, 16);
    }

    bool resize_targets() {
        engine_->resize(w_, h_);
        if (!engine_->ok()) return fail(engine_->error().c_str(), S_OK);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(w_);
        td.Height = static_cast<UINT>(h_);
        td.MipLevels = td.ArraySize = 1;
        td.Format = GpuEngine::kFormat;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        scratch_.Reset();
        HRESULT hr = dev_->CreateTexture2D(&td, nullptr, &scratch_);
        if (FAILED(hr)) return fail("scratch texture", hr);
        timeline_.clear();
        last_pick_ = {};
        return true;
    }

    bool check_resize() {
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        if (rc.right <= 0 || rc.bottom <= 0) return true;  // minimised: keep what there is
        int w, h;
        client_size(w, h);
        if (w == w_ && h == h_) return true;
        w_ = w;
        h_ = h;
        ctx_->ClearState();
        HRESULT hr = sc_->ResizeBuffers(0, static_cast<UINT>(w), static_cast<UINT>(h), DXGI_FORMAT_UNKNOWN, kSwapChainFlags);
        if (FAILED(hr)) return fail("ResizeBuffers", hr);
        if (!resize_targets()) return false;
        // Paused video gets no new frames: draw the current one again at the new size.
        return add_current_frame(false, last_target_);
    }

    // Presents what mpv's own window shows right now (video, subtitles and all, at the window's
    // size), so that this window can be raised over it without a visible change.
    bool present_snapshot() {
        mpv_node res{};
        const char* rgba[] = {"screenshot-raw", "window", "rgba", nullptr};
        const char* plain[] = {"screenshot-raw", "window", nullptr};  // mpv without the format argument
        if (mpv_command_ret(mpv_, rgba, &res) < 0 && mpv_command_ret(mpv_, plain, &res) < 0)
            return fail("screenshot-raw", S_OK);
        bool ok = present_image(res);
        mpv_free_node_contents(&res);
        return ok;
    }

    bool present_image(const mpv_node& res) {
        if (res.format != MPV_FORMAT_NODE_MAP) return fail("screenshot-raw: no image", S_OK);
        int64_t w = 0, h = 0, stride = 0;
        std::string format;
        const mpv_byte_array* data = nullptr;
        const mpv_node_list* map = res.u.list;
        for (int i = 0; i < map->num; ++i) {
            const std::string key = map->keys[i];
            const mpv_node& v = map->values[i];
            if (v.format == MPV_FORMAT_INT64) {
                if (key == "w") w = v.u.int64;
                else if (key == "h") h = v.u.int64;
                else if (key == "stride") stride = v.u.int64;
            } else if (key == "format" && v.format == MPV_FORMAT_STRING) {
                format = v.u.string;
            } else if (key == "data" && v.format == MPV_FORMAT_BYTE_ARRAY) {
                data = v.u.ba;
            }
        }
        if (w != w_ || h != h_ || !data || stride < w * 4 || data->size < static_cast<size_t>(stride * h)) {
            log("snapshot unusable: %lldx%lld %s for a %dx%d window", static_cast<long long>(w),
                static_cast<long long>(h), format.c_str(), w_, h_);
            return false;
        }
        const auto* src = static_cast<const uint8_t*>(data->data);
        std::vector<uint8_t> converted;
        UINT pitch = static_cast<UINT>(stride);
        if (format == "bgr0" || format == "bgra") {
            converted.resize(static_cast<size_t>(w * h * 4));
            for (int64_t y = 0; y < h; ++y) {
                const uint8_t* in = src + y * stride;
                uint8_t* out = converted.data() + y * w * 4;
                for (int64_t x = 0; x < w; ++x, in += 4, out += 4) {
                    out[0] = in[2];
                    out[1] = in[1];
                    out[2] = in[0];
                    out[3] = 255;
                }
            }
            src = converted.data();
            pitch = static_cast<UINT>(w * 4);
        } else if (format != "rgba" && format != "rgb0") {
            log("snapshot in an unexpected format: %s", format.c_str());
            return false;
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(w);
        td.Height = static_cast<UINT>(h);
        td.MipLevels = td.ArraySize = 1;
        td.Format = GpuEngine::kFormat;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{src, pitch, 0};
        ComPtr<ID3D11Texture2D> image;
        HRESULT hr = dev_->CreateTexture2D(&td, &init, &image);
        if (FAILED(hr)) return fail("snapshot texture", hr);
        WaitForSingleObject(waitable_, 100);
        ComPtr<ID3D11Texture2D> back;
        hr = sc_->GetBuffer(0, IID_PPV_ARGS(&back));
        if (SUCCEEDED(hr)) {
            ctx_->CopyResource(back.Get(), image.Get());
            back.Reset();
            hr = sc_->Present(1, 0);
        }
        if (FAILED(hr)) return fail("snapshot present", hr);
        log("primed with a %s snapshot", format.c_str());
        last_present_ = GetTickCount64();
        return true;
    }

    bool render(ID3D11Texture2D* target) {
        D3D11Fbo fbo{target};
        int block = 0;  // frames arrive ahead of their time; the timeline shows them when due
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_D3D11_FBO, &fbo},
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        return mpv_render_context_render(rc_, params) >= 0;
    }

    mpv_render_frame_info next_frame() {
        mpv_render_frame_info info{};
        mpv_render_param param{MPV_RENDER_PARAM_NEXT_FRAME_INFO, &info};
        mpv_render_context_get_info(rc_, param);
        return info;
    }

    static bool is_new(const mpv_render_frame_info& info) {
        return (info.flags & MPV_RENDER_FRAME_INFO_PRESENT) && !(info.flags & MPV_RENDER_FRAME_INFO_REDRAW);
    }

    bool on_update() {
        if (!(mpv_render_context_update(rc_) & MPV_RENDER_UPDATE_FRAME)) return true;
        mpv_render_frame_info info = next_frame();
        int64_t now = mpv_get_time_ns(mpv_);
        if (is_new(info)) {
            // How long before it is due the frame arrived: the time there is to interpolate towards it.
            int64_t lead = info.target_time - now;
            ++new_frames_;
            lead_sum_ += lead;
            lead_min_ = std::min(lead_min_, lead);
            return add_current_frame(true, info.target_time > 0 ? info.target_time : now);
        }
        if (now < own_redraw_until_) {
            render(scratch_.Get());  // our own subtitle toggling: nothing changed
            return true;
        }
        // A redraw of the same frame (seek while paused, a subtitle change, ...): start afresh.
        return add_current_frame(false, last_target_ ? last_target_ : now);
    }

    // Renders mpv's next (or current) frame into a slot and gives it to the engine.
    bool add_current_frame(bool new_frame, int64_t target) {
        if (!new_frame) timeline_.clear();
        int slot = timeline_.next_slot();
        if (!render(engine_->full(slot))) return true;
        bool overlay = false;
        if (subtitles_) {
            // Subtitles are drawn by mpv into the frame. A second render with them hidden gives
            // the picture the motion is estimated and interpolated on; where the two differ,
            // the in-between frames show the subtitle as it is, never moved or blended.
            mpv_set_property_string(mpv_, "sub-visibility", "no");
            if (!is_new(next_frame())) overlay = render(engine_->clean(slot));
            mpv_set_property_string(mpv_, "sub-visibility", "yes");
            own_redraw_until_ = mpv_get_time_ns(mpv_) + kOwnRedrawNs;
        }
        int previous = timeline_.newest();
        bool paired = timeline_.push(slot, target);
        engine_->add_frame(slot, overlay, paired ? previous : -1);
        last_target_ = target;
        last_pick_ = {};  // the slot's picture changed: present at least once
        idle_ = false;
        ++frames_;
        return true;
    }

    bool on_vsync() {
        // What is presented now reaches the screen at the next refresh.
        int64_t display = mpv_get_time_ns(mpv_) + period_;
        Timeline::Pick pick = timeline_.pick(display);
        if (pick.a < 0 || (pick == last_pick_ && !pick.interpolate() && pick.a == timeline_.newest())) {
            idle_ = true;  // the newest frame is on screen: nothing to do until mpv sends another
            return true;
        }
        ID3D11Texture2D* source;
        if (pick.interpolate()) {
            engine_->interpolate(pick.a, pick.b, pick.t256);
            source = engine_->output();
            ++interpolated_;
        } else {
            source = engine_->full(pick.a);
            ++held_;
        }
        ComPtr<ID3D11Texture2D> back;
        HRESULT hr = sc_->GetBuffer(0, IID_PPV_ARGS(&back));
        if (SUCCEEDED(hr)) {
            ctx_->CopyResource(back.Get(), source);
            back.Reset();
            hr = sc_->Present(1, 0);
        }
        if (device_lost(hr) || device_lost(dev_->GetDeviceRemovedReason())) return fail("device lost", hr);
        last_pick_ = pick;
        last_present_ = GetTickCount64();
        return true;
    }

    HWND hwnd_;
    HWND notify_;
    LPARAM id_;
    mpv_handle* mpv_;
    HANDLE quit_, update_;
    const std::atomic<bool>& subtitles_;
    std::atomic<bool>& prime_;
    FILE* log_;

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<IDXGISwapChain2> sc_;
    HANDLE waitable_ = nullptr;
    std::unique_ptr<GpuEngine> engine_;
    ComPtr<ID3D11Texture2D> scratch_;
    mpv_render_context* rc_ = nullptr;

    int w_ = 0, h_ = 0;
    Timeline timeline_;
    Timeline::Pick last_pick_;
    int64_t last_target_ = 0;
    int64_t own_redraw_until_ = 0;
    int64_t period_ = 16'666'667;
    ULONGLONG period_checked_ = 0;
    bool idle_ = true;
    ULONGLONG last_present_ = 0;
    ULONGLONG stats_logged_ = 0;
    int frames_ = 0, interpolated_ = 0, held_ = 0, new_frames_ = 0;
    int unpaced_ = 0;
    int64_t lead_sum_ = 0, lead_min_ = INT64_MAX;
};

}  // namespace

MotionPresenter::MotionPresenter(HINSTANCE instance, HWND parent, void* mpv_handle, HWND notify)
    : parent_(parent), notify_(notify), mpv_(mpv_handle) {
    static std::atomic<LPARAM> next_id{0};
    id_ = ++next_id;
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = instance;
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);  // fails harmlessly when already registered
    RECT rc{};
    GetClientRect(parent, &rc);
    // Hidden until the presenter is ready (presenting into a hidden window can leave the swap
    // chain's frame pacing stuck); disabled so the mouse reaches the main window.
    hwnd_ = CreateWindowExW(0, kWindowClass, L"", WS_CHILD | WS_DISABLED | WS_CLIPSIBLINGS, 0, 0, rc.right, rc.bottom,
                            parent, nullptr, instance, nullptr);
    quit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    update_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!hwnd_ || !quit_ || !update_) {
        PostMessageW(notify_, WM_APP_MOTION, kMotionFailed, id_);
        return;
    }
    thread_ = std::thread([this] { run(); });
}

MotionPresenter::~MotionPresenter() {
    if (thread_.joinable()) {
        SetEvent(quit_);
        // DXGI may send a message to the window's thread (this one) while presenting or
        // resizing: keep handling sent messages while waiting so that cannot deadlock.
        HANDLE h = thread_.native_handle();
        while (MsgWaitForMultipleObjects(1, &h, FALSE, INFINITE, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1) {
            MSG msg;
            PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
        thread_.join();
    }
    if (hwnd_) DestroyWindow(hwnd_);
    if (quit_) CloseHandle(quit_);
    if (update_) CloseHandle(update_);
}

void MotionPresenter::layout() {
    if (!hwnd_) return;
    RECT rc{};
    GetClientRect(parent_, &rc);
    MoveWindow(hwnd_, 0, 0, rc.right, rc.bottom, TRUE);
    if (update_) SetEvent(update_);  // the thread notices the new size
}

void MotionPresenter::prime() {
    if (!hwnd_) return;
    // Visible but beneath mpv's window, which covers it: presenting into a hidden window can
    // leave the swap chain's frame pacing stuck.
    SetWindowPos(hwnd_, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    prime_ = true;
    if (update_) SetEvent(update_);
}

void MotionPresenter::show() {
    if (hwnd_) SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void MotionPresenter::hide() {
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
}

void MotionPresenter::run() {
    Loop loop(hwnd_, notify_, id_, static_cast<mpv_handle*>(mpv_), quit_, update_, subtitles_, prime_);
    if (!loop.setup()) {
        PostMessageW(notify_, WM_APP_MOTION, kMotionFailed, id_);
        return;
    }
    PostMessageW(notify_, WM_APP_MOTION, kMotionReady, id_);
    if (!loop.run()) PostMessageW(notify_, WM_APP_MOTION, kMotionFailed, id_);
}

}  // namespace win
