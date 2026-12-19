#pragma once

// httpscreen - vendor-freies H.264-Encoder-Interface.
//
// Das Encoding soll unabhaengig von der GPU sein (AMD = AMF, NVIDIA = NVENC,
// Intel = QSV). Diese Datei definiert das gemeinsame Interface + eine Factory,
// die den GPU-Vendor erkennt und das passende Backend erzeugt.
//
// Backends:
//   - AmfH264Encoder   (AMD, amfrt64.dll)   [implementiert]
//   - NvencH264Encoder (NVIDIA, nvencodeapi) [folgt]
//   - QsvH264Encoder   (Intel)               [folgt]
//
// Die Uebrige Pipeline (VideoConverter, StreamServer, StreamPipeline) ist
// vendor-agnostic und hangelt sich allein ueber IH264Encoder.

#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <functional>
#include <cstdint>
#include <string>
#include <memory>

namespace httpscreen
{
    struct EncoderConfig
    {
        UINT width  = 1920;
        UINT height = 1080;
        int  fps        = 60;
        int  bitrateKbps = 20000;   // Ziel-Bitrate
        int  gopFrames   = 120;     // IDR-Periode in Frames
        int  level       = 50;      // H.264 level_idc; fest 5.0 (StreamPipeline.cpp kH264Level)
    };

    // Wird aufgerufen, sobald ein encodiertes Access Unit (Annex-B) bereitsteht.
    // keyframe = true -> selbstenthalten (IDR + SPS/PPS), fuer Client-Start/Recover.
    // pts ist intern (das Wire-Protokoll braucht keinen Timestamp).
    using EncodedFrameCallback =
        std::function<void(const uint8_t* data, size_t size, bool keyframe, int64_t pts)>;

    class IH264Encoder
    {
    public:
        virtual ~IH264Encoder() = default;

        // Initialisiert den Encoder auf dem gegebenen D3D11-Geraet.
        // nv12-Texturen (vom VideoConverter) muessen vom selben Geraet sein.
        virtual bool Init(Microsoft::WRL::ComPtr<ID3D11Device> device,
                          const EncoderConfig& cfg,
                          EncodedFrameCallback cb) = 0;

        // Reicht eine NV12-Textur ein — NON-BLOCKING (claude2 §4): kopiert die Textur
        // intern in einen Ring + gibt sofort zurueck. Encoding läuft auf dem
        // Encoder-Worker-Thread, Output via Callback. Der Caller darf die
        // Quelldatextur (VideoConverter) sofort wiederverwenden.
        virtual HRESULT Submit(ID3D11Texture2D* nv12) = 0;

        // Fordert ein IDR fuer das naechste eingereichte Frame an (neuer Client,
        // Recover nach Drop, Auflösungswechsel). Eigener Aufruf — kein Submit-Flag.
        virtual void ForceIdr() = 0;

        // Rekonfiguriert (Aufloesung/fps/Bitrate). Legt den Encoder NEU an
        // (claude2 §4: nicht "Properties ändern und hoffen").
        virtual HRESULT Reconfigure(const EncoderConfig& cfg) = 0;

        // Endgueltig freigeben (AMF/NVENC/... Ressourcen). Idempotent.
        virtual void Shutdown() = 0;

        virtual std::wstring BackendName() const = 0;
        virtual bool         IsReady()    const = 0;
    };

    enum class GpuVendor { Unknown = 0, Amd, Nvidia, Intel };

    // Erkennt den GPU-Vendor aus dem D3D11-Geraet (DXGI-Adapter VendorId).
    GpuVendor DetectGpuVendor(Microsoft::WRL::ComPtr<ID3D11Device> device);

    // Factory: waehlt + erzeugt das Backend passend zum Vendor.
    // nullptr, falls kein Backend verfuegbar ist.
    std::unique_ptr<IH264Encoder> CreateH264Encoder(Microsoft::WRL::ComPtr<ID3D11Device> device);
}
