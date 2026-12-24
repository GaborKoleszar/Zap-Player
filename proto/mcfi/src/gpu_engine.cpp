#include "gpu_engine.h"
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifndef MCFI_SHADER_DIR
#define MCFI_SHADER_DIR "shaders"
#endif

namespace mcfi {

namespace {
void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) { std::fprintf(stderr, "%s failed: 0x%08lx\n", what, (unsigned long)hr); std::exit(1); }
}
struct Params { int W, H, BW, BH, CW, CH, T, Pass, CountScene, pad[3]; };
}  // namespace

GpuEngine::GpuEngine(int W, int H) : W_(W), H_(H), bw_(W / kBlock), bh_(H / kBlock), cw_(W / kCoarseDiv), ch_(H / kCoarseDiv) {
    double t_dev = now_ms();
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev_, nullptr, &ctx_),
          "D3D11CreateDevice");
    if (std::getenv("MCFI_STARTUP")) std::printf("startup: D3D11CreateDevice %.1f ms\n", now_ms() - t_dev);

    auto num = [](int v) { return std::to_string(v); };
    std::string defs[][2] = {{"BLOCK", num(kBlock)}, {"CDIV", num(kCoarseDiv)}, {"CRANGE", num(kCoarseRange)}, {"CWINSZ", num(kCoarseWin)}, {"HRANGE", num(kHistRange)},
                             {"CLAMBDA", num(kCoarseLambda)}, {"LAMBDA", num(kLambda)}, {"OCC_MUL", num(kOccMul)},
                             {"OCC_ADD", num(kOccAdd)}, {"SCENE_BLOCK_COST", num(kSceneBlockCost)}};
    std::vector<D3D_SHADER_MACRO> macros;
    for (auto& d : defs) macros.push_back({d[0].c_str(), d[1].c_str()});
    macros.push_back({nullptr, nullptr});
    std::wstring path = std::wstring(L"" MCFI_SHADER_DIR) + L"/mcfi.hlsl";
    double create_ms = 0;
    auto compile = [&](const char* entry, ComPtr<ID3D11ComputeShader>& out) {
        ComPtr<ID3DBlob> code, err;
        HRESULT hr = D3DCompileFromFile(path.c_str(), macros.data(), nullptr, entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        if (FAILED(hr)) { std::fprintf(stderr, "shader %s: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "?"); std::exit(1); }
        double tc = now_ms();
        check(dev_->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &out), entry);
        create_ms += now_ms() - tc;
    };
    double t_compile = now_ms();
    compile("cs_down", cs_down_);
    compile("cs_coarse", cs_coarse_);
    compile("cs_me", cs_me_);
    compile("cs_interp", cs_interp_);
    compile("cs_hist", cs_hist_);
    compile("cs_argmax", cs_argmax_);
    if (std::getenv("MCFI_STARTUP")) std::printf("startup: shader compile + create %.1f ms (CreateComputeShader alone %.2f ms)\n", now_ms() - t_compile, create_ms);

    D3D11_BUFFER_DESC cb{sizeof(Params), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE};
    check(dev_->CreateBuffer(&cb, nullptr, &params_), "params");
    UINT n = (UINT)(bw_ * bh_);
    coarse_vec_ = make_buffer(8, n, false);
    hist_ = make_buffer(4, (2 * kHistRange + 1) * (2 * kHistRange + 1), false);
    modes_ = make_buffer(8, 2, false);
    p1_ = make_buffer(8, n, false);
    fwd_ = make_buffer(16, n, false); bwd_ = make_buffer(16, n, false);
    prev_fwd_ = make_buffer(16, n, false); prev_bwd_ = make_buffer(16, n, false);
    scene_ = make_buffer(4, 4, true);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8_UINT;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check(dev_->CreateTexture2D(&td, nullptr, &stage_y_), "stage y");
    td.Width = W / 2; td.Height = H / 2; td.Format = DXGI_FORMAT_R8G8_UINT;
    check(dev_->CreateTexture2D(&td, nullptr, &stage_uv_), "stage uv");

    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT};
    dev_->CreateQuery(&qd, &q_disjoint_);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    dev_->CreateQuery(&qd, &q_begin_);
    dev_->CreateQuery(&qd, &q_end_);
    qd.Query = D3D11_QUERY_EVENT;
    dev_->CreateQuery(&qd, &q_event_);
}

