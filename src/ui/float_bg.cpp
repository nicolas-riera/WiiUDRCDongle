#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "float_bg.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

#include "float_icons.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

namespace ui {
namespace {

// ---- Look / framing constants (tune here) ----
// Camera of the Wii U Menu (men.rpx LoungeCamera preset 0) and its depth of field (Env/env.bagldof).
constexpr float kFovYDeg = 15.0f;
constexpr float kCamTargetY = 438.9f;
constexpr float kCamPitchDeg = 19.2f;
constexpr float kCamDist = 1560.0f;
constexpr float kDofStart = 1460.0f, kDofEnd = 2280.0f;
// Background: soft multi-colour light field = base colour + gaussian blotches (centre x,y in 0..1 of the frame, radius in frame heights)
constexpr float kBgBase[3] = {0.915f, 0.933f, 0.937f};
constexpr float kBlobPos[3][3] = {{0.12f, 0.22f, 0.55f}, {0.45f, 0.85f, 0.50f}, {0.98f, 0.45f, 0.45f}};  // x, y, radius
constexpr float kBlobCol[3][3] = {{0.868f, 0.893f, 0.875f},    // pale grey-green, upper left
                                  {0.950f, 0.960f, 0.925f},    // warm white glow, lower middle
                                  {0.962f, 0.970f, 0.975f}};   // near white, right edge
constexpr float kLightDir[3] = {-0.45f, 0.65f, 0.62f};    // direction TOWARDS the light (world; the camera looks down -Z)
constexpr float kAlbedo[3] = {1.0f, 1.0f, 1.0f};    // lit colour (near white)
constexpr float kShadowColor[3] = {0.78f, 0.81f, 0.86f};  // cool shadow side (kept close to the lit colour: low contrast)
constexpr float kIrisBlue[3] = {0.80f, 0.90f, 1.0f};      // pearl/glass reflections on the edges
constexpr float kIrisPeach[3] = {1.0f, 0.86f, 0.76f};
constexpr float kRimStrength = 0.16f;                      // strength of the iridescent edge tint
constexpr float kSpecStrength = 0.35f;                     // soft white highlight
constexpr float kFogMax = 0.40f;           // max fog amount
constexpr float kWrapDiffuse = 0.45f;      // wrapped lambert, softens the terminator
constexpr float kBlurNearPx = 2.5f;        // blur radius (px, ~2 sigma) for the nearest icons
constexpr float kBlurFarPx = 9.0f;         // blur radius for the farthest icons
constexpr int kDarkEvery = 6, kDarkIndex = 2;  // every kDarkEvery-th mesh (from kDarkIndex) is a darker grey
constexpr float kDarkTint[3] = {0.76f, 0.78f, 0.79f};
constexpr int kMsaa = 4;

const char* kShader = R"(
cbuffer Obj : register(b0) {
    float4x4 wvp;
    float4x4 nrmMat;   // inverse transpose of the world matrix (xyz used)
    float4x4 world;
    float4 cam;        // xyz camera position
    float4 fog;        // x near distance, y 1/(far-near), z fogMax, w rim strength
    float4 lightDir;   // xyz, w = wrap
    float4 albedo;     // xyz, w = spec strength
    float4 shadow;
    float4 irisA;
    float4 irisB;
    float4 tint;
    float4 bgBase;
    float4 blobPos[3]; // x, y, radius
    float4 blobCol[3];
    float4 blur;       // xy = step direction in uv per px, z = near px, w = far px
};
struct VSOut { float4 pos : SV_Position; float3 n : NORMAL; float3 wp : TEXCOORD0; };
VSOut VS(float3 p : POSITION, float3 n : NORMAL) {
    VSOut o;
    o.pos = mul(wvp, float4(p, 1));
    o.n = mul((float3x3)nrmMat, n);
    o.wp = mul(world, float4(p, 1)).xyz;
    return o;
}
float3 Bg(float2 px) {
    float2 uv = px / float2(854.0, 480.0);
    float3 c = bgBase.xyz;
    [unroll] for (int k = 0; k < 3; k++) {
        float2 d = (uv - blobPos[k].xy) * float2(854.0 / 480.0, 1.0);
        float w = exp(-dot(d, d) / (blobPos[k].z * blobPos[k].z));
        c = lerp(c, blobCol[k].xyz, w);
    }
    return c;
}
float4 PS(VSOut i) : SV_Target {
    float3 n = normalize(i.n);
    float3 v = normalize(cam.xyz - i.wp);
    float3 l = normalize(lightDir.xyz);
    float d = saturate((dot(n, l) + lightDir.w) / (1 + lightDir.w));
    d = d * d * (3 - 2 * d);
    float3 c = lerp(shadow.xyz, albedo.xyz, d) * tint.xyz;
    float f = pow(1 - saturate(dot(n, v)), 2.5);
    float3 iris = lerp(irisA.xyz, irisB.xyz, saturate(n.x * 0.5 + 0.5 + 0.35 * n.y));
    c = lerp(c, iris * tint.xyz, saturate(f * fog.w * 1.6));
    float3 h = normalize(l + v);
    c += pow(saturate(dot(n, h)), 24) * albedo.w;
    float depth = length(cam.xyz - i.wp);
    float t = saturate((depth - fog.x) * fog.y);
    c = lerp(c, Bg(i.pos.xy), t * fog.z);
    return float4(saturate(c), t);  // alpha = blur amount (0 near .. 1 far)
}
struct BgOut { float4 pos : SV_Position; };
BgOut VSBg(uint id : SV_VertexID) {
    BgOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * 2 - 1, 0.9999, 1);
    return o;
}
float4 PSBg(BgOut i) : SV_Target { return float4(Bg(i.pos.xy), 0.6); }
Texture2D src : register(t0);
SamplerState lin : register(s0);
float4 PSBlur(BgOut i) : SV_Target {
    float2 uv = i.pos.xy / float2(854.0, 480.0);
    float4 c0 = src.Sample(lin, uv);
    float r = lerp(blur.z, blur.w, c0.a);
    float3 sum = 0; float wsum = 0;
    [unroll] for (int k = -6; k <= 6; k++) {
        float u = k / 6.0;
        float w = exp(-2.0 * u * u);
        sum += src.Sample(lin, uv + blur.xy * (u * r)).rgb * w;
        wsum += w;
    }
    return float4(sum / wsum, c0.a);
}
)";

