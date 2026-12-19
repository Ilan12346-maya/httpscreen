#include "Encoder.h"
#include "AmfH264Encoder.h"

#include <dxgi1_4.h>
#include <d3d11.h>

// NVENC (NVIDIA) und QSV (Intel) folgen als weitere IH264Encoder-Backends.

namespace httpscreen
{
    using Microsoft::WRL::ComPtr;

    GpuVendor DetectGpuVendor(ComPtr<ID3D11Device> device)
    {
        if (!device) return GpuVendor::Unknown;

        ComPtr<IDXGIDevice> dxgi;
        if (FAILED(device.As(&dxgi))) return GpuVendor::Unknown;

        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dxgi->GetAdapter(&adapter))) return GpuVendor::Unknown;

        ComPtr<IDXGIAdapter1> a1;
        if (FAILED(adapter.As(&a1))) return GpuVendor::Unknown;

        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(a1->GetDesc1(&desc))) return GpuVendor::Unknown;

        switch (desc.VendorId)
        {
            case 0x1002: return GpuVendor::Amd;     // AMD  -> AMF
            case 0x10DE: return GpuVendor::Nvidia;  // NVIDIA -> NVENC (folgt)
            case 0x8086: return GpuVendor::Intel;   // Intel -> QSV  (folgt)
            default:     return GpuVendor::Unknown;
        }
    }

    std::unique_ptr<IH264Encoder> CreateH264Encoder(ComPtr<ID3D11Device> device)
    {
        const GpuVendor vendor = DetectGpuVendor(device);

        // Aktuell nur AMD-Backend (AMF). Vendor Unknown faellt auf AMF zurueck
        // (hufig AMD ohne sauber gemeldeten VendorId); NVENC/QSV folgen.
        if (vendor == GpuVendor::Amd || vendor == GpuVendor::Unknown)
        {
            return std::make_unique<AmfH264Encoder>();
        }

        // NVIDIA / Intel: Backend noch nicht implementiert.
        return nullptr;
    }
}
