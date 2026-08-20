#include "D3D11Renderer.h"
#include "D3D11DeviceOwner.h"
#include <QQuickWindow>
#include <QTimer>
#include "Logger.h"
#include <cstdio>
#include <cstring>
#include <chrono>
extern "C" {
#include <libavutil/frame.h>
#include <libavcodec/avcodec.h>
}

namespace {
int64_t rendererSteadyNowUs() noexcept {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

static const char* g_vs = R"(
struct VSIn { float2 p : POSITION; float2 uv : TEXCOORD0; };
struct VSOut { float4 p : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut main(VSIn i) { VSOut o; o.p = float4(i.p,0,1); o.uv = i.uv; return o; }
)";

static const char* g_ps = R"(
Texture2D texY : register(t0);
Texture2D texU : register(t1);
Texture2D texV : register(t2);
SamplerState sam : register(s0);
cbuffer CB : register(b0) {
    float4 mCol0, mCol1, mCol2;
    float exposure;
    float gamma;
};

static const float PQ_m1 = 0.1593017578125;
static const float PQ_m2 = 78.84375;
static const float PQ_c1 = 0.8359375;
static const float PQ_c2 = 18.8515625;
static const float PQ_c3 = 18.6875;

float3 pq2lin(float3 x) {
    x = max(x, 0.0);
    float3 xp = pow(x, 1.0 / PQ_m2);
    float3 n = max(xp - PQ_c1, 0.0);
    float3 d = PQ_c2 - PQ_c3 * xp;
    return pow(n / max(d, 0.0001), 1.0 / PQ_m1);
}

float4 main(float4 p:SV_POSITION, float2 uv:TEXCOORD0) : SV_TARGET {
    float y = texY.Sample(sam, uv).r;
    float u = texU.Sample(sam, uv).r;
    float v = texV.Sample(sam, uv).r;
    float3 yuv = float3(y - 0.0627, u - 0.5, v - 0.5);
    float3 rgb = max(float3(dot(yuv, mCol0.xyz), dot(yuv, mCol1.xyz), dot(yuv, mCol2.xyz)), 0.0);
    float3 lin = (gamma > 0.5f) ? pow(rgb, 2.4f) : pq2lin(rgb) * exposure;
    lin = lin / (lin + 1.0);
    return float4(lin, 1.0);
}
)";

// NV12 原生双纹理 PS (零拷贝路径, Texture2DArray)
static const char* g_psNV12 = R"(
Texture2DArray texY  : register(t0);
Texture2DArray texUV : register(t1);
SamplerState sam : register(s0);
cbuffer CB : register(b0) {
    float4 mCol0, mCol1, mCol2;
    float exposure;
    float gamma;
};

static const float PQ_m1 = 0.1593017578125;
static const float PQ_m2 = 78.84375;
static const float PQ_c1 = 0.8359375;
static const float PQ_c2 = 18.8515625;
static const float PQ_c3 = 18.6875;

float3 pq2lin(float3 x) {
    x = max(x, 0.0);
    float3 xp = pow(x, 1.0 / PQ_m2);
    float3 n = max(xp - PQ_c1, 0.0);
    float3 d = PQ_c2 - PQ_c3 * xp;
    return pow(n / max(d, 0.0001), 1.0 / PQ_m1);
}

float4 main(float4 p:SV_POSITION, float2 uv:TEXCOORD0) : SV_TARGET {
    float y = texY.Sample(sam, float3(uv, 0)).r;
    float2 uv2 = texUV.Sample(sam, float3(uv, 0)).rg;
    float3 yuv = float3(y - 0.0627, uv2.r - 0.5, uv2.g - 0.5);
    float3 rgb = max(float3(dot(yuv, mCol0.xyz), dot(yuv, mCol1.xyz), dot(yuv, mCol2.xyz)), 0.0);
    float3 lin = (gamma > 0.5f) ? pow(rgb, 2.4f) : pq2lin(rgb) * exposure;
    lin = lin / (lin + 1.0);
    return float4(lin, 1.0);
}
)";

// P010 10-bit SDR PS (R16_UNORM Y + R16G16_UNORM UV, Texture2DArray, no HDR tone mapping)
static const char* g_psP010 = R"(
Texture2DArray texY  : register(t0);
Texture2DArray texUV : register(t1);
SamplerState sam : register(s0);
cbuffer CB : register(b0) {
    float4 mCol0, mCol1, mCol2;
    float exposure;
    float contrast;
};

float4 main(float4 p:SV_POSITION, float2 uv:TEXCOORD0) : SV_TARGET {
    float y10  = texY.Sample(sam, float3(uv, 0)).r * 1023.0;
    float2 uv10 = texUV.Sample(sam, float3(uv, 0)).rg * 1023.0;
    // 10-bit limited range: Y 64-940, UV 64-960, neutral 512
    float Y = saturate((y10 - 64.0) / (940.0 - 64.0));
    float U = (uv10.r - 512.0) / (960.0 - 64.0);
    float V = (uv10.g - 512.0) / (960.0 - 64.0);
    float3 rgb = max(float3(dot(float3(Y,U,V), mCol0.xyz),
                            dot(float3(Y,U,V), mCol1.xyz),
                            dot(float3(Y,U,V), mCol2.xyz)), 0.0);
    return float4(saturate(rgb), 1.0);
}
)";

struct CB { float m[3][4]; float exposure, contrast; float pad[2]; };

