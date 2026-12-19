#include "VideoConverter.h"
#include <algorithm>

namespace httpscreen
{
    using Microsoft::WRL::ComPtr;

    VideoConverter::~VideoConverter()
    {
        ReleaseAll();
    }

    void VideoConverter::ReleaseAll()
    {
        m_outputView.Reset();
        m_nv12.Reset();
        m_inputView.Reset();
        m_bgraStaging.Reset();
        m_processor.Reset();
        m_enumerator.Reset();
        m_srcW = m_srcH = m_outW = m_outH = 0;
        m_nv12W = m_nv12H = 0;
        m_processorDirty = true;
    }

    HRESULT VideoConverter::Init(ComPtr<ID3D11Device> device)
    {
        if (!device) return E_INVALIDARG;
        m_device = device;
        m_device->GetImmediateContext(&m_context);
        HRESULT hr = m_device.As(&m_videoDevice);
        if (FAILED(hr)) return hr;
        hr = m_context.As(&m_videoContext);
        if (FAILED(hr)) return hr;
        return S_OK;
    }

    void VideoConverter::SetTargetSize(UINT w, UINT h)
    {
        // Auf gerade Groessen runden (NV12-Chroma-Subsampling).
        w = (w + 1) & ~1u;
        h = (h + 1) & ~1u;
        if (w != m_outW || h != m_outH)
        {
            m_outW = w;
            m_outH = h;
            m_processorDirty = true;
            // Output-Textur/View wegwerfen (Groesse geaendert).
            m_outputView.Reset();
            m_nv12.Reset();
        }
    }

