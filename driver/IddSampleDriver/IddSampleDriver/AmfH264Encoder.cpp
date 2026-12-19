#include "AmfH264Encoder.h"
#include "Logger.h"

// AMF-Header (include-Pfad: third_party\amf\include, im vcxproj gesetzt)
#include "core/Factory.h"
#include "core/Context.h"
#include "core/Data.h"
#include "core/Buffer.h"
#include "core/Surface.h"
#include "core/Variant.h"
#include "core/Version.h"
#include "core/Result.h"
#include "components/VideoEncoderVCE.h"
#include "components/Component.h"

#include <d3d11.h>
#include <d3d11_4.h>   // ID3D11Multithread (SetMultithreadProtected) — im OneCore-Facaade hier
#include <mutex>
#include <thread>
#include <condition_variable>
#include <deque>
#include <atomic>
#include <chrono>
#include <vector>

namespace httpscreen
{
    using Microsoft::WRL::ComPtr;

    // Scannt einen Annex-B-Buffer auf IDR-NAL (nal_unit_type == 5).
    static bool AnnexBHasIdr(const uint8_t* d, size_t n)
    {
        for (size_t i = 0; i + 3 < n; ++i)
        {
            if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)
            {
                const uint8_t nalType = static_cast<uint8_t>(d[i + 3] & 0x1F);
                if (nalType == 5) return true;   // IDR -> Keyframe
            }
        }
        return false;
    }

    class AmfH264Encoder::Impl
    {
    public:
        // ---- AMF ----
        amf::AMFFactory*     factory = nullptr;   // Singleton, kein Release
        amf::AMFContextPtr   context;
        amf::AMFComponentPtr encoder;
        HMODULE              module      = nullptr;
        bool                 ready       = false;
        std::mutex           amfMtx;              // schuetzt encoder-/ring-Zugriff (Worker vs. Shutdown/Reconfig)
        EncoderConfig        cfg;
        EncodedFrameCallback cb;
        ComPtr<ID3D11Device>        device;
        ComPtr<ID3D11DeviceContext> ctx;          // fuer CopyResource (Submit, RunCore-Thread)
        int64_t              frameCounter = 0;

        // ---- NV12-Ring (encoder-eigen; claude2 §4) ----
        // Submit kopiert die Converter-Textur hierin (sync GPU-Copy, §1.3 ok), der
        // Worker encodiert daraus. So kann der Converter seine Textur sofort
        // wiederverwenden (der Encoder besitzt einen eigenen Ring).
        static const int RING = 3;
        struct Slot
        {
            ComPtr<ID3D11Texture2D> tex;
            amf::AMFSurfacePtr      surface;
            std::atomic<int>        state{0};     // 0=frei, 1=gequeued, 2=encodiert(laeuft)
        };
        Slot ring[RING];
        std::deque<int>       queue;               // Ring-Indizes bereit zum Encodieren
        std::mutex            qMtx;
        std::condition_variable qCv;
        std::thread           worker;
        // Perf: eigener Output-Collector. Bisher fragte EncodeSlot() direkt nach SubmitInput() mit
        // QUERY_TIMEOUT=0 ab -> das Ergebnis war fast nie schon fertig (AMF_REPEAT) und wurde erst beim
        // NAECHSTEN Frame abgeholt: +1 Frame Latenz (16,7 ms @60) und der letzte Frame einer Bewegung
        // blieb auf ruhigem Desktop haengen, bis wieder etwas gerendert wurde. Der Collector blockiert
        // jetzt (QUERY_TIMEOUT) in QueryOutput, aber in EIGENEM Thread -> Submit wird nie ausgebremst
        // (das war der Grund fuer Spike-1b Bug 4: 50 ms Timeout im Submit-Thread deckelte auf ~18 fps).
        std::thread           collector;
        std::mutex            cMtx;
        std::condition_variable cCv;
        std::atomic<int>      inflight{0};          // erfolgreich eingereichte, noch nicht abgeholte Frames
        std::atomic<bool>     running{false};
        std::atomic<bool>     forceIdrPending{false};
        std::atomic<bool>     reconfigPending{false};
        EncoderConfig         reconfigCfg;
        std::atomic<uint64_t> dropped{0};

        bool CreateAmfComponent();                 // CreateComponent + Properties
        bool CreateRing();
        void DestroyRing();
        void WorkerLoop();
        void CollectorLoop();
        void DeliverOutput(amf::AMFData* pData);
        void EncodeSlot(int idx);
        void RecreateEncoder(const EncoderConfig& newCfg);
    };

    // ---- AMF-Component + Properties (von Init und RecreateEncoder geteilt) ----
    bool AmfH264Encoder::Impl::CreateAmfComponent()
    {
        if (factory->CreateComponent(context, AMFVideoEncoderVCE_AVC, &encoder) != AMF_OK || !encoder)
            return false;

        amf::AMFComponent* enc = encoder;
        auto setI = [&](const wchar_t* name, amf_int64 v) {
            amf::AMFVariant var; var = v; enc->SetProperty(name, var);
        };
        auto setB = [&](const wchar_t* name, bool v) {
            amf::AMFVariant var; var = static_cast<amf_bool>(v ? 1 : 0); enc->SetProperty(name, var);
        };

        // --- Low-Latency-Desktop-Streaming-Profil ---
        setI(AMF_VIDEO_ENCODER_USAGE, AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY);
        setI(AMF_VIDEO_ENCODER_QUALITY_PRESET, AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED);
        setI(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR);
        setI(AMF_VIDEO_ENCODER_PROFILE, AMF_VIDEO_ENCODER_PROFILE_HIGH);
        setI(AMF_VIDEO_ENCODER_PROFILE_LEVEL, cfg.level);
        setI(AMF_VIDEO_ENCODER_TARGET_BITRATE, static_cast<amf_int64>(cfg.bitrateKbps) * 1000);
        setI(AMF_VIDEO_ENCODER_PEAK_BITRATE,   static_cast<amf_int64>(cfg.bitrateKbps) * 1000 * 3 / 2);
        setI(AMF_VIDEO_ENCODER_IDR_PERIOD,     cfg.gopFrames);
        setI(AMF_VIDEO_ENCODER_B_PIC_PATTERN,  0);
        setI(AMF_VIDEO_ENCODER_MAX_CONSECUTIVE_BPICTURES, 0);
        setI(AMF_VIDEO_ENCODER_INPUT_QUEUE_SIZE, 4);
        // Blockierendes Warten NUR im Collector-Thread (siehe Impl::collector). Im Submit-Thread waere
        // jedes Timeout > 0 ein fps-Deckel (Spike-1b Bug 4). 4 ms << Frame-Intervall, haelt Shutdown/Reconfig schnell.
        setI(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, 4);
        setB(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
        setB(AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, false);
        setB(AMF_VIDEO_ENCODER_INSERT_SPS, true);
        setB(AMF_VIDEO_ENCODER_INSERT_PPS, true);
        setI(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_PICTURE_TYPE_NONE);
        {
            amf::AMFVariant var; var = AMFConstructSize(static_cast<amf_int32>(cfg.width), static_cast<amf_int32>(cfg.height));
            enc->SetProperty(AMF_VIDEO_ENCODER_FRAMESIZE, var);
        }
        {
            amf::AMFVariant var; var = AMFConstructRate(static_cast<amf_uint32>(cfg.fps), 1);
            enc->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, var);
        }
        // AMF verlangt Init(format, w, h) nach CreateComponent + Properties (alle Samples, z.B.
        // EncoderPipeline.cpp:93). Ohne ihn liefert jede SubmitInput AMF_NOT_INITIALIZED (13) —
        // Spike-1b Bug 1 (stiller Totalausfall, da der Rueckgabewert vorher verworfen wurde).
        AMF_RESULT rIni = encoder->Init(amf::AMF_SURFACE_NV12,
                                        static_cast<amf_int32>(cfg.width),
                                        static_cast<amf_int32>(cfg.height));
        if (rIni != AMF_OK) { LOG(L"Amf", "encoder->Init failed=0x%08X", static_cast<unsigned>(rIni)); return false; }
        return true;
    }

    bool AmfH264Encoder::Impl::CreateRing()
    {
        for (int i = 0; i < RING; ++i)
        {
            ring[i].state = 0;
            ring[i].tex.Reset();
            ring[i].surface = nullptr;

            D3D11_TEXTURE2D_DESC td = {};
            td.Width = cfg.width; td.Height = cfg.height;
            td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1; td.SampleDesc.Quality = 0;
            td.Usage = D3D11_USAGE_DEFAULT;
            // SRV|UAV: von AMF-Surfaces bruachlich; RT nicht noetig.
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &ring[i].tex)))
                return false;

            amf::AMFSurface* raw = nullptr;
            if (context->CreateSurfaceFromDX11Native(ring[i].tex.Get(), &raw, nullptr) != AMF_OK || !raw)
                return false;
            ring[i].surface.Attach(raw);
        }
        return true;
    }

    void AmfH264Encoder::Impl::DestroyRing()
    {
        for (int i = 0; i < RING; ++i)
        {
            ring[i].surface = nullptr;
            ring[i].tex.Reset();
            ring[i].state = 0;
        }
    }

    void AmfH264Encoder::Impl::WorkerLoop()
    {
        while (running.load())
        {
            int idx = -1;
            {
                std::unique_lock<std::mutex> lk(qMtx);
                qCv.wait(lk, [this]{ return !queue.empty() || !running.load() || reconfigPending.load(); });
                if (!running.load()) break;
                if (reconfigPending.load())
                {
                    reconfigPending = false;
                    EncoderConfig nc = reconfigCfg;
                    lk.unlock();
                    RecreateEncoder(nc);
                    continue;
                }
                idx = queue.front();
                queue.pop_front();
            }
            EncodeSlot(idx);
        }
    }

    void AmfH264Encoder::Impl::EncodeSlot(int idx)
    {
        Slot& s = ring[idx];
        std::lock_guard<std::mutex> lk(amfMtx);
        if (!ready || !encoder) { s.state = 0; return; }

        const bool force = forceIdrPending.exchange(false);
        // ForceIdr auf der SURFACE (nicht Component): die Component-Property wird von der RX 6600
        // mid-stream ignoriert (Spike-1b Bug 2; Sample-Weg pusht sie auf die Surface). Ring-Surfaces
        // werden wiederverwendet -> pro Submit explizit IDR oder NONE setzen.
        {
            amf::AMFVariant var;
            var = static_cast<amf_int64>(force ? AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR
                                               : AMF_VIDEO_ENCODER_PICTURE_TYPE_NONE);
            s.surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, var);
        }

        s.state = 2;   // wird encodiert
        amf::AMFComponent* enc = encoder;
        const AMF_RESULT rSub = enc->SubmitInput(s.surface);
        if (rSub == AMF_OK)
        {
            inflight.fetch_add(1);
            { std::lock_guard<std::mutex> cl(cMtx); }   // Lost-Wakeup-Schutz fuer den Collector-Wait
            cCv.notify_one();
        }
        else
        {
            LOG(L"Amf", "SubmitInput failed=0x%08X", static_cast<unsigned>(rSub));
            // Ein angeforderter IDR ging mit diesem Frame verloren -> fuer den naechsten erneut anfordern.
            if (force) forceIdrPending = true;
        }
        // Ergebnisse holt der Collector ab (kein QueryOutput mehr hier).
        s.state = 0;   // Slot wieder frei (Verhalten unveraendert: sofort nach SubmitInput)
    }

    // Eine fertige AU an den Callback geben (Collector-Thread).
    void AmfH264Encoder::Impl::DeliverOutput(amf::AMFData* pData)
    {
        amf::AMFBufferPtr pBuffer(pData);
        if (pBuffer)
        {
            void*   native = pBuffer->GetNative();
            amf_size size  = pBuffer->GetSize();
            if (native && size && cb)
            {
                const uint8_t* d = static_cast<const uint8_t*>(native);
                bool key = AnnexBHasIdr(d, size);
                if (!key)
                {
                    // Zusaetzlich das AMF-Metadatum (statt force-Flag des Submits, das der Collector nicht kennt).
                    amf::AMFVariant v;
                    if (pBuffer->GetProperty(AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE, &v) == AMF_OK &&
                        v.ToInt64() == AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_IDR)
                        key = true;
                }
                cb(d, size, key, frameCounter++);
            }
        }
        pData->Release();
    }

    void AmfH264Encoder::Impl::CollectorLoop()
    {
        while (running.load())
        {
            // Nichts in Flight -> schlafen (kein Polling im Leerlauf, on-demand-Idee bleibt erhalten).
            {
                std::unique_lock<std::mutex> lk(cMtx);
                cCv.wait_for(lk, std::chrono::milliseconds(50),
                             [this]{ return !running.load() || inflight.load() > 0; });
            }
            if (!running.load()) break;
            if (inflight.load() <= 0) continue;

            // Refcount-Kopie des Encoders; amfMtx wird NICHT waehrend des (blockierenden) Query gehalten,
            // sonst wuerde SubmitInput im Worker warten. AMF erlaubt Submit/Query aus getrennten Threads.
            amf::AMFComponentPtr enc;
            {
                std::lock_guard<std::mutex> lk(amfMtx);
                if (ready && encoder) enc = encoder;
            }
            if (!enc) { Sleep(1); continue; }

            LARGE_INTEGER t0, t1, freq;
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&t0);
            amf::AMFData* pData = nullptr;
            const AMF_RESULT qr = enc->QueryOutput(&pData);
            if (qr == AMF_OK && pData)
            {
                int cur = inflight.load();
                while (cur > 0 && !inflight.compare_exchange_weak(cur, cur - 1)) {}
                DeliverOutput(pData);
                continue;   // gleich nach weiteren fertigen AUs schauen
            }
            // AMF_REPEAT: (noch) nichts fertig. Wenn die Runtime QUERY_TIMEOUT ignoriert und sofort
            // zurueckkehrt, nicht heiss drehen: kurz die Zeitscheibe abgeben.
            QueryPerformanceCounter(&t1);
            const double ms = 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
            if (ms < 0.5) SwitchToThread();
            if (qr != AMF_OK && qr != AMF_REPEAT) Sleep(1);   // EOF/Fehler (z.B. waehrend Recreate)
        }
    }

    void AmfH264Encoder::Impl::RecreateEncoder(const EncoderConfig& newCfg)
    {
        std::lock_guard<std::mutex> lk(amfMtx);
        {
            std::lock_guard<std::mutex> ql(qMtx);
            queue.clear();
        }
        DestroyRing();
        if (encoder) { encoder->Terminate(); }
        encoder = nullptr;
        inflight = 0;   // alte Frames kommen nie mehr raus

        cfg = newCfg;
        if (!CreateAmfComponent()) { /* Encoder bleibt null; Submit wird E_UNEXPECTED liefern */ }
        else if (!CreateRing())    { /* s.o. */ }
    }

    // ---------------- AmfH264Encoder (public) ----------------

    AmfH264Encoder::AmfH264Encoder()
        : m_impl(std::make_unique<Impl>())
    {
    }

    AmfH264Encoder::~AmfH264Encoder()
    {
        Shutdown();
    }

    bool AmfH264Encoder::IsReady() const
    {
        return m_impl && m_impl->ready;
    }

    bool AmfH264Encoder::Init(ComPtr<ID3D11Device> device, const EncoderConfig& cfg, EncodedFrameCallback cb)
    {
        Impl& I = *m_impl;
        std::lock_guard<std::mutex> lk(I.amfMtx);
        if (I.ready) return true;

        I.device = device;
        I.cfg    = cfg;
        I.cb     = std::move(cb);

        // Geraet thread-sicher machen: Converter (RunCore) + Encoder-Worker greifen zu.
        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(device.As(&mt)) && mt) mt->SetMultithreadProtected(TRUE);
        device->GetImmediateContext(&I.ctx);

        // AMF-Runtime dynamisch laden.
        I.module = LoadLibraryW(L"amfrt64.dll");
        if (!I.module) { LOG(L"Amf", "LoadLibraryW(amfrt64.dll) failed: GetLastError=%lu", GetLastError()); return false; }

        auto initFn = reinterpret_cast<AMFInit_Fn>(GetProcAddress(I.module, AMF_INIT_FUNCTION_NAME));
        if (!initFn) { LOG(L"Amf", "GetProcAddress(AMFInit) failed"); return false; }

        amf::AMFFactory* rawFactory = nullptr;
        AMF_RESULT rInit = initFn(AMF_FULL_VERSION, &rawFactory);
        if (rInit != AMF_OK || !rawFactory) { LOG(L"Amf", "AMFInit failed=0x%08X", static_cast<unsigned>(rInit)); return false; }
        I.factory = rawFactory;
        LOG(L"Amf", "AMFInit OK");

        if (I.factory->CreateContext(&I.context) != AMF_OK || !I.context) { LOG(L"Amf", "CreateContext failed"); return false; }
        AMF_RESULT rDx = I.context->InitDX11(device.Get(), amf::AMF_DX11_1);
        if (rDx != AMF_OK) { LOG(L"Amf", "InitDX11 failed=0x%08X", static_cast<unsigned>(rDx)); return false; }

        if (!I.CreateAmfComponent()) { LOG(L"Amf", "CreateComponent/props failed"); return false; }
        if (!I.CreateRing())         { LOG(L"Amf", "CreateRing failed"); return false; }

        // Worker-Thread starten.
        I.running = true;
        Impl* ip = &I;
        I.worker    = std::thread([ip]{ ip->WorkerLoop(); });
        I.collector = std::thread([ip]{ ip->CollectorLoop(); });

        LOG(L"Amf", "encoder ready %ux%u@%ufps %dkbps", cfg.width, cfg.height, cfg.fps, cfg.bitrateKbps);
        I.ready = true;
        return true;
    }

    HRESULT AmfH264Encoder::Submit(ID3D11Texture2D* nv12)
    {
        Impl& I = *m_impl;
        if (!I.ready || !nv12) return E_UNEXPECTED;

        // freien Ring-Slot suchen (state 0 -> 1).
        int idx = -1;
        for (int i = 0; i < Impl::RING; ++i)
        {
            int expect = 0;
            if (I.ring[i].state.compare_exchange_strong(expect, 1)) { idx = i; break; }
        }
        if (idx < 0)
        {
            I.dropped.fetch_add(1);     // alle busy -> live droppen (nie blocken)
            return S_OK;
        }

        // Sync GPU-Copy in den Ring-Slot (§1.3 erlaubt sync GPU-Copy im Hook).
        I.ctx->CopyResource(I.ring[idx].tex.Get(), nv12);

        // Worker informieren.
        {
            std::lock_guard<std::mutex> lk(I.qMtx);
            I.queue.push_back(idx);
        }
        I.qCv.notify_one();
        return S_OK;
    }

    void AmfH264Encoder::ForceIdr()
    {
        m_impl->forceIdrPending = true;
    }

    HRESULT AmfH264Encoder::Reconfigure(const EncoderConfig& cfg)
    {
        Impl& I = *m_impl;
        if (!I.ready) return E_UNEXPECTED;
        I.reconfigCfg   = cfg;
        I.reconfigPending = true;
        I.qCv.notify_all();   // Worker aufwecken
        return S_OK;
    }

    void AmfH264Encoder::Shutdown()
    {
        if (!m_impl) return;
        Impl& I = *m_impl;

        // Worker stoppen.
        I.running = false;
        I.qCv.notify_all();
        { std::lock_guard<std::mutex> cl(I.cMtx); }
        I.cCv.notify_all();
        if (I.worker.joinable()) I.worker.join();
        if (I.collector.joinable()) I.collector.join();
        I.inflight = 0;

        std::lock_guard<std::mutex> lk(I.amfMtx);
        {
            std::lock_guard<std::mutex> ql(I.qMtx);
            I.queue.clear();
        }
        I.DestroyRing();
        if (I.encoder) I.encoder->Terminate();
        I.encoder = nullptr;
        if (I.context) I.context->Terminate();
        I.context = nullptr;
        I.factory = nullptr;   // Singleton, kein Release
        // amfrt64.dll NICHT entladen (claude3 §5: FreeLibrary im Treiber = Crash-Falle).
        I.ctx.Reset();
        I.ready = false;
    }
}
