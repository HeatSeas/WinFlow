#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <vector>

namespace FlowFullscreen {
struct Frame {
    int width{}, height{};
    std::vector<DWORD> pixels;
};

// One frame from the actual output, on a private device and worker thread.
// The retained CPU copy remains usable after a display-mode reset.
inline Frame ReadFrame(HMONITOR monitor, RECT bounds, HWND foreground) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return {};
    for (UINT a = 0; ; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(a, &adapter))) return {};
        for (UINT i = 0; ; ++i) {
            ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(i, &output))) break;
            DXGI_OUTPUT_DESC outputDesc{};
            if (FAILED(output->GetDesc(&outputDesc)) || outputDesc.Monitor != monitor) continue;
            if (outputDesc.Rotation != DXGI_MODE_ROTATION_IDENTITY ||
                !EqualRect(&outputDesc.DesktopCoordinates, &bounds)) return {};

            ComPtr<ID3D11Device> device;
            ComPtr<ID3D11DeviceContext> context;
            if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                &device, nullptr, &context))) return {};
            ComPtr<IDXGIOutput1> output1;
            ComPtr<IDXGIOutputDuplication> capture;
            if (FAILED(output.As(&output1)) || GetForegroundWindow() != foreground ||
                FAILED(output1->DuplicateOutput(device.Get(), &capture))) return {};
            ComPtr<IDXGIResource> resource;
            DXGI_OUTDUPL_FRAME_INFO info{};
            if (FAILED(capture->AcquireNextFrame(24, &info, &resource))) return {};
            struct ReleaseFrame {
                IDXGIOutputDuplication* capture;
                ~ReleaseFrame() { capture->ReleaseFrame(); }
            } release{capture.Get()};
            if (info.ProtectedContentMaskedOut || !info.LastPresentTime.QuadPart ||
                GetForegroundWindow() != foreground) return {};
            ComPtr<ID3D11Texture2D> image;
            if (FAILED(resource.As(&image))) return {};
            D3D11_TEXTURE2D_DESC desc{};
            image->GetDesc(&desc);
            if (desc.Width != static_cast<UINT>(bounds.right - bounds.left) ||
                desc.Height != static_cast<UINT>(bounds.bottom - bounds.top) ||
                desc.Width > 3840 || desc.Height > 2160 ||
                desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) return {};
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            desc.BindFlags = desc.MiscFlags = 0;
            ComPtr<ID3D11Texture2D> readback;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &readback))) return {};
            const int w = std::min<int>(desc.Width, 768);
            const int h = std::max(1, static_cast<int>(desc.Height * w / desc.Width));
            Frame frame{w, h, std::vector<DWORD>(w * h)};
            context->CopyResource(readback.Get(), image.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return {};
            bool nonblack = false;
            for (int y = 0; y < h; ++y) {
                const auto* row = reinterpret_cast<const DWORD*>(
                    static_cast<const BYTE*>(mapped.pData) + (y * desc.Height / h) * mapped.RowPitch);
                for (int x = 0; x < w; ++x) {
                    const DWORD pixel = row[x * desc.Width / w];
                    frame.pixels[y * w + x] = pixel | 0xff000000u;
                    nonblack |= (pixel & 0x00ffffffu) != 0;
                }
            }
            context->Unmap(readback.Get(), 0);
            if (!nonblack || GetForegroundWindow() != foreground) return {};
            return frame;
        }
    }
}
}
