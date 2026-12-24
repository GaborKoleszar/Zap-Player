#include "vp/motion/gpu_engine.h"

#include <cstdio>
#include <cstring>
#include <vector>

// Shader bytecode, compiled by fxc at build time (see motion/CMakeLists.txt).
#include "motion_cs_argmax.h"
#include "motion_cs_coarse.h"
#include "motion_cs_down.h"
#include "motion_cs_hist.h"
#include "motion_cs_interp.h"
#include "motion_cs_luma.h"
#include "motion_cs_me.h"
#include "motion_cs_pick.h"

namespace vp::motion {

using Microsoft::WRL::ComPtr;

namespace {
struct Params { int W, H, PW, PH, BW, BH, CW, CH, T, MePass, Slot, HasOverlay; };
static_assert(sizeof(Params) % 16 == 0);
}  // namespace

void GpuEngine::fail(const char* what, HRESULT hr) {
    if (!ok_ && !error_.empty()) return;
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
    error_ = buf;
    ok_ = false;
}

GpuEngine::GpuEngine(ID3D11Device* device) : dev_(device) {
    dev_->GetImmediateContext(&ctx_);
    ok_ = true;
    auto make = [&](const BYTE* code, size_t size, ComPtr<ID3D11ComputeShader>& out, const char* name) {
        HRESULT hr = dev_->CreateComputeShader(code, size, nullptr, &out);
        if (FAILED(hr)) fail(name, hr);
    };
    make(g_cs_luma, sizeof(g_cs_luma), cs_luma_, "cs_luma");
    make(g_cs_down, sizeof(g_cs_down), cs_down_, "cs_down");
    make(g_cs_coarse, sizeof(g_cs_coarse), cs_coarse_, "cs_coarse");
    make(g_cs_hist, sizeof(g_cs_hist), cs_hist_, "cs_hist");
    make(g_cs_argmax, sizeof(g_cs_argmax), cs_argmax_, "cs_argmax");
    make(g_cs_me, sizeof(g_cs_me), cs_me_, "cs_me");
    make(g_cs_pick, sizeof(g_cs_pick), cs_pick_, "cs_pick");
    make(g_cs_interp, sizeof(g_cs_interp), cs_interp_, "cs_interp");
    D3D11_BUFFER_DESC cb{sizeof(Params), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE};
    HRESULT hr = dev_->CreateBuffer(&cb, nullptr, &params_);
    if (FAILED(hr)) fail("constant buffer", hr);
    hist_ = make_buffer(4, (2 * MC_HIST_RANGE + 1) * (2 * MC_HIST_RANGE + 1), false);
    modes_ = make_buffer(8, 2, false);
}

GpuEngine::Buffer GpuEngine::make_buffer(UINT elem, UINT count, bool raw) {
    Buffer b;
    D3D11_BUFFER_DESC d{elem * count, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0,
                        raw ? static_cast<UINT>(D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS)
                            : static_cast<UINT>(D3D11_RESOURCE_MISC_BUFFER_STRUCTURED),
                        raw ? 0 : elem};
    std::vector<uint8_t> zero(d.ByteWidth, 0);
    D3D11_SUBRESOURCE_DATA init{zero.data()};
    HRESULT hr = dev_->CreateBuffer(&d, &init, &b.buf);
    if (FAILED(hr)) { fail("buffer", hr); return b; }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    if (raw) {
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sd.BufferEx.NumElements = count;
        sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = count;
        ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    } else {
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = count;
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = count;
    }
    if (FAILED(hr = dev_->CreateShaderResourceView(b.buf.Get(), &sd, &b.srv))) fail("buffer view", hr);
    if (FAILED(hr = dev_->CreateUnorderedAccessView(b.buf.Get(), &ud, &b.uav))) fail("buffer view", hr);
    return b;
}

void GpuEngine::resize(int w, int h) {
    if (!ok_ || w <= 0 || h <= 0) return;
    w_ = w; h_ = h;
    pw_ = padded(w); ph_ = padded(h);
    bw_ = pw_ / MC_BLOCK; bh_ = ph_ / MC_BLOCK;
    cw_ = pw_ / MC_COARSE_DIV; ch_ = ph_ / MC_COARSE_DIV;
    UINT blocks = static_cast<UINT>(bw_ * bh_);
    coarse_vec_ = make_buffer(8, blocks, false);
    p1_ = make_buffer(8, blocks, false);
    zero_field_ = make_buffer(16, blocks, false);
    pick_ = make_buffer(16, blocks, false);

    auto texture = [&](int tw, int th, DXGI_FORMAT fmt, UINT bind, ComPtr<ID3D11Texture2D>& out) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(tw); td.Height = static_cast<UINT>(th); td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fmt; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = bind;
        HRESULT hr = dev_->CreateTexture2D(&td, nullptr, &out);
        if (FAILED(hr)) fail("texture", hr);
    };
    for (Slot& s : slots_) {
        s = Slot{};
        texture(w, h, kFormat, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, s.full);
        texture(w, h, kFormat, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, s.clean);
        texture(pw_, ph_, DXGI_FORMAT_R8_UINT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, s.luma);
        texture(cw_, ch_, DXGI_FORMAT_R8_UINT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, s.coarse);
        if (!ok_) return;
        dev_->CreateShaderResourceView(s.full.Get(), nullptr, &s.full_srv);
        dev_->CreateShaderResourceView(s.clean.Get(), nullptr, &s.clean_srv);
        dev_->CreateShaderResourceView(s.luma.Get(), nullptr, &s.luma_srv);
        dev_->CreateShaderResourceView(s.coarse.Get(), nullptr, &s.coarse_srv);
        dev_->CreateUnorderedAccessView(s.luma.Get(), nullptr, &s.luma_uav);
        dev_->CreateUnorderedAccessView(s.coarse.Get(), nullptr, &s.coarse_uav);
        s.fwd = make_buffer(16, blocks, false);
        s.bwd = make_buffer(16, blocks, false);
        s.scene = make_buffer(4, 4, true);
    }
    texture(w, h, kFormat, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, output_);
    if (ok_) dev_->CreateUnorderedAccessView(output_.Get(), nullptr, &output_uav_);
}

