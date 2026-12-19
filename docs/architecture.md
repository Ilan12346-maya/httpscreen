# httpscreen architecture

httpscreen is a virtual Windows monitor implemented as an IddCx / UMDF driver.
The driver embeds an HTTPS/WSS server, a D3D11 GPU conversion/scaling stage,
and an AMD AMF H.264 encoder. A browser PWA is the only client; there is no
desktop application, tray icon, service, or native client installation.

The wire protocol is documented in [protocol.md](protocol.md).

## Modules

Files live under `driver/IddSampleDriver/IddSampleDriver/`:

| Module | Files | Responsibility |
|--------|-------|----------------|
| Config | `Config.h/.cpp` | Dependency-free INI parser for `C:\IddSampleDriver\httpscreen.ini` (`[stream]`, `[tls]`, `[dev]`), typed structs with defaults, thread-safe access |
| VideoConverter | `VideoConverter.h/.cpp` | D3D11 VideoProcessor: BGRA8 to NV12 GPU blit including scaling to the target size (fixed `width`/`height` or percentage `scale`), even output dimensions |
| Encoder interface | `Encoder.h` | Vendor-neutral interface (`Submit`, `ForceIdr`, `Reconfigure`, output callback) |
| AmfH264Encoder | `AmfH264Encoder.h/.cpp` | AMD AMF H.264 implementation (VCE), lazy create/destroy, reconfigure, forced IDR; `amfrt64.dll` loaded dynamically |
| StreamPipeline | `StreamPipeline.h/.cpp` | Glue between swap-chain frames, converter, encoder, and stream server; effective stream config, target resolution, last-frame cache, SPS/PPS handling |
| StreamServer | `StreamServer.h/.cpp` | Winsock server inside the driver process: HTTP/1.1 endpoints, PWA assets, WebSocket upgrade and RFC 6455 framing, per-client send queues, backpressure/drop recovery, SChannel TLS, token and origin checks |
| Driver glue | `Driver.cpp/.h` | IddCx device and monitor creation from `option.txt`, holds `StreamPipeline`, hooks `SwapChainProcessor::RunCore()` |

Constraints: user-mode C++17 with only Windows SDK libraries (`ws2_32`, `bcrypt`,
`secur32`, `wincrypt`/`crypt32`), the WDK/IddCx headers, `Microsoft::WRL::ComPtr`,
and the vendored AMF SDK headers in `third_party/amf/`.

## Frame path

`SwapChainProcessor::RunCore()` in `Driver.cpp`:

1. Acquire the swap-chain buffer as an `ID3D11Texture2D` (BGRA8).
2. Synchronously copy the GPU texture into `StreamPipeline`'s own texture,
   because the acquired buffer is only valid until released.
3. Release the buffer and call `IddCxSwapChainFinishedProcessingFrame()`
   immediately so the Windows compositor is never blocked by encoding.
4. In `StreamPipeline::ProcessFrame`, convert and scale on the GPU with the
   D3D11 VideoProcessor (`BGRA8 -> NV12`, output rectangle = target resolution).
5. Cache the last NV12 frame for static desktops and submit it asynchronously
   to the encoder when a client is connected.
6. `AmfH264Encoder` outputs Annex-B Access Units from its worker thread; keyframes
   are prefixed with cached SPS/PPS if needed and broadcast to all clients.
7. `StreamServer` prepends the 4-byte frame header `[key?1:0, 0, 0, 0]` and sends
   one binary WebSocket message per Access Unit.

```text
AcquireBuffer -> GPU copy -> VideoProcessorBlt -> AMF encode -> WS broadcast
   (1 frame)      (own tex)    (BGRA->NV12+scale)    (async)
       |
       +-- Reset() + FinishedProcessingFrame (immediately after copy)
```

Notes:

- Format v1 is `DXGI_FORMAT_B8G8R8A8_UNORM` (SDR); non-BGRA/HDR frames are skipped.
- Static desktops produce no new IddCx frames. The last converted NV12 surface
  is kept and re-encoded on IDR requests, so a new client still gets an image.
- A size change triggers an encoder reconfigure and a fresh `hello`.
- The encoder's D3D11 device is created on the IddCx render adapter's LUID.
  On multi-GPU systems the encoder must use that adapter, not "the first AMD GPU".

## On-demand encoding

- With no clients, only the listening socket is open. Frames may be copied and
  released, but no encoder exists and GPU load is near zero.
- The first client (`onConnect`) lazily creates the encoder and forces an IDR.
- The last disconnect (`onDisconnect`) destroys the encoder and clears cached
  state.
- Lifecycle: `D0Entry` loads `option.txt`, loads the INI, starts `StreamServer`,
  and creates `StreamPipeline`; `D0Exit`/device removal stops the server, joins
  client threads, and cleans up Winsock.
- Never block IddCx/WDF callbacks: server start, accept loop, and TLS handshakes
  run on their own threads.

## Stream configuration and multiclient behavior

- Every encoded Access Unit is broadcast to all clients.
- Each client has an `awaitingKey` flag. A client with the flag set only receives
  frames starting at the next keyframe. This applies to new clients, reconfigures,
  and dropped frames.
- `config` messages carry per-client wishes: `fps`, `bitrateKbps`, `scale`, and
  optional fixed `width`/`height`. Requests are clamped to config limits and
  rounded to even valid dimensions.
