#pragma once

// httpscreen - BGRA8 -> NV12 Konverter (+ Skalierung) via D3D11 VideoProcessor.
// Nimmt die BGRA-Textur aus dem IddCx-SwapChain-Frame, liefert eine NV12-Textur
// (Zielgroesse = base*scale, gerade gerundet) als Input fuer den AMF-Encoder.
//
// Hinweis: Der SwapChain-Surface wird zuerst per CopyResource in eine eigene
// BGRA-Staging-Textur kopiert (IddCx-Buffer sind nicht immer direkt als
// VideoProcessor-Input nutzbar). Bei Groessenwechsel wird der VideoProcessor
// rekreiert.

#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <wrl/client.h>
#include <cstdint>

namespace httpscreen
{
    class VideoConverter
    {
    public:
        VideoConverter() = default;
        ~VideoConverter();

        VideoConverter(const VideoConverter&) = delete;
        VideoConverter& operator=(const VideoConverter&) = delete;

        // Stellt den VideoProcessor fuer das gegebene Geraet ein.
        HRESULT Init(Microsoft::WRL::ComPtr<ID3D11Device> device);

        // Konvertiert + skaliert bgra (srcW x srcH) auf outW x outW nach *ppNv12.
        // *ppNv12 wird (wiederverwendet) zurueckgegeben; Owner: Aufrufer (Release).
        // Zielgroesse muss gerade sein; wird hier notfalls gerundet.
        HRESULT Convert(ID3D11Texture2D* bgra, UINT srcW, UINT srcH,
                        UINT outW, UINT outH, ID3D11Texture2D** ppNv12);

        // Aktualisiert die Ausgabegroeesse (rekreiert Processor/Texturen bei Change).
        void SetTargetSize(UINT w, UINT h);

        // Device-Context flushen (vor AMF-Submit sicherheitshalber).
        void Flush();

    private:
        HRESULT EnsureProcessor();
        HRESULT EnsureTextures(UINT w, UINT h);
        void    ReleaseAll();

        Microsoft::WRL::ComPtr<ID3D11Device>         m_device;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext>  m_context;
        Microsoft::WRL::ComPtr<ID3D11VideoDevice>    m_videoDevice;
        Microsoft::WRL::ComPtr<ID3D11VideoContext>   m_videoContext;

        Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> m_enumerator;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessor>           m_processor;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_bgraStaging;   // Copy-Target vom SwapChain
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView>  m_inputView;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_nv12;          // Output fuer AMF
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> m_outputView;

        UINT m_srcW = 0, m_srcH = 0;     // Groesse der letzten Konvertierung (Staging)
        UINT m_outW = 0, m_outH = 0;     // Zielgroesse NV12
        UINT m_nv12W = 0, m_nv12H = 0;   // Groesse der aktuell allokierten NV12-Textur
        bool m_processorDirty = true;
    };
}
