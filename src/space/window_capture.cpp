#include "space/window_capture.h"

#include <d3d11.h>
#include <dwmapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <format>
#include <map>

#include "video/convert.h"
#include "win/gpu_scaler.h"

#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "dwmapi.lib")

namespace space {

namespace {
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wd3d = winrt::Windows::Graphics::DirectX::Direct3D11;
using Microsoft::WRL::ComPtr;
constexpr auto kFormat = winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized;

// Popups (menus, tooltips, Chrome's bookmark folders) drawn over the window
// with their transparency: their shadow and rounded corners are transparent
// (premultiplied alpha from the capture); copied as they were, they showed a
// black frame.
const char kBlendHlsl[] = R"(
Texture2D src : register(t0);
cbuffer C : register(b0) { float4 off; };  // xy: viewport origin, zw: source origin
float4 vs(uint id : SV_VertexID) : SV_Position {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps(float4 pos : SV_Position) : SV_Target {
  return src.Load(int3(int2(pos.xy - off.xy + off.zw), 0));
}
)";

struct PopupBlender {
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  ComPtr<ID3D11BlendState> blend;
  ComPtr<ID3D11Buffer> cb;
  bool Init(ID3D11Device* dev) {
    ComPtr<ID3DBlob> vsb, psb;
    if (FAILED(D3DCompile(kBlendHlsl, sizeof(kBlendHlsl) - 1, "blend", nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vsb,
                          nullptr)) ||
        FAILED(D3DCompile(kBlendHlsl, sizeof(kBlendHlsl) - 1, "blend", nullptr, nullptr, "ps", "ps_4_0", 0, 0, &psb,
                          nullptr)))
      return false;
    D3D11_BLEND_DESC bd{};
    auto& rt = bd.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_ONE;  // (premultiplied)
    rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE;
    rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_BUFFER_DESC cd{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    return SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs)) &&
           SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps)) &&
           SUCCEEDED(dev->CreateBlendState(&bd, &blend)) && SUCCEEDED(dev->CreateBuffer(&cd, nullptr, &cb));
  }
  // `srcTex` at (sx, sy), pw x ph of it, over `rtv` at (dx, dy).
  void Draw(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, ID3D11Texture2D* srcTex, int sx,
            int sy, int dx, int dy, int pw, int ph) {
    ComPtr<ID3D11ShaderResourceView> view;
    if (FAILED(dev->CreateShaderResourceView(srcTex, nullptr, &view))) return;
    const float off[4] = {(float)dx, (float)dy, (float)sx, (float)sy};
    ctx->UpdateSubresource(cb.Get(), 0, nullptr, off, 0, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    ctx->PSSetShaderResources(0, 1, view.GetAddressOf());
    ctx->OMSetBlendState(blend.Get(), nullptr, 0xffffffff);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp{(float)dx, (float)dy, (float)pw, (float)ph, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    ctx->PSSetShaderResources(0, 1, &none);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
  }
};
constexpr int kW = 854, kH = 480;

// One captured window: its latest frame, copied out of the frame pool.
struct Source {
  HWND hwnd = nullptr;
  wgc::GraphicsCaptureItem item{nullptr};
  wgc::Direct3D11CaptureFramePool pool{nullptr};
  wgc::GraphicsCaptureSession session{nullptr};
  winrt::Windows::Graphics::SizeInt32 poolSize{};
  ComPtr<ID3D11Texture2D> tex;
  int w = 0, h = 0;

  bool Open(HWND target, const wd3d::IDirect3DDevice& d3d, HANDLE wake) {
    hwnd = target;
    try {
      auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
      if (FAILED(interop->CreateForWindow(target, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item))))
        return false;
      poolSize = item.Size();
      pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(d3d, kFormat, 2, poolSize);
      session = pool.CreateCaptureSession(item);
      try {
        session.IsBorderRequired(false);  // (no yellow frame)
      } catch (...) {
      }
      try {
        session.IsCursorCaptureEnabled(false);
      } catch (...) {
      }
      pool.FrameArrived([wake](auto&&, auto&&) { SetEvent(wake); });
      session.StartCapture();
      return true;
    } catch (...) {
      return false;
    }
  }
  void Close() {
    try {
      if (session) session.Close();
      if (pool) pool.Close();
    } catch (...) {
    }
    session = nullptr;
    pool = nullptr;
    item = nullptr;
  }
  // Takes the newest frame, if any.
  bool Drain(ID3D11Device* dev, ID3D11DeviceContext* ctx, const wd3d::IDirect3DDevice& d3d) {
    bool got = false;
    try {
      for (;;) {
        auto f = pool.TryGetNextFrame();
        if (!f) break;
        auto cs = f.ContentSize();
        auto access = f.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> t;
        access->GetInterface(IID_PPV_ARGS(&t));
        if (t) {
          D3D11_TEXTURE2D_DESC d;
          t->GetDesc(&d);
          int fw = std::min<int>(cs.Width, d.Width), fh = std::min<int>(cs.Height, d.Height);
          if (!tex || w != fw || h != fh) {
            D3D11_TEXTURE2D_DESC td{(UINT)fw, (UINT)fh, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                    D3D11_BIND_SHADER_RESOURCE, 0, 0};
            tex.Reset();
            dev->CreateTexture2D(&td, nullptr, &tex);
            w = fw, h = fh;
          }
          D3D11_BOX box{0, 0, 0, (UINT)fw, (UINT)fh, 1};
          if (tex) ctx->CopySubresourceRegion(tex.Get(), 0, 0, 0, 0, t.Get(), 0, &box);
          got = true;
        }
        f = nullptr;
        if (cs.Width != poolSize.Width || cs.Height != poolSize.Height) {  // resized: the pool follows
          poolSize = cs;
          pool.Recreate(d3d, kFormat, 2, cs);
        }
      }
    } catch (...) {
    }
    return got;
  }
};