D3D11Renderer::D3D11Renderer(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    setAcceptedMouseButtons(Qt::NoButton);
    connect(this, &QQuickItem::windowChanged, this, [this] {
        if (window()) {
            m_windowReady.store(true, std::memory_order_release);
            if (m_devicePolicy == D3D11DevicePolicy::AllowPrivateFallback &&
                !m_ready.load(std::memory_order_acquire) && !m_autoInitScheduled) {
                m_autoInitScheduled = true;
                QTimer::singleShot(50, this, [this]{
                    m_autoInitScheduled = false;
                    if (!window() ||
                        m_devicePolicy != D3D11DevicePolicy::AllowPrivateFallback ||
                        m_ready.load(std::memory_order_acquire)) {
                        return;
                    }
                    initializeD3D11();
                });
            }
        }
    });
}

D3D11Renderer::~D3D11Renderer() {
    drainInFlight(true);
    releaseDComp();
    if (m_ctx) m_ctx->ClearState();
}

void D3D11Renderer::releaseDComp() {
    m_ready.store(false, std::memory_order_release);
    drainInFlight(true);
    if (m_target) { m_target->SetRoot(nullptr); }
    if (m_dcompDev) { m_dcompDev->Commit(); }
    m_visual.Reset();
    m_target.Reset();
}

void D3D11Renderer::geometryChange(const QRectF &, const QRectF &) { updateVisualPos(); }

void D3D11Renderer::drainInFlight(bool waitAll)
{
    if (waitAll && m_ctx) {
        m_ctx->Flush();
    }

    int64_t startUs = rendererSteadyNowUs();
    static constexpr int64_t kWaitTimeoutUs = 5'000'000;  // 5s

    while (!m_nativeInFlight.empty()) {
        auto& entry = m_nativeInFlight.front();

        HRESULT hr = m_ctx->GetData(entry.query.Get(), nullptr, 0,
            waitAll ? 0 : D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_OK) {
            av_frame_free(&entry.frame);
            m_nativeInFlight.pop_front();
            continue;
        }
        if (hr == S_FALSE && waitAll) {
            if (rendererSteadyNowUs() - startUs > kWaitTimeoutUs) {
                Logger::error(LogCategory::Video,
                    "D3D11_INFLIGHT_DRAIN_TIMEOUT remaining=%zu\n", m_nativeInFlight.size());
                // Force-release remaining frames — GPU may be hung
                while (!m_nativeInFlight.empty()) {
                    av_frame_free(&m_nativeInFlight.front().frame);
                    m_nativeInFlight.pop_front();
                }
                break;
            }
            Sleep(1);
            continue;
        }
        if (hr == S_FALSE) {
            break;  // not waiting — stop at first incomplete frame
        }
        // Device removed or error — force-drain all
        while (!m_nativeInFlight.empty()) {
            av_frame_free(&m_nativeInFlight.front().frame);
            m_nativeInFlight.pop_front();
        }
        break;
    }
}

void D3D11Renderer::updateVisualPos() {
    if (!m_visual || !window()) return;
    qreal dpr = window()->devicePixelRatio();
    QPointF sp = mapToScene(QPointF(0, 0));
    int x = (int)(sp.x() * dpr), y = (int)(sp.y() * dpr);
    int w = (int)(width() * dpr), h = (int)(height() * dpr);
    m_visual->SetOffsetX((float)x); m_visual->SetOffsetY((float)y);
    if (w > 0 && h > 0 && (w != m_swapW || h != m_swapH)) {
        m_swapW = w; m_swapH = h; m_rtv.Reset();
        m_swap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0);
    }
    m_dcompDev->Commit();
}

ID3D11Device* D3D11Renderer::nativeDeviceForDiagnostics() const noexcept
{
    return m_dev.Get();
}

ID3D11Device* D3D11Renderer::sharedDeviceForDiagnostics() const noexcept
{
    return m_sharedDeviceOwner ? m_sharedDeviceOwner->device.Get() : nullptr;
}

bool D3D11Renderer::setSharedDevice(std::shared_ptr<D3D11DeviceOwner> owner)
{
    Logger::info(LogCategory::Video,
        "D3D11_SET_SHARED_DEVICE_BEGIN renderer=%p owner=%p device=%p "
        "ready=%d devRef=%p swap=%p\n",
        static_cast<void*>(this),
        static_cast<void*>(owner.get()),
        owner ? static_cast<void*>(owner->device.Get()) : nullptr,
        static_cast<int>(m_ready.load(std::memory_order_acquire)),
        static_cast<void*>(m_devRef.Get()),
        static_cast<void*>(m_swap.Get()));

    if (!owner || !owner->device) return false;

    // Idempotent: already bound to same owner or same device → success
    if (m_sharedDeviceOwner) {
        if (m_sharedDeviceOwner.get() == owner.get()) {
            Logger::info(LogCategory::Video,
                "D3D11_SET_SHARED_DEVICE_END result=already_same_owner stored=1 renderer=%p device=%p\n",
                static_cast<void*>(this),
                static_cast<void*>(owner->device.Get()));
            return true;
        }
        if (m_sharedDeviceOwner->device.Get() == owner->device.Get()) {
            Logger::info(LogCategory::Video,
                "D3D11_SET_SHARED_DEVICE_END result=already_same_device stored=1 renderer=%p device=%p\n",
                static_cast<void*>(this),
                static_cast<void*>(owner->device.Get()));
            return true;
        }
        // Different owner/device — reject
        Logger::error(LogCategory::Video,
            "D3D11_SHARED_DEVICE_BIND_REJECTED reason=different_owner renderer=%p\n",
            static_cast<void*>(this));
        return false;
    }

    // Already initialized with a device — accept if it matches owner's device
    if (m_ready.load(std::memory_order_acquire) && m_devRef) {
        if (m_devRef.Get() == owner->device.Get()) {
            m_sharedDeviceOwner = std::move(owner);
            return true;
        }
        Logger::error(LogCategory::Video,
            "D3D11_SHARED_DEVICE_BIND_REJECTED reason=already_initialized_different_device renderer=%p\n",
            static_cast<void*>(this));
        return false;
    }

    if (m_swap) {
        Logger::error(LogCategory::Video,
            "D3D11_SHARED_DEVICE_BIND_REJECTED reason=swap_exists renderer=%p\n",
            static_cast<void*>(this));
        return false;
    }

    m_sharedDeviceOwner = std::move(owner);
    const bool stored = m_sharedDeviceOwner && m_sharedDeviceOwner->device;
    Logger::info(LogCategory::Video,
        "D3D11_SET_SHARED_DEVICE_END renderer=%p stored=%d owner=%p device=%p\n",
        static_cast<void*>(this),
        static_cast<int>(stored),
        static_cast<void*>(m_sharedDeviceOwner.get()),
        stored ? static_cast<void*>(m_sharedDeviceOwner->device.Get()) : nullptr);
    return stored;
}

