#include "D3D11DeviceOwner.h"
#ifdef HAHA_ENABLE_D3D11_NATIVE
#include "Logger.h"
#include <d3d11_4.h>

std::shared_ptr<D3D11DeviceOwner> D3D11DeviceOwner::create()
{
    auto owner = std::make_shared<D3D11DeviceOwner>();

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    D3D_FEATURE_LEVEL gotFl{};

    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        flags, &fl, 1, D3D11_SDK_VERSION,
        &owner->device, &gotFl, &owner->context);

    if (FAILED(hr)) {
        Logger::error(LogCategory::Video,
            "D3D11_SHARED_DEVICE_FAILED stage=create_device hr=0x%lx\n",
            (unsigned long)hr);
        return nullptr;
    }

    // Enable multithread protection: FFmpeg decode thread + Render thread
    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread;
    HRESULT mtHr = owner->context.As(&multithread);
    if (SUCCEEDED(mtHr) && multithread) {
        multithread->SetMultithreadProtected(TRUE);
        owner->multithreadProtected = (multithread->GetMultithreadProtected() == TRUE);
    } else {
        owner->multithreadProtected = false;
        Logger::warn(LogCategory::Video,
            "D3D11_MULTITHREAD_PROTECTION_FAILED hr=0x%08X\n",
            static_cast<unsigned int>(mtHr));
    }

    Logger::info(LogCategory::Video,
        "D3D11_SHARED_DEVICE_CREATED device=%p featureLevel=0x%x multithreadProtected=%d\n",
        static_cast<void*>(owner->device.Get()),
        static_cast<unsigned>(gotFl),
        static_cast<int>(owner->multithreadProtected));
    return owner;
}

#endif // HAHA_ENABLE_D3D11_NATIVE
