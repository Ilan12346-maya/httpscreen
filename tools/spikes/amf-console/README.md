# AMF Spike 1b — H.264 Hardware-Encoding Validierung (RX 6600, headless)

Datum: 2026-12-18 · Host: Homelab (10.10.10.4) · Status: **Encoding funktioniert — aber 3 Treiber-Bugs gefunden**

## Dateien
Nur der Quellcode ist im Repo; Binary und `.h264`-Dumps entstehen beim Bauen/Laufen
(`*.exe`, `*.obj`, `*.h264` sind gitignored).

- `amf_spike1b.cpp` — Standalone-App (spiegelt `AmfH264Encoder.cpp` 1:1)
- `build.cmd` — VS2022 cl, /std:c++17, Include `third_party\amf\include`

Erzeugte Artefakte (aus dem Spike-Lauf 2026-12-18):
- `amf_spike1b.exe` — gebautes Binary
- `out.h264` — Haupt-Artefakt: 1920x1080@60, 8 Mbit CBR, GOP 120, 60 Frames, Frame-0-IDR erzwungen
- `out_force20_surface.h264` — ForceIdr bei Frame 20 ueber SURFACE-Property (funktioniert)
- `out_force20.h264` — ForceIdr bei Frame 20 ueber COMPONENT-Property (wird ignoriert!)
- `out_gop30.h264` / `out_noll_gop30.h264` / `out_transcoding_gop30.h264` — IDRPeriod-Diagnosen

## Reproduktion
```
build.cmd
amf_spike1b.exe --out out.h264                                  # Haupt-Run
amf_spike1b.exe --frames 40 --force-idr-at 20 --force-via surface --out x.h264
amf_spike1b.exe --usage 0 --gop 30 --frames 65 --no-force --out y.h264
```
Flags: `--width --height --fps --bitrate --gop --level --frames --out --no-force
--force-idr-at N --force-via surface|component --usage N --noll --trace`

## System
- 5 Adapter: RX 9070 (0), Tesla P100 (1), **RX 6600 (2, LUID 00013D99:00000000, dev 0x73FF, 8 GB)**,
  RX 9070 (3), Basic Render Driver (4). Spike waehlt die RX 6600 explizit (Vendor 0x1002 + Desc-Match).
- AMF-Runtime **1.4.37.0** (System32\amfrt64.dll), Header 1.5.3.0 — laeuft, alle Properties angenommen.
- Headless in gesperrter Session: OK (kein Fenster/Swapchain noetig). D3D11 FL 11_0.

## Ergebnis Haupt-Run (out.h264, 291120 Bytes)
- 60 Frames -> **60 AUs** (genau 1 AU pro Input, je genau 1 Slice-NAL, keine Multi-AU-Buffer,
  keine spaeten AUs, keine Non-BUFFER-Outputs).
- IDR: 1 (Frame 0), NALs **[AUD, SPS, PPS, IDR]** — SPS/PPS in-band.
- P-Frames: [AUD, slice]. **keine B-Frames** (ffprobe: has_b_frames=0).
- ffprobe: h264 / **High** / **Level 42 (4.2)** / 1920x1080 / yuv420p / **pures Annex-B** (is_avc=false).
- ffmpeg -f null: 60 Frames, exit 0, keine Fehler.
- Encoder-Hardware: ~5-7 ms pro 1080p-Frame (deutlich unter 16.6 ms @60fps).
- Bitrate ~0.65 Mbit/s bei synthetischem Inhalt (CBR ohne Filler padet leichte Inhalte nicht hoch — erwartet).

## BUGS fuer den Head (wichtig!)

### BUG 1 (kritisch): `encoder->Init()` fehlt im Treiber
`AmfH264Encoder.cpp::CreateAmfComponent` setzt nur Properties, ruft aber nie
`encoder->Init(AMF_SURFACE_NV12, width, height)` (alle AMF-Samples machen das, z.B.
EncoderPipeline.cpp:93). Ohne Init: **SubmitInput -> AMF_NOT_INITIALIZED (13/0x0D)**.
EncodeSlot verwirft den Rueckgabewert -> stilles Fehler-Verhalten, 0 Output, kein Crash.
**Fix:** Init() nach den Properties in CreateAmfComponent (gilt auch fuer RecreateEncoder,
der dieselbe Funktion nutzt) + SubmitInput-Rueckgabewert in EncodeSlot pruefen/loggen.