bool D3D11Renderer::initializeD3D11()
{
    if (m_ready.load(std::memory_order_acquire)) return true;

    Logger::info(LogCategory::Video,
        "D3D11_INIT_BEGIN renderer=%p sharedOwner=%p sharedDevice=%p "
        "policy=%d ready=%d window=%p\n",
        static_cast<void*>(this),
        static_cast<void*>(m_sharedDeviceOwner.get()),
        m_sharedDeviceOwner ? static_cast<void*>(m_sharedDeviceOwner->device.Get()) : nullptr,
        static_cast<int>(m_devicePolicy),
        static_cast<int>(m_ready.load(std::memory_order_acquire)),
        static_cast<void*>(window()));

    if (!window() || !m_windowReady.load(std::memory_order_acquire)) {
        m_windowReady.store(window() != nullptr, std::memory_order_release);
        if (!m_windowReady.load(std::memory_order_acquire)) return false;
    }

    if (m_devicePolicy == D3D11DevicePolicy::ExternalRequired) {
        if (!m_sharedDeviceOwner || !m_sharedDeviceOwner->device || !m_sharedDeviceOwner->context) {
            Logger::error(LogCategory::Video,
                "D3D11_INIT_REJECTED reason=external_device_missing renderer=%p\n",
                static_cast<void*>(this));
            return false;
        }
    }

    initD3D11Internal();
    return m_ready.load(std::memory_order_acquire);
}