GpuBuffer GpuEngine::make_buffer(UINT elem, UINT count, bool raw) {
    GpuBuffer b;
    D3D11_BUFFER_DESC d{elem * count, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0,
                        raw ? (UINT)D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS : (UINT)D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, raw ? 0 : elem};
    std::vector<uint8_t> zero(d.ByteWidth, 0);
    D3D11_SUBRESOURCE_DATA init{zero.data()};
    check(dev_->CreateBuffer(&d, &init, &b.buf), "buffer");
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    if (raw) {
        sd.Format = DXGI_FORMAT_R32_TYPELESS; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sd.BufferEx.NumElements = count; sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = count; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    } else {
        sd.Format = DXGI_FORMAT_UNKNOWN; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = count;
        ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = count;
    }
    check(dev_->CreateShaderResourceView(b.buf.Get(), &sd, &b.srv), "buffer srv");
    check(dev_->CreateUnorderedAccessView(b.buf.Get(), &ud, &b.uav), "buffer uav");
    return b;
}

void GpuEngine::create_frame(GpuFrame& f) {
    D3D11_TEXTURE2D_DESC td{};
    td.MipLevels = 1; td.ArraySize = 1; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    td.Width = W_; td.Height = H_; td.Format = DXGI_FORMAT_R8_UINT;
    check(dev_->CreateTexture2D(&td, nullptr, &f.y), "y");
    td.Width = W_ / 2; td.Height = H_ / 2; td.Format = DXGI_FORMAT_R8G8_UINT;
    check(dev_->CreateTexture2D(&td, nullptr, &f.uv), "uv");
    td.Width = cw_; td.Height = ch_; td.Format = DXGI_FORMAT_R8_UINT;
    check(dev_->CreateTexture2D(&td, nullptr, &f.coarse), "coarse");
    dev_->CreateShaderResourceView(f.y.Get(), nullptr, &f.y_srv);
    dev_->CreateShaderResourceView(f.uv.Get(), nullptr, &f.uv_srv);
    dev_->CreateShaderResourceView(f.coarse.Get(), nullptr, &f.coarse_srv);
    dev_->CreateUnorderedAccessView(f.y.Get(), nullptr, &f.y_uav);
    dev_->CreateUnorderedAccessView(f.uv.Get(), nullptr, &f.uv_uav);
    dev_->CreateUnorderedAccessView(f.coarse.Get(), nullptr, &f.coarse_uav);
}

void GpuEngine::upload(const Frame& src, GpuFrame& dst) {
    ctx_->UpdateSubresource(dst.y.Get(), 0, nullptr, src.y.data(), src.W, 0);
    ctx_->UpdateSubresource(dst.uv.Get(), 0, nullptr, src.uv.data(), src.W, 0);
}

