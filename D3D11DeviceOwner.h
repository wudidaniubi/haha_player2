#pragma once
#ifdef HAHA_ENABLE_D3D11_NATIVE

#include <d3d11.h>
#include <wrl/client.h>
#include <memory>

struct D3D11DeviceOwner {
    Microsoft::WRL::ComPtr<ID3D11Device>        device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    bool multithreadProtected{false};

    // Create a shared D3D11 device suitable for both FFmpeg D3D11VA decode
    // and D3D11Renderer.  Returns nullptr on failure.
    static std::shared_ptr<D3D11DeviceOwner> create();
};

#endif // HAHA_ENABLE_D3D11_NATIVE
