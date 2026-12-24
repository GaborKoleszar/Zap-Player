// Phase 0: which libmpv render API backends does the pinned libmpv-2.dll accept?
// Tries "d3d11", "opengl" (WGL, plus a WGL_NV_DX_interop check) and "sw" and prints the
// mpv_render_context_create error codes. With a file argument it also renders one frame
// through each backend that was created, to prove frames really come out.
#include <windows.h>
#include <d3d11.h>
#include <GL/gl.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>
#include <algorithm>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "opengl32.lib")

// render_d3d11.h is not shipped in the dev package. This is a guess at its layout
// (a device pointer first); it is only passed when the call without it says "invalid parameter".
struct guess_d3d11_init_params { ID3D11Device* device; };
struct guess_d3d11_fbo { ID3D11Texture2D* tex; int w, h; };

static mpv_handle* make_core(const char* file) {
    mpv_handle* mpv = mpv_create();
    mpv_set_option_string(mpv, "vo", "libmpv");
    mpv_set_option_string(mpv, "hwdec", "auto-safe");
    mpv_set_option_string(mpv, "terminal", "no");
    mpv_set_option_string(mpv, "msg-level", "all=warn");
    mpv_set_option_string(mpv, "pause", "yes");
    mpv_initialize(mpv);
    (void)file;
    return mpv;
}

static void load_and_wait(mpv_handle* mpv, mpv_render_context* rc, const char* file) {
    const char* cmd[] = {"loadfile", file, nullptr};
    mpv_command(mpv, cmd);
    auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5)) {
        mpv_event* e = mpv_wait_event(mpv, 0.01);
        if (e->event_id == MPV_EVENT_PLAYBACK_RESTART) break;
        if (rc) mpv_render_context_update(rc);
    }
}

static void report(const char* api, int err) {
    std::printf("%-8s mpv_render_context_create -> %d (%s)\n", api, err, mpv_error_string(err));
}

// ---------------------------------------------------------------- sw
static void probe_sw(const char* file) {
    mpv_handle* mpv = make_core(file);
    mpv_render_param p[] = {{MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW}, {MPV_RENDER_PARAM_INVALID, nullptr}};
    mpv_render_context* rc = nullptr;
    int err = mpv_render_context_create(&rc, mpv, p);
    report("sw", err);
    if (err >= 0 && file) {
        load_and_wait(mpv, rc, file);
        int size[2] = {1920, 1080};
        size_t stride = 1920 * 4;
        std::vector<unsigned char> buf(stride * 1080);
        mpv_render_param rp[] = {{MPV_RENDER_PARAM_SW_SIZE, size}, {MPV_RENDER_PARAM_SW_FORMAT, (void*)"rgb0"},
                                 {MPV_RENDER_PARAM_SW_STRIDE, &stride}, {MPV_RENDER_PARAM_SW_POINTER, buf.data()},
                                 {MPV_RENDER_PARAM_INVALID, nullptr}};
        auto t0 = std::chrono::steady_clock::now();
        int r = mpv_render_context_render(rc, rp);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        unsigned sum = 0; for (size_t i = 0; i < buf.size(); i += 4097) sum += buf[i];
        std::printf("         sw render 1080p -> %d, %.1f ms, checksum %u\n", r, ms, sum);
    }
    if (rc) mpv_render_context_free(rc);
    mpv_terminate_destroy(mpv);
}

