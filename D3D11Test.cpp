#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_3.h>
#include <wrl/client.h>
#include <cstdint>

using Microsoft::WRL::ComPtr;

static const char* g_vs = R"(
struct VSIn { float2 p : POSITION; float2 uv : TEXCOORD0; };
struct VSOut { float4 p : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut main(VSIn i) { VSOut o; o.p = float4(i.p,0,1); o.uv = i.uv; return o; }
)";

static const char* g_ps =
    "Texture2D tex : register(t0);\n"
    "SamplerState sam : register(s0);\n"
    "float4 main(float4 p:SV_POSITION, float2 uv:TEXCOORD0):SV_TARGET {\n"
    "    return tex.Sample(sam, uv);\n"
    "}\n";

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProc(hwnd, msg, wp, lp);
}

#include <cstdio>
int main() {
    HINSTANCE hInst = GetModuleHandle(nullptr);
    printf("D3D11 Test starting...\n");
    // Register window
    WNDCLASSEXW wcx = {};
    wcx.cbSize = sizeof(wcx);
    wcx.lpfnWndProc = WndProc;
    wcx.hInstance = hInst;
    wcx.lpszClassName = L"D3D11TestWnd";
    RegisterClassExW(&wcx);

    HWND hwnd = CreateWindowExW(0, L"D3D11TestWnd", L"D3D11 Test",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 640, 480,
        nullptr, nullptr, hInst, nullptr);
    ShowWindow(hwnd, SW_SHOW);

    // D3D11 init
    printf("Creating D3D11 device...\n");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        &fl, 1, D3D11_SDK_VERSION, &device, nullptr, &context);
    if (FAILED(hr)) {
        printf("D3D11CreateDevice failed: 0x%08X\n", hr);
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            &fl, 1, D3D11_SDK_VERSION, &device, nullptr, &context);
        if (FAILED(hr)) { printf("WARP also failed\n"); return 1; }
        printf("Using WARP software renderer\n");
    }
    printf("D3D11 device OK\n"); fflush(stdout);

    printf("Getting DXGI factory...\n"); fflush(stdout);
    ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT hr2 = device.As(&dxgiDevice);
    printf("device->As: 0x%08X dxgi=%p\n", hr2, dxgiDevice.Get());
    ComPtr<IDXGIAdapter> adapter;
    dxgiDevice->GetAdapter(&adapter);
    printf("adapter: %p\n", adapter.Get());
    ComPtr<IDXGIFactory2> factory;
    hr2 = adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&factory);
    printf("factory: %p hr=0x%08X\n", factory.Get(), hr2);

    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = 0; scd.Height = 0;
    scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGISwapChain1> swapchain;
    factory->CreateSwapChainForHwnd(device.Get(), hwnd, &scd, nullptr, nullptr, &swapchain);

    // Test texture (color gradient)
    uint8_t pixels[256 * 256 * 4];
    for (int y = 0; y < 256; y++)
    for (int x = 0; x < 256; x++) {
        int i = (y * 256 + x) * 4;
        pixels[i] = (uint8_t)x;
        pixels[i+1] = (uint8_t)y;
        pixels[i+2] = 128;
        pixels[i+3] = 255;
    }

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 256; td.Height = 256; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initData = {pixels, 256 * 4, 0};
    ComPtr<ID3D11Texture2D> texture;
    device->CreateTexture2D(&td, &initData, &texture);
    ComPtr<ID3D11ShaderResourceView> srv;
    device->CreateShaderResourceView(texture.Get(), nullptr, &srv);

    // Shaders
    printf("Compiling shaders...\n");
    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    HRESULT vsHr = D3DCompile(g_vs, strlen(g_vs), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsBlob, &errBlob);
    if (FAILED(vsHr)) { printf("VS compile error: %s\n", (char*)errBlob->GetBufferPointer()); return 1; }
    HRESULT psHr = D3DCompile(g_ps, strlen(g_ps), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psBlob, &errBlob);
    if (FAILED(psHr)) { printf("PS compile error: %s\n", (char*)errBlob->GetBufferPointer()); return 1; }
    printf("Shaders compiled OK\n");

    ComPtr<ID3D11VertexShader> vs;
    device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
    ComPtr<ID3D11PixelShader> ps;
    device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);

    D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ComPtr<ID3D11InputLayout> inputLayout;
    device->CreateInputLayout(layout, 2, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &inputLayout);

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ComPtr<ID3D11SamplerState> sampler;
    device->CreateSamplerState(&sd, &sampler);

    struct Vertex { float x, y, u, v; };
    Vertex verts[] = {{-1,-1,0,1}, {1,-1,1,1}, {-1,1,0,0}, {1,1,1,0}};
    D3D11_BUFFER_DESC vbd = {sizeof(verts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER};
    D3D11_SUBRESOURCE_DATA vd = {verts};
    ComPtr<ID3D11Buffer> vertexBuffer;
    device->CreateBuffer(&vbd, &vd, &vertexBuffer);

    // Create RTV once (backbuffer from swapchain, re-obtain each frame for flip discard)
    ComPtr<ID3D11RenderTargetView> rtv;

    // 关掉背面剔除便于测试
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    ComPtr<ID3D11RasterizerState> rs;
    device->CreateRasterizerState(&rd, &rs);
    context->RSSetState(rs.Get());

    // Main loop
    MSG msg = {};
    while (msg.message != WM_QUIT) {
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }

        ComPtr<ID3D11Texture2D> backBuffer;
        swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuffer);
        device->CreateRenderTargetView(backBuffer.Get(), nullptr, rtv.ReleaseAndGetAddressOf());

        float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        context->ClearRenderTargetView(rtv.Get(), clear);

        context->IASetInputLayout(inputLayout.Get());
        UINT stride = sizeof(Vertex), offset = 0;
        context->IASetVertexBuffers(0, 1, vertexBuffer.GetAddressOf(), &stride, &offset);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(ps.Get(), nullptr, 0);
        context->PSSetShaderResources(0, 1, srv.GetAddressOf());
        context->PSSetSamplers(0, 1, sampler.GetAddressOf());

        D3D11_VIEWPORT vp = {0, 0, 640, 480, 0, 1};
        context->RSSetViewports(1, &vp);
        context->Draw(4, 0);

        swapchain->Present(1, 0);
    }
    return 0;
}