struct Cb {
    float wvp[16], nrm[16], world[16];
    float cam[4], fog[4], light[4], albedo[4], shadow[4], irisA[4], irisB[4], tint[4], bgBase[4], blobPos[3][4], blobCol[3][4], blur[4];
};

using Mat = std::array<float, 16>;  // column-major

Mat Mul(const Mat& a, const Mat& b) {  // a * b
    Mat r{};
    for (int c = 0; c < 4; c++)
        for (int rr = 0; rr < 4; rr++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += a[k * 4 + rr] * b[c * 4 + k];
            r[c * 4 + rr] = s;
        }
    return r;
}

// Inverse transpose of the upper 3x3 of m (cofactor matrix / determinant), as a 4x4, column-major.
Mat NormalMatrix(const Mat& m) {
    const float a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], f = m[9], g = m[2], h = m[6], i = m[10];
    const float cof[3][3] = {{e * i - f * h, -(d * i - f * g), d * h - e * g},
                             {-(b * i - c * h), a * i - c * g, -(a * h - b * g)},
                             {b * f - c * e, -(a * f - c * d), a * e - b * d}};
    const float det = a * cof[0][0] + b * cof[0][1] + c * cof[0][2];
    const float id = std::fabs(det) > 1e-12f ? 1.0f / det : 0.0f;
    Mat r{};
    for (int row = 0; row < 3; row++)
        for (int col = 0; col < 3; col++) r[col * 4 + row] = cof[row][col] * id;
    r[15] = 1;
    return r;
}

}  // namespace

struct FloatBackground::Impl {
    FloatIcons icons;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VertexShader> vs, vsBg;
    ComPtr<ID3D11PixelShader> ps, psBg, psBlur;
    ComPtr<ID3D11SamplerState> samp;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11RasterizerState> rast;
    ComPtr<ID3D11DepthStencilState> dsOn, dsOff;
    ComPtr<ID3D11Texture2D> msaa, depth, resolved, blurA, blurB, staging;
    ComPtr<ID3D11ShaderResourceView> srvResolved, srvBlurA;
    ComPtr<ID3D11RenderTargetView> rtvBlurA, rtvBlurB;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    struct Gpu {
        ComPtr<ID3D11Buffer> vb, ib;
        UINT count = 0;
    };
    std::vector<Gpu> gpu;
    std::vector<Mat> world;
    Mat proj{}, view{};
    float camPos[3] = {};
    float fogNear = 0, fogRange = 1;

