// ============================================================================
// amf_spike1b.cpp - Spike 1b (claude3.md Par. 3.1b)
//
// Validiert AMF H.264 Hardware-Encoding als Standalone-Console-App auf der
// AMD RX 6600 - OHNE Treiber-Install, OHNE Reboot, OHNE Systemaenderungen.
// Laeuft headless (kein Fenster, kein Swapchain).
//
// Spiegelt 1:1 das Property-Set und den Submit/Query-Flow aus
//   driver\IddSampleDriver\IddSampleDriver\AmfH264Encoder.cpp
// (CreateAmfComponent / CreateRing / EncodeSlot), encodiert synthetische
// NV12-Frames (Bewegungstest) und schreibt einen reinen Annex-B-Stream.
//
// Analyse pro Output-Buffer:
//   - NAL-Typen (Scan ueber Start-Codes)
//   - IDR-Erkennung mit der GENAUEN Driver-Funktion AnnexBHasIdr()
//   - SPS/PPS-Praesenz pro IDR, Slice-NALs pro AU ("eine AU pro Output?")
//
// Build:  build.cmd   (VS2022 cl, /std:c++17, Include third_party\amf\include)
// Run:    amf_spike1b.exe [--frames 60] [--gop 120] [--bitrate 8000]
//                        [--width 1920] [--height 1080] [--level 42]
//                        [--out out.h264] [--no-force] [--trace]
// ============================================================================

#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

// AMF-Header (Include-Wurzel: L:\httpscreen\third_party\amf\include - wie im Treiber-vcxproj)
#include "core/Factory.h"
#include "core/Context.h"
#include "core/Data.h"
#include "core/Buffer.h"
#include "core/Surface.h"
#include "core/Variant.h"
#include "core/Version.h"
#include "core/Result.h"
#include "core/Trace.h"
#include "components/VideoEncoderVCE.h"
#include "components/Component.h"

#include <cstdio>
#include <cstdint>
#include <cstdarg>
#include <vector>
#include <string>
#include <chrono>
#include <algorithm>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static void Log(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

