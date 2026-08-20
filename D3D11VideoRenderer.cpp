#include "D3D11VideoRenderer.h"
#include <QQuickWindow>
#include <QtQuick/qsgtexture_platform.h>
#include <QDebug>
#include <cstring>

static const char* g_vs =
    "struct VSIn { float2 p : POS; float2 uv : TEXCOORD0; };\n"
    "struct VSOut { float4 p : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VSOut main(VSIn i) { VSOut o; o.p = float4(i.p,0,1); o.uv = i.uv; return o; }\n";

static const char* g_ps =
    "Texture2D texY:register(t0);Texture2D texU:register(t1);Texture2D texV:register(t2);\n"
    "SamplerState sam:register(s0);\n"
    "cbuffer CB:register(b0){float3x3 m;float b;float c;float2 pad;};\n"
    "float4 main(float4 p:SV_POSITION,float2 uv:TEXCOORD0):SV_TARGET{\n"
    " float3 y;y.x=texY.Sample(sam,uv).r-0.0627;y.y=texU.Sample(sam,uv).r-0.5;y.z=texV.Sample(sam,uv).r-0.5;\n"
    " float3 r=mul(m,y);r=(r-0.5)*c+0.5+b;return float4(r,1);}\n";

struct CB { float mat[9]; float b, c; float pad[2]; };

D3D11VideoRenderer::D3D11VideoRenderer(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
}

D3D11VideoRenderer::~D3D11VideoRenderer() {
    if (m_ctx) m_ctx->ClearState();
}

bool D3D11VideoRenderer::initD3D11() {
    if (m_ready) return true;

    // 获取 Qt Quick 的 D3D11 设备
    if (window() && window()->rendererInterface()) {
        m_dev = static_cast<ID3D11Device*>(window()->rendererInterface()->getResource(
            window(), QSGRendererInterface::DeviceResource));
        if (m_dev) {
            m_dev->GetImmediateContext(&m_ctx);
            qDebug() << "【D3D11】使用 Qt 共享设备";
        }
    }

    // 回退：自建设备（m_ownDev 持有引用）
    if (!m_dev) {
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef _DEBUG
        flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            flags, &fl, 1, D3D11_SDK_VERSION, &m_ownDev, nullptr, &m_ctx);
        if (FAILED(hr)) { qWarning() << "D3D11 device failed:" << hr; return false; }
        m_dev = m_ownDev.Get();
        qDebug() << "【D3D11】自建设备（回退）";
    }

    ComPtr<ID3DBlob> vsB, psB;
    D3DCompile(g_vs, strlen(g_vs), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsB, nullptr);
    D3DCompile(g_ps, strlen(g_ps), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psB, nullptr);
    m_dev->CreateVertexShader(vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr, &m_vs);
    m_dev->CreatePixelShader(psB->GetBufferPointer(), psB->GetBufferSize(), nullptr, &m_ps);

    D3D11_INPUT_ELEMENT_DESC il[] = {
        {"POS",0,DXGI_FORMAT_R32G32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
        {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,8,D3D11_INPUT_PER_VERTEX_DATA,0},
    };
    m_dev->CreateInputLayout(il, 2, vsB->GetBufferPointer(), vsB->GetBufferSize(), &m_il);

    struct V { float x,y,u,v; } verts[] = {{-1,-1,0,1},{1,-1,1,1},{-1,1,0,0},{1,1,1,0}};
    D3D11_BUFFER_DESC vbd = {sizeof(verts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER};
    D3D11_SUBRESOURCE_DATA vd = {verts};
    m_dev->CreateBuffer(&vbd, &vd, &m_vb);

    D3D11_BUFFER_DESC cbd = {sizeof(CB), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
    m_dev->CreateBuffer(&cbd, nullptr, &m_cbMatrix);

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    m_dev->CreateSamplerState(&sd, &m_sampler);

    D3D11_RASTERIZER_DESC rd = {}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE;
    m_dev->CreateRasterizerState(&rd, &m_rs);

    m_ready = true;
    qDebug() << "【D3D11VideoRenderer】OK";
    return true;
}

void D3D11VideoRenderer::updateFrame(int w, int h,
    const uint8_t* y, const uint8_t* u, const uint8_t* v,
    int yStride, int uvStride)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_w = w; m_h = h;
    int ys = yStride > 0 ? yStride : w;
    int uvs = uvStride > 0 ? uvStride : w/2;
    m_y.assign(y, y + ys * h);
    m_u.assign(u, u + uvs * (h/2));
    m_v.assign(v, v + uvs * (h/2));
    m_frameReady = true;
    QMetaObject::invokeMethod(this, "update", Qt::QueuedConnection);
}

void D3D11VideoRenderer::setColorMatrix(const float mat[9]) {
    std::lock_guard<std::mutex> lock(m_mutex);
    memcpy(m_matrix, mat, 9*sizeof(float));
}

void D3D11VideoRenderer::setBrightness(float b, float c) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_bright = b; m_contrast = c;
}