    bool Init(const std::filesystem::path& pack, const std::atomic<bool>& stop);
};

bool FloatBackground::Impl::Init(const std::filesystem::path& pack, const std::atomic<bool>& stop) {
    std::string err;
    if (!icons.Load(pack.wstring(), &err) || icons.meshes().empty()) return false;
    if (stop) return false;

    const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 3, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr))
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 3, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) return false;
    if (stop) return false;

    auto compile = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> errs;
        return SUCCEEDED(D3DCompile(kShader, std::strlen(kShader), nullptr, nullptr, nullptr, entry, target,
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &errs));
    };
    ComPtr<ID3DBlob> bVs, bPs, bVsBg, bPsBg, bPsBlur;
    if (!compile("VS", "vs_4_0", bVs) || !compile("PS", "ps_4_0", bPs) || !compile("VSBg", "vs_4_0", bVsBg) ||
        !compile("PSBg", "ps_4_0", bPsBg) || !compile("PSBlur", "ps_4_0", bPsBlur))
        return false;
    if (FAILED(dev->CreateVertexShader(bVs->GetBufferPointer(), bVs->GetBufferSize(), nullptr, &vs)) ||
        FAILED(dev->CreatePixelShader(bPs->GetBufferPointer(), bPs->GetBufferSize(), nullptr, &ps)) ||
        FAILED(dev->CreateVertexShader(bVsBg->GetBufferPointer(), bVsBg->GetBufferSize(), nullptr, &vsBg)) ||
        FAILED(dev->CreatePixelShader(bPsBg->GetBufferPointer(), bPsBg->GetBufferSize(), nullptr, &psBg)) ||
        FAILED(dev->CreatePixelShader(bPsBlur->GetBufferPointer(), bPsBlur->GetBufferSize(), nullptr, &psBlur)))
        return false;
    const D3D11_INPUT_ELEMENT_DESC il[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(dev->CreateInputLayout(il, 2, bVs->GetBufferPointer(), bVs->GetBufferSize(), &layout))) return false;

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Cb);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &cb))) return false;

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;  // closed meshes; the depth test hides back faces, no winding guesswork
    rd.DepthClipEnable = TRUE;
    rd.MultisampleEnable = TRUE;
    if (FAILED(dev->CreateRasterizerState(&rd, &rast))) return false;
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dd.DepthFunc = D3D11_COMPARISON_LESS;
    if (FAILED(dev->CreateDepthStencilState(&dd, &dsOn))) return false;
    dd.DepthEnable = FALSE;
    if (FAILED(dev->CreateDepthStencilState(&dd, &dsOff))) return false;

    D3D11_SAMPLER_DESC sm{};
    sm.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sm.ComparisonFunc = D3D11_COMPARISON_NEVER;
    if (FAILED(dev->CreateSamplerState(&sm, &samp))) return false;

    auto tex = [&](DXGI_FORMAT f, UINT samples, UINT bind, D3D11_USAGE u, UINT cpu, ComPtr<ID3D11Texture2D>& out) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kWidth;
        td.Height = kHeight;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = f;
        td.SampleDesc.Count = samples;
        td.Usage = u;
        td.BindFlags = bind;
        td.CPUAccessFlags = cpu;
        return SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &out));
    };
    UINT q = 0;
    UINT samples = kMsaa;
    if (FAILED(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, samples, &q)) || q == 0) samples = 1;
    if (!tex(DXGI_FORMAT_B8G8R8A8_UNORM, samples, D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, msaa) ||
        !tex(DXGI_FORMAT_D24_UNORM_S8_UINT, samples, D3D11_BIND_DEPTH_STENCIL, D3D11_USAGE_DEFAULT, 0, depth) ||
        !tex(DXGI_FORMAT_B8G8R8A8_UNORM, 1, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, resolved) ||
        !tex(DXGI_FORMAT_B8G8R8A8_UNORM, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, blurA) ||
        !tex(DXGI_FORMAT_B8G8R8A8_UNORM, 1, D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, blurB) ||
        !tex(DXGI_FORMAT_B8G8R8A8_UNORM, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, staging))
        return false;
    if (FAILED(dev->CreateRenderTargetView(msaa.Get(), nullptr, &rtv)) ||
        FAILED(dev->CreateDepthStencilView(depth.Get(), nullptr, &dsv)) ||
        FAILED(dev->CreateShaderResourceView(resolved.Get(), nullptr, &srvResolved)) ||
        FAILED(dev->CreateShaderResourceView(blurA.Get(), nullptr, &srvBlurA)) ||
        FAILED(dev->CreateRenderTargetView(blurA.Get(), nullptr, &rtvBlurA)) ||
        FAILED(dev->CreateRenderTargetView(blurB.Get(), nullptr, &rtvBlurB)))
        return false;

    for (const auto& m : icons.meshes()) {
        Gpu g;
        const size_t nv = m.pos.size() / 3;
        std::vector<float> vb(nv * 6);
        for (size_t v = 0; v < nv; v++) {
            for (int k = 0; k < 3; k++) {
                vb[v * 6 + k] = m.pos[v * 3 + k];
                vb[v * 6 + 3 + k] = m.nrm.size() >= (v + 1) * 3 ? m.nrm[v * 3 + k] : 0.0f;
            }
        }
        g.count = (UINT)m.idx.size();
        if (nv && g.count) {
            D3D11_BUFFER_DESC b{};
            b.ByteWidth = (UINT)(vb.size() * sizeof(float));
            b.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            D3D11_SUBRESOURCE_DATA sd{vb.data(), 0, 0};
            if (FAILED(dev->CreateBuffer(&b, &sd, &g.vb))) return false;
            b.ByteWidth = (UINT)(m.idx.size() * sizeof(uint32_t));
            b.BindFlags = D3D11_BIND_INDEX_BUFFER;
            sd.pSysMem = m.idx.data();
            if (FAILED(dev->CreateBuffer(&b, &sd, &g.ib))) return false;
        }
        gpu.push_back(std::move(g));
    }
    if (stop) return false;

    // Camera: the icons sit on two horizontal carousels (bones locator1, low,
    // and locator2, high) turning around vertical axes; like the Wii U Menu,
    // the camera stands between them on their axis and looks along -Z, so the
    // icons drift across the frame above and below, at all depths.
    float mn[3], mx[3];
    icons.BoundsOverLoop(96, mn, mx);
    const float depthExtent = mx[2] - mn[2];
    float c1[3] = {0.5f * (mn[0] + mx[0]), mn[1], 0.5f * (mn[2] + mx[2])}, c2[3] = {c1[0], mx[1], c1[2]};
    {
        std::vector<std::array<float, 16>> bw;
        icons.BonePose(0, bw);
        for (size_t i = 0; i < bw.size() && i < icons.bones().size(); ++i) {
            float* d = icons.bones()[i].name == "locator1" ? c1 : icons.bones()[i].name == "locator2" ? c2 : nullptr;
            if (d) d[0] = bw[i][12], d[1] = bw[i][13], d[2] = bw[i][14];
        }
    }
    (void)c1, (void)c2;
    // The Wii U Menu's own GamePad camera (men.rpx, "LoungeCamera" preset 0):
    // looks at (0, 438.9, 0) from 1560 units, pitched 19.2 degrees, fovy 15. Static: only panned by the menu's
    // scrolling, which the background does not do.
    const float aspect = (float)kWidth / kHeight;
    const float tanY = std::tan(kFovYDeg * 3.14159265f / 360.0f);
    const float pitch = kCamPitchDeg * 3.14159265f / 180.0f;
    const float at[3] = {0, kCamTargetY, 0};
    // eye = target + D * (Rx(pitch) * +Z), above the target looking down (the
    // other sign leaves the lower half of the frame empty)
    camPos[0] = at[0];
    camPos[1] = at[1] + kCamDist * std::sin(pitch);
    camPos[2] = at[2] + kCamDist * std::cos(pitch);
    float f[3] = {at[0] - camPos[0], at[1] - camPos[1], at[2] - camPos[2]};
    float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    for (float& v : f) v /= fl;
    float sx[3] = {-f[2], 0, f[0]};  // f x up(0,1,0)
    float sl = std::sqrt(sx[0] * sx[0] + sx[2] * sx[2]);
    sx[0] /= sl, sx[2] /= sl;
    float u[3] = {sx[1] * f[2] - sx[2] * f[1], sx[2] * f[0] - sx[0] * f[2], sx[0] * f[1] - sx[1] * f[0]};
    auto dot = [&](const float* a) { return a[0] * camPos[0] + a[1] * camPos[1] + a[2] * camPos[2]; };
    view = Mat{sx[0], u[0], -f[0], 0, sx[1], u[1], -f[1], 0, sx[2], u[2], -f[2], 0, -dot(sx), -dot(u), dot(f), 1};
    const float zn = 10.0f, zf = 20000.0f;
    proj = Mat{};
    proj[0] = 1.0f / (tanY * aspect);
    proj[5] = 1.0f / tanY;
    proj[10] = -zf / (zf - zn);  // D3D depth 0..1, right-handed
    proj[11] = -1;
    proj[14] = -zn * zf / (zf - zn);
    // Fog and blur over the menu's depth of field range (env.bagldof).
    fogNear = kDofStart;
    fogRange = kDofEnd - kDofStart;
    (void)depthExtent;
    return true;
}

