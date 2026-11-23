#include "win/screen_capture.h"
#include "video/convert.h"

#include <d2d1.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <format>
#include <functional>
#include <map>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace win {

namespace {
// A game keeping the GPU busy made each capture pass (copy, pointer, scaling,
// read back) wait behind its frames: 100-300 ms per picture, 3 pictures a
// second (2026-11-23 20:33-20:35, the pad's own menus fine meanwhile). Like
// screen recorders: our GPU work goes first (device thread priority, and the
// process's GPU scheduling class: "high" works without admin rights,
// "realtime" needs them).
void RaiseGpuPriority(ID3D11Device* dev, const std::function<void(const std::string&)>& log) {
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
}  // namespace

using Microsoft::WRL::ComPtr;

namespace {
constexpr int kW = 854, kH = 480;

// GDI device name ("\\.\DISPLAY1") -> monitor friendly name ("DELL U2720Q").
std::map<std::wstring, std::wstring> FriendlyNames() {
  std::map<std::wstring, std::wstring> r;
  UINT32 np = 0, nm = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return r;
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS) return r;
  for (UINT32 i = 0; i < np; ++i) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
    src.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(src), paths[i].sourceInfo.adapterId, paths[i].sourceInfo.id};
    DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
    tgt.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(tgt), paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
    if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS && DisplayConfigGetDeviceInfo(&tgt.header) == ERROR_SUCCESS)
      r[src.viewGdiDeviceName] = tgt.monitorFriendlyDeviceName;
  }
  return r;
}

// Downscaling for the GamePad picture: separable Lanczos-3 on the GPU (a
// horizontal pass into a float texture, then a vertical one into the picture
// area), with the kernel widened by the scale factor so that it filters out
// what 854x480 cannot show. The D3D11 video processor scaled 1920x1080 with
// barely any filtering: broken, jagged letters and shimmering edges in
// motion (compared with ffmpeg's Lanczos on the same screenshot, 2026-11-23).
const char kScaleHlsl[] = R"(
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
    od.Width = kW;
    od.Height = kH;
    D3D11_TEXTURE2D_DESC yd{kW, kH * 3 / 2, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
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
    vp = {0, 0, (float)kW, (float)(kH * 3 / 2), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->PSSetShader(psYuv.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, outView.GetAddressOf());
    ctx->Draw(3, 0);
    ctx->PSSetShaderResources(0, 1, &none);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    ctx->CopyResource(staging.Get(), yuv.Get());
  }
};
}  // namespace

std::vector<MonitorInfo> ListMonitors() {
  std::vector<MonitorInfo> v;
  auto names = FriendlyNames();
  struct Ctx {
    std::vector<MonitorInfo>* v;
    std::map<std::wstring, std::wstring>* names;
  } ctx{&v, &names};
  EnumDisplayMonitors(
      nullptr, nullptr,
      [](HMONITOR h, HDC, LPRECT, LPARAM p) -> BOOL {
        auto& c = *(Ctx*)p;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(h, &mi)) return TRUE;
        MonitorInfo m;
        m.handle = h;
        m.rect = mi.rcMonitor;
        m.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        auto it = c.names->find(mi.szDevice);
        m.name = it != c.names->end() && !it->second.empty() ? it->second : std::wstring(L"Écran");
        c.v->push_back(m);
        return TRUE;
      },
      (LPARAM)&ctx);
  // Primary first, then left to right.
  std::stable_sort(v.begin(), v.end(), [](const MonitorInfo& a, const MonitorInfo& b) {
    if (a.primary != b.primary) return a.primary;
    return a.rect.left < b.rect.left;
  });
  return v;
}

bool MonitorThumbnail(const MonitorInfo& m, int w, int h, std::vector<uint8_t>& bgra) {
  HDC screen = GetDC(nullptr);
  HDC mem = CreateCompatibleDC(screen);
  BITMAPINFO bi{};
  bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
  void* bits = nullptr;
  HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  bool ok = false;
  if (dib && bits) {
    HGDIOBJ old = SelectObject(mem, dib);
    int rw = m.rect.right - m.rect.left, rh = m.rect.bottom - m.rect.top;
    float s = std::min((float)w / rw, (float)h / rh);
    int dw = (int)(rw * s), dh = (int)(rh * s);
    PatBlt(mem, 0, 0, w, h, BLACKNESS);
    SetStretchBltMode(mem, HALFTONE);
    SetBrushOrgEx(mem, 0, 0, nullptr);
    ok = StretchBlt(mem, (w - dw) / 2, (h - dh) / 2, dw, dh, screen, m.rect.left, m.rect.top, rw, rh, SRCCOPY | CAPTUREBLT);
    GdiFlush();
    bgra.assign((uint8_t*)bits, (uint8_t*)bits + (size_t)w * h * 4);
    for (size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;
    SelectObject(mem, old);
    DeleteObject(dib);
  }
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  return ok;
}

bool ScreenCapture::Start(const MonitorInfo& m, OnFrame onFrame) {
  Stop();
  mon_ = m;
  onFrame_ = std::move(onFrame);
  stop_ = false;
  thread_ = std::thread(&ScreenCapture::Run, this);
  return true;
}

void ScreenCapture::Stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
}