// ---------------------------------------------------------------- d3d11
static void probe_d3d11(const char* file) {
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                      D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    {
        mpv_handle* mpv = make_core(file);
        mpv_render_param p[] = {{MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_D3D11}, {MPV_RENDER_PARAM_INVALID, nullptr}};
        mpv_render_context* rc = nullptr;
        int err = mpv_render_context_create(&rc, mpv, p);
        std::printf("(no init params) ");
        report("d3d11", err);
        if (rc) mpv_render_context_free(rc);
        mpv_terminate_destroy(mpv);
        if (err == MPV_ERROR_NOT_IMPLEMENTED) { dev->Release(); ctx->Release(); return; }
    }
    // The backend exists in some form: try the guessed init-params layout.
    mpv_handle* mpv = make_core(file);
    guess_d3d11_init_params ip{dev};
    mpv_render_param p[] = {{MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_D3D11},
                            {MPV_RENDER_PARAM_D3D11_INIT_PARAMS, &ip}, {MPV_RENDER_PARAM_INVALID, nullptr}};
    mpv_render_context* rc = nullptr;
    int err = mpv_render_context_create(&rc, mpv, p);
    std::printf("(guessed params) ");
    report("d3d11", err);
    if (err >= 0 && file) {
        load_and_wait(mpv, rc, file);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 1920; td.Height = 1080; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D* tex = nullptr; ID3D11Texture2D* stage = nullptr;
        dev->CreateTexture2D(&td, nullptr, &tex);
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateTexture2D(&td, nullptr, &stage);
        guess_d3d11_fbo fbo{tex, 1920, 1080};
        mpv_render_param rp[] = {{MPV_RENDER_PARAM_D3D11_FBO, &fbo}, {MPV_RENDER_PARAM_INVALID, nullptr}};
        double best = 1e9; int r = 0;
        for (int i = 0; i < 5; i++) {
            auto t0 = std::chrono::steady_clock::now();
            r = mpv_render_context_render(rc, rp);
            best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        ctx->CopyResource(stage, tex);
        D3D11_MAPPED_SUBRESOURCE m{};
        ctx->Map(stage, 0, D3D11_MAP_READ, 0, &m);
        unsigned sum = 0;
        for (int y = 0; y < 1080; y += 37) for (int x = 0; x < 1920 * 4; x += 41) sum += ((unsigned char*)m.pData)[(size_t)y * m.RowPitch + x];
        ctx->Unmap(stage, 0);
        char* hw = mpv_get_property_string(mpv, "hwdec-current");
        std::printf("         d3d11 render into BGRA texture -> %d, %.2f ms (CPU side, best of 5), sampled checksum %u, hwdec-current=%s\n",
                    r, best, sum, hw ? hw : "(none)");
        mpv_free(hw);
        stage->Release(); tex->Release();
    }
    if (rc) mpv_render_context_free(rc);
    mpv_terminate_destroy(mpv);
    dev->Release(); ctx->Release();
}

// ---------------------------------------------------------------- opengl
static void* gl_proc(void*, const char* name) {
    void* p = (void*)wglGetProcAddress(name);
    if (!p || p == (void*)1 || p == (void*)2 || p == (void*)3 || p == (void*)-1)
        p = (void*)GetProcAddress(GetModuleHandleA("opengl32.dll"), name);
    return p;
}

static void probe_opengl(const char* file) {
    WNDCLASSA wc{}; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "mcfiprobe";
    wc.style = CS_OWNDC;
    RegisterClassA(&wc);
    HWND w = CreateWindowA("mcfiprobe", "probe", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    HDC dc = GetDC(w);
    PIXELFORMATDESCRIPTOR pfd{sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
    SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
    HGLRC glrc = wglCreateContext(dc);
    wglMakeCurrent(dc, glrc);
    std::printf("         GL_VERSION %s, GL_RENDERER %s\n", (const char*)glGetString(GL_VERSION), (const char*)glGetString(GL_RENDERER));
    using PFNGETEXT = const char*(WINAPI*)(HDC);
    auto getext = (PFNGETEXT)wglGetProcAddress("wglGetExtensionsStringARB");
    const char* ext = getext ? getext(dc) : "";
    bool interop = std::string(ext).find("WGL_NV_DX_interop2") != std::string::npos;
    bool interop1 = std::string(ext).find("WGL_NV_DX_interop") != std::string::npos;
    std::printf("         WGL_NV_DX_interop %s, WGL_NV_DX_interop2 %s\n", interop1 ? "yes" : "no", interop ? "yes" : "no");

    mpv_handle* mpv = make_core(file);
    mpv_opengl_init_params gi{gl_proc, nullptr};
    mpv_render_param p[] = {{MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
                            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gi}, {MPV_RENDER_PARAM_INVALID, nullptr}};
    mpv_render_context* rc = nullptr;
    int err = mpv_render_context_create(&rc, mpv, p);
    report("opengl", err);
    if (err >= 0 && file) {
        load_and_wait(mpv, rc, file);
        mpv_opengl_fbo fbo{0, 64, 64, 0};
        int flip = 1;
        mpv_render_param rp[] = {{MPV_RENDER_PARAM_OPENGL_FBO, &fbo}, {MPV_RENDER_PARAM_FLIP_Y, &flip}, {MPV_RENDER_PARAM_INVALID, nullptr}};
        auto t0 = std::chrono::steady_clock::now();
        int r = mpv_render_context_render(rc, rp);
        glFinish();
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        unsigned char px[4]{};
        glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        char* hw = mpv_get_property_string(mpv, "hwdec-current");
        std::printf("         opengl render -> %d, %.1f ms, centre pixel %u,%u,%u, hwdec-current=%s\n", r, ms, px[0], px[1], px[2], hw ? hw : "(none)");
        mpv_free(hw);
    }
    if (rc) mpv_render_context_free(rc);
    mpv_terminate_destroy(mpv);
    wglMakeCurrent(nullptr, nullptr); wglDeleteContext(glrc); ReleaseDC(w, dc); DestroyWindow(w);
}

int main(int argc, char** argv) {
    const char* file = argc > 1 ? argv[1] : nullptr;
    std::printf("libmpv client API %lu.%lu\n", mpv_client_api_version() >> 16, mpv_client_api_version() & 0xffff);
    probe_sw(file);
    probe_opengl(file);
    probe_d3d11(file);
    return 0;
}
