#pragma once

// httpscreen - AMF H.264 Hardware-Encoder (AMD).
// Implementiert IH264Encoder ueber AMF (amfrt64.dll, dynamisch geladen).
// AMF-Header sind nur in der .cpp (pimpl) -> vendor-freies Interface bleibt sauber.

#include "Encoder.h"
#include <memory>

namespace httpscreen
{
    class AmfH264Encoder : public IH264Encoder
    {
    public:
        AmfH264Encoder();
        ~AmfH264Encoder() override;

        bool Init(Microsoft::WRL::ComPtr<ID3D11Device> device,
                  const EncoderConfig& cfg,
                  EncodedFrameCallback cb) override;

        HRESULT Submit(ID3D11Texture2D* nv12) override;
        void    ForceIdr() override;
        HRESULT Reconfigure(const EncoderConfig& cfg) override;

        void Shutdown() override;

        std::wstring BackendName() const override { return L"AMF"; }
        bool         IsReady()    const override;

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