- Fixed target resolution has priority over percentage scaling. Scaling happens
  in the GPU VideoProcessor before the encoder receives the frame.
- The effective stream is the maximum across connected clients. The Node dev
  server selects the requested target with the largest area. The current driver
  integration applies the most recent client config to the shared encoder.
- On an effective change, the encoder/source is reconfigured, an IDR is forced,
  all clients are marked `awaitingKey`, and a fresh `hello` is broadcast.

## Backpressure

- Each client has an outgoing queue. The server never buffers frames for later;
  it drops them to keep latency low.
- The threshold is time-based: roughly 200-300 ms of stream data, about 2-3
  frames at 20 Mbit/s, not a multi-megabyte queue.
- Client sockets use `TCP_NODELAY`.
- Dropping a P-frame breaks the decoder chain. The server marks that client
  `awaitingKey` and requests an IDR, rate-limited to at most once per second.
  The driver forces IDR via AMF (`ForceIdr`); the dev server waits for ffmpeg's
  next GOP keyframe.

## TLS and HTTP

WebCodecs (`VideoDecoder`) only exists in a secure context, so HTTPS/WSS is
mandatory for LAN clients. Plain HTTP is intended only for local tests on
`127.0.0.1`.

- `scripts/make-cert.mjs` generates a local CA, server certificate, private key,
  and PKCS#12 PFX in `config/certs/`.
- `StreamServer` loads the PFX into a temporary certificate store, finds the
  certificate with private key, and uses SChannel (`AcquireCredentialsHandle`,
  `AcceptSecurityContext`) per connection. TLS 1.2/1.3 depends on Windows
  SChannel.
- The CA certificate is served at `/ca.crt`; clients install it as a trusted root
  to avoid browser warnings.
- HTTP routes: `/`, `/health`, `/status`, `/debug`, `/log` (loopback only),
  `/ca.crt`, PWA assets (`/manifest.webmanifest`, `/sw.js`, icons), `/ws`.
- Security basics: token check in constant time for non-trusted source networks,
  Origin check on WebSocket upgrade, client/header/frame-size limits, handshake
  and idle timeouts, unknown opcodes close the connection.
- File access: WUDFHost runs under a restricted account. The installer sets ACLs
  on `C:\IddSampleDriver\` so the driver can read config/web/certs and write only
  to `logs\`. Private keys are readable only by the driver account and admins.
- Logging: rotating files under `C:\IddSampleDriver\logs\` plus
  `OutputDebugString`.

## Encoder settings (AMF)

- Usage `LOW_LATENCY`, quality preset `SPEED`; CBR rate control, no filler,
  no B-frames.
- GOP derived from `keyframe_interval_ms`; H.264 High Profile, Level 5.0 fixed
  in the driver, covering all modes in `option.txt` up to 1920x1200@60.
- Forced IDR via `AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE = IDR` on client connect
  and after reconfigure.
- SPS/PPS are in-band in every IDR because the browser decoder runs in Annex-B
  mode without a separate `description`. The codec string in `hello` is derived
  from the actual SPS when available, otherwise from the active level.
- Each AMF output is exactly one Access Unit; keyframe detection uses NAL type 5.
- Runtime loading: `LoadLibrary("amfrt64.dll")` -> `AMFInit` -> factory ->
  context (D3D11 device) -> `AMFVideoEncoderVCE_AVC`.

## Threading and error handling

- Swap-chain thread: GPU copy, VideoProcessor blit, encoder submit (short,
  asynchronous handoff).
- Encoder worker thread: output callback, SPS/PPS insertion, broadcast.
- Accept thread: HTTP/WebSocket connections and TLS handshakes.
- Per-client send path: queue drain with drop policy.
- SEH/`/EHa` and `try/catch` wrap the hook and thread entry points. Access
  violations are not C++ exceptions; a WUDFHost crash takes the virtual monitor
  down with it.
- A stream or encoder error must never take down the virtual monitor itself.

## GPU context

The IddCx render adapter may differ from the GPU used for rendering workloads.
The D3D11 device for conversion and encoding is created on the render adapter
LUID (`Direct3DDevice::Init`). On the author's multi-GPU machine the RX 9070 is
the render/test GPU. The AMF runtime must support the D3D11 device that is
passed to it.

## Build, signing, and installation

- Build: `scripts\build-driver.ps1` (MSBuild, WDK, Windows SDK).
- Development signing: test signing plus a self-signed test certificate
  (Secure Boot must be off). `scripts\install-dev.ps1 -Install` enables test
  signing if needed, deploys files and certificates to `C:\IddSampleDriver\`,
  sets ACLs, adds a firewall rule for TCP 9900, and installs the root-enumerated
  device `root\IddSampleDriver`.
- A reboot is required when test signing was newly enabled.
- Production distribution would require an EV code-signing certificate and
  Microsoft attestation signing; that is outside the current scope.

## Known limitations and possible next steps

- Only AMD AMF is implemented. NVIDIA NVENC or Intel Quick Sync would be added
  behind the encoder interface (`IH264Encoder`/`Encoder.h`).
- Test-signed driver, LAN-focused security model, German UI.
- View-only; keyboard/mouse input injection is not implemented.
- Further ideas: per-client independent encoders, HDR/10-bit, HEVC/AV1,
  multi-monitor, production signing, and MSE fallback for older browsers.