### BUG 2 (kritisch): ForceIdr() ueber Component-Property wird ignoriert
`encoder->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, IDR)` -> AMF_OK, aber der
RX 6600 ignoriert es mid-stream (Frame 20 blieb P-Frame, verifiziert).
Richtig ist der Sample-Weg: Property auf der **Surface** setzen vor SubmitInput
(EncoderPipeline.cpp:200 pusht ParamEncoderFrame auf die Surface). Verifiziert:
`surface->SetProperty(ForcePictureType, IDR)` -> Frame 20 wird IDR.
**Fix:** EncodeSlot setzt ForcePictureType auf `s.surface` (Ring-Surfaces werden
wiederverwendet! Also pro Submit explizit IDR oder NONE setzen, sonst bleibt ein
erzwungenes IDR auf dem Slot haängen und feuert beim naechsten Durchlauf erneut).

### BUG 3 (Protokoll): Erzwung/periodische IDRs haben KEIN SPS/PPS
Nur das initiale IDR (Frame 0) traegt [AUD,SPS,PPS,IDR]. Erzwungene IDRs (Surface-Force)
und periodische IDRs (TRANSCODING+IDRPeriod) liefern nur [AUD,IDR] — trotz
InsertSPS/InsertPPS=true. CLAUDE.md §5.4 verlangt SPS/PPS in jedem IDR (WebCodecs
annexb ohne description).
**Folge/Fix:** StreamServer muss SPS/PPS cachen (vom ersten IDR) und Keyframe-AUs an
Clients im awaitingKey-Zustand (bzw. alle IDRs) mit den gepaarten SPS/PPS praefixieren.
Bestehende Sessions dekodieren weiter (Decoder behaelt SPS/PPS), aber neue Client
bekommen sonst undekodierbare Keyframes.

### BUG 4 (Performance): QUERY_TIMEOUT=50 deckelt den Worker auf ~18 fps
Das EncodeSlot-Drain-Muster macht pro Frame eine leere QueryOutput, die bei
QUERY_TIMEOUT=50 voll 50 ms blockiert (gemessen: 57 ms/Wandzeit-Frame, worst query 51 ms).
Bei 60 fps-Ziel wuerden ~2/3 der Frames gedroppt (Ring voll).
**Optionen:** (a) QUERY_TIMEOUT=0 + eigenes Polling mit kurzem Sleep bis AU oder Deadline;
(b) QUERY_TIMEOUT=5-10; (c) nur 1 Query pro Submit (1 AU pro Input ist hier verifiziert,
aber GPU-/Runtime-abhaengig). Empfehlung: (a) oder (b).

### BUG 5 (Doku/Erwartung): IDRPeriod wird unter USAGE_LOW_LATENCY ignoriert
usage=2 (LOW_LATENCY): IDRPeriod=30 erzeugt KEINE periodischen IDRs (65 Frames, 1 IDR) —
unabhaengig von LowLatencyInternal (true/false getestet). usage=0 (TRANSCODING):
IDRPeriod=30 -> IDRs bei Frame 0/30/60. Der Treiber-Setting IDR_PERIOD=120 ist also
im aktuellen Usage-Modus wirkungslos. Keyframes laufen dann ueber ForceIdr (BUG-2-Fix)
+ SPS/PPS-Prafix (BUG-3-Fix). Alternative: Usage wechseln (Low-Latency-Verhalten
dann separat validieren). ULTRA_LOW_LATENCY (1) / WEBCAM (3) nicht getestet.

### Kleiner Befund
- `Map(WRITE_DISCARD)` auf NV12-Staging-Textur scheitert auf diesem AMD-Treiber mit
  E_INVALIDARG (0x80070057); `D3D11_MAP_WRITE` funktioniert. (Nur Spike-relevant —
  der Treiber nutzt kein Staging fuer NV12.)
- Jeder AU enthaelt ein AUD (NAL 9); keine SEI-NALs (kein Timing/Buffering-SEI) —
  fuer das Wire-Protokoll egal, nur zur Info.
- Alle 19 SetProperty-Aufrufe -> AMF_OK (der Driver loggt/prueft die Rueckgabewerte
  nicht — auf anderen GPUs/Runtimes koennten Properties ablehnen werden; Spike loggt alle).

## Fazit
AMF H.264 HW-Encoding auf der RX 6600 funktioniert headless und die
Treiber-Property-Set ist gueltig (High/4.2/CBR/kein B-Pattern/SPS+PPS am Start).
Vor dem Treiber-Install muessen BUG 1-4 (idealerweise auch 5) in AmfH264Encoder.cpp
bzw. StreamServer gefixt werden — sonst lieferte der Treiber weder Keyframes on
Demand noch 60 fps noch dekodierbare Keyframes fuer neue Clients.