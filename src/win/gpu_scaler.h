#pragma once
// GPU picture pipeline shared by the screen capture (duplication) and the
// window capture (Second espace): Lanczos-3 downscaling into the 854x480
// picture and BT.601 I420 conversion, on the GPU.
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdio>
#include <format>
#include <functional>
#include <string>

#pragma comment(lib, "d3dcompiler.lib")

namespace win {

using Microsoft::WRL::ComPtr;

namespace gpu {
constexpr int kW = 854, kH = 480;
}

// A game keeping the GPU busy made each capture pass (copy, pointer, scaling,
// read back) wait behind its frames: 100-300 ms per picture, 3 pictures a
// second (2026-11-23 20:33-20:35, the pad's own menus fine meanwhile). Like
// screen recorders: our GPU work goes first (device thread priority, and the
// process's GPU scheduling class: "high" works without admin rights,
// "realtime" needs them).
inline void RaiseGpuPriority(ID3D11Device* dev, const std::function<void(const std::string&)>& log) {
  static bool processDone = false;
  if (!processDone) {
    processDone = true;
    using SetClassFn = LONG(WINAPI*)(HANDLE, int);
    auto fn = (SetClassFn)GetProcAddress(GetModuleHandleW(L"gdi32.dll"), "D3DKMTSetProcessSchedulingPriorityClass");
    if (fn) {
      // D3DKMT_SCHEDULINGPRIORITYCLASS: 4 high, 5 realtime.
      LONG st = fn(GetCurrentProcess(), 5);
      if (st != 0) st = fn(GetCurrentProcess(), 4) == 0 ? 1 : st;
      log(st == 0 ? "screen capture: GPU scheduling class realtime"
                  : st == 1 ? "screen capture: GPU scheduling class high"
                            : std::format("screen capture: GPU scheduling class unchanged (0x{:08x})", (uint32_t)st));
    }
  }
  Microsoft::WRL::ComPtr<IDXGIDevice> dx;
  if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dx)))) {
    HRESULT hr = dx->SetGPUThreadPriority(7);
    if (FAILED(hr)) hr = dx->SetGPUThreadPriority(2);
    INT pr = 0;
    dx->GetGPUThreadPriority(&pr);
    log(std::format("screen capture: GPU thread priority {}", pr));
  }
}

// Downscaling for the GamePad picture: separable Lanczos-3 on the GPU (a
// horizontal pass into a float texture, then a vertical one into the picture
// area), with the kernel widened by the scale factor so that it filters out
// what 854x480 cannot show. The D3D11 video processor scaled 1920x1080 with
// barely any filtering: broken, jagged letters and shimmering edges in
// motion (compared with ffmpeg's Lanczos on the same screenshot, 2026-11-23).
inline constexpr char kScaleHlsl[] = R"(
cbuffer P : register(b0) {
  float scale;     // source pixels per output pixel along the pass axis
  int axis;        // 0 horizontal, 1 vertical
  int2 srcSize;
  int2 origin;     // top-left of the picture area in the render target
  int2 pad;
};
Texture2D<float4> src : register(t0);
void vs(uint id : SV_VertexID, out float4 pos : SV_Position) {
  float2 t = float2((id << 1) & 2, id & 2);
  pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float lanczos3(float x) {
  x = abs(x);
  if (x < 1e-4) return 1;
  if (x >= 3) return 0;
  float px = 3.14159265 * x;
  return 3 * sin(px) * sin(px / 3) / (px * px);
}
float4 ps(float4 pos : SV_Position) : SV_Target {
  int2 o = int2(pos.xy) - origin;
  float s = max(scale, 1.0);
  float c = ((axis == 0 ? o.x : o.y) + 0.5) * scale - 0.5;
  int n = axis == 0 ? srcSize.x : srcSize.y;
  int i0 = (int)ceil(c - 3 * s), i1 = (int)floor(c + 3 * s);
  float4 acc = 0;
  float wsum = 0;
  [loop] for (int i = i0; i <= i1; ++i) {
    float w = lanczos3((i - c) / s);
    int k = clamp(i, 0, n - 1);
    acc += w * src.Load(int3(axis == 0 ? int2(k, o.y) : int2(o.x, k), 0));
    wsum += w;
  }
  return float4((acc / wsum).rgb, 1);
}
// RGB (854x480) -> I420 laid out as one 854x720 R8 picture: rows 0-479 Y,
// then U (427x240 = 120 rows of 854) and V. BT.601 limited range, chroma the
// average of each 2x2 block (sited between the luma samples, as the encoder
// assumes).
Texture2D<float4> rgb : register(t0);
float4 yuv(float4 pos : SV_Position) : SV_Target {
  int2 p = int2(pos.xy);
  if (p.y < 480) {
    float3 c = saturate(rgb.Load(int3(p, 0)).rgb);
    return (16 + dot(c, float3(65.481, 128.553, 24.966))) / 255;
  }
  int i = (p.y - 480) * 854 + p.x;
  bool isV = i >= 427 * 240;
  if (isV) i -= 427 * 240;
  int2 q = int2(i % 427, i / 427) * 2;
  float3 c = saturate(rgb.Load(int3(q, 0)).rgb) + saturate(rgb.Load(int3(q + int2(1, 0), 0)).rgb) +
             saturate(rgb.Load(int3(q + int2(0, 1), 0)).rgb) + saturate(rgb.Load(int3(q + int2(1, 1), 0)).rgb);
  c *= 0.25;
  float v = isV ? dot(c, float3(112, -93.786, -18.214)) : dot(c, float3(-37.797, -74.203, 112));
  return (128 + v) / 255;
}
)";