RECT FrameBounds(HWND h) {
  RECT r{};
  if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) GetWindowRect(h, &r);
  return r;
}
}  // namespace

void WindowCapture::Start(HWND main, OnFrame onFrame) {
  Stop();
  main_ = main;
  onFrame_ = std::move(onFrame);
  stop_ = false;
  {
    std::lock_guard l(mu_);
    last_.clear();
  }
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  thread_ = std::thread(&WindowCapture::Run, this);
}

void WindowCapture::Stop() {
  stop_ = true;
  if (wake_) SetEvent(wake_);
  if (thread_.joinable()) thread_.join();
  if (wake_) CloseHandle(wake_);
  wake_ = nullptr;
  main_ = nullptr;
}

void WindowCapture::SetPopups(const std::vector<HWND>& popups) {
  std::lock_guard l(mu_);
  if (popups == popups_) return;
  popups_ = popups;
  popupsChanged_ = true;
  if (wake_) SetEvent(wake_);
}

void WindowCapture::Repeat() {
  repeat_ = true;
  if (wake_) SetEvent(wake_);
}

bool WindowCapture::MapToClient(float x, float y, POINT* pt) const {
  float px = x * kW - dstX_, py = y * kH - dstY_;
  if (px < 0 || py < 0 || px >= dstW_ || py >= dstH_) return false;
  pt->x = (LONG)(px / dstW_ * srcW_);
  pt->y = (LONG)(py / dstH_ * srcH_);
  return true;
}

bool WindowCapture::Preview(int w, int h, std::vector<uint8_t>& bgra) const {
  std::vector<uint8_t> i420, full;
  {
    std::lock_guard l(mu_);
    if (last_.size() != (size_t)kW * kH * 3 / 2) return false;
    i420 = last_;
  }
  video::I420ToBgra(i420.data(), full);
  bgra.resize((size_t)w * h * 4);
  for (int y = 0; y < h; ++y) {  // (box-ish: nearest of the block centre)
    const uint8_t* row = &full[(size_t)((y * kH + kH / 2) / h) * kW * 4];
    for (int x = 0; x < w; ++x) memcpy(&bgra[((size_t)y * w + x) * 4], row + (size_t)((x * kW + kW / 2) / w) * 4, 4);
  }
  return true;
}

