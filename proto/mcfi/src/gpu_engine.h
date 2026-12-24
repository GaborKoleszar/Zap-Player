// Engine B: D3D11 compute shaders on R8_UINT (luma) / R8G8_UINT (chroma) textures.
#pragma once
#include "common.h"
#include <d3d11.h>
#include <wrl/client.h>

namespace mcfi {

using Microsoft::WRL::ComPtr;

struct GpuFrame {
    ComPtr<ID3D11Texture2D> y, uv, coarse;
    ComPtr<ID3D11ShaderResourceView> y_srv, uv_srv, coarse_srv;
    ComPtr<ID3D11UnorderedAccessView> y_uav, uv_uav, coarse_uav;
};

struct GpuBuffer {
    ComPtr<ID3D11Buffer> buf;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
};

class GpuEngine {
public:
    GpuEngine(int W, int H);
    ID3D11Device* device() const { return dev_.Get(); }
    ID3D11DeviceContext* context() const { return ctx_.Get(); }

    void create_frame(GpuFrame& f);
    void upload(const Frame& src, GpuFrame& dst);
    void download(const GpuFrame& src, Frame& dst);

    void push_frame(GpuFrame* f);
    void interpolate(int t256, GpuFrame& out);

    // Waits for the GPU and returns the GPU time spent between begin_timer() and end_timer().
    void begin_timer();
    double end_timer_ms();
    void finish();  // blocks until the GPU is idle

private:
    void dispatch(ID3D11ComputeShader* cs, int gx, int gy, std::initializer_list<ID3D11ShaderResourceView*> srvs,
                  std::initializer_list<ID3D11UnorderedAccessView*> uavs);
    void set_params(int t, int pass, int count_scene);
    void estimate(GpuFrame& X, GpuFrame& Y, GpuBuffer& temporal, GpuBuffer& out, bool count_scene);
    GpuBuffer make_buffer(UINT elem_size, UINT count, bool raw);

    int W_, H_, bw_, bh_, cw_, ch_;
    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<ID3D11ComputeShader> cs_down_, cs_coarse_, cs_me_, cs_interp_, cs_hist_, cs_argmax_;
    ComPtr<ID3D11Buffer> params_;
    GpuBuffer hist_, modes_, coarse_vec_, p1_, fwd_, bwd_, prev_fwd_, prev_bwd_, scene_;
    ComPtr<ID3D11Texture2D> stage_y_, stage_uv_;
    ComPtr<ID3D11Query> q_disjoint_, q_begin_, q_end_, q_event_;
    GpuFrame* A_ = nullptr;
    GpuFrame* B_ = nullptr;
};

}  // namespace mcfi