void GpuEngine::set_params(int t, int pass, int slot_arg, int overlay) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx_->Map(params_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    Params p{w_, h_, pw_, ph_, bw_, bh_, cw_, ch_, t, pass, slot_arg, overlay};
    std::memcpy(m.pData, &p, sizeof p);
    ctx_->Unmap(params_.Get(), 0);
}

void GpuEngine::dispatch(ID3D11ComputeShader* cs, UINT gx, UINT gy, std::initializer_list<ID3D11ShaderResourceView*> srvs,
                         std::initializer_list<ID3D11UnorderedAccessView*> uavs) {
    ID3D11ShaderResourceView* s[8] = {};
    ID3D11UnorderedAccessView* u[4] = {};
    UINT ns = 0, nu = 0;
    for (auto* p : srvs) s[ns++] = p;
    for (auto* p : uavs) u[nu++] = p;
    ctx_->CSSetShader(cs, nullptr, 0);
    ctx_->CSSetConstantBuffers(0, 1, params_.GetAddressOf());
    ctx_->CSSetShaderResources(0, 8, s);
    ctx_->CSSetUnorderedAccessViews(0, 4, u, nullptr);
    ctx_->Dispatch(gx, gy, 1);
    // Unbind, so the same resources can be bound the other way round by the next dispatch.
    ID3D11ShaderResourceView* no_s[8] = {};
    ID3D11UnorderedAccessView* no_u[4] = {};
    ctx_->CSSetShaderResources(0, 8, no_s);
    ctx_->CSSetUnorderedAccessViews(0, 4, no_u, nullptr);
}

