#pragma once
#include "IVideoRenderer.h"
#include <QQuickItem>
#include <atomic>
#include <mutex>
#include <deque>
#include <vector>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <memory>

struct D3D11DeviceOwner;

using Microsoft::WRL::ComPtr;

// ZC-2.1: Device policy for D3D11 initialization
enum class D3D11DevicePolicy : uint8_t {
    AllowPrivateFallback,  // Create private device if no shared device (legacy)
    ExternalRequired       // Must have shared device — fail if not set
};

// DirectComposition 官方 HDR 混合方案
class D3D11Renderer : public QQuickItem, public IVideoRenderer
{
    Q_OBJECT
public:
    explicit D3D11Renderer(QQuickItem *parent = nullptr);
    ~D3D11Renderer() override;

    QQuickItem* item() override { return this; }
    Q_INVOKABLE void releaseDComp();
    VideoSubmitResult updateFrame(int w, int h, const uint8_t* y, const uint8_t* u, const uint8_t* v,
                     int yStride, int uvStride) override;
    VideoSubmitResult updateFrameNV12(int w, int h, const uint8_t* y, int yStride,
                         const uint8_t* uv, int uvStride) override;
    void setColorMatrix(const float mat[9]) override;
    void setBrightness(float brightness, float contrast) override;
    void setMaxCLL(float maxCLL) override;
    VideoSubmitResult updateFrameD3D11(const D3D11VideoFrameView& frame) override;

    // ZC-2.1: shared device injection + explicit init
    void setDevicePolicy(D3D11DevicePolicy policy) { m_devicePolicy = policy; }
    bool setSharedDevice(std::shared_ptr<D3D11DeviceOwner> owner);
    Q_INVOKABLE bool initializeD3D11();
    ID3D11Device* nativeDeviceForDiagnostics() const noexcept;
    ID3D11Device* sharedDeviceForDiagnostics() const noexcept;
    bool isNativeRendererReady() const noexcept { return m_psNV12.Get() != nullptr; }
    bool probeNativeFrame(const D3D11VideoFrameView& view);

protected:
    void geometryChange(const QRectF &newGeo, const QRectF &oldGeo) override;

private:
    void initD3D11Internal();
    VideoSubmitResult render();
    void updateVisualPos();

    ComPtr<ID3D11Device> m_dev;
    ComPtr<ID3D11DeviceContext> m_ctx;
    ComPtr<IDXGISwapChain1> m_swap;
    ComPtr<ID3D11RenderTargetView> m_rtv;
    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11PixelShader> m_ps;
    ComPtr<ID3D11PixelShader> m_psNV12;  // 零拷贝 NV12 PS
    ComPtr<ID3D11PixelShader> m_psP010;  // 零拷贝 P010 PS
    ComPtr<ID3D11InputLayout> m_il;
    ComPtr<ID3D11Buffer> m_vb, m_cbMatrix;
    ComPtr<ID3D11Texture2D> m_texY, m_texU, m_texV, m_texUV;
    ComPtr<ID3D11ShaderResourceView> m_srvY, m_srvU, m_srvV, m_srvUV;
    ComPtr<ID3D11SamplerState> m_sampler;
    ComPtr<ID3D11RasterizerState> m_rs;
    ComPtr<ID3D11Device> m_devRef;  // 持有自建设备引用

    // DirectComposition
    ComPtr<IDCompositionDevice> m_dcompDev;
    ComPtr<IDCompositionVisual> m_visual;
    ComPtr<IDCompositionTarget> m_target;

    int m_w = 0, m_h = 0;
    int m_swapW = 0, m_swapH = 0;
    float m_matrix[9] = {1.164f,1.164f,1.164f, 0.0f,-0.392f,2.017f, 1.596f,-0.813f,0.0f};
    float m_bright = 0, m_contrast = 1.0f;
    float m_maxCLL = 1000.0f;  // 默认 1000 nit

    std::vector<uint8_t> m_y, m_u, m_v, m_uv; // m_uv: NV12 交错UV平面
    bool m_isNV12 = false;
    std::mutex m_mutex;
    D3D11DevicePolicy m_devicePolicy{D3D11DevicePolicy::AllowPrivateFallback};
    std::atomic<bool> m_ready{false};
    std::atomic<bool> m_windowReady{false};
    bool m_autoInitScheduled{false};
    bool m_frameReady = false;

    // ZC-2.1: shared device owner (set before initializeD3D11 via setSharedDevice)
    std::shared_ptr<D3D11DeviceOwner> m_sharedDeviceOwner;

    // ZC-3: in-flight native AVFrame + GPU completion query
    struct InFlightEntry {
        AVFrame* frame{nullptr};
        Microsoft::WRL::ComPtr<ID3D11Query> query;
    };
    std::deque<InFlightEntry> m_nativeInFlight;
    void drainInFlight(bool forceAll);

    // 零拷贝: D3D11VA 原生纹理
    ID3D11Texture2D* m_nativeTexY = nullptr;
    ID3D11Texture2D* m_nativeTexUV = nullptr;
    int m_nativeFrameW = 0, m_nativeFrameH = 0;
    bool m_hasNativeFrame = false;
};