    HRESULT VideoConverter::EnsureProcessor()
    {
        if (!m_processorDirty && m_processor && m_enumerator) return S_OK;

        m_processor.Reset();
        m_enumerator.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc = {};
        desc.InputFrameFormat   = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputWidth         = m_srcW ? m_srcW : 1920;
        desc.InputHeight        = m_srcH ? m_srcH : 1080;
        desc.OutputWidth        = m_outW ? m_outW : desc.InputWidth;
        desc.OutputHeight       = m_outH ? m_outH : desc.InputHeight;
        desc.Usage              = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        HRESULT hr = m_videoDevice->CreateVideoProcessorEnumerator(&desc, &m_enumerator);
        if (FAILED(hr)) return hr;
        hr = m_videoDevice->CreateVideoProcessor(m_enumerator.Get(), 0, &m_processor);
        if (FAILED(hr)) return hr;

        // Farbraum: Desktop = BGRA full-range (RGB), Encoder-Input NV12 = BT.709 limited.
        if (m_videoContext)
        {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs = {};
            inCs.RGB_Range       = 1;   // 0-255
            inCs.YCbCr_Matrix    = 1;   // BT.709
            inCs.Nominal_Range   = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            m_videoContext->VideoProcessorSetStreamColorSpace(m_processor.Get(), 0, &inCs);
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs = {};
            outCs.RGB_Range      = 0;
            outCs.YCbCr_Matrix   = 1;   // BT.709
            outCs.Nominal_Range  = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            m_videoContext->VideoProcessorSetOutputColorSpace(m_processor.Get(), &outCs);
            m_videoContext->VideoProcessorSetStreamFrameFormat(m_processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        }

        m_processorDirty = false;
        return S_OK;
    }

    HRESULT VideoConverter::EnsureTextures(UINT w, UINT h)
    {
        // BGRA-Staging (Copy-Target vom SwapChain-Frame).
        if (!m_bgraStaging || m_srcW != w || m_srcH != h)
        {
            m_inputView.Reset();
            m_bgraStaging.Reset();
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = w; td.Height = h;
            td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1; td.SampleDesc.Quality = 0;
            td.Usage = D3D11_USAGE_DEFAULT;
            // RENDER_TARGET ist PFLICHT: der AMD-Treiber lehnt CreateVideoProcessorInputView auf
            // einer reinen SHADER_RESOURCE-Textur mit E_INVALIDARG ab (Spike conv-spike Variante C).
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            HRESULT hr = m_device->CreateTexture2D(&td, nullptr, &m_bgraStaging);
            if (FAILED(hr)) return hr;
            m_srcW = w; m_srcH = h;
        }

        // NV12-Output (Zielgroesse), wiederverwendet — NUR neu anlegen bei Groessenwechsel
        // (vorher: Bedingung war immer wahr -> Textur + OutputView jeden Frame neu).
        if (!m_nv12 || m_nv12W != m_outW || m_nv12H != m_outH)
        {
            m_outputView.Reset();
            m_nv12.Reset();
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = m_outW; td.Height = m_outH;
            td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1; td.SampleDesc.Quality = 0;
            td.Usage = D3D11_USAGE_DEFAULT;
            // RENDER_TARGET + UAV + SRV: deckt VideoProcessor-Output und AMF-Zugriff ab.
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
            HRESULT hr = m_device->CreateTexture2D(&td, nullptr, &m_nv12);
            if (FAILED(hr)) return hr;
            m_nv12W = m_outW; m_nv12H = m_outH;
        }
        return S_OK;
    }

    HRESULT VideoConverter::Convert(ID3D11Texture2D* bgra, UINT srcW, UINT srcH,
                                    UINT outW, UINT outH, ID3D11Texture2D** ppNv12)
    {
        if (!bgra || !ppNv12) return E_INVALIDARG;
        if (!m_videoDevice || !m_videoContext) return E_UNEXPECTED;

        // Zielgroesse uebernehmen (gerade).
        outW = (outW + 1) & ~1u;
        outH = (outH + 1) & ~1u;
        if (outW != m_outW || outH != m_outH) SetTargetSize(outW, outH);

        // Processor bei Groessenwechsel (neu) aufbauen.
        if (m_srcW != srcW || m_srcH != srcH || m_processorDirty)
        {
            // Staging-Groesse an Quelle anpassen.
            m_srcW = srcW; m_srcH = srcH;
            m_bgraStaging.Reset();
            m_inputView.Reset();
            if (!m_processorDirty) m_processorDirty = true;   // Enumerator/Processor auf neue Groesse
        }
        HRESULT hr = EnsureProcessor();
        if (FAILED(hr)) return hr;
        hr = EnsureTextures(srcW, srcH);
        if (FAILED(hr)) return hr;

        // 1) SwapChain-Frame in Staging kopieren.
        m_context->CopyResource(m_bgraStaging.Get(), bgra);

        // 2) Input-View (einmalig pro Staging-Textur).
        if (!m_inputView)
        {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {};
            ivd.FourCC = 0;
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ivd.Texture2D.MipSlice = 0;
            hr = m_videoDevice->CreateVideoProcessorInputView(
                m_bgraStaging.Get(), m_enumerator.Get(), &ivd, &m_inputView);
            if (FAILED(hr)) return hr;
        }

        // 3) Output-View (einmalig pro NV12-Textur).
        if (!m_outputView)
        {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {};
            ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            ovd.Texture2D.MipSlice = 0;
            hr = m_videoDevice->CreateVideoProcessorOutputView(
                m_nv12.Get(), m_enumerator.Get(), &ovd, &m_outputView);
            if (FAILED(hr)) return hr;
        }

        // 4) Blt (skaliert Staging -> NV12). VideoProcessorBlt erwartet ein
        //    D3D11_VIDEO_PROCESSOR_STREAM-Array (nicht den Input-View direkt).
        D3D11_VIDEO_PROCESSOR_STREAM stream = {};
        stream.Enable = TRUE;
        stream.pInputSurface = m_inputView.Get();
        m_videoContext->VideoProcessorBlt(m_processor.Get(), m_outputView.Get(), 0, 1, &stream);

        *ppNv12 = m_nv12.Get();
        (*ppNv12)->AddRef(); // Owner muss Release aufrufen
        return S_OK;
    }

    void VideoConverter::Flush()
    {
        if (m_context) m_context->Flush();
    }
}