void GpuEngine::download(const GpuFrame& src, Frame& dst) {
    ctx_->CopyResource(stage_y_.Get(), src.y.Get());
    ctx_->CopyResource(stage_uv_.Get(), src.uv.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    ctx_->Map(stage_y_.Get(), 0, D3D11_MAP_READ, 0, &m);
    for (int r = 0; r < H_; r++) std::memcpy(&dst.y[(size_t)r * W_], (uint8_t*)m.pData + (size_t)r * m.RowPitch, W_);
    ctx_->Unmap(stage_y_.Get(), 0);
    ctx_->Map(stage_uv_.Get(), 0, D3D11_MAP_READ, 0, &m);
    for (int r = 0; r < H_ / 2; r++) std::memcpy(&dst.uv[(size_t)r * W_], (uint8_t*)m.pData + (size_t)r * m.RowPitch, W_);
    ctx_->Unmap(stage_uv_.Get(), 0);
}

void GpuEngine::set_params(int t, int pass, int count_scene) {
    D3D11_MAPPED_SUBRESOURCE m;
    ctx_->Map(params_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
    Params p{W_, H_, bw_, bh_, cw_, ch_, t, pass, count_scene, {}};
    std::memcpy(m.pData, &p, sizeof p);
    ctx_->Unmap(params_.Get(), 0);
}

void GpuEngine::dispatch(ID3D11ComputeShader* cs, int gx, int gy, std::initializer_list<ID3D11ShaderResourceView*> srvs,
                         std::initializer_list<ID3D11UnorderedAccessView*> uavs) {
    ID3D11ShaderResourceView* s[8] = {};
    ID3D11UnorderedAccessView* u[8] = {};
    int ns = 0, nu = 0;
    for (auto* p : srvs) s[ns++] = p;
    for (auto* p : uavs) u[nu++] = p;
    ctx_->CSSetShader(cs, nullptr, 0);
    ctx_->CSSetConstantBuffers(0, 1, params_.GetAddressOf());
    ctx_->CSSetShaderResources(0, 8, s);
    ctx_->CSSetUnorderedAccessViews(0, 8, u, nullptr);
    ctx_->Dispatch(gx, gy, 1);
    ID3D11ShaderResourceView* ns8[8] = {};
    ID3D11UnorderedAccessView* nu8[8] = {};
    ctx_->CSSetShaderResources(0, 8, ns8);
    ctx_->CSSetUnorderedAccessViews(0, 8, nu8, nullptr);
}

void GpuEngine::estimate(GpuFrame& X, GpuFrame& Y, GpuBuffer& temporal, GpuBuffer& out, bool count_scene) {
    set_params(0, 0, 0);
    dispatch(cs_coarse_.Get(), bw_, bh_, {X.coarse_srv.Get(), Y.coarse_srv.Get()}, {coarse_vec_.uav.Get()});
    // Global candidates: most common coarse vector -> modes[0], most common previous-field vector -> modes[1].
    UINT zero[4] = {};
    int groups = (bw_ * bh_ + 63) / 64;
    ctx_->ClearUnorderedAccessViewUint(hist_.uav.Get(), zero);
    set_params(0, 0, 0);
    dispatch(cs_hist_.Get(), groups, 1, {coarse_vec_.srv.Get(), nullptr}, {hist_.uav.Get()});
    dispatch(cs_argmax_.Get(), 1, 1, {}, {hist_.uav.Get(), modes_.uav.Get()});
    ctx_->ClearUnorderedAccessViewUint(hist_.uav.Get(), zero);
    set_params(0, 1, 1);
    dispatch(cs_hist_.Get(), groups, 1, {nullptr, temporal.srv.Get()}, {hist_.uav.Get()});
    dispatch(cs_argmax_.Get(), 1, 1, {}, {hist_.uav.Get(), modes_.uav.Get()});

    set_params(0, 1, 0);
    dispatch(cs_me_.Get(), bw_, bh_, {X.y_srv.Get(), Y.y_srv.Get(), temporal.srv.Get(), coarse_vec_.srv.Get(), nullptr, modes_.srv.Get()},
             {p1_.uav.Get()});
    set_params(0, 2, count_scene ? 1 : 0);
    dispatch(cs_me_.Get(), bw_, bh_, {X.y_srv.Get(), Y.y_srv.Get(), nullptr, nullptr, p1_.srv.Get()},
             {nullptr, out.uav.Get(), scene_.uav.Get()});
}

void GpuEngine::push_frame(GpuFrame* f) {
    A_ = B_;
    B_ = f;
    set_params(0, 0, 0);
    dispatch(cs_down_.Get(), (cw_ + 7) / 8, (ch_ + 7) / 8, {B_->y_srv.Get()}, {B_->coarse_uav.Get()});
    if (!A_) return;
    std::swap(prev_fwd_, fwd_);
    std::swap(prev_bwd_, bwd_);
    UINT zero[4] = {};
    ctx_->ClearUnorderedAccessViewUint(scene_.uav.Get(), zero);
    estimate(*A_, *B_, prev_fwd_, fwd_, true);
    estimate(*B_, *A_, prev_bwd_, bwd_, false);
}

void GpuEngine::interpolate(int t, GpuFrame& out) {
    set_params(t, 0, 0);
    dispatch(cs_interp_.Get(), bw_, bh_,
             {A_->y_srv.Get(), B_->y_srv.Get(), A_->uv_srv.Get(), B_->uv_srv.Get(), fwd_.srv.Get(), bwd_.srv.Get(), scene_.srv.Get()},
             {out.y_uav.Get(), out.uv_uav.Get()});
}

void GpuEngine::begin_timer() {
    ctx_->Begin(q_disjoint_.Get());
    ctx_->End(q_begin_.Get());
}

double GpuEngine::end_timer_ms() {
    ctx_->End(q_end_.Get());
    ctx_->End(q_disjoint_.Get());
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    while (ctx_->GetData(q_disjoint_.Get(), &dj, sizeof dj, 0) != S_OK) {}
    UINT64 a = 0, b = 0;
    while (ctx_->GetData(q_begin_.Get(), &a, sizeof a, 0) != S_OK) {}
    while (ctx_->GetData(q_end_.Get(), &b, sizeof b, 0) != S_OK) {}
    if (dj.Disjoint) return -1;
    return (double)(b - a) * 1000.0 / (double)dj.Frequency;
}

void GpuEngine::finish() {
    ctx_->End(q_event_.Get());
    BOOL done = FALSE;
    while (ctx_->GetData(q_event_.Get(), &done, sizeof done, 0) != S_OK) {}
}

}  // namespace mcfi