void ScreenCapture::Repeat() { repeat_ = true; }

bool ScreenCapture::MapToScreen(float x, float y, POINT* pt) const {
  float px = x * kW - dstX_, py = y * kH - dstY_;
  if (px < 0 || py < 0 || px >= dstW_ || py >= dstH_) return false;
  // Where the monitor is now (the screens may have been rearranged since the
  // duplication started).
  RECT rc = mon_.rect;
  MONITORINFO mi{sizeof(mi)};
  if (GetMonitorInfoW(mon_.handle, &mi)) rc = mi.rcMonitor;
  int rw = rc.right - rc.left, rh = rc.bottom - rc.top;
  pt->x = rc.left + (LONG)(px / dstW_ * rw);
  pt->y = rc.top + (LONG)(py / dstH_ * rh);
  return true;
}

void ScreenCapture::Run() {
  SetThreadDescription(GetCurrentThread(), L"screen-capture");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  while (!stop_) {
    // ---- setup (again after a mode change, a lost duplication, ...)
    ComPtr<IDXGIFactory1> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output;
    DXGI_OUTPUT_DESC outDesc{};
    for (UINT a = 0; factory && !output && factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf()) == S_OK; ++a) {
      ComPtr<IDXGIOutput> o;
      for (UINT i = 0; adapter->EnumOutputs(i, o.ReleaseAndGetAddressOf()) == S_OK; ++i) {
        DXGI_OUTPUT_DESC d;
        if (SUCCEEDED(o->GetDesc(&d)) && d.Monitor == mon_.handle) {
          o.As(&output);
          outDesc = d;
          break;
        }
      }
    }
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIOutputDuplication> dup;
    if (output)
      D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                        D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (dev) RaiseGpuPriority(dev.Get(), [this](const std::string& s) { Log(s); });
    HRESULT hr = dev ? output->DuplicateOutput(dev.Get(), &dup) : E_FAIL;
    if (FAILED(hr)) {
      Log(std::format("capture d'écran : impossible de dupliquer l'écran (0x{:08x}), nouvel essai", (uint32_t)hr));
      for (int i = 0; i < 10 && !stop_; ++i) Sleep(100);
      continue;
    }
    DXGI_OUTDUPL_DESC dd;
    dup->GetDesc(&dd);
    UINT W = dd.ModeDesc.Width, H = dd.ModeDesc.Height;

    // Clean copy of the desktop, and the same with the pointer drawn in.
    D3D11_TEXTURE2D_DESC td{W, H, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> clean, composed;
    dev->CreateTexture2D(&td, nullptr, &clean);
    dev->CreateTexture2D(&td, nullptr, &composed);
    ComPtr<ID2D1Factory> d2f;
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2f.GetAddressOf());
    ComPtr<IDXGISurface> surf;
    composed.As(&surf);
    ComPtr<ID2D1RenderTarget> d2;
    if (d2f && surf)
      d2f->CreateDxgiSurfaceRenderTarget(
          surf.Get(),
          D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                       D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96),
          &d2);

    // Video processor: only for rotated screens or if the Lanczos scaler
    // (GpuScaler, scaling and I420 conversion on the GPU) cannot be set up.
    // It scales to 854x480 BGRA, converted on the CPU with 2x2 averaged
    // chroma (video::BgraToI420): its own NV12 output left red/blue fringes on
    // every edge (chroma sited/sampled off the luma, 2026-11-23).
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    dev.As(&vdev);
    ctx.As(&vctx);
    ComPtr<ID3D11VideoProcessorEnumerator> ven;
    ComPtr<ID3D11VideoProcessor> vp;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {60, 1}, W, H, {60, 1}, kW, kH,
                                          D3D11_VIDEO_USAGE_PLAYBACK_NORMAL};
    if (vdev) vdev->CreateVideoProcessorEnumerator(&cd, &ven);
    if (ven) vdev->CreateVideoProcessor(ven.Get(), 0, &vp);
    UINT outFmtFlags = 0;
    const bool bgraOut = ven && SUCCEEDED(ven->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &outFmtFlags)) &&
                         (outFmtFlags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT);
    D3D11_TEXTURE2D_DESC od{kW, kH, 1, 1, bgraOut ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_NV12, {1, 0},
                            D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    ComPtr<ID3D11Texture2D> nv12, staging;
    dev->CreateTexture2D(&od, nullptr, &nv12);
    od.Usage = D3D11_USAGE_STAGING;
    od.BindFlags = 0;
    od.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&od, nullptr, &staging);
    ComPtr<ID3D11VideoProcessorOutputView> ov;
    ComPtr<ID3D11VideoProcessorInputView> iv;
    if (vp && nv12) {
      D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{D3D11_VPOV_DIMENSION_TEXTURE2D};
      vdev->CreateVideoProcessorOutputView(nv12.Get(), ven.Get(), &ovd, &ov);
      D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{0, D3D11_VPIV_DIMENSION_TEXTURE2D, {0, 0}};
      vdev->CreateVideoProcessorInputView(composed.Get(), ven.Get(), &ivd, &iv);
    }
    if (!vp || !ov || !iv || !staging || !d2) {
      Log("capture d'écran : processeur vidéo indisponible");
      for (int i = 0; i < 20 && !stop_; ++i) Sleep(100);
      continue;
    }
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{}, out{};
    in.RGB_Range = 0;  // full
    if (bgraOut) {
      out.RGB_Range = 0;  // full-range RGB out, converted by BgraToI420
    } else {
      out.YCbCr_Matrix = 0;  // BT.601
      out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    }
    vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &in);
    vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &out);
    // A rotated (portrait) screen is duplicated in the panel's own orientation:
    // turn it back upright.
    bool sideways = dd.Rotation == DXGI_MODE_ROTATION_ROTATE90 || dd.Rotation == DXGI_MODE_ROTATION_ROTATE270;
    if (dd.Rotation == DXGI_MODE_ROTATION_ROTATE90)
      vctx->VideoProcessorSetStreamRotation(vp.Get(), 0, TRUE, D3D11_VIDEO_PROCESSOR_ROTATION_90);
    else if (dd.Rotation == DXGI_MODE_ROTATION_ROTATE180)
      vctx->VideoProcessorSetStreamRotation(vp.Get(), 0, TRUE, D3D11_VIDEO_PROCESSOR_ROTATION_180);
    else if (dd.Rotation == DXGI_MODE_ROTATION_ROTATE270)
      vctx->VideoProcessorSetStreamRotation(vp.Get(), 0, TRUE, D3D11_VIDEO_PROCESSOR_ROTATION_270);
    UINT VW = sideways ? H : W, VH = sideways ? W : H;  // upright size
    // Touch maps to the output's real desktop rectangle.
    if (outDesc.DesktopCoordinates.right > outDesc.DesktopCoordinates.left) mon_.rect = outDesc.DesktopCoordinates;
    float s = std::min((float)kW / VW, (float)kH / VH);
    int dw = std::min(kW, (int)(VW * s + 0.5f)) & ~1, dh = std::min(kH, (int)(VH * s + 0.5f)) & ~1;
    // A couple of pixels short of the frame (1920x1080 -> 852x480): fill it
    // (a 0.2 % stretch) rather than leave a black line at the edge.
    if (kW - dw <= 4) dw = kW;
    if (kH - dh <= 4) dh = kH;
    RECT dst{((kW - dw) / 2) & ~1, ((kH - dh) / 2) & ~1, 0, 0};
    dst.right = dst.left + dw;
    dst.bottom = dst.top + dh;
    dstX_ = (float)dst.left;
    dstY_ = (float)dst.top;
    dstW_ = (float)dw;
    dstH_ = (float)dh;
    RECT all{0, 0, kW, kH};
    vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &all);
    vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dst);
    D3D11_VIDEO_COLOR black{};
    if (bgraOut) black.RGBA = {0.f, 0.f, 0.f, 1.f};
    else black.YCbCr = {16 / 255.f, 0.5f, 0.5f, 1.f};
    vctx->VideoProcessorSetOutputBackgroundColor(vp.Get(), bgraOut ? FALSE : TRUE, &black);
    vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);
    Log(std::format("screen capture: {}x{} rotation {}, desktop ({},{})-({},{}), picture {}x{} at ({},{}), {}", W, H,
                    (int)dd.Rotation, mon_.rect.left, mon_.rect.top, mon_.rect.right, mon_.rect.bottom, dw, dh,
                    dst.left, dst.top, bgraOut ? "BGRA out" : "NV12 out (fallback)"));
    // Lanczos scaling on the GPU (upright screens; the video processor stays
    // for rotated ones and as a fallback).
    GpuScaler scaler;
    const bool useScaler = !sideways && dd.Rotation != DXGI_MODE_ROTATION_ROTATE180 &&
                           scaler.Init(dev.Get(), composed.Get(), W, H, dst);
    Log(useScaler ? "screen capture: Lanczos scaling" : "screen capture: video processor scaling");

    // Pointer.
    bool ptrVisible = false;
    POINT ptrPos{};
    std::vector<uint8_t> shapeBuf;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape{};
    ComPtr<ID2D1Bitmap> ptrBmp;
    POINT hot{};

    bool have = false;
    LARGE_INTEGER qf;
    QueryPerformanceFrequency(&qf);
    int64_t costSum = 0, costMax = 0, costN = 0;
    ULONGLONG costLog = GetTickCount64();
    // At most one picture every 11 ms: the pad shows 59.94 a second, and the
    // pointer alone is reported at the mouse's rate (up to 1000 Hz), each
    // update a full GPU pass (copy, pointer, scaling, read back): moving the
    // mouse kept the GPU busy enough to make the user's graphics card whine.
    // Updates in between are gathered; the latest goes out when it is time.
    const int64_t minGap = qf.QuadPart * 11 / 1000;
    int64_t lastOut = 0;
    bool pending = false;
    while (!stop_) {
      DXGI_OUTDUPL_FRAME_INFO fi{};
      ComPtr<IDXGIResource> res;
      UINT waitMs = 50;
      if (pending) {
        LARGE_INTEGER n;
        QueryPerformanceCounter(&n);
        const int64_t left = lastOut + minGap - n.QuadPart;
        waitMs = left <= 0 ? 0 : (UINT)std::max<int64_t>(1, left * 1000 / qf.QuadPart);
      }
      hr = waitMs ? dup->AcquireNextFrame(waitMs, &fi, &res) : DXGI_ERROR_WAIT_TIMEOUT;
      LARGE_INTEGER t0;
      QueryPerformanceCounter(&t0);
      if (GetTickCount64() - costLog >= 30000) {
        // Diagnostics: desktop update -> picture handed to the streamer (mostly
      // waiting for the GPU: the passes take 0.2-0.9 ms).
        if (costN)
          Log(std::format("screen capture: {} pictures in 30 s, processing avg {} us max {} us", costN,
                          costSum / costN, costMax));
        costSum = costMax = costN = 0;
        costLog = GetTickCount64();
      }
      const bool acquired = hr != DXGI_ERROR_WAIT_TIMEOUT;
      const bool due = !acquired && pending && t0.QuadPart - lastOut >= minGap;  // (gathered updates: their turn)
      if (!acquired && !due) {
        if (repeat_.exchange(false) && have) {
          std::vector<uint8_t> f;
          {
            std::lock_guard l(lastMutex_);
            f = last_;
          }
          onFrame_(std::move(f));
        }
        continue;
      }
      if (acquired) {
        if (FAILED(hr)) break;  // access lost (mode change, secure desktop...): set up again
        bool newImage = fi.AccumulatedFrames > 0 || fi.LastPresentTime.QuadPart != 0;
        bool ptrChanged = fi.LastMouseUpdateTime.QuadPart != 0;
        if (ptrChanged) {
          ptrVisible = fi.PointerPosition.Visible != 0;
          ptrPos = fi.PointerPosition.Position;
        }
        if (fi.PointerShapeBufferSize) {
          shapeBuf.resize(fi.PointerShapeBufferSize);
          UINT got = 0;
          if (SUCCEEDED(dup->GetFramePointerShape((UINT)shapeBuf.size(), shapeBuf.data(), &got, &shape))) {
            // To premultiplied BGRA.
            bool mono = shape.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
            UINT w = shape.Width, h = mono ? shape.Height / 2 : shape.Height;
            std::vector<uint32_t> px(w * h);
            for (UINT y = 0; y < h; ++y)
              for (UINT x = 0; x < w; ++x) {
                uint32_t c = 0;
                if (mono) {
                  int andBit = (shapeBuf[y * shape.Pitch + x / 8] >> (7 - x % 8)) & 1;
                  int xorBit = (shapeBuf[(y + h) * shape.Pitch + x / 8] >> (7 - x % 8)) & 1;
                  if (!andBit) c = xorBit ? 0xFFFFFFFF : 0xFF000000;
                  else if (xorBit) c = 0xFF000000;  // "invert": drawn black
                } else {
                  uint32_t v = *(uint32_t*)&shapeBuf[y * shape.Pitch + x * 4];
                  uint32_t a = v >> 24;
                  if (shape.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                    c = a == 0 ? (v | 0xFF000000) : ((v & 0xFFFFFF) ? 0xFF000000 : 0);
                  } else {
                    uint32_t r = ((v >> 16) & 0xff) * a / 255, g = ((v >> 8) & 0xff) * a / 255, b = (v & 0xff) * a / 255;
                    c = a << 24 | r << 16 | g << 8 | b;
                  }
                }
                px[y * w + x] = c;
              }
            ptrBmp.Reset();
            d2->CreateBitmap({w, h}, px.data(), w * 4,
                             D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)),
                             &ptrBmp);
            hot = {(LONG)shape.HotSpot.x, (LONG)shape.HotSpot.y};
            ptrChanged = true;
          }
        }
        if (newImage && res) {
          ComPtr<ID3D11Texture2D> desk;
          res.As(&desk);
          if (desk) ctx->CopyResource(clean.Get(), desk.Get());
          have = true;
        }
        dup->ReleaseFrame();
        if (!have || (!newImage && !ptrChanged && !pending)) continue;
        pending = true;
        if (t0.QuadPart - lastOut < minGap) continue;
      }
      pending = false;
      lastOut = t0.QuadPart;

      ctx->CopyResource(composed.Get(), clean.Get());
      if (ptrVisible && ptrBmp) {
        auto sz = ptrBmp->GetSize();
        d2->BeginDraw();
        float x = (float)(ptrPos.x), y = (float)(ptrPos.y);
        d2->DrawBitmap(ptrBmp.Get(), {x, y, x + sz.width, y + sz.height});
        (void)hot;  // the position reported is already the shape's top-left
        d2->EndDraw();
      }
      if (useScaler) {
        scaler.Run(ctx.Get(), H);
        D3D11_MAPPED_SUBRESOURCE sm;
        if (FAILED(ctx->Map(scaler.staging.Get(), 0, D3D11_MAP_READ, 0, &sm))) continue;
        std::vector<uint8_t> i420((size_t)kW * kH * 3 / 2);
        for (int y = 0; y < kH * 3 / 2; ++y)
          memcpy(&i420[(size_t)y * kW], (const uint8_t*)sm.pData + (size_t)y * sm.RowPitch, kW);
        ctx->Unmap(scaler.staging.Get(), 0);
        LARGE_INTEGER t1;
        QueryPerformanceCounter(&t1);
        const int64_t us = (t1.QuadPart - t0.QuadPart) * 1000000 / qf.QuadPart;
        costSum += us, ++costN;
        costMax = std::max(costMax, us);
        {
          std::lock_guard l(lastMutex_);
          last_ = i420;
        }
        onFrame_(std::move(i420));
        continue;
      }
      D3D11_VIDEO_PROCESSOR_STREAM st{TRUE};
      st.pInputSurface = iv.Get();
      if (FAILED(vctx->VideoProcessorBlt(vp.Get(), ov.Get(), 0, 1, &st))) continue;
      ctx->CopyResource(staging.Get(), nv12.Get());
      D3D11_MAPPED_SUBRESOURCE m;
      if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) continue;
      std::vector<uint8_t> i420((size_t)kW * kH * 3 / 2);
      const uint8_t* src = (const uint8_t*)m.pData;
      if (bgraOut) {
        video::BgraToI420(src, (int)m.RowPitch, i420);
        ctx->Unmap(staging.Get(), 0);
        {
          std::lock_guard l(lastMutex_);
          last_ = i420;
        }
        onFrame_(std::move(i420));
        continue;
      }
      for (int y = 0; y < kH; ++y) memcpy(&i420[(size_t)y * kW], src + (size_t)y * m.RowPitch, kW);
      const uint8_t* uv = src + (size_t)m.RowPitch * kH;
      uint8_t* U = i420.data() + kW * kH;
      uint8_t* V = U + (kW / 2) * (kH / 2);
      for (int y = 0; y < kH / 2; ++y) {
        const uint8_t* row = uv + (size_t)y * m.RowPitch;
        for (int x = 0; x < kW / 2; ++x) {
          U[y * (kW / 2) + x] = row[2 * x];
          V[y * (kW / 2) + x] = row[2 * x + 1];
        }
      }
      ctx->Unmap(staging.Get(), 0);
      {
        std::lock_guard l(lastMutex_);
        last_ = i420;
      }
      onFrame_(std::move(i420));
    }
  }
}

}  // namespace win