void WindowCapture::Run() {
  SetThreadDescription(GetCurrentThread(), L"space-capture");
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                    D3D11_SDK_VERSION, &dev, nullptr, &ctx);
  wd3d::IDirect3DDevice d3d{nullptr};
  if (dev) {
    win::RaiseGpuPriority(dev.Get(), [this](const std::string& s) { Log(s); });
    ComPtr<IDXGIDevice> dx;
    dev.As(&dx);
    winrt::com_ptr<::IInspectable> insp;
    if (dx && SUCCEEDED(CreateDirect3D11DeviceFromDXGIDevice(dx.Get(), insp.put()))) d3d = insp.as<wd3d::IDirect3DDevice>();
  }
  Source mainSrc;
  if (!d3d || !mainSrc.Open(main_, d3d, wake_)) {
    Log(std::format("space: window {} cannot be captured", (void*)main_));
    winrt::uninit_apartment();
    return;
  }
  std::map<HWND, Source> pops;
  ComPtr<ID3D11Texture2D> canvas;
  ComPtr<ID3D11RenderTargetView> canvasRtv;
  PopupBlender blender;
  const bool haveBlender = blender.Init(dev.Get());
  win::GpuScaler scaler;
  int cw = 0, ch = 0;
  bool haveScaler = false;
  LARGE_INTEGER qf, lastOut{};
  QueryPerformanceFrequency(&qf);
  const int64_t minGap = qf.QuadPart * 15 / 1000;
  bool pending = false;
  std::vector<HWND> order;
  while (!stop_) {
    DWORD wait = 100;
    if (pending) {
      LARGE_INTEGER n;
      QueryPerformanceCounter(&n);
      int64_t left = lastOut.QuadPart + minGap - n.QuadPart;
      wait = left <= 0 ? 0 : (DWORD)std::max<int64_t>(1, left * 1000 / qf.QuadPart);
    }
    if (wait) WaitForSingleObject(wake_, wait);
    if (stop_) break;
    if (!IsWindow(main_)) break;
    bool changed = mainSrc.Drain(dev.Get(), ctx.Get(), d3d);
    {
      std::lock_guard l(mu_);
      if (popupsChanged_) {
        popupsChanged_ = false;
        changed = true;
        for (auto it = pops.begin(); it != pops.end();) {
          if (std::find(popups_.begin(), popups_.end(), it->first) == popups_.end()) {
            it->second.Close();
            it = pops.erase(it);
          } else {
            ++it;
          }
        }
        for (HWND h : popups_)
          if (!pops.count(h) && h != main_) {
            Source s;
            if (s.Open(h, d3d, wake_)) pops.emplace(h, std::move(s));
          }
        order = popups_;
      }
    }
    for (auto& [h, s] : pops) changed |= s.Drain(dev.Get(), ctx.Get(), d3d);
    if (repeat_.exchange(false)) {
      std::vector<uint8_t> f;
      {
        std::lock_guard l(mu_);
        f = last_;
      }
      if (!f.empty()) onFrame_(std::move(f));
    }
    if (changed) pending = true;
    if (!pending || !mainSrc.tex) continue;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart - lastOut.QuadPart < minGap) continue;
    pending = false;
    lastOut = now;

    // The client area: where it is inside the captured window frame.
    RECT cr{};
    GetClientRect(main_, &cr);
    POINT co{0, 0};
    ClientToScreen(main_, &co);
    RECT fb = FrameBounds(main_);
    int w = std::max<int>(1, cr.right), h = std::max<int>(1, cr.bottom);
    int ox = co.x - fb.left, oy = co.y - fb.top;
    if (ox < 0 || oy < 0 || ox + w > mainSrc.w || oy + h > mainSrc.h) {  // (the frame is the client: borderless)
      ox = oy = 0;
      w = mainSrc.w, h = mainSrc.h;
    }
    if (!canvas || w != cw || h != ch) {
      cw = w, ch = h;
      D3D11_TEXTURE2D_DESC td{(UINT)cw, (UINT)ch, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                              D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0};
      canvas.Reset();
      canvasRtv.Reset();
      dev->CreateTexture2D(&td, nullptr, &canvas);
      if (canvas) dev->CreateRenderTargetView(canvas.Get(), nullptr, &canvasRtv);
      float s = std::min((float)kW / cw, (float)kH / ch);
      int dw = std::min(kW, (int)(cw * s + 0.5f)) & ~1, dh = std::min(kH, (int)(ch * s + 0.5f)) & ~1;
      if (kW - dw <= 4) dw = kW;
      if (kH - dh <= 4) dh = kH;
      RECT dst{((kW - dw) / 2) & ~1, ((kH - dh) / 2) & ~1, 0, 0};
      dst.right = dst.left + dw;
      dst.bottom = dst.top + dh;
      dstX_ = (float)dst.left, dstY_ = (float)dst.top, dstW_ = (float)dw, dstH_ = (float)dh;
      srcW_ = cw, srcH_ = ch;
      scaler = win::GpuScaler{};
      haveScaler = canvas && scaler.Init(dev.Get(), canvas.Get(), cw, ch, dst);
      Log(std::format("space: capturing {} client {}x{} -> {}x{} at ({},{}){}", (void*)main_, cw, ch, dw, dh, dst.left,
                      dst.top, haveScaler ? "" : " (scaler failed)"));
    }
    if (!haveScaler) continue;
    D3D11_BOX box{(UINT)ox, (UINT)oy, 0, (UINT)(ox + cw), (UINT)(oy + ch), 1};
    ctx->CopySubresourceRegion(canvas.Get(), 0, 0, 0, 0, mainSrc.tex.Get(), 0, &box);
    // Popups over it, where they are on the screen.
    for (HWND hp : order) {
      auto it = pops.find(hp);
      if (it == pops.end() || !it->second.tex || !IsWindowVisible(hp)) continue;
      RECT pb = FrameBounds(hp);
      int dx = pb.left - co.x, dy = pb.top - co.y;
      int sx = 0, sy = 0, pw = it->second.w, ph = it->second.h;
      if (dx < 0) sx = -dx, pw += dx, dx = 0;
      if (dy < 0) sy = -dy, ph += dy, dy = 0;
      pw = std::min(pw, cw - dx);
      ph = std::min(ph, ch - dy);
      if (pw <= 0 || ph <= 0) continue;
      if (haveBlender && canvasRtv) {
        blender.Draw(dev.Get(), ctx.Get(), canvasRtv.Get(), it->second.tex.Get(), sx, sy, dx, dy, pw, ph);
      } else {
        D3D11_BOX pbx{(UINT)sx, (UINT)sy, 0, (UINT)(sx + pw), (UINT)(sy + ph), 1};
        ctx->CopySubresourceRegion(canvas.Get(), 0, dx, dy, 0, it->second.tex.Get(), 0, &pbx);
      }
    }
    scaler.Run(ctx.Get(), ch);
    D3D11_MAPPED_SUBRESOURCE sm;
    if (FAILED(ctx->Map(scaler.staging.Get(), 0, D3D11_MAP_READ, 0, &sm))) continue;
    std::vector<uint8_t> i420((size_t)kW * kH * 3 / 2);
    for (int y = 0; y < kH * 3 / 2; ++y) memcpy(&i420[(size_t)y * kW], (const uint8_t*)sm.pData + (size_t)y * sm.RowPitch, kW);
    ctx->Unmap(scaler.staging.Get(), 0);
    {
      std::lock_guard l(mu_);
      last_ = i420;
    }
    onFrame_(std::move(i420));
  }
  for (auto& [h, s] : pops) s.Close();
  mainSrc.Close();
  winrt::uninit_apartment();
}

}  // namespace space
