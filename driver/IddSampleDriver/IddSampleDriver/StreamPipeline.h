#pragma once

// httpscreen - StreamPipeline: das Glue-Stueck zwischen IddCx-Frame und StreamServer.
//
// Datenpfad (aufruf aus SwapChainProcessor::RunCore, darf NICHT blockieren — claude3/CLAUDE §1.3):
//   RunCore -> ProcessFrame(bgra) -> VideoConverter (BGRA->NV12, sync GPU) -> Encoder.Submit
//   (non-blocking, kopiert in Encoder-Ring) -> [Encoder-Worker] -> Callback -> StreamServer.Broadcast.
//
// On-Demand (claude3 §1.4): Encoder existert nur wenn >=1 Client. Erster Client -> Encoder an +
// ForceIdr; letzter Client -> Encoder aus (~0% GPU).
//
// Statischer Desktop (CLAUDE §5.1 / claude3 §5.1): IddCx liefert nur bei Änderung Frames.
// Letzte NV12 cachen + ein Pacer-Thread encodiert im Stillstand >=1 Hz weiter (Heartbeat),
// damit ein neuer Client sofort ein Bild bekommt.

#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <memory>

#include "Config.h"

namespace httpscreen
{
    class StreamServer;

    class StreamPipeline
    {
    public:
        StreamPipeline();
        ~StreamPipeline();

        StreamPipeline(const StreamPipeline&) = delete;
        StreamPipeline& operator=(const StreamPipeline&) = delete;

        // device = IddCx-Render-Device (desselben LUID-Adapters). server = Ziel-Server.
        // cfg = ini (Obergrenzen + Pfade). Verdrahtet die Server-Callbacks.
        bool Init(Microsoft::WRL::ComPtr<ID3D11Device> device, StreamServer* server, const Config& cfg);
        void Shutdown();

        // Aufruf aus dem RunCore-Hook. Non-blocking (sync GPU-Copies ok).
        // bgra = SwapChain-Frame-Textur; w/h = deren Groesse.
        void ProcessFrame(ID3D11Texture2D* bgra, UINT w, UINT h);

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