FloatBackground::FloatBackground() = default;

FloatBackground::~FloatBackground() { Stop(); }

void FloatBackground::Start(const std::filesystem::path& men2Pack) {
    const int st = state_.load();
    if (st == kLoading || st == kReady) return;
    if (thread_.joinable()) thread_.join();
    stop_ = false;
    state_ = kLoading;
    impl_ = std::make_unique<Impl>();
    thread_ = std::thread([this, men2Pack] { LoadThread(men2Pack); });
}

void FloatBackground::LoadThread(std::filesystem::path pack) {
    bool ok = false;
    try {
        ok = impl_->Init(pack, stop_);
    } catch (...) {
        ok = false;
    }
    state_ = ok ? kReady : kFailed;
}

void FloatBackground::Stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    impl_.reset();
    state_ = kIdle;
    stop_ = false;
}

bool FloatBackground::Render(double seconds, uint8_t* bgra, int stride) {
    if (state_.load() != kReady || !impl_ || !bgra) return false;
    Impl& s = *impl_;
    ID3D11DeviceContext* ctx = s.ctx.Get();

    const int frames = std::max(1, s.icons.frameCount());
    double f = std::fmod(seconds * FloatIcons::kFramesPerSecond, (double)frames);
    if (f < 0) f += frames;
    s.icons.Pose((float)f, s.world);

    ID3D11RenderTargetView* rtv = s.rtv.Get();
    ctx->OMSetRenderTargets(1, &rtv, s.dsv.Get());
    D3D11_VIEWPORT vp{0, 0, (float)kWidth, (float)kHeight, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(s.rast.Get());
    ctx->ClearDepthStencilView(s.dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);

    Cb cb{};
    const Mat vpm = Mul(s.proj, s.view);
    auto fill = [&](const Mat& w) {
        const Mat wvp = Mul(vpm, w);
        const Mat nm = NormalMatrix(w);
        std::memcpy(cb.wvp, wvp.data(), 64);
        std::memcpy(cb.nrm, nm.data(), 64);
        std::memcpy(cb.world, w.data(), 64);
    };
    std::memcpy(cb.cam, s.camPos, 12);
    cb.fog[0] = s.fogNear;
    cb.fog[1] = 1.0f / s.fogRange;
    cb.fog[2] = kFogMax;
    cb.fog[3] = kRimStrength;
    std::memcpy(cb.light, kLightDir, 12);
    cb.light[3] = kWrapDiffuse;
    std::memcpy(cb.albedo, kAlbedo, 12);
    cb.albedo[3] = kSpecStrength;
    std::memcpy(cb.shadow, kShadowColor, 12);
    std::memcpy(cb.irisA, kIrisBlue, 12);
    std::memcpy(cb.irisB, kIrisPeach, 12);
    std::memcpy(cb.bgBase, kBgBase, 12);
    for (int k = 0; k < 3; k++) {
        std::memcpy(cb.blobPos[k], kBlobPos[k], 12);
        std::memcpy(cb.blobCol[k], kBlobCol[k], 12);
    }
    cb.blur[2] = kBlurNearPx;
    cb.blur[3] = kBlurFarPx;
    cb.tint[0] = cb.tint[1] = cb.tint[2] = 1;
    ID3D11Buffer* cbp = s.cb.Get();
    ctx->VSSetConstantBuffers(0, 1, &cbp);
    ctx->PSSetConstantBuffers(0, 1, &cbp);

    // Background gradient (fullscreen triangle)
    fill(Mat{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
    ctx->UpdateSubresource(s.cb.Get(), 0, nullptr, &cb, 0, 0);
    ctx->OMSetDepthStencilState(s.dsOff.Get(), 0);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(s.vsBg.Get(), nullptr, 0);
    ctx->PSSetShader(s.psBg.Get(), nullptr, 0);
    ctx->Draw(3, 0);

    ctx->OMSetDepthStencilState(s.dsOn.Get(), 0);
    ctx->IASetInputLayout(s.layout.Get());
    ctx->VSSetShader(s.vs.Get(), nullptr, 0);
    ctx->PSSetShader(s.ps.Get(), nullptr, 0);
    for (size_t i = 0; i < s.gpu.size() && i < s.world.size(); i++) {
        const auto& g = s.gpu[i];
        if (!g.vb) continue;
        fill(s.world[i]);
        const float* tn = (int)i % kDarkEvery == kDarkIndex ? kDarkTint : nullptr;  // (no warm tint: the user wants grey/white only)
        for (int k = 0; k < 3; k++) cb.tint[k] = tn ? tn[k] : 1.0f;
        ctx->UpdateSubresource(s.cb.Get(), 0, nullptr, &cb, 0, 0);
        const UINT vbStride = 24, off = 0;
        ID3D11Buffer* vb = g.vb.Get();
        ctx->IASetVertexBuffers(0, 1, &vb, &vbStride, &off);
        ctx->IASetIndexBuffer(g.ib.Get(), DXGI_FORMAT_R32_UINT, 0);
        ctx->DrawIndexed(g.count, 0, 0);
    }

    ctx->ResolveSubresource(s.resolved.Get(), 0, s.msaa.Get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);

    // Depth-dependent separable gaussian blur (alpha = blur amount)
    ctx->OMSetDepthStencilState(s.dsOff.Get(), 0);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(s.vsBg.Get(), nullptr, 0);
    ctx->PSSetShader(s.psBlur.Get(), nullptr, 0);
    ID3D11SamplerState* smp = s.samp.Get();
    ctx->PSSetSamplers(0, 1, &smp);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    auto pass = [&](ID3D11ShaderResourceView* in, ID3D11RenderTargetView* out, float dx, float dy) {
        ctx->OMSetRenderTargets(1, &out, nullptr);
        ctx->PSSetShaderResources(0, 1, &in);
        cb.blur[0] = dx / kWidth;
        cb.blur[1] = dy / kHeight;
        ctx->UpdateSubresource(s.cb.Get(), 0, nullptr, &cb, 0, 0);
        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 1, &nullSrv);
    };
    pass(s.srvResolved.Get(), s.rtvBlurA.Get(), 1, 0);
    pass(s.srvBlurA.Get(), s.rtvBlurB.Get(), 0, 1);
    ctx->CopyResource(s.staging.Get(), s.blurB.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(ctx->Map(s.staging.Get(), 0, D3D11_MAP_READ, 0, &map))) return false;
    for (int y = 0; y < kHeight; y++) {
        const uint8_t* src = (const uint8_t*)map.pData + (size_t)y * map.RowPitch;
        uint8_t* dst = bgra + (size_t)y * stride;
        std::memcpy(dst, src, (size_t)kWidth * 4);
        for (int x = 0; x < kWidth; x++) dst[x * 4 + 3] = 255;
    }
    ctx->Unmap(s.staging.Get(), 0);
    return true;
}

}  // namespace ui