struct GpuScaler {
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps, psYuv;
  ComPtr<ID3D11Buffer> cb[2];
  ComPtr<ID3D11Texture2D> mid, out, yuv, staging;
  ComPtr<ID3D11ShaderResourceView> srcView, midView, outView;
  ComPtr<ID3D11RenderTargetView> midRtv, outRtv, yuvRtv;
  RECT dst{};

  bool Init(ID3D11Device* dev, ID3D11Texture2D* src, UINT W, UINT H, RECT d) {
    dst = d;
    const int dw = d.right - d.left, dh = d.bottom - d.top;
    ComPtr<ID3DBlob> vsb, psb, yb;
    if (FAILED(D3DCompile(kScaleHlsl, sizeof(kScaleHlsl) - 1, "scale", nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vsb, nullptr)) ||
        FAILED(D3DCompile(kScaleHlsl, sizeof(kScaleHlsl) - 1, "scale", nullptr, nullptr, "ps", "ps_4_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psb, nullptr)) ||
        FAILED(D3DCompile(kScaleHlsl, sizeof(kScaleHlsl) - 1, "scale", nullptr, nullptr, "yuv", "ps_4_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &yb, nullptr)))
      return false;
    if (FAILED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs)) ||
        FAILED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps)) ||
        FAILED(dev->CreatePixelShader(yb->GetBufferPointer(), yb->GetBufferSize(), nullptr, &psYuv)))
      return false;
    struct Params {
      float scale;
      int axis;
      int srcW, srcH, ox, oy, pad[2];
    } prm[2] = {{(float)W / dw, 0, (int)W, (int)H, 0, 0, {}}, {(float)H / dh, 1, dw, (int)H, (int)d.left, (int)d.top, {}}};
    for (int i = 0; i < 2; ++i) {
      D3D11_BUFFER_DESC bd{sizeof(Params), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
      D3D11_SUBRESOURCE_DATA init{&prm[i], 0, 0};
      if (FAILED(dev->CreateBuffer(&bd, &init, &cb[i]))) return false;
    }
    D3D11_TEXTURE2D_DESC md{(UINT)dw, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_TEXTURE2D_DESC od = md;  // (float: no rounding before the YUV conversion)
    od.Width = gpu::kW;
    od.Height = gpu::kH;
    D3D11_TEXTURE2D_DESC yd{gpu::kW, gpu::kH * 3 / 2, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    D3D11_TEXTURE2D_DESC sd = yd;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(dev->CreateTexture2D(&md, nullptr, &mid)) && SUCCEEDED(dev->CreateTexture2D(&od, nullptr, &out)) &&
           SUCCEEDED(dev->CreateTexture2D(&yd, nullptr, &yuv)) && SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &staging)) &&
           SUCCEEDED(dev->CreateShaderResourceView(out.Get(), nullptr, &outView)) &&
           SUCCEEDED(dev->CreateRenderTargetView(yuv.Get(), nullptr, &yuvRtv)) &&
           SUCCEEDED(dev->CreateShaderResourceView(src, nullptr, &srcView)) &&
           SUCCEEDED(dev->CreateShaderResourceView(mid.Get(), nullptr, &midView)) &&
           SUCCEEDED(dev->CreateRenderTargetView(mid.Get(), nullptr, &midRtv)) &&
           SUCCEEDED(dev->CreateRenderTargetView(out.Get(), nullptr, &outRtv));
  }

  // Scales the source and converts it into `staging` (854x480 I420 as one
  // 854x720 R8 picture, black around the picture).
  void Run(ID3D11DeviceContext* ctx, UINT H) {
    ID3D11ShaderResourceView* none = nullptr;
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    ctx->OMSetDepthStencilState(nullptr, 0);
    ctx->RSSetState(nullptr);
    // Horizontal pass: source -> mid (picture width x source height).
    D3D11_VIEWPORT vp{0, 0, (float)(dst.right - dst.left), (float)H, 0, 1};
    ctx->OMSetRenderTargets(1, midRtv.GetAddressOf(), nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->PSSetConstantBuffers(0, 1, cb[0].GetAddressOf());
    ctx->PSSetShaderResources(0, 1, srcView.GetAddressOf());
    ctx->Draw(3, 0);
    // Vertical pass: mid -> the picture area of the output.
    const float black[4] = {0, 0, 0, 1};
    ctx->OMSetRenderTargets(1, outRtv.GetAddressOf(), nullptr);
    ctx->ClearRenderTargetView(outRtv.Get(), black);
    vp = {(float)dst.left, (float)dst.top, (float)(dst.right - dst.left), (float)(dst.bottom - dst.top), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->PSSetConstantBuffers(0, 1, cb[1].GetAddressOf());
    ctx->PSSetShaderResources(0, 1, midView.GetAddressOf());
    ctx->Draw(3, 0);
    // YUV pass: out -> yuv.
    ctx->OMSetRenderTargets(1, yuvRtv.GetAddressOf(), nullptr);
    vp = {0, 0, (float)gpu::kW, (float)(gpu::kH * 3 / 2), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->PSSetShader(psYuv.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, outView.GetAddressOf());
    ctx->Draw(3, 0);
    ctx->PSSetShaderResources(0, 1, &none);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    ctx->CopyResource(staging.Get(), yuv.Get());
  }
};

}  // namespace win