void D3D11Renderer::initD3D11Internal() {
    Logger::info(LogCategory::Video, "[DComp] init\n");
    if (m_ready.load() || !window()) return;

    if (m_sharedDeviceOwner) {
        m_devRef = m_sharedDeviceOwner->device;
        m_dev = m_sharedDeviceOwner->device;
        m_ctx  = m_sharedDeviceOwner->context;
        Logger::info(LogCategory::Video,
            "D3D11_INIT_SHARED_DEVICE device=%p\n",
            static_cast<void*>(m_dev.Get()));
    } else {
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            flags, &fl, 1, D3D11_SDK_VERSION, &m_devRef, nullptr, &m_ctx);
        m_dev = m_devRef;
        Logger::info(LogCategory::Video,
            "D3D11_INIT_PRIVATE_DEVICE device=%p\n",
            static_cast<void*>(m_dev.Get()));
    }

    ComPtr<IDXGIDevice> dxgi; m_dev.As(&dxgi);
    DCompositionCreateDevice(dxgi.Get(), __uuidof(IDCompositionDevice), (void**)&m_dcompDev);

    ComPtr<IDXGIAdapter> adapter; dxgi->GetAdapter(&adapter);
    ComPtr<IDXGIFactory2> factory; adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&factory);

    m_swapW = (int)(width() * window()->devicePixelRatio());
    m_swapH = (int)(height() * window()->devicePixelRatio());
    if (m_swapW <= 0) m_swapW = 100; if (m_swapH <= 0) m_swapH = 100;

    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = (UINT)m_swapW; scd.Height = (UINT)m_swapH;
    scd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;  // scRGB HDR
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    factory->CreateSwapChainForComposition(m_dev.Get(), &scd, nullptr, &m_swap);

    // HDR metadata
    ComPtr<IDXGISwapChain4> sc4;
    if (SUCCEEDED(m_swap.As(&sc4))) {
        DXGI_HDR_METADATA_HDR10 hdr10 = {};
        hdr10.RedPrimary[0]=17000; hdr10.RedPrimary[1]=7970;
        hdr10.GreenPrimary[0]=13250; hdr10.GreenPrimary[1]=34500;
        hdr10.BluePrimary[0]=7500; hdr10.BluePrimary[1]=3000;
        hdr10.WhitePoint[0]=15635; hdr10.WhitePoint[1]=16450;
        hdr10.MaxMasteringLuminance = 1000;
        hdr10.MinMasteringLuminance = 0;
        hdr10.MaxContentLightLevel = 1000;
        hdr10.MaxFrameAverageLightLevel = 400;
        sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(hdr10), &hdr10);
    }

    ComPtr<ID3DBlob> vsB, psB, errB;
    if (FAILED(D3DCompile(g_vs, strlen(g_vs), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsB, &errB)))
    { Logger::error(LogCategory::Video, "VS compile error: %s\n", (errB?(char*)errB->GetBufferPointer():"?")); return; }
    if (FAILED(D3DCompile(g_ps, strlen(g_ps), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psB, &errB)))
    { Logger::error(LogCategory::Video, "PS compile error: %s\n", (errB?(char*)errB->GetBufferPointer():"?")); return; }
    m_dev->CreateVertexShader(vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr, &m_vs);
    m_dev->CreatePixelShader(psB->GetBufferPointer(), psB->GetBufferSize(), nullptr, &m_ps);

    if (FAILED(D3DCompile(g_psNV12, strlen(g_psNV12), "psN", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psB, &errB)))
    { Logger::warn(LogCategory::Video, "PS NV12 compile error: %s\n", (errB?(char*)errB->GetBufferPointer():"?")); }
    else m_dev->CreatePixelShader(psB->GetBufferPointer(), psB->GetBufferSize(), nullptr, &m_psNV12);

    if (FAILED(D3DCompile(g_psP010, strlen(g_psP010), "psP", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psB, &errB)))
    { Logger::warn(LogCategory::Video, "PS P010 compile error: %s\n", (errB?(char*)errB->GetBufferPointer():"?")); }
    else m_dev->CreatePixelShader(psB->GetBufferPointer(), psB->GetBufferSize(), nullptr, &m_psP010);

    D3D11_INPUT_ELEMENT_DESC il[] = {
        {"POSITION",0,DXGI_FORMAT_R32G32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
        {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,8,D3D11_INPUT_PER_VERTEX_DATA,0},
    };
    m_dev->CreateInputLayout(il, 2, vsB->GetBufferPointer(), vsB->GetBufferSize(), &m_il);
    struct V { float x,y,u,v; } verts[] = {{-1,-1,0,1},{1,-1,1,1},{-1,1,0,0},{1,1,1,0}};
    D3D11_BUFFER_DESC vbd = {sizeof(verts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER};
    D3D11_SUBRESOURCE_DATA vd = {verts};
    m_dev->CreateBuffer(&vbd, &vd, &m_vb);

    D3D11_BUFFER_DESC cbd = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
    m_dev->CreateBuffer(&cbd, nullptr, &m_cbMatrix);

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    m_dev->CreateSamplerState(&sd, &m_sampler);

    D3D11_RASTERIZER_DESC rd = {}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE;
    m_dev->CreateRasterizerState(&rd, &m_rs);

    ComPtr<IDCompositionVisual> visual;
    m_dcompDev->CreateVisual(&visual);
    visual.As(&m_visual);
    m_visual->SetContent(m_swap.Get());
    m_dcompDev->CreateTargetForHwnd((HWND)window()->winId(), FALSE, &m_target);
    m_target->SetRoot(m_visual.Get());
    updateVisualPos();

    m_ready.store(true, std::memory_order_release);
    Logger::info(LogCategory::Video, "[DComp] OK scRGB %dx%d\n", m_swapW, m_swapH);
}

VideoSubmitResult D3D11Renderer::updateFrame(int w, int h,
    const uint8_t* y, const uint8_t* u, const uint8_t* v,
    int yStride, int uvStride)
{
    if (!m_ready.load(std::memory_order_acquire)) return VideoSubmitResult::NotReady;
    if (!m_swap || !m_dev || !m_ctx) return VideoSubmitResult::NotReady;

    std::lock_guard<std::mutex> lock(m_mutex);
    m_w = w; m_h = h;
    int ys = yStride > 0 ? yStride : w;
    int uvs = uvStride > 0 ? uvStride : w/2;
    m_y.assign(y, y + ys * h);
    m_u.assign(u, u + uvs * (h/2));
    m_v.assign(v, v + uvs * (h/2));
    m_isNV12 = false;
    m_frameReady = true;
    return render();
}

VideoSubmitResult D3D11Renderer::updateFrameNV12(int w, int h,
    const uint8_t* y, int yStride,
    const uint8_t* uv, int uvStride)
{
    if (!m_ready.load(std::memory_order_acquire)) return VideoSubmitResult::NotReady;
    if (!m_swap || !m_dev || !m_ctx) return VideoSubmitResult::NotReady;

    std::lock_guard<std::mutex> lock(m_mutex);
    m_w = w; m_h = h;
    bool is10bit = (yStride > 0 && yStride >= w * 2); // P010: 2字节/像素
    int yPixelBytes = is10bit ? 2 : 1;
    int uvPairBytes = is10bit ? 4 : 2; // UV pair = U + V, 各1或2字节

    // Y 平面：去 GPU padding
    int ys = yStride > 0 ? yStride : (w * yPixelBytes);
    m_y.resize(w * h * yPixelBytes);
    for (int row = 0; row < h; row++)
        memcpy(m_y.data() + row * w * yPixelBytes, y + row * ys, w * yPixelBytes);

    // NV12/P010 → YUV420P: 拆分交错 UV → 独立 U/V
    int uvs = uvStride > 0 ? uvStride : (w * yPixelBytes);
    int szU = (w / 2) * (h / 2) * (is10bit ? 2 : 1);
    m_u.resize(szU); m_v.resize(szU);
    for (int row = 0; row < h / 2; row++) {
        const uint8_t* src = uv + row * uvs;
        uint8_t* dstU = m_u.data() + row * (w / 2) * yPixelBytes;
        uint8_t* dstV = m_v.data() + row * (w / 2) * yPixelBytes;
        for (int col = 0; col < w / 2; col++) {
            memcpy(dstU + col * yPixelBytes, src + col * uvPairBytes, yPixelBytes);
            memcpy(dstV + col * yPixelBytes, src + col * uvPairBytes + yPixelBytes, yPixelBytes);
        }
    }
    m_isNV12 = false; // 拆完后走 YUV420P 3纹理路径
    m_frameReady = true;
    return render();
}

bool D3D11Renderer::probeNativeFrame(const D3D11VideoFrameView& view)
{
    if (!view.frame || view.frame->format != AV_PIX_FMT_D3D11 ||
        !view.texture || view.width <= 0 || view.height <= 0)
        return false;

    D3D11_TEXTURE2D_DESC desc{};
    view.texture->GetDesc(&desc);
    if (view.arraySlice >= desc.ArraySize) return false;
    if (!(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return false;
    if (desc.Format != DXGI_FORMAT_NV12 && desc.Format != DXGI_FORMAT_P010) return false;
    if (desc.Format == DXGI_FORMAT_P010 && !m_psP010) return false;
    if (desc.Format == DXGI_FORMAT_NV12 && !m_psNV12) return false;

    // Actually create SRVs to verify driver supports this format + slice
    DXGI_FORMAT yFmt  = (desc.Format == DXGI_FORMAT_P010) ? DXGI_FORMAT_R16_UNORM  : DXGI_FORMAT_R8_UNORM;
    DXGI_FORMAT uvFmt = (desc.Format == DXGI_FORMAT_P010) ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;

    ComPtr<ID3D11ShaderResourceView> probeY, probeUV;
    D3D11_SHADER_RESOURCE_VIEW_DESC srvY = {};
    srvY.Format = yFmt;
    srvY.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    srvY.Texture2DArray.MostDetailedMip = 0;
    srvY.Texture2DArray.MipLevels = 1;
    srvY.Texture2DArray.FirstArraySlice = view.arraySlice;
    srvY.Texture2DArray.ArraySize = 1;
    if (FAILED(m_dev->CreateShaderResourceView(view.texture, &srvY, probeY.GetAddressOf())))
        return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvUV = {};
    srvUV.Format = uvFmt;
    srvUV.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    srvUV.Texture2DArray.MostDetailedMip = 0;
    srvUV.Texture2DArray.MipLevels = 1;
    srvUV.Texture2DArray.FirstArraySlice = view.arraySlice;
    srvUV.Texture2DArray.ArraySize = 1;
    if (FAILED(m_dev->CreateShaderResourceView(view.texture, &srvUV, probeUV.GetAddressOf())))
        return false;

    return true;
}

void D3D11Renderer::setColorMatrix(const float mat[9]) { memcpy(m_matrix, mat, sizeof(m_matrix)); }
void D3D11Renderer::setBrightness(float b, float c) { m_bright = b; m_contrast = c; }
VideoSubmitResult D3D11Renderer::updateFrameD3D11(const D3D11VideoFrameView& view)
{
    if (!m_ready.load(std::memory_order_acquire)) return VideoSubmitResult::NotReady;
    if (!m_swap || !m_dev || !m_ctx) return VideoSubmitResult::NotReady;
    if (!m_psNV12) return VideoSubmitResult::UnsupportedFormat;

    // Validate frame
    if (!view.frame || view.frame->format != AV_PIX_FMT_D3D11 ||
        !view.texture || view.width <= 0 || view.height <= 0)
        return VideoSubmitResult::Failed;

    D3D11_TEXTURE2D_DESC desc{};
    view.texture->GetDesc(&desc);
    if (view.arraySlice >= desc.ArraySize)
        return VideoSubmitResult::Failed;

    // Determine format: NV12 or P010
    const bool isP010 = (desc.Format == DXGI_FORMAT_P010);
    const bool isNV12 = (desc.Format == DXGI_FORMAT_NV12);
    if (!isNV12 && !isP010)
        return VideoSubmitResult::UnsupportedFormat;

    if (isP010 && !m_psP010)
        return VideoSubmitResult::UnsupportedFormat;

    if (!(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE))
        return VideoSubmitResult::UnsupportedFormat;

    // Create SRVs for this array slice
    {
        DXGI_FORMAT yFmt  = isP010 ? DXGI_FORMAT_R16_UNORM  : DXGI_FORMAT_R8_UNORM;
        DXGI_FORMAT uvFmt = isP010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;

        D3D11_SHADER_RESOURCE_VIEW_DESC srvY = {};
        srvY.Format = yFmt;
        srvY.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        srvY.Texture2DArray.MostDetailedMip = 0;
        srvY.Texture2DArray.MipLevels = 1;
        srvY.Texture2DArray.FirstArraySlice = view.arraySlice;
        srvY.Texture2DArray.ArraySize = 1;
        HRESULT hr = m_dev->CreateShaderResourceView(view.texture, &srvY, m_srvY.ReleaseAndGetAddressOf());
        if (FAILED(hr)) return VideoSubmitResult::Failed;

        D3D11_SHADER_RESOURCE_VIEW_DESC srvUV = {};
        srvUV.Format = uvFmt;
        srvUV.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        srvUV.Texture2DArray.MostDetailedMip = 0;
        srvUV.Texture2DArray.MipLevels = 1;
        srvUV.Texture2DArray.FirstArraySlice = view.arraySlice;
        srvUV.Texture2DArray.ArraySize = 1;
        hr = m_dev->CreateShaderResourceView(view.texture, &srvUV, m_srvUV.ReleaseAndGetAddressOf());
        if (FAILED(hr)) { m_srvY.Reset(); return VideoSubmitResult::Failed; }
    }

    // Set constant buffer (BT.2020 matrix or custom)
    float cbData[16] = {};
    if (m_bright > 0.01f) {
        cbData[0]=1.164f; cbData[1]=0.0f;    cbData[2]=1.4746f;
        cbData[4]=1.164f; cbData[5]=-0.1646f; cbData[6]=-0.5714f;
        cbData[8]=1.164f; cbData[9]=1.8814f;  cbData[10]=0.0f;
        cbData[12]=80.0f/sqrtf(m_maxCLL/100.0f); cbData[13]=0.0f;
    } else {
        cbData[0]=m_matrix[0]; cbData[1]=m_matrix[3]; cbData[2]=m_matrix[6];
        cbData[4]=m_matrix[1]; cbData[5]=m_matrix[4]; cbData[6]=m_matrix[7];
        cbData[8]=m_matrix[2]; cbData[9]=m_matrix[5]; cbData[10]=m_matrix[8];
        cbData[12]=1.0f; cbData[13]=2.4f;
    }
    m_ctx->UpdateSubresource(m_cbMatrix.Get(), 0, nullptr, cbData, 0, 0);

    // Render target
    ComPtr<ID3D11Texture2D> bb;
    HRESULT hrBB = m_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)bb.GetAddressOf());
    if (FAILED(hrBB)) {
        m_srvY.Reset(); m_srvUV.Reset();
        return (hrBB == DXGI_ERROR_DEVICE_REMOVED || hrBB == DXGI_ERROR_DEVICE_RESET)
            ? VideoSubmitResult::DeviceLost : VideoSubmitResult::Failed;
    }
    HRESULT hrRTV = m_dev->CreateRenderTargetView(bb.Get(), nullptr, m_rtv.ReleaseAndGetAddressOf());
    if (FAILED(hrRTV)) {
        m_srvY.Reset(); m_srvUV.Reset();
        return (hrRTV == DXGI_ERROR_DEVICE_REMOVED || hrRTV == DXGI_ERROR_DEVICE_RESET)
            ? VideoSubmitResult::DeviceLost : VideoSubmitResult::Failed;
    }

    // ── P0-1: Create query + clone AVFrame BEFORE any Draw call ──
    Microsoft::WRL::ComPtr<ID3D11Query> query;
    D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
    HRESULT hrQ = m_dev->CreateQuery(&qd, query.GetAddressOf());
    if (FAILED(hrQ)) {
        m_srvY.Reset(); m_srvUV.Reset();
        return VideoSubmitResult::NotReady;
    }
    AVFrame* inFlight = av_frame_clone(view.frame);
    if (!inFlight) {
        m_srvY.Reset(); m_srvUV.Reset();
        return VideoSubmitResult::Failed;
    }
    // From here: AVFrame reference is held. Draw has not executed yet.
    // If anything fails after Draw, inFlight must be kept until query completes.

    float clear[4] = {0,0,0,1};
    m_ctx->OMSetRenderTargets(1, m_rtv.GetAddressOf(), nullptr);
    m_ctx->ClearRenderTargetView(m_rtv.Get(), clear);
    m_ctx->RSSetState(m_rs.Get()); m_ctx->IASetInputLayout(m_il.Get());
    UINT stride = 16, offset = 0;
    m_ctx->IASetVertexBuffers(0, 1, m_vb.GetAddressOf(), &stride, &offset);
    m_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    m_ctx->VSSetShader(m_vs.Get(), nullptr, 0);
    m_ctx->PSSetShader(isP010 ? m_psP010.Get() : m_psNV12.Get(), nullptr, 0);
    m_ctx->PSSetConstantBuffers(0, 1, m_cbMatrix.GetAddressOf());
    m_ctx->PSSetShaderResources(0, 1, m_srvY.GetAddressOf());
    m_ctx->PSSetShaderResources(1, 1, m_srvUV.GetAddressOf());
    m_ctx->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
    D3D11_VIEWPORT vp = {0,0,(float)m_swapW,(float)m_swapH,0,1};
    m_ctx->RSSetViewports(1, &vp);
    m_ctx->Draw(4, 0);

    // GPU has been dispatched — mark completion and Present
    m_ctx->End(query.Get());
    HRESULT hrPresent = m_swap->Present(0, 0);

    // Always track in-flight (even on Present failure — GPU already has Draw queued)
    {
        InFlightEntry entry;
        entry.frame = inFlight;
        entry.query = std::move(query);
        m_nativeInFlight.push_back(std::move(entry));
    }

    if (FAILED(hrPresent)) {
        return (hrPresent == DXGI_ERROR_DEVICE_REMOVED || hrPresent == DXGI_ERROR_DEVICE_RESET)
            ? VideoSubmitResult::DeviceLost : VideoSubmitResult::Presented;
    }

    // Poll for completed in-flight frames
    drainInFlight(false);

    static bool firstFrameLogged = false;
    if (!firstFrameLogged) {
        firstFrameLogged = true;
        Logger::info(LogCategory::Video,
            "D3D11_ZERO_COPY_FIRST_FRAME texture=%p slice=%u format=%s w=%d h=%d\n",
            static_cast<void*>(view.texture), (unsigned)view.arraySlice,
            isP010 ? "P010" : "NV12", view.width, view.height);
    }

    return VideoSubmitResult::Presented;
}

void D3D11Renderer::setMaxCLL(float maxCLL) { m_maxCLL = maxCLL > 0 ? maxCLL : 1000.0f; }

VideoSubmitResult D3D11Renderer::render() {
    if (!m_ready.load(std::memory_order_acquire)) return VideoSubmitResult::NotReady;
    if (!m_swap || !m_dev || !m_ctx) return VideoSubmitResult::NotReady;

    // === 零拷贝路径 (待设备共享后激活) ===
    if (0 && m_hasNativeFrame && m_nativeTexY && m_nativeTexUV && m_psNV12) {
        int w = m_nativeFrameW, h = m_nativeFrameH;
        m_hasNativeFrame = false;

        // 创建原生纹理的 SRV (同设备，零拷贝)
        m_dev->CreateShaderResourceView(m_nativeTexY, nullptr, m_srvY.ReleaseAndGetAddressOf());
        m_dev->CreateShaderResourceView(m_nativeTexUV, nullptr, m_srvUV.ReleaseAndGetAddressOf());

        float cbData[16] = {};
        // BT.2020 矩阵 + 曝光 (跟传统路径一致)
        if (m_bright > 0.01f) {
            cbData[0]=1.164f; cbData[1]=0.0f;    cbData[2]=1.4746f;
            cbData[4]=1.164f; cbData[5]=-0.1646f; cbData[6]=-0.5714f;
            cbData[8]=1.164f; cbData[9]=1.8814f;  cbData[10]=0.0f;
            cbData[12]=80.0f/sqrtf(m_maxCLL/100.0f); cbData[13]=0.0f;
        } else {
            cbData[0]=m_matrix[0]; cbData[1]=m_matrix[3]; cbData[2]=m_matrix[6];
            cbData[4]=m_matrix[1]; cbData[5]=m_matrix[4]; cbData[6]=m_matrix[7];
            cbData[8]=m_matrix[2]; cbData[9]=m_matrix[5]; cbData[10]=m_matrix[8];
            cbData[12]=1.0f; cbData[13]=2.4f;
        }
        m_ctx->UpdateSubresource(m_cbMatrix.Get(), 0, nullptr, cbData, 0, 0);

        ComPtr<ID3D11Texture2D> bb;
        HRESULT hr = m_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)bb.GetAddressOf());
        if (FAILED(hr)) {
            m_nativeTexY = nullptr; m_nativeTexUV = nullptr;
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                m_ready.store(false, std::memory_order_release);
                return VideoSubmitResult::DeviceLost;
            }
            return VideoSubmitResult::Failed;
        }
        hr = m_dev->CreateRenderTargetView(bb.Get(), nullptr, m_rtv.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            m_nativeTexY = nullptr; m_nativeTexUV = nullptr;
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                m_ready.store(false, std::memory_order_release);
                return VideoSubmitResult::DeviceLost;
            }
            return VideoSubmitResult::Failed;
        }
        float clear[4] = {0,0,0,1};
        m_ctx->OMSetRenderTargets(1, m_rtv.GetAddressOf(), nullptr);
        m_ctx->ClearRenderTargetView(m_rtv.Get(), clear);
        m_ctx->RSSetState(m_rs.Get()); m_ctx->IASetInputLayout(m_il.Get());
        UINT stride = 16, offset = 0;
        m_ctx->IASetVertexBuffers(0, 1, m_vb.GetAddressOf(), &stride, &offset);
        m_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        m_ctx->VSSetShader(m_vs.Get(), nullptr, 0);
        m_ctx->PSSetShader(m_psNV12.Get(), nullptr, 0);
        m_ctx->PSSetConstantBuffers(0, 1, m_cbMatrix.GetAddressOf());
        m_ctx->PSSetShaderResources(0, 1, m_srvY.GetAddressOf());
        m_ctx->PSSetShaderResources(1, 1, m_srvUV.GetAddressOf());
        m_ctx->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
        D3D11_VIEWPORT vp = {0,0,(float)m_swapW,(float)m_swapH,0,1};
        m_ctx->RSSetViewports(1, &vp);
        m_ctx->Draw(4, 0);
        HRESULT hrPresent = m_swap->Present(0, 0);
        m_nativeTexY = nullptr; m_nativeTexUV = nullptr;
        if (FAILED(hrPresent)) {
            if (hrPresent == DXGI_ERROR_DEVICE_REMOVED || hrPresent == DXGI_ERROR_DEVICE_RESET) {
                m_ready.store(false, std::memory_order_release);
                return VideoSubmitResult::DeviceLost;
            }
            return VideoSubmitResult::Failed;
        }
        return VideoSubmitResult::Presented;
    }

    // === 传统路径: CPU YUV 上传 ===
    if (!m_frameReady || m_y.empty() || m_w <= 0 || m_h <= 0)
        return VideoSubmitResult::NotReady;
    int w = m_w, h = m_h;
    UINT yRP = (UINT)(m_y.size() / h);
    UINT uvRP = (UINT)(m_u.size() / (h/2));
    bool is10bit = (yRP >= (UINT)(w * 2));

    auto ensureTex = [this, is10bit](ComPtr<ID3D11Texture2D>& tx, ComPtr<ID3D11ShaderResourceView>& sr,
                              int tw, int th, const uint8_t* d, UINT rp) -> HRESULT {
        if (!tx)  {
            D3D11_TEXTURE2D_DESC td = {}; td.Width = (UINT)tw; td.Height = (UINT)th;
            td.MipLevels = 1; td.ArraySize = 1;
            td.Format = is10bit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
            td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            HRESULT hr = m_dev->CreateTexture2D(&td, nullptr, tx.ReleaseAndGetAddressOf());
            if (FAILED(hr)) return hr;
            hr = m_dev->CreateShaderResourceView(tx.Get(), nullptr, sr.ReleaseAndGetAddressOf());
            if (FAILED(hr)) { tx.Reset(); return hr; }
        }
        m_ctx->UpdateSubresource(tx.Get(), 0, nullptr, d, rp, 0);
        return S_OK;
    };
    HRESULT hrTex = ensureTex(m_texY, m_srvY, w, h, m_y.data(), yRP);
    if (hrTex == DXGI_ERROR_DEVICE_REMOVED || hrTex == DXGI_ERROR_DEVICE_RESET) {
        m_ready.store(false, std::memory_order_release);
        return VideoSubmitResult::DeviceLost;
    }
    if (FAILED(hrTex)) return VideoSubmitResult::Failed;
    hrTex = ensureTex(m_texU, m_srvU, w/2, h/2, m_u.data(), uvRP);
    if (hrTex == DXGI_ERROR_DEVICE_REMOVED || hrTex == DXGI_ERROR_DEVICE_RESET) {
        m_ready.store(false, std::memory_order_release);
        return VideoSubmitResult::DeviceLost;
    }
    if (FAILED(hrTex)) return VideoSubmitResult::Failed;
    hrTex = ensureTex(m_texV, m_srvV, w/2, h/2, m_v.data(), uvRP);
    if (hrTex == DXGI_ERROR_DEVICE_REMOVED || hrTex == DXGI_ERROR_DEVICE_RESET) {
        m_ready.store(false, std::memory_order_release);
        return VideoSubmitResult::DeviceLost;
    }
    if (FAILED(hrTex)) return VideoSubmitResult::Failed;

    float cbData[16] = {};
    if (m_bright > 0.01f) {
        // BT.2020 矩阵三行
        cbData[0]=1.164f; cbData[1]=0.0f;    cbData[2]=1.4746f;
        cbData[4]=1.164f; cbData[5]=-0.1646f; cbData[6]=-0.5714f;
        cbData[8]=1.164f; cbData[9]=1.8814f;  cbData[10]=0.0f;
        // 曝光自适应: 80/sqrt(MaxCLL/100) → 参考白映射到 scRGB 中灰
        cbData[12] = 80.0f / sqrtf(m_maxCLL / 100.0f);
        cbData[13] = 0.0f;   // gamma=0 → HDR PQ 路径
    } else {
        // 转置: VodController 列主序 → CB 行主序 (R/G/B 行)
        cbData[0]=m_matrix[0]; cbData[1]=m_matrix[3]; cbData[2]=m_matrix[6];
        cbData[4]=m_matrix[1]; cbData[5]=m_matrix[4]; cbData[6]=m_matrix[7];
        cbData[8]=m_matrix[2]; cbData[9]=m_matrix[5]; cbData[10]=m_matrix[8];
        cbData[12] = 1.0f;
        cbData[13] = 2.4f;   // gamma=2.4 → SDR Gamma→线性 路径
    }
    m_ctx->UpdateSubresource(m_cbMatrix.Get(), 0, nullptr, cbData, 0, 0);

    ComPtr<ID3D11Texture2D> bb;
    HRESULT hrBB = m_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
    if (FAILED(hrBB)) {
        m_frameReady = false;
        if (hrBB == DXGI_ERROR_DEVICE_REMOVED || hrBB == DXGI_ERROR_DEVICE_RESET) {
            m_ready.store(false, std::memory_order_release);
            return VideoSubmitResult::DeviceLost;
        }
        return VideoSubmitResult::Failed;
    }
    HRESULT hrRTV = m_dev->CreateRenderTargetView(bb.Get(), nullptr, m_rtv.ReleaseAndGetAddressOf());
    if (FAILED(hrRTV)) {
        m_frameReady = false;
        if (hrRTV == DXGI_ERROR_DEVICE_REMOVED || hrRTV == DXGI_ERROR_DEVICE_RESET) {
            m_ready.store(false, std::memory_order_release);
            return VideoSubmitResult::DeviceLost;
        }
        return VideoSubmitResult::Failed;
    }

    float clear[4] = {0, 0, 0, 1};
    m_ctx->OMSetRenderTargets(1, m_rtv.GetAddressOf(), nullptr);
    m_ctx->ClearRenderTargetView(m_rtv.Get(), clear);
    m_ctx->RSSetState(m_rs.Get());
    m_ctx->IASetInputLayout(m_il.Get());
    UINT stride = 16, offset = 0;
    m_ctx->IASetVertexBuffers(0, 1, m_vb.GetAddressOf(), &stride, &offset);
    m_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    m_ctx->VSSetShader(m_vs.Get(), nullptr, 0);
    m_ctx->PSSetShader(m_ps.Get(), nullptr, 0);
    m_ctx->PSSetConstantBuffers(0, 1, m_cbMatrix.GetAddressOf());
    m_ctx->PSSetShaderResources(0, 1, m_srvY.GetAddressOf());
    m_ctx->PSSetShaderResources(1, 1, m_srvU.GetAddressOf());
    m_ctx->PSSetShaderResources(2, 1, m_srvV.GetAddressOf());
    m_ctx->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
    D3D11_VIEWPORT vp = {0, 0, (float)m_swapW, (float)m_swapH, 0, 1};
    m_ctx->RSSetViewports(1, &vp);
    m_ctx->Draw(4, 0);

    HRESULT hrPresent = m_swap->Present(0, 0);
    m_frameReady = false;
    if (FAILED(hrPresent)) {
        if (hrPresent == DXGI_ERROR_DEVICE_REMOVED || hrPresent == DXGI_ERROR_DEVICE_RESET) {
            m_ready.store(false, std::memory_order_release);
            return VideoSubmitResult::DeviceLost;
        }
        return VideoSubmitResult::Failed;
    }
    return VideoSubmitResult::Presented;
}