void D3D11VideoRenderer::ensureTexture(int w, int h) {
    auto ct = [&](ComPtr<ID3D11Texture2D>& tx, ComPtr<ID3D11ShaderResourceView>& sr, int tw, int th) {
        if (tx) return;
        D3D11_TEXTURE2D_DESC td = {}; td.Width = tw; td.Height = th;
        td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8_UNORM;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        m_dev->CreateTexture2D(&td, nullptr, &tx);
        m_dev->CreateShaderResourceView(tx.Get(), nullptr, &sr);
    };
    ct(m_texY, m_srvY, w, h);
    ct(m_texU, m_srvU, w/2, h/2);
    ct(m_texV, m_srvV, w/2, h/2);

    if (!m_texOut || m_texOutW != w || m_texOutH != h) {
        m_texOutW = w; m_texOutH = h;
        D3D11_TEXTURE2D_DESC td = {}; td.Width = w; td.Height = h;
        td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        m_texOut.Reset(); m_rtvOut.Reset();
        m_dev->CreateTexture2D(&td, nullptr, &m_texOut);
        m_dev->CreateRenderTargetView(m_texOut.Get(), nullptr, &m_rtvOut);
    }
}

QSGNode *D3D11VideoRenderer::updatePaintNode(QSGNode *old, UpdatePaintNodeData *) {
    if (!initD3D11()) {
        QImage red(16, 16, QImage::Format_RGBA8888); red.fill(QColor(255, 0, 0));
        auto *n = static_cast<QSGSimpleTextureNode*>(old);
        if (!n) n = new QSGSimpleTextureNode();
        auto *t = window()->createTextureFromImage(red);
        if (t) { if (n->texture()) delete n->texture(); n->setTexture(t); n->setRect(boundingRect()); }
        return n;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_frameReady || m_y.empty()) return old;

    int w = m_w, h = m_h;
    ensureTexture(w, h);

    m_ctx->UpdateSubresource(m_texY.Get(), 0, nullptr, m_y.data(), w, 0);
    m_ctx->UpdateSubresource(m_texU.Get(), 0, nullptr, m_u.data(), w/2, 0);
    m_ctx->UpdateSubresource(m_texV.Get(), 0, nullptr, m_v.data(), w/2, 0);

    CB cb; memcpy(cb.mat, m_matrix, 9*sizeof(float)); cb.b = m_bright; cb.c = m_contrast; memset(cb.pad, 0, sizeof(cb.pad));
    m_ctx->UpdateSubresource(m_cbMatrix.Get(), 0, nullptr, &cb, 0, 0);

    float clear[4] = {0,0,0,1};
    m_ctx->OMSetRenderTargets(1, m_rtvOut.GetAddressOf(), nullptr);
    m_ctx->ClearRenderTargetView(m_rtvOut.Get(), clear);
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
    D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
    m_ctx->RSSetViewports(1, &vp);
    m_ctx->Draw(4, 0);

    // 恢复 D3D11 状态，不污染 Qt 的 immediate context
    ID3D11ShaderResourceView *nullSRVs[3] = {nullptr, nullptr, nullptr};
    m_ctx->PSSetShaderResources(0, 3, nullSRVs);
    m_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    m_ctx->Flush();

    // 零拷贝：D3D11 纹理 → Qt SceneGraph
    auto *n = static_cast<QSGSimpleTextureNode*>(old);
    if (!n) n = new QSGSimpleTextureNode();
    auto *t = QNativeInterface::QSGD3D11Texture::fromNative(
        m_texOut.Get(), window(), QSize(w, h));
    if (t) {
        if (n->texture()) delete n->texture();
        n->setTexture(t);
        n->setRect(boundingRect());
    }
    delete old;
    m_frameReady = false;
    return n;
}