static std::string W2A(const wchar_t* w)
{
    if (!w) return "(null)";
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "(conv-fail)";
    std::string s(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

static const char* AmfResName(AMF_RESULT r)
{
    switch (r)
    {
    case AMF_OK:             return "AMF_OK";
    case AMF_FAIL:           return "AMF_FAIL";
    case AMF_UNEXPECTED:     return "AMF_UNEXPECTED";
    case AMF_ACCESS_DENIED:  return "AMF_ACCESS_DENIED";
    case AMF_INVALID_ARG:    return "AMF_INVALID_ARG";
    case AMF_OUT_OF_RANGE:   return "AMF_OUT_OF_RANGE";
    case AMF_OUT_OF_MEMORY:  return "AMF_OUT_OF_MEMORY";
    case AMF_INVALID_POINTER:return "AMF_INVALID_POINTER";
    case AMF_NO_INTERFACE:   return "AMF_NO_INTERFACE";
    case AMF_NOT_IMPLEMENTED:return "AMF_NOT_IMPLEMENTED";
    case AMF_NOT_SUPPORTED:  return "AMF_NOT_SUPPORTED";
    case AMF_NOT_FOUND:      return "AMF_NOT_FOUND";
    case AMF_WRONG_STATE:    return "AMF_WRONG_STATE";
    case AMF_EOF:            return "AMF_EOF";
    case AMF_REPEAT:         return "AMF_REPEAT";
    case AMF_INPUT_FULL:     return "AMF_INPUT_FULL";
    case AMF_NEED_MORE_INPUT:return "AMF_NEED_MORE_INPUT";
    case AMF_RESOLUTION_CHANGED: return "AMF_RESOLUTION_CHANGED";
    case AMF_INVALID_RESOLUTION: return "AMF_INVALID_RESOLUTION";
    case AMF_CODEC_NOT_SUPPORTED: return "AMF_CODEC_NOT_SUPPORTED";
    case AMF_ENCODER_NOT_PRESENT: return "AMF_ENCODER_NOT_PRESENT";
    case AMF_DIRECTX_FAILED: return "AMF_DIRECTX_FAILED";
    default:                 return "?";
    }
}

// ---------------------------------------------------------------------------
// Driver-Funktion 1:1 (AmfH264Encoder.cpp:30 AnnexBHasIdr)
// ---------------------------------------------------------------------------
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

// NAL-Scan: liefert alle NAL-Typen in einem Annex-B-Buffer (Start-Code 3 oder 4 Bytes).
struct NalScan
{
    std::vector<int>          types;    // nal_unit_type (0..31)
    std::vector<std::size_t>  offsets;  // Offset des Typ-Bytes (Start-Code + 3)
};

static NalScan ScanNals(const uint8_t* d, size_t n)
{
    NalScan out;
    for (size_t i = 0; i + 3 < n; ++i)
    {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)
        {
            out.types.push_back(static_cast<int>(d[i + 3] & 0x1F));
            out.offsets.push_back(i + 3);
            i += 2; // Typ-Byte uebersprungen
        }
    }
    return out;
}

static std::string NalTypeList(const NalScan& s)
{
    std::string r = "[";
    for (size_t i = 0; i < s.types.size(); ++i)
    {
        if (i) r += ",";
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", s.types[i]);
        r += buf;
    }
    return r + "]";
}

// ---------------------------------------------------------------------------
// Konfiguration (spiegelt httpscreen::EncoderConfig, Encoder.h:29)
// ---------------------------------------------------------------------------
struct Cfg
{
    UINT        width       = 1920;
    UINT        height      = 1080;
    int         fps         = 60;
    int         bitrateKbps = 8000;    // Task: ~8 Mbit (Treiber-Default waere 20000)
    int         gopFrames   = 120;     // Treiber-Default (EncoderConfig::gopFrames)
    int         level       = 42;      // Treiber-Default (Level 4.2)
    int         frames      = 60;      // Task: 30-60 Frames
    bool        forceFirstIdr = true;  // Frame 0 via FORCE_PICTURE_TYPE=IDR (wie Driver ForceIdr)
    int         forceIdrAt   = -1;     // Frame N via FORCE_PICTURE_TYPE=IDR erzwingen (ForceIdr()-Pfad des Treibers)
    int         forceVia     = 0;      // 0=Component-Property (Driver-Verhalten), 1=Surface-Property (AMF-Sample-Verhalten)
    int         usage        = AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY;  // Usage-Ueberschreibung (Diagnose)
    bool        noLowLatency = false;  // LowLatencyInternal=false (Diagnose)
    bool        traceInfo   = false;
    std::string outPath     = "out.h264";
};

static bool ParseArgs(int argc, char** argv, Cfg& cfg)
{
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        auto next = [&](const char* name) -> const char* {
            if (i + 1 >= argc) { Log("Fehler: %s erwartet Wert\n", name); exit(64); }
            return argv[++i];
        };
        if      (a == "--width")   cfg.width   = static_cast<UINT>(atoi(next("--width")));
        else if (a == "--height")  cfg.height  = static_cast<UINT>(atoi(next("--height")));
        else if (a == "--fps")     cfg.fps     = atoi(next("--fps"));
        else if (a == "--bitrate") cfg.bitrateKbps = atoi(next("--bitrate"));
        else if (a == "--gop")     cfg.gopFrames   = atoi(next("--gop"));
        else if (a == "--level")   cfg.level   = atoi(next("--level"));
        else if (a == "--frames")  cfg.frames  = atoi(next("--frames"));
        else if (a == "--force-idr-at") cfg.forceIdrAt = atoi(next("--force-idr-at"));
        else if (a == "--force-via")  cfg.forceVia = (std::string(next("--force-via")) == "surface") ? 1 : 0;
        else if (a == "--usage")   cfg.usage   = atoi(next("--usage"));
        else if (a == "--noll")    cfg.noLowLatency = true;
        else if (a == "--out")     cfg.outPath = next("--out");
        else if (a == "--no-force") cfg.forceFirstIdr = false;
        else if (a == "--trace")   cfg.traceInfo = true;
        else { Log("Unbekanntes Argument: %s\n", a.c_str()); return false; }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Synthetische NV12-Frames (Bewegungstest: Y-Gradient + Chroma-Balken wandern)
// ---------------------------------------------------------------------------
static void FillNv12(uint8_t* yPlane, size_t yPitch,
                     uint8_t* uvPlane, size_t uvPitch,
                     UINT w, UINT h, int frame)
{
    // Y: horizontaler Gradient, pro Frame um 11 px verschoben + dezent zeilenabhaengig
    for (UINT row = 0; row < h; ++row)
    {
        uint8_t* yr = yPlane + static_cast<size_t>(row) * yPitch;
        const int rowOff = static_cast<int>((row / 96) % 8);
        for (UINT x = 0; x < w; ++x)
        {
            const int v = static_cast<int>((x + static_cast<unsigned>(frame) * 11u) % 256u);
            int yv = 16 + (v * 219) / 255 + rowOff;      // 16..242, im Legal-Bereich
            yr[x] = static_cast<uint8_t>(yv);
        }
    }
    // UV: interleaved, Chroma-Balken wandern horizontal
    for (UINT row = 0; row < h / 2; ++row)
    {
        uint8_t* ur = uvPlane + static_cast<size_t>(row) * uvPitch;
        for (UINT x = 0; x < w / 2; ++x)
        {
            const int c = static_cast<int>(((static_cast<unsigned>(x) * 2u + static_cast<unsigned>(frame) * 7u) / 16u) % 32u);
            ur[2 * x]     = static_cast<uint8_t>(128 + c - 16);  // U: 112..143
            ur[2 * x + 1] = static_cast<uint8_t>(128 - c + 16);  // V: 113..144
        }
    }
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
int main(int argc, char** argv)
{
    SetConsoleOutputCP(CP_UTF8);

    Cfg cfg;
    if (!ParseArgs(argc, argv, cfg))
        return 64;

    Log("=== AMF Spike 1b - H.264 Hardware-Encoding Validierung (headless) ===\n");
    Log("Konfig: %ux%u@%dfps  bitrate=%dkbps  peak=%dkbps  GOP=%d  level=%d  frames=%d  forceFirstIdr=%d  forceIdrAt=%d  usage=%d  noLL=%d  out=%s\n",
        cfg.width, cfg.height, cfg.fps, cfg.bitrateKbps,
        cfg.bitrateKbps * 3 / 2, cfg.gopFrames, cfg.level, cfg.frames,
        cfg.forceFirstIdr ? 1 : 0, cfg.forceIdrAt, cfg.usage, cfg.noLowLatency ? 1 : 0, cfg.outPath.c_str());

    // ------------------------------------------------------------------
    // 1) GPU waehlen: explizit nach "AMD Radeon RX 6600" suchen (Multi-GPU!)
    // ------------------------------------------------------------------
    ComPtr<IDXGIFactory1> dxgiFactory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&dxgiFactory));
    if (FAILED(hr)) { Log("FEHLER: CreateDXGIFactory1 failed=0x%08X\n", static_cast<unsigned>(hr)); return 2; }

    struct AdapterRow { UINT idx; std::string desc; UINT vendorId; UINT deviceId; DXGI_ADAPTER_DESC1 desc1; };
    std::vector<AdapterRow> adapters;
    for (UINT i = 0; ; ++i)
    {
        ComPtr<IDXGIAdapter1> ad;
        const HRESULT hEnum = dxgiFactory->EnumAdapters1(i, &ad);
        if (FAILED(hEnum) || !ad)
            break;
        DXGI_ADAPTER_DESC1 d1 = {};
        ad->GetDesc1(&d1);
        AdapterRow row{ i, W2A(d1.Description), d1.VendorId, d1.DeviceId, d1 };
        Log("Adapter %u: %-40s vendor=0x%04X device=0x%04X subSys=0x%04X rev=%u dediVidMem=%lluMB flags=0x%X LUID=%08X:%08X\n",
            row.idx, row.desc.c_str(), row.vendorId, row.deviceId,
            d1.SubSysId, d1.Revision,
            static_cast<unsigned long long>(d1.DedicatedVideoMemory >> 20),
            static_cast<unsigned>(d1.Flags),
            static_cast<unsigned>(d1.AdapterLuid.LowPart),
            static_cast<unsigned>(d1.AdapterLuid.HighPart));
        adapters.push_back(row);
    }
    if (adapters.empty()) { Log("FEHLER: keine DXGI-Adapter gefunden\n"); return 2; }

    // Auswahl: erst RX 6600 explizit, dann beliebige AMD-GPU (mit Warnung)
    const int VENDOR_AMD = 0x1002;
    int pick = -1;
    for (const auto& a : adapters)
    {
        std::string d = a.desc;
        std::transform(d.begin(), d.end(), d.begin(), ::tolower);
        if (a.vendorId == VENDOR_AMD && d.find("rx 6600") != std::string::npos) { pick = static_cast<int>(a.idx); break; }
    }
    bool explicitPick = pick >= 0;
    if (pick < 0)
    {
        for (const auto& a : adapters)
            if (a.vendorId == VENDOR_AMD) { pick = static_cast<int>(a.idx); break; }
        if (pick >= 0)
            Log("WARNUNG: keine 'RX 6600' gefunden - fallback auf erste AMD-GPU (Adapter %d)\n", pick);
    }
    if (pick < 0)
    {
        Log("FEHLER: keine AMD-GPU (VendorId 0x1002) vorhanden - AMF-Spike nicht moeglich.\n");
        return 2;
    }

    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(dxgiFactory->EnumAdapters1(static_cast<UINT>(pick), &adapter)))
    { Log("FEHLER: EnumAdapters1(%d) fehlgeschlagen\n", pick); return 2; }
    Log("GEWAEHLTE GPU: Adapter %d - '%s' (LUID %08X:%08X, %s)\n",
        pick, adapters[pick].desc.c_str(),
        static_cast<unsigned>(adapters[pick].desc1.AdapterLuid.LowPart),
        static_cast<unsigned>(adapters[pick].desc1.AdapterLuid.HighPart),
        explicitPick ? "explizit 'RX 6600'" : "Fallback erste AMD-GPU");

    // ------------------------------------------------------------------
    // 2) D3D11-Geraet auf diesem Adapter (headless, kein Swapchain)
    // ------------------------------------------------------------------
    D3D_FEATURE_LEVEL flRequested = D3D_FEATURE_LEVEL_11_0;
    D3D_FEATURE_LEVEL flUsed = D3D_FEATURE_LEVEL_11_0;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx11;
    hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                           &flRequested, 1, D3D11_SDK_VERSION,
                           &device, &flUsed, &ctx11);
    if (FAILED(hr) || !device)
    { Log("FEHLER: D3D11CreateDevice auf Adapter %d failed=0x%08X\n", pick, static_cast<unsigned>(hr)); return 2; }
    Log("D3D11: Geraet erstellt, FeatureLevel=%u (0x%04X)\n", static_cast<unsigned>(flUsed), static_cast<unsigned>(flUsed));

    // ------------------------------------------------------------------
    // 3) AMF-Runtime dynamisch laden (wie AmfH264Encoder::Init)
    // ------------------------------------------------------------------
    HMODULE amfMod = LoadLibraryW(AMF_DLL_NAME);   // L"amfrt64.dll"
    if (!amfMod)
    { Log("FEHLER: LoadLibraryW(%s) failed, GetLastError=%lu\n", W2A(AMF_DLL_NAME).c_str(), GetLastError()); return 3; }

    auto queryVerFn = reinterpret_cast<AMFQueryVersion_Fn>(GetProcAddress(amfMod, AMF_QUERY_VERSION_FUNCTION_NAME));
    if (queryVerFn)
    {
        amf_uint64 rtVer = 0;
        if (queryVerFn(&rtVer) == AMF_OK)
            Log("AMF-Runtime: %u.%u.%u.%u (header: %u.%u.%u.%u)\n",
                (unsigned)(rtVer >> 48), (unsigned)((rtVer >> 32) & 0xFFFF),
                (unsigned)((rtVer >> 16) & 0xFFFF), (unsigned)(rtVer & 0xFFFF),
                AMF_VERSION_MAJOR, AMF_VERSION_MINOR, AMF_VERSION_RELEASE, AMF_VERSION_BUILD_NUM);
    }

    auto initFn = reinterpret_cast<AMFInit_Fn>(GetProcAddress(amfMod, AMF_INIT_FUNCTION_NAME));
    if (!initFn) { Log("FEHLER: Export 'AMFInit' nicht gefunden\n"); return 3; }

    amf::AMFFactory* factory = nullptr;
    AMF_RESULT rInit = initFn(AMF_FULL_VERSION, &factory);
    if (rInit != AMF_OK || !factory)
    { Log("FEHLER: AMFInit failed=0x%08X (%s)\n", static_cast<unsigned>(rInit), AmfResName(rInit)); return 3; }
    Log("AMFInit OK\n");

    // AMF-Trace (Diagnose) - default WARNING, mit --trace INFO
    {
        amf::AMFTrace* trace = nullptr;
        if (factory->GetTrace(&trace) == AMF_OK && trace)
        {
            const amf_int32 lvl = cfg.traceInfo ? AMF_TRACE_INFO : AMF_TRACE_WARNING;
            trace->SetGlobalLevel(lvl);
            trace->SetWriterLevel(AMF_TRACE_WRITER_CONSOLE, lvl);
        }
    }

    // ------------------------------------------------------------------
    // 4) Context + Encoder-Komponente (wie Driver)
    // ------------------------------------------------------------------
    amf::AMFContextPtr context;
    if (factory->CreateContext(&context) != AMF_OK || !context)
    { Log("FEHLER: CreateContext failed\n"); return 3; }

    AMF_RESULT rDx = context->InitDX11(device.Get(), amf::AMF_DX11_1);
    if (rDx != AMF_OK)
    { Log("FEHLER: InitDX11 failed=0x%08X (%s)\n", static_cast<unsigned>(rDx), AmfResName(rDx)); return 3; }
    Log("InitDX11(AMF_DX11_1) OK\n");

    amf::AMFComponentPtr encoder;
    AMF_RESULT rC = factory->CreateComponent(context, AMFVideoEncoderVCE_AVC, &encoder);
    if (rC != AMF_OK || !encoder)
    { Log("FEHLER: CreateComponent(AMFVideoEncoderVCE_AVC) failed=0x%08X (%s)\n",
          static_cast<unsigned>(rC), AmfResName(rC)); return 4; }
    Log("CreateComponent(AMFVideoEncoderVCE_AVC) OK\n");

    // ------------------------------------------------------------------
    // 5) Properties - IDENTISCH zu AmfH264Encoder::Impl::CreateAmfComponent
    //    (Reihenfolge und Werte 1:1; zusaetzlich wird JEDER Rueckgabewert
    //    von SetProperty geloggt - der Driver verwirft ihn bisher, siehe Bericht)
    // ------------------------------------------------------------------
    int propFails = 0;
    {
        amf::AMFComponent* enc = encoder;
        auto setI = [&](const wchar_t* name, amf_int64 v) {
            amf::AMFVariant var; var = v;
            AMF_RESULT rs = enc->SetProperty(name, var);
            const bool bad = (rs != AMF_OK);
            if (bad) ++propFails;
            Log("  SetProperty(%-42s = %-8lld) -> %s%s\n",
                W2A(name).c_str(), (long long)v, AmfResName(rs), bad ? "  <<< FEHLGESCHLAGEN" : "");
        };
        auto setB = [&](const wchar_t* name, bool v) {
            amf::AMFVariant var; var = static_cast<amf_bool>(v ? 1 : 0);
            AMF_RESULT rs = enc->SetProperty(name, var);
            const bool bad = (rs != AMF_OK);
            if (bad) ++propFails;
            Log("  SetProperty(%-42s = %-8s) -> %s%s\n",
                W2A(name).c_str(), v ? "true" : "false", AmfResName(rs), bad ? "  <<< FEHLGESCHLAGEN" : "");
        };

        // --- Low-Latency-Desktop-Streaming-Profil (Treiber 1:1) ---
        setI(AMF_VIDEO_ENCODER_USAGE, cfg.usage);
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
        setI(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, 50);          // ms; wie Driver-Worker
        setB(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, !cfg.noLowLatency);
        setB(AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, false);
        setB(AMF_VIDEO_ENCODER_INSERT_SPS, true);
        setB(AMF_VIDEO_ENCODER_INSERT_PPS, true);
        setI(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_PICTURE_TYPE_NONE);
        {
            amf::AMFVariant var; var = AMFConstructSize(static_cast<amf_int32>(cfg.width), static_cast<amf_int32>(cfg.height));
            AMF_RESULT rs = enc->SetProperty(AMF_VIDEO_ENCODER_FRAMESIZE, var);
            if (rs != AMF_OK) ++propFails;
            Log("  SetProperty(%-42s = %ux%u) -> %s%s\n", W2A(AMF_VIDEO_ENCODER_FRAMESIZE).c_str(),
                cfg.width, cfg.height, AmfResName(rs), rs != AMF_OK ? "  <<< FEHLGESCHLAGEN" : "");
        }
        {
            amf::AMFVariant var; var = AMFConstructRate(static_cast<amf_uint32>(cfg.fps), 1);
            AMF_RESULT rs = enc->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, var);
            if (rs != AMF_OK) ++propFails;
            Log("  SetProperty(%-42s = %u/1) -> %s%s\n", W2A(AMF_VIDEO_ENCODER_FRAMERATE).c_str(),
                cfg.fps, AmfResName(rs), rs != AMF_OK ? "  <<< FEHLGESCHLAGEN" : "");
        }
    }

    // ------------------------------------------------------------------
    // 5b) Encoder-Init — WICHTIG: Alle AMF-Samples rufen nach CreateComponent +
    //     Properties encoder->Init(format, w, h) auf (z.B. EncoderPipeline.cpp:93).
    //     Der Treiber (AmfH264Encoder.cpp) tut das NICHT -> SubmitInput liefert
    //     dann AMF_NOT_INITIALIZED (13). Spike-Befund!
    // ------------------------------------------------------------------
    {
        AMF_RESULT rIni = encoder->Init(amf::AMF_SURFACE_NV12,
                                        static_cast<amf_int32>(cfg.width),
                                        static_cast<amf_int32>(cfg.height));
        if (rIni != AMF_OK)
        { Log("FEHLER: encoder->Init(NV12, %ux%u) failed=0x%08X (%s)\n",
              cfg.width, cfg.height, static_cast<unsigned>(rIni), AmfResName(rIni)); return 4; }
        Log("encoder->Init(AMF_SURFACE_NV12, %ux%u) OK\n", cfg.width, cfg.height);
    }

    // ------------------------------------------------------------------
    // 6) NV12-Ring (3 Slots, wie Driver CreateRing) + Staging-Textur
    // ------------------------------------------------------------------
    static const int RING = 3;
    struct Slot { ComPtr<ID3D11Texture2D> tex; amf::AMFSurfacePtr surface; };
    Slot ring[RING];

    for (int i = 0; i < RING; ++i)
    {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = cfg.width; td.Height = cfg.height;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1; td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &ring[i].tex)))
        { Log("FEHLER: CreateTexture2D NV12 Slot %d failed\n", i); return 5; }

        amf::AMFSurface* raw = nullptr;
        AMF_RESULT rSf = context->CreateSurfaceFromDX11Native(ring[i].tex.Get(), &raw, nullptr);
        if (rSf != AMF_OK || !raw)
        { Log("FEHLER: CreateSurfaceFromDX11Native Slot %d failed=0x%08X (%s)\n",
              i, static_cast<unsigned>(rSf), AmfResName(rSf)); return 5; }
        ring[i].surface.Attach(raw);
    }
    Log("NV12-Ring (%d Slots, %ux%u) + AMF-Surfaces OK\n", RING, cfg.width, cfg.height);

    ComPtr<ID3D11Texture2D> staging;
    {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = cfg.width; td.Height = cfg.height;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1; td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &staging)))
        { Log("FEHLER: CreateTexture2D NV12 Staging failed\n"); return 5; }
    }

    // ------------------------------------------------------------------
    // 7) Encode-Loop: SubmitInput + QueryOutput (wie Driver EncodeSlot)
    // ------------------------------------------------------------------
    FILE* out = nullptr;
    if (fopen_s(&out, cfg.outPath.c_str(), "wb") != 0 || !out)
    { Log("FEHLER: kann '%s' nicht oeffnen\n", cfg.outPath.c_str()); return 5; }

    int auCount = 0, idrCount = 0;
    size_t totalBytes = 0, maxAuBytes = 0, minAuBytes = ~static_cast<size_t>(0);
    int sliceViolations = 0;      // AU mit != 1 Slice-NAL
    int idrMissingSpsPps = 0;     // IDR ohne SPS oder PPS im selben Buffer
    int nonVideoOutputs = 0;
    int submitFails = 0;
    int queryTimeouts = 0;
    double worstQueryMs = 0.0;

    const auto tAll0 = std::chrono::high_resolution_clock::now();

    for (int f = 0; f < cfg.frames; ++f)
    {
        Slot& s = ring[f % RING];

        // Frame 0 / forceIdrAt erzwingen wie Driver ForceIdr().
        // Zwei Pfade:
        //   forceVia=0 (Component): encoder->SetProperty(ForcePictureType=IDR) - bisheriger Driver-Weg
        //   forceVia=1 (Surface)  : surface->SetProperty(ForcePictureType=IDR) - AMF-Sample-Weg
        //                           (EncoderPipeline.cpp:200 pusht ParamEncoderFrame auf die Surface)
        const bool forceThis = (f == 0 && cfg.forceFirstIdr) || (cfg.forceIdrAt >= 0 && f == cfg.forceIdrAt);
        if (cfg.forceVia == 1)
        {
            // Sample-Muster: pro Frame explizit setzen (IDR oder NONE), da Surfaces wiederverwendet werden
            amf::AMFVariant var;
            var = static_cast<amf_int64>(forceThis ? AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR
                                                   : AMF_VIDEO_ENCODER_PICTURE_TYPE_NONE);
            AMF_RESULT rs = s.surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, var);
            if (rs != AMF_OK) Log("WARNUNG: Surface SetProperty(ForcePictureType) failed=0x%08X\n", static_cast<unsigned>(rs));
        }
        else if (forceThis)
        {
            amf::AMFVariant var; var = static_cast<amf_int64>(AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR);
            AMF_RESULT rs = encoder->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, var);
            if (rs != AMF_OK) Log("WARNUNG: SetProperty(ForcePictureType=IDR) failed=0x%08X\n", static_cast<unsigned>(rs));
        }

        // Staging fuellen -> GPU-Copy in Ring-Slot (wie Driver Submit: CopyResource)
        // Hinweis: Map(WRITE_DISCARD) scheitert auf diesem AMD-Treiber mit NV12-Staging
        // (E_INVALIDARG 0x80070057) - D3D11_MAP_WRITE funktioniert. Spike-relevant nur,
        // der Treiber nutzt kein Staging (VideoConverter rendert direkt).
        {
            D3D11_MAPPED_SUBRESOURCE ms = {};
            HRESULT hMap = ctx11->Map(staging.Get(), 0, D3D11_MAP_WRITE, 0, &ms);
            if (FAILED(hMap))
            { Log("FEHLER: Map staging failed=0x%08X (Frame %d)\n", static_cast<unsigned>(hMap), f); return 5; }
            FillNv12(static_cast<uint8_t*>(ms.pData), ms.RowPitch,
                     static_cast<uint8_t*>(ms.pData) + static_cast<size_t>(cfg.height) * ms.RowPitch,
                     ms.RowPitch, cfg.width, cfg.height, f);
            ctx11->Unmap(staging.Get(), 0);
        }
        ctx11->CopyResource(s.tex.Get(), staging.Get());

        AMF_RESULT rSub = encoder->SubmitInput(s.surface.GetPtr());
        if (rSub != AMF_OK)
        {
            ++submitFails;
            Log("FEHLER: SubmitInput Frame %d failed=0x%08X (%s)\n",
                f, static_cast<unsigned>(rSub), AmfResName(rSub));
        }

        if (cfg.forceVia == 0 && forceThis)
        {
            amf::AMFVariant var; var = static_cast<amf_int64>(AMF_VIDEO_ENCODER_PICTURE_TYPE_NONE);
            encoder->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, var);
        }

        // Drain (Driver EncodeSlot-Muster): QueryOutput bis AMF_REPEAT/Fehler
        int guard = 0;
        while (guard++ < 64)
        {
            const auto tq0 = std::chrono::high_resolution_clock::now();
            amf::AMFData* pData = nullptr;
            const AMF_RESULT qr = encoder->QueryOutput(&pData);
            const double qms = std::chrono::duration<double, std::milli>(
                std::chrono::high_resolution_clock::now() - tq0).count();
            if (qms > worstQueryMs) worstQueryMs = qms;

            if (qr == AMF_OK && pData)
            {
                if (pData->GetDataType() != amf::AMF_DATA_BUFFER)
                {
                    ++nonVideoOutputs;
                    Log("Hinweis: Output hat DataType=%d (nicht AMF_DATA_BUFFER) - uebersprungen\n",
                        static_cast<int>(pData->GetDataType()));
                    pData->Release();
                    continue;
                }
                amf::AMFBufferPtr pBuffer(pData);
                if (pBuffer)
                {
                    void*  native = pBuffer->GetNative();
                    amf_size size = pBuffer->GetSize();
                    if (native && size)
                    {
                        const uint8_t* d = static_cast<const uint8_t*>(native);
                        const bool key = AnnexBHasIdr(d, size);          // Driver-Logik 1:1
                        const NalScan nals = ScanNals(d, size);

                        int slices = 0, hasSps = 0, hasPps = 0, hasSei = 0, hasAud = 0;
                        for (int t : nals.types)
                        {
                            if (t == 1 || t == 5) ++slices;
                            else if (t == 7) ++hasSps;
                            else if (t == 8) ++hasPps;
                            else if (t == 6) ++hasSei;
                            else if (t == 9) ++hasAud;
                        }
                        if (slices != 1) ++sliceViolations;
                        if (key && (!hasSps || !hasPps)) ++idrMissingSpsPps;

                        fwrite(d, 1, static_cast<size_t>(size), out);
                        ++auCount;
                        if (key) ++idrCount;
                        totalBytes += static_cast<size_t>(size);
                        maxAuBytes = std::max(maxAuBytes, static_cast<size_t>(size));
                        minAuBytes = std::min(minAuBytes, static_cast<size_t>(size));

                        Log("AU #%03d (Frame %2d): %6zu Bytes  IDR=%d  nals=%-28s slices=%d sps=%d pps=%d sei=%d aud=%d\n",
                            auCount - 1, f, static_cast<size_t>(size), key ? 1 : 0,
                            NalTypeList(nals).c_str(), slices, hasSps, hasPps, hasSei, hasAud);
                    }
                    else
                    {
                        Log("WARNUNG: Output leer (native=%p size=%llu)\n",
                            native, static_cast<unsigned long long>(size));
                    }
                }
                pData->Release();
                continue;   // weiter, bis keine weitere AU mehr kommt (wie Driver)
            }
            if (qr == AMF_REPEAT) ++queryTimeouts;
            break;          // AMF_REPEAT / EOF / Fehler -> Frame fertig (wie Driver)
        }
    }

    // Zusaetzlicher Final-Drain: spaetestens liegende AUs einsammeln.
    // (Der Driver hat dieses Extra-Drain NICHT - falls hier noch AUs kommen,
    //  ist das ein Hinweis fuer den Head; siehe Bericht.)
    int lateAUs = 0;
    for (int i = 0; i < 64; ++i)
    {
        amf::AMFData* pData = nullptr;
        const AMF_RESULT qr = encoder->QueryOutput(&pData);
        if (qr == AMF_OK && pData)
        {
            amf::AMFBufferPtr pBuffer(pData);
            if (pBuffer)
            {
                void* native = pBuffer->GetNative();
                amf_size size = pBuffer->GetSize();
                if (native && size)
                {
                    const uint8_t* d = static_cast<const uint8_t*>(native);
                    const bool key = AnnexBHasIdr(d, size);
                    fwrite(d, 1, static_cast<size_t>(size), out);
                    ++auCount; ++lateAUs;
                    if (key) ++idrCount;
                    totalBytes += static_cast<size_t>(size);
                    Log("SPAET-AU #%d: %zu Bytes IDR=%d (kam erst im Final-Drain)\n",
                        auCount - 1, static_cast<size_t>(size), key ? 1 : 0);
                }
            }
            pData->Release();
            continue;
        }
        break;
    }

    const double totalMs = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - tAll0).count();

    fclose(out);

    // ------------------------------------------------------------------
    // 8) Zusammenfassung
    // ------------------------------------------------------------------
    Log("");
    Log("=== ZUSAMMENFASSUNG ===");
    Log("GPU            : Adapter %d '%s' (LUID %08X:%08X)",
        pick, adapters[pick].desc.c_str(),
        static_cast<unsigned>(adapters[pick].desc1.AdapterLuid.LowPart),
        static_cast<unsigned>(adapters[pick].desc1.AdapterLuid.HighPart));
    Log("Encode-Lauf    : %d Frames eingereicht, %d AUs empfangen (%d davon spaet)", cfg.frames, auCount, lateAUs);
    Log("IDRs           : %d (Driver-AnnexBHasIdr-Logik)", idrCount);
    Log("Bytes          : gesamt=%zu  min/AU=%zu  max/AU=%zu  (avg=%zu)",
        totalBytes, minAuBytes, maxAuBytes, auCount ? totalBytes / static_cast<size_t>(auCount) : 0);
    Log("Bitrate-Check  : %zu Bytes / %.1f ms  ->  ~%.2f Mbit/s (Ziel %d kbps)",
        totalBytes, totalMs, totalBytes * 8.0 / std::max(totalMs, 1.0) * 1000.0 / 1e6, cfg.bitrateKbps);
    Log("Zeit           : %.1f ms gesamt, %.2f ms/Frame, worst QueryOutput=%.1f ms",
        totalMs, totalMs / std::max(cfg.frames, 1), worstQueryMs);
    Log("Slice-Verstoesse (AU mit !=1 Slice-NAL): %d", sliceViolations);
    Log("IDRs ohne SPS/PPS: %d", idrMissingSpsPps);
    Log("QueryOutput-Timeouts (AMF_REPEAT): %d, SubmitInput-Fehler: %d, Property-Fehler: %d, non-BUFFER-Outputs: %d",
        queryTimeouts, submitFails, propFails, nonVideoOutputs);
    Log("Output-Datei   : %s", cfg.outPath.c_str());

    // ------------------------------------------------------------------
    // 9) Cleanup (amfrt64.dll NICHT entladen - claude3 Par. 5)
    // ------------------------------------------------------------------
    encoder->Terminate();
    context->Terminate();

    const int rc = (submitFails || propFails || auCount == 0) ? 1 : 0;
    Log("");
    Log(rc == 0 ? "ERGEBNIS: OK - AMF H.264 Encoding funktioniert auf dieser GPU."
                : "ERGEBNIS: FEHLER - siehe Logs oben.");
    return rc;
}