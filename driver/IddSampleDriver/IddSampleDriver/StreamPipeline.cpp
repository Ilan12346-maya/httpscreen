#include "StreamPipeline.h"
#include "StreamServer.h"
#include "VideoConverter.h"
#include "Encoder.h"
#include "Logger.h"

#include <mutex>
#include <atomic>
#include <string>
#include <cstdio>

namespace httpscreen
{
    using Microsoft::WRL::ComPtr;

    static UINT EvenRound(UINT v) { return (v + 1) & ~1u; }

    // --- SPS/PPS-Helfer (Spike-1b Bug 3: nur das ERSTE IDR traegt SPS/PPS, spatere IDRs nicht.
    //     CLAUDE §5.4 verlangt SPS/PPS in jedem IDR (Decoder laeuft mit annexb, ohne description).
    //     Loesung: SPS/PPS aus dem ersten Keyframe cachen + spateren IDRs ohne SPS/PPS praefixen.) ---
    static bool HasSpsNal(const uint8_t* d, size_t n)
    {
        for (size_t i = 0; i + 3 < n; ++i)
            if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 1 && (d[i+3] & 0x1F) == 7)
                return true;
        return false;
    }
    static void ExtractSpsPps(const uint8_t* d, size_t n, std::vector<uint8_t>& out)
    {
        out.clear();
        size_t i = 0;
        while (i + 3 < n)
        {
            size_t scLen = 0;
            if (d[i]==0 && d[i+1]==0 && d[i+2]==1) scLen = 3;
            else if (i+4 <= n && d[i]==0 && d[i+1]==0 && d[i+2]==0 && d[i+3]==1) scLen = 4;
            if (scLen == 0) { ++i; continue; }
            size_t nalStart = i + scLen;
            if (nalStart >= n) break;
            uint8_t nalType = static_cast<uint8_t>(d[nalStart] & 0x1F);
            size_t j = nalStart + 1, nalEnd = n;
            while (j + 2 < n) { if (d[j]==0 && d[j+1]==0 && d[j+2]==1) { nalEnd = j; break; } ++j; }
            if (nalType == 7 || nalType == 8)
                out.insert(out.end(), d + i, d + nalEnd);   // inkl. Start-Code kopieren
            i = nalEnd;
            if (nalEnd >= n) break;
        }
    }

    // --- Codec-String-Ableitung (CLAUDE §5.4 / protocol §hello: NICHT hardcoden) ---
    // avc1.<profile_idc><constraint_flags><level_idc> (je 2 Hex) aus der echten SPS.
    // Die ersten 3 Bytes nach dem NAL-Header sind profile_idc/constraint_flags/level_idc
    // (raw; profile_idc ist nie 0, also kein Emulation-Prevention-Problem hier).
    static std::string DeriveCodecFromSps(const std::vector<uint8_t>& spsPps)
    {
        size_t i = 0, n = spsPps.size();
        while (i + 4 < n)
        {
            size_t scLen = 0;
            if (spsPps[i]==0 && spsPps[i+1]==0 && spsPps[i+2]==1) scLen = 3;
            else if (i+4 <= n && spsPps[i]==0 && spsPps[i+1]==0 && spsPps[i+2]==0 && spsPps[i+3]==1) scLen = 4;
            if (scLen == 0) { ++i; continue; }
            size_t nalStart = i + scLen;
            if (nalStart + 4 > n) break;
            if ((spsPps[nalStart] & 0x1F) == 7)   // SPS
            {
                char buf[16];
                snprintf(buf, sizeof(buf), "avc1.%02X%02X%02X",
                         spsPps[nalStart+1], spsPps[nalStart+2], spsPps[nalStart+3]);
                return std::string(buf);
            }
            i = nalStart + 1;
        }
        return {};
    }
    // Fallback (vor dem ersten Keyframe, noch keine SPS): Encoder laeuft auf High-Profil
    // (profile_idc=100=0x64), constraint_flags=0x00, Level aus der aktiven Config.
    static std::string CodecFromConfig(int level)
    {
        char buf[16];
        snprintf(buf, sizeof(buf), "avc1.6400%02X", level & 0xFF);
        return std::string(buf);
    }

    // H.264-Level: fest 5.0 (AMF_H264_LEVEL__5 = 50, identisch mit level_idc).
    // Deckt alle Modi aus option.txt ab (max. 1920x1200@60 = 9000 MB/Frame,
    // 540000 MB/s <= Level-5.0-Grenzen 22080 / 589824).
    static const int kH264Level = 50;

    class StreamPipeline::Impl
    {
    public:
        ComPtr<ID3D11Device> device;
        StreamServer*        server = nullptr;
        Config               cfg;                 // ini
        VideoConverter       converter;
        std::unique_ptr<IH264Encoder> encoder;
        std::atomic<int>     clients{0};
        bool                 encoderRunning = false;
        std::mutex           mtx;

        ComPtr<ID3D11Texture2D> lastNv12;         // letzter Frame (für neuen Client / Stillstand)
        std::vector<uint8_t> m_spsPps;            // gecachte SPS+PPS (Annex-B, aus erstem Keyframe)
        std::vector<uint8_t> m_kfBuf;             // Scratch: Keyframe mit SPS/PPS-Praefix
        UINT curW = 0, curH = 0;                  // aktuelle Zielgröße (NV12)
        UINT srcW = 0, srcH = 0;                  // letzte Quelldaten-Größe

        // Effektive Encoder-Konfig (einfacher Running-Max über Clients, geglättet auf ini).
        EncoderConfig eff;
        double effScale = 1.0;   // Skalierung; getrennt von EncoderConfig (Encoder bekommt Ziel-w/h)
        UINT fixedW = 0, fixedH = 0; // feste Zielaufloesung (0/0 = Prozent-Scale)
        int iniMaxFps = 60;
        int iniBitrateKbps = 20000;   // Default-Bitrate ([stream] bitrate_kbps)
        int iniMaxBitrate = 50000;   // Obergrenze ([stream] max_bitrate_kbps)
        double iniScale = 1.0;

        static UINT ClampEvenDim(int v, UINT lo, UINT hi)
        {
            if (v <= 0) return 0;
            UINT u = EvenRound(static_cast<UINT>(v));
            if (u < lo) u = lo;
            if (u > hi) u = hi;
            return EvenRound(u);
        }

        // Zielgroesse: feste Aufloesung hat Vorrang, sonst Prozent-Scale der Quelle.
        void ComputeTarget(UINT sw, UINT sh, UINT& tw, UINT& th) const
        {
            if (fixedW && fixedH)
            {
                tw = fixedW; th = fixedH;
            }
            else
            {
                tw = EvenRound(static_cast<UINT>(static_cast<double>(sw) * effScale));
                th = EvenRound(static_cast<UINT>(static_cast<double>(sh) * effScale));
            }
        }

        // --- Encoder-Leben (on-demand) ---
        void EnsureEncoder()
        {
            if (encoderRunning && encoder) return;
            const GpuVendor vendor = DetectGpuVendor(device);
            LOG(L"pipe", "EnsureEncoder: vendor=%d target=%ux%u@%ufps %dkbps level=%d", static_cast<int>(vendor), eff.width, eff.height, eff.fps, eff.bitrateKbps, eff.level);
            encoder = CreateH264Encoder(device);
            if (!encoder) { LOG(L"pipe", "CreateH264Encoder -> null (vendor=%d: kein Backend)", static_cast<int>(vendor)); return; } // z.B. NVIDIA/Intel noch nicht
            if (!encoder->Init(device, eff, [this](const uint8_t* d, size_t n, bool key, int64_t){
                    HandleEncodedFrame(d, n, key);
                }))
            {
                LOG(L"pipe", "encoder->Init FEHLGESCHLAGEN (Details: Amf-Zeilen oben)");
                encoder.reset();
                return;
            }
            encoderRunning = true;
            if (server) server->SetEncoderActive(true);
            LOG(L"pipe", "encoder start %ux%u@%ufps %dkbps level=%d", eff.width, eff.height, eff.fps, eff.bitrateKbps, eff.level);
        }

        void DestroyEncoder()
        {
            if (!encoderRunning && !encoder) return;
            if (encoder) { encoder->Shutdown(); encoder.reset(); }
            encoderRunning = false;
            if (server) server->SetEncoderActive(false);
            LOG(L"pipe", "encoder stop (on-demand: keine Clients)");
            m_spsPps.clear();   // Cache zuruecksetzen (Encoder wird neu erzeugt)
        }

        // Encoder-Output (Worker-Thread): Keyframe bei Bedarf mit SPS/PPS praefixieren (Bug 3),
        // dann broadcasten.
        void HandleEncodedFrame(const uint8_t* d, size_t n, bool key)
        {
            if (!server) return;
            if (key)
            {
                if (m_spsPps.empty())
                    ExtractSpsPps(d, n, m_spsPps);      // aus erstem Keyframe caches
                if (!m_spsPps.empty() && !HasSpsNal(d, n))
                {
                    m_kfBuf.clear();
                    m_kfBuf.insert(m_kfBuf.end(), m_spsPps.begin(), m_spsPps.end());
                    m_kfBuf.insert(m_kfBuf.end(), d, d + n);
                    server->Broadcast(m_kfBuf.data(), m_kfBuf.size(), key);
                    return;
                }
            }
            server->Broadcast(d, n, key);
        }

        void RecomputeEff()
        {
            // Running-Max (ini als Obergrenze). v1: einfacher Max über empfangene Configs.
            if (eff.fps < 1) eff.fps = iniMaxFps;
            eff.bitrateKbps = eff.bitrateKbps > 0 ? eff.bitrateKbps : iniMaxBitrate;
            if (effScale <= 0) effScale = iniScale;
        }

        // Baut das hello-JSON (protocol §hello). Der Client braucht es, um ueberhaupt
        // einen WebCodecs-Decoder zu bauen. codec: aus der echten SPS abgeleitet, sobald
        // vorhanden; sonst Config-Fallback (High-Profil + aktives Level). width/height/
        // fps/bitrate = effektiver Stream; maxFps/maxBitrate = ini-Obergrenzen.
        std::string BuildHelloJson()
        {
            std::string codec = m_spsPps.empty() ? std::string() : DeriveCodecFromSps(m_spsPps);
            if (codec.empty()) codec = CodecFromConfig(eff.level);
            int w    = eff.width  ? static_cast<int>(eff.width)  : 1920;
            int h    = eff.height ? static_cast<int>(eff.height) : 1080;
            int fps  = eff.fps > 0 ? eff.fps : iniMaxFps;
            int kbps = eff.bitrateKbps > 0 ? eff.bitrateKbps : iniMaxBitrate;
            int gopMs = (eff.gopFrames > 0 && fps > 0)
                        ? static_cast<int>(static_cast<int64_t>(eff.gopFrames) * 1000 / fps) : 2000;
            char buf[640];
            snprintf(buf, sizeof(buf),
                "{\"type\":\"hello\",\"width\":%d,\"height\":%d,\"fps\":%d,\"codec\":\"%s\","
                "\"format\":\"annexb\",\"bitrateKbps\":%d,\"keyframeIntervalMs\":%d,"
                "\"maxFps\":%d,\"maxBitrateKbps\":%d,\"scale\":%g,\"source\":\"driver\"}",
                w, h, fps, codec.c_str(), kbps, gopMs, iniMaxFps, iniMaxBitrate, effScale);
            return std::string(buf);
        }

        // --- Server-Callbacks ---
        void OnConnect()
        {
            std::lock_guard<std::mutex> lk(mtx);
            int c = ++clients;
            if (c == 1)
            {
                // erster Client -> Encoder hochfahren + sofortiges Keyframe
                if (fixedW && fixedH) { eff.width = fixedW; eff.height = fixedH; }
                else if (curW && curH) { eff.width = curW; eff.height = curH; }
                // Init-Fix: eff.width/height koennten 0 sein (OnDisconnect setzt sie zurueck).
                // AMF Init(NV12, 0, 0) wuerde fehlschlagen -> Encoder tot, kein Stream. Defaults.
                if (eff.width  == 0) eff.width  = 1920;
                if (eff.height == 0) eff.height = 1080;
                RecomputeEff();
                EnsureEncoder();
            }
            if (encoder) encoder->ForceIdr();
        }

        void OnDisconnect()
        {
            std::lock_guard<std::mutex> lk(mtx);
            int c = --clients;
            if (c < 0) c = 0;
            clients = c;
            if (c == 0)
            {
                DestroyEncoder();                 // on-demand: kein Client -> kein Encoder
                lastNv12.Reset();
                // eff zurück auf ini-Basis für die nächste Session
                eff.fps = iniMaxFps; eff.bitrateKbps = iniBitrateKbps; effScale = iniScale;
                fixedW = fixedH = 0;
                eff.width = 0; eff.height = 0;
                curW = curH = 0; srcW = srcH = 0;
            }
        }

        void OnKeyframeNeeded()
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (!encoderRunning || !encoder) return;
            encoder->ForceIdr();
            // Statischer Desktop: letzten Cache erneut encodieren, damit der Client sofort ein Bild hat.
            if (lastNv12)
                encoder->Submit(lastNv12.Get());
        }

        void OnConfig(const ClientConfig& cc)
        {
            std::lock_guard<std::mutex> lk(mtx);
            bool changed = false;
            if (cc.fps > 0 && cc.fps <= iniMaxFps && cc.fps != eff.fps) { eff.fps = cc.fps; changed = true; }
            if (cc.bitrateKbps > 0 && cc.bitrateKbps <= iniMaxBitrate && cc.bitrateKbps != eff.bitrateKbps) { eff.bitrateKbps = cc.bitrateKbps; changed = true; }
            // width/height (>0) = feste Zielaufloesung; 0/0 = Prozent-Scale (cc.scale).
            // Fehlen width/height (alte/partielle Clients), bleibt eine feste Aufloesung erhalten.
            const bool wantFixed = (cc.width > 0 && cc.height > 0);
            if (cc.hasSize && wantFixed)
            {
                UINT fw = ClampEvenDim(cc.width, 160, 3840);
                UINT fh = ClampEvenDim(cc.height, 160, 2160);
                if (fw != fixedW || fh != fixedH || effScale != 1.0)
                {
                    fixedW = fw; fixedH = fh;
                    effScale = 1.0;
                    changed = true;
                }
            }
            else if (cc.hasSize || (cc.scale >= 0.25 && cc.scale <= iniScale))
            {
                // Prozent-Modus: explizit 0/0, oder Scale-Wunsch ohne width/height.
                if (cc.scale >= 0.25 && cc.scale <= iniScale)
                {
                    if (cc.scale != effScale || fixedW || fixedH)
                    {
                        effScale = cc.scale;
                        fixedW = fixedH = 0;
                        changed = true;
                    }
                }
                else if (fixedW || fixedH)
                {
                    fixedW = fixedH = 0;
                    effScale = iniScale;
                    changed = true;
                }
            }
            if (changed && encoderRunning && encoder && curW && curH)
            {
                UINT tw = 0, th = 0;
                ComputeTarget(srcW, srcH, tw, th);
                if (tw && th)
                {
                    eff.width = tw; eff.height = th;
                    encoder->Reconfigure(eff);
                    curW = eff.width; curH = eff.height;
                    m_spsPps.clear();   // H3: Reconfigure legt den Encoder NEU an -> neue SPS; alter Cache invalid.
                }
            }
            // K1/protocol §Stream-Config: bei effektiver Change ein frisches hello an ALLE Clients,
            // damit diese Decoder/Anzeige anpassen. (Lock-Reihenfolge pipeline->clients->send ist
            // sicher: niemand haelt clientsMtx/sendMtx while er die pipeline-mtx nimmt.)
            if (changed && server) server->BroadcastHello();
        }
    };

    // ---------------- StreamPipeline ----------------

    StreamPipeline::StreamPipeline() : m_impl(std::make_unique<Impl>()) {}
    StreamPipeline::~StreamPipeline() { Shutdown(); }

    bool StreamPipeline::Init(ComPtr<ID3D11Device> device, StreamServer* server, const Config& cfg)
    {
        Impl& I = *m_impl;
        I.device = device;
        I.server = server;
        I.cfg = cfg;

        I.iniMaxFps    = cfg.stream.fps > 0 ? cfg.stream.fps : 60;
        I.iniBitrateKbps = cfg.stream.bitrateKbps > 0 ? cfg.stream.bitrateKbps : 20000;
        I.iniMaxBitrate = cfg.stream.maxBitrateKbps > 0 ? cfg.stream.maxBitrateKbps : 50000;
        I.iniScale     = cfg.stream.scale > 0 ? cfg.stream.scale : 1.0;

        // Effekt-Defaults = ini-Basis.
        I.eff.fps = I.iniMaxFps;
        I.eff.bitrateKbps = I.iniBitrateKbps;
        I.effScale = I.iniScale;
        I.eff.gopFrames = cfg.stream.gopFrames;
        I.eff.level = kH264Level;   // fest 5.0

        const HRESULT hrConv = I.converter.Init(device);
        if (FAILED(hrConv))
        {
            LOG(L"pipe", "converter.Init FAILED hr=0x%08X", static_cast<unsigned>(hrConv));
            return false;
        }

        // Server-Callbacks verdrahten.
        if (I.server)
        {
            I.server->onConnect        = [&I]{ I.OnConnect(); };
            I.server->onDisconnect     = [&I]{ I.OnDisconnect(); };
            I.server->onKeyframeNeeded = [&I]{ I.OnKeyframeNeeded(); };
            I.server->onConfig         = [&I](const ClientConfig& cc){ I.OnConfig(cc); };
            I.server->getHelloJson     = [&I]{ return I.BuildHelloJson(); };
        }
        return true;
    }

    void StreamPipeline::Shutdown()
    {
        if (!m_impl) return;
        Impl& I = *m_impl;
        std::lock_guard<std::mutex> lk(I.mtx);
        I.DestroyEncoder();
        I.lastNv12.Reset();
        if (I.server)
        {
            I.server->onConnect = nullptr;
            I.server->onDisconnect = nullptr;
            I.server->onKeyframeNeeded = nullptr;
            I.server->onConfig = nullptr;
        }
    }

    void StreamPipeline::ProcessFrame(ID3D11Texture2D* bgra, UINT w, UINT h)
    {
        Impl& I = *m_impl;
        if (!bgra || w == 0 || h == 0) return;

        std::lock_guard<std::mutex> lk(I.mtx);

        // Zielgröße aus Scale.
        UINT tw = 0, th = 0;
        I.ComputeTarget(w, h, tw, th);
        if (tw == 0 || th == 0) return;

        // Größen-/Scale-Wechsel? -> Encoder rekonfigurieren (nur wenn er läuft).
        bool sizeChanged = (tw != I.curW || th != I.curH || w != I.srcW || h != I.srcH);
        if (sizeChanged)
        {
            I.srcW = w; I.srcH = h; I.curW = tw; I.curH = th;
            I.eff.width = tw; I.eff.height = th;
            if (I.encoderRunning && I.encoder)
            {
                I.encoder->Reconfigure(I.eff);
                I.m_spsPps.clear();   // H3: Reconfigure legt den Encoder NEU an -> neue SPS; alter Cache invalid.
            }
        }

        // BGRA -> NV12 (sync GPU, §1.3 ok). H5: AUCH ohne Client konvertieren + cachen, damit
        // ein spaeter verbundener Client auf statischem Desktop sofort ein Bild hat (IDR aus
        // lastNv12). Encoding bleibt gated (unten) -> on-demand. Auf ruhigem Desktop feuert
        // RunCore gar nicht, also keine GPU-Last (~0% erhalten).
        ID3D11Texture2D* nv12 = nullptr;
        HRESULT hr = I.converter.Convert(bgra, w, h, tw, th, &nv12);
        if (FAILED(hr) || !nv12)
        {
            // Fehler nur bei Aenderung loggen (kein Pro-Frame-Spam, §4).
            static HRESULT s_lastConvHr = S_OK;
            if (hr != s_lastConvHr)
            {
                s_lastConvHr = hr;
                LOG(L"pipe", "Convert FAILED hr=0x%08X (%ux%u -> %ux%u)", static_cast<unsigned>(hr), w, h, tw, th);
            }
            return;
        }

        I.lastNv12.Attach(nv12);                  // übernimmt Convert's +1 (gibt alten auf)

        // Encoding nur wenn Encoder läuft (Clients > 0) — on-demand-Gate.
        if (I.encoderRunning && I.encoder)
        {
            I.encoder->Submit(nv12);              // non-blocking (kopiert in Encoder-Ring)
            if (I.server) I.server->SetStreamInfo(static_cast<int>(tw), static_cast<int>(th), I.eff.fps);
            // Resolutionswechsel -> frisches hello, damit der Client den Decoder anpasst (K1).
            if (sizeChanged && I.server) I.server->BroadcastHello();
        }
    }
}
