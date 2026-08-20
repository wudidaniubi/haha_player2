#pragma once
#include "IVideoRenderer.h"
#include <QQuickItem>
#include <QSGSimpleTextureNode>
#include <mutex>
#include <vector>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

class D3D11VideoRenderer : public QQuickItem, public IVideoRenderer
{
    Q_OBJECT
public:
    explicit D3D11VideoRenderer(QQuickItem *parent = nullptr);
    ~D3D11VideoRenderer() override;

    QQuickItem* item() override { return this; }
    void updateFrame(int w, int h, const uint8_t* y, const uint8_t* u, const uint8_t* v,
                     int yStride, int uvStride) override;
    void setColorMatrix(const float mat[9]) override;
    void setBrightness(float brightness, float contrast) override;

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override;

private:
    bool initD3D11();
    void renderToTexture();
    void ensureTexture(int w, int h);

    // 帧数据（渲染线程写入，updatePaintNode 读取）
    std::mutex m_mutex;
    int m_w = 0, m_h = 0;
    std::vector<uint8_t> m_y, m_u, m_v;
    bool m_frameReady = false;

    float m_matrix[9] = {1.164f,1.164f,1.164f, 0.0f,-0.392f,2.017f, 1.596f,-0.813f,0.0f};
    float m_bright = 0, m_contrast = 1.0f;
    bool m_paramsDirty = false;

    // D3D11 资源
    ID3D11Device *m_dev = nullptr;             // 指向当前活动设备的裸指针
    ComPtr<ID3D11Device> m_ownDev;             // 自建设备的生命周期管理
    ComPtr<ID3D11DeviceContext> m_ctx;
    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11PixelShader> m_ps;
    ComPtr<ID3D11InputLayout> m_il;
    ComPtr<ID3D11Buffer> m_vb, m_cbMatrix, m_cbBrightness;
    ComPtr<ID3D11SamplerState> m_sampler;
    ComPtr<ID3D11RasterizerState> m_rs;
    ComPtr<ID3D11Texture2D> m_texY, m_texU, m_texV, m_texOut;
    ComPtr<ID3D11ShaderResourceView> m_srvY, m_srvU, m_srvV;
    ComPtr<ID3D11RenderTargetView> m_rtvOut;
    int m_texOutW = 0, m_texOutH = 0;

    bool m_ready = false;
};