// Field from X to Y (X's blocks found in Y), temporal candidates from `temporal`.
void GpuEngine::estimate(Slot& X, Slot& Y, const Buffer& temporal, Buffer& out, Buffer* scene) {
    set_params(0, 0, 0, 0);
    dispatch(cs_coarse_.Get(), bw_, bh_, {X.coarse_srv.Get(), Y.coarse_srv.Get()}, {coarse_vec_.uav.Get()});
    // Global candidates: most common coarse vector -> modes[0], most common temporal vector -> modes[1].
    UINT zero[4] = {};
    UINT groups = static_cast<UINT>((bw_ * bh_ + 63) / 64);
    ctx_->ClearUnorderedAccessViewUint(hist_.uav.Get(), zero);
    dispatch(cs_hist_.Get(), groups, 1, {coarse_vec_.srv.Get(), nullptr}, {hist_.uav.Get()});
    dispatch(cs_argmax_.Get(), 1, 1, {}, {hist_.uav.Get(), modes_.uav.Get()});
    ctx_->ClearUnorderedAccessViewUint(hist_.uav.Get(), zero);
    set_params(0, 1, 1, 0);
    dispatch(cs_hist_.Get(), groups, 1, {nullptr, temporal.srv.Get()}, {hist_.uav.Get()});
    dispatch(cs_argmax_.Get(), 1, 1, {}, {hist_.uav.Get(), modes_.uav.Get()});

    set_params(0, 1, 0, 0);
    dispatch(cs_me_.Get(), bw_, bh_,
             {X.luma_srv.Get(), Y.luma_srv.Get(), temporal.srv.Get(), coarse_vec_.srv.Get(), nullptr, modes_.srv.Get()},
             {p1_.uav.Get()});
    set_params(0, 2, scene ? 1 : 0, 0);
    dispatch(cs_me_.Get(), bw_, bh_, {X.luma_srv.Get(), Y.luma_srv.Get(), nullptr, nullptr, p1_.srv.Get()},
             {nullptr, out.uav.Get(), scene ? scene->uav.Get() : nullptr});
}

void GpuEngine::add_frame(int slot, bool overlay, int previous) {
    if (!ok_ || w_ == 0) return;
    Slot& s = slots_[slot];
    s.overlay = overlay;
    s.has_fields = false;
    set_params(0, 0, 0, 0);
    dispatch(cs_luma_.Get(), (pw_ + 7) / 8, (ph_ + 7) / 8, {overlay ? s.clean_srv.Get() : s.full_srv.Get()}, {s.luma_uav.Get()});
    dispatch(cs_down_.Get(), (cw_ + 7) / 8, (ch_ + 7) / 8, {s.luma_srv.Get()}, {s.coarse_uav.Get()});
    if (previous < 0) return;
    Slot& p = slots_[previous];
    UINT zero[4] = {};
    ctx_->ClearUnorderedAccessViewUint(s.scene.uav.Get(), zero);
    estimate(p, s, p.has_fields ? p.fwd : zero_field_, s.fwd, &s.scene);
    estimate(s, p, p.has_fields ? p.bwd : zero_field_, s.bwd, nullptr);
    s.has_fields = true;
}

void GpuEngine::interpolate(int a, int b, int t) {
    if (!ok_ || w_ == 0) return;
    Slot& A = slots_[a];
    Slot& B = slots_[b];
    set_params(t, 0, 0, A.overlay ? 1 : 0);
    ID3D11ShaderResourceView* a_clean = A.overlay ? A.clean_srv.Get() : A.full_srv.Get();
    ID3D11ShaderResourceView* b_clean = B.overlay ? B.clean_srv.Get() : B.full_srv.Get();
    dispatch(cs_pick_.Get(), bw_, bh_, {A.luma_srv.Get(), B.luma_srv.Get(), B.fwd.srv.Get(), B.bwd.srv.Get()},
             {pick_.uav.Get()});
    dispatch(cs_interp_.Get(), static_cast<UINT>((w_ + 15) / 16), static_cast<UINT>((h_ + 15) / 16),
             {A.full_srv.Get(), a_clean, b_clean, pick_.srv.Get(), B.scene.srv.Get()}, {output_uav_.Get()});
}

}  // namespace vp::motion
