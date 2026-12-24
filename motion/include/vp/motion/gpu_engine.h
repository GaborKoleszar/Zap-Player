// Motion-compensated interpolation with D3D11 compute shaders (precompiled at build time).
// Frames live in slots; mpv renders straight into a slot's textures, and nothing is copied
// back to the CPU.
#pragma once
#include <d3d11.h>
#include <wrl/client.h>

#include <string>

#include "math.h"

namespace vp::motion {

class GpuEngine {
public:
    static constexpr int kSlots = Timeline::kSlots;
    static constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    // Creates the shaders and shared buffers. Check ok() afterwards; error() says why not.
    explicit GpuEngine(ID3D11Device* device);
    bool ok() const { return ok_; }
    const std::string& error() const { return error_; }

    // (Re)creates every per-slot texture at this size; forgets all frames.
    void resize(int w, int h);
    int width() const { return w_; }
    int height() const { return h_; }

    // Render targets for a slot: the picture as shown, and the same picture without subtitles.
    ID3D11Texture2D* full(int slot) const { return slots_[slot].full.Get(); }
    ID3D11Texture2D* clean(int slot) const { return slots_[slot].clean.Get(); }
    // Call after the slot's textures hold a new frame. `overlay`: clean() was rendered too.
    // `previous`: slot of the frame before it in the same run, or -1; when given, the motion
    // between the two is estimated now.
    void add_frame(int slot, bool overlay, int previous);
    // Writes the picture at phase t (1..255) between slots a and b (b added right after a)
    // into output().
    void interpolate(int a, int b, int t256);
    ID3D11Texture2D* output() const { return output_.Get(); }

private:
    struct Buffer {
        Microsoft::WRL::ComPtr<ID3D11Buffer> buf;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    };
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> full, clean, luma, coarse;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> full_srv, clean_srv, luma_srv, coarse_srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> luma_uav, coarse_uav;
        Buffer fwd, bwd, scene;  // motion from the previous slot to this one
        bool overlay = false;
        bool has_fields = false;
    };
    Buffer make_buffer(UINT elem, UINT count, bool raw);
    void set_params(int t, int pass, int slot_arg, int overlay);
    void dispatch(ID3D11ComputeShader* cs, UINT gx, UINT gy, std::initializer_list<ID3D11ShaderResourceView*> srvs,
                  std::initializer_list<ID3D11UnorderedAccessView*> uavs);
    void estimate(Slot& x, Slot& y, const Buffer& temporal, Buffer& out, Buffer* scene);
    void fail(const char* what, HRESULT hr);

    bool ok_ = false;
    std::string error_;
    Microsoft::WRL::ComPtr<ID3D11Device> dev_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_luma_, cs_down_, cs_coarse_, cs_hist_, cs_argmax_, cs_me_, cs_pick_, cs_interp_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> params_;
    Buffer coarse_vec_, p1_, hist_, modes_, zero_field_;
    Buffer pick_;  // per block of the interpolated picture: vector and mode (cs_pick -> cs_interp)
    Slot slots_[kSlots];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> output_uav_;
    int w_ = 0, h_ = 0, pw_ = 0, ph_ = 0, bw_ = 0, bh_ = 0, cw_ = 0, ch_ = 0;
};

}  // namespace vp::motion
