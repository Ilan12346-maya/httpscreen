# httpscreen

httpscreen turns a Windows PC into a self-hosted remote display. It is a
virtual monitor driver (IddCx / UMDF) with a built-in HTTPS/WSS server and an
H.264 encoder. A browser opens the stream directly with WebCodecs; no desktop
application, tray icon, service, or client installation is required.

The driver itself is the server. Frames are taken from the virtual monitor's
swap chain in `SwapChainProcessor::RunCore()`, converted and scaled on the GPU
(D3D11 VideoProcessor, BGRA8 to NV12), encoded asynchronously with AMD AMF
(H.264), and broadcast over WebSocket to connected browsers.

The web client is an installable PWA (`web/`). It decodes Annex-B H.264 with
`VideoDecoder` and renders to a canvas. It supports multiple simultaneous
clients, on-demand encoding (no client = no encoder activity), live bitrate
and frame-rate settings, percentage scaling, and fixed target resolutions such
as 1280x720, 854x480, or 640x360 for the encoder input.

Status: experimental developer preview. It has only been built, installed, and
tested on the author's own PC with an AMD Radeon RX 9070. The encoder backend
uses AMD AMF (`amfrt64.dll`). NVIDIA users would need to implement an NVENC
backend behind the existing `IH264Encoder` interface; forks and contributions
are welcome. It is not production-hardened, the UI is currently in German, and
only the AMD AMF backend is implemented.

## Why this exists

I had a tablet lying around and wanted to use it as an extra screen for my PC.
I remembered that the Windows Indirect Display Driver sample (`IddSampleDriver`)
exists, which makes it possible to create a virtual monitor without a physical
dummy plug or extra hardware. From there the idea grew into putting the whole
streaming server, H.264 encoding, and HTTPS/WebSocket stack directly into a
small IddCx driver and viewing the result in the browser on the tablet.

## Screenshots

The virtual monitor appears in Windows display settings like a normal display
and can be extended to it. The browser client streams the monitor live over
WSS with WebCodecs; the HUD shows the actual encoder resolution.

| Windows display settings | Browser client (WebCodecs) |
|--------------------------|-----------------------------|
| ![Virtual monitor in Windows display settings](docs/images/virtual-display-settings.png) | ![Browser client streaming the virtual monitor](docs/images/client-live.png) |

The adapter also shows up in Device Manager under "Display adapters" as
`httpScreen(9900)`:

![Device Manager showing the httpScreen display adapter](docs/images/device-manager.png)

Short demo video (tablet as the client, ~21 s) - click the image to play it
directly (MP4 from this repo), or watch it on YouTube:

[![Demo video: tablet streaming the virtual monitor](docs/images/demo-video-thumb.png)](https://github.com/Ilan12346-maya/httpscreen/raw/main/docs/demo.mp4)

YouTube: [https://youtu.be/OwdfQdbkp-Y](https://youtu.be/OwdfQdbkp-Y)

## Features

- Virtual monitor with configurable modes from `option.txt`
- HTTPS/WSS server embedded in the driver process, using SChannel and a local CA
- H.264 High Profile Level 5.0 encoding via AMD AMF (`amfrt64.dll`)
- GPU color conversion and scaling with D3D11 VideoProcessor before encoding
- On-demand encoding: no connected clients means no encoder and near-zero GPU load
- Multi-client broadcast with per-client backpressure drops and IDR recovery
- Per-client settings: 30/60 fps, 1/5/10/20/50 Mbit/s, 100/75/50 %, or fixed
  encoder targets (1080p, 1200p, 720p, 480p, 360p)
- PWA client with fullscreen/fit/1:1 modes, stats HUD, and device-local settings
- Standalone Node.js dev server (`tools/devserver.mjs`) that speaks the same
  protocol and streams an ffmpeg test pattern without installing the driver

## How it works

```text
Windows desktop
      |
      v
IddCx swap chain (virtual monitor)
      |
      v
SwapChainProcessor::RunCore()          synchronous GPU copy, then release buffer
      |
      v
VideoConverter (D3D11 VideoProcessor)  BGRA8 -> NV12, scale to target resolution
      |
      v
AmfH264Encoder (H.264, Annex-B)        asynchronous worker, IDR on demand
      |
      v
StreamServer (Winsock + SChannel)      HTTPS/WSS on TCP 9900
      |
      v
Browser PWA (WebCodecs VideoDecoder)
```

Key design points:

- The compositor is never blocked. The swap-chain buffer is copied on the GPU
  and released immediately; encoding and networking happen on separate threads.
- The encoder is created lazily when the first client connects and destroyed
  when the last client leaves.
- Stream settings are negotiated with small JSON messages. The effective
  stream is the maximum over all connected clients, capped by the INI config.
  Changing settings triggers an encoder reconfigure and a forced IDR.
- Dropped frames are never buffered for later. A client that falls behind is
  marked `awaitingKey` and resumes at the next keyframe.
- TLS is mandatory for LAN clients because WebCodecs requires a secure context.
  Plain HTTP is only intended for local tests on `127.0.0.1`.

More details: [docs/architecture.md](docs/architecture.md) and
[docs/protocol.md](docs/protocol.md).

## Requirements

Tested environment: one Windows 11 Pro PC (Build 26300) with an AMD Radeon
RX 9070, Visual Studio 2022 with C++ desktop workload, Windows Driver Kit (WDK),
Node.js 26, and ffmpeg 7.1 for the dev server. It has not been tested on other
GPUs or machines; the encoding path is AMD AMF only and would need an NVENC or
other backend port for NVIDIA/Intel systems.

To build and install the driver you need:

- Windows 11 x64
- Visual Studio 2022 with "Desktop development with C++"
- Windows Driver Kit (for example `winget install Microsoft.WindowsWDK.10.0.26100`)
- An AMD GPU with `amfrt64.dll` available (the encoder must run on the GPU
  used by the IddCx render adapter)
- Administrator rights for driver installation
- Secure Boot disabled and test signing enabled for the development driver
  (the install script handles test signing and may require a reboot)

The dev server only needs Node.js and ffmpeg.

## Build the driver

From an elevated or normal PowerShell in the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build-driver.ps1
```

Output:

```text
driver\IddSampleDriver\x64\Release\IddSampleDriver.dll
```

Other configurations:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build-driver.ps1 -Configuration Debug
```

The script locates MSBuild through `vswhere`, pins the installed WDK build
folder and a complete Windows SDK version, and builds `Release|x64` by default.
See [AGENTS.md](AGENTS.md) for common WDK/MSBuild issues.

The driver is test-signed for development. It is not a production-signed
driver and requires test signing mode on the target machine.

## Run the dev server (no driver required)

The dev server implements the same protocol and streams an ffmpeg test pattern.

```powershell
node tools\devserver.mjs
```

Open `https://127.0.0.1:9900/` after generating certificates and trusting the
local CA if needed. For a quick local test without TLS:

```powershell
$env:HTSCREEN_TLS="0"
$env:HTSCREEN_PORT="9901"
node tools\devserver.mjs
```

Then open `http://127.0.0.1:9901/`.

## Install the driver

Build first, then run the installer as administrator:

```powershell
.\install-driver.bat
```

or directly:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install-dev.ps1 -Install
```

The installer deploys files to `C:\IddSampleDriver\`, generates certificates if
needed, creates a random access token, sets restrictive ACLs for the driver
account, adds the firewall rule for TCP 9900, enables test signing if required,
and installs the root-enumerated device `root\IddSampleDriver`. A reboot is
required when test signing was just enabled. During installation the virtual
monitor may disappear briefly and reappear.

Uninstall:

```powershell
.\uninstall-driver.bat
```

or:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\uninstall-dev.ps1 -Uninstall
```

## Use it

After installation, Windows shows an additional virtual monitor. Open:

- Local: `https://127.0.0.1:9900/`
- LAN: `https://<host-ip>:9900/` after trusting the CA certificate on the client
  device, or `https://<host-ip>:9900/?token=<TOKEN>` for non-trusted networks

The CA certificate is served at `/ca.crt` and is also written to
`config\certs\ca.crt` by `scripts\make-cert.mjs` (or by the installer).
Install it as a trusted root CA on phones/tablets if you want to avoid browser
certificate warnings and use WebCodecs over HTTPS.

Health check and diagnostics:

```powershell
curl.exe -sk https://127.0.0.1:9900/health
curl.exe -sk "https://127.0.0.1:9900/log?lines=200"
```

`/health` returns JSON such as:

```json
{"ok":true,"clients":2,"tls":true,"tlsConfigured":true,"swapChain":1,"listenerActive":true,"encoderActive":true,"width":1920,"height":1080,"fps":60,"framesSent":648,"framesDropped":1}
```

`width` and `height` are the actual encoder input dimensions after scaling.
For example, requesting a fixed 1280x720 target makes the encoder receive
exactly 1280x720.

## Configuration

`config\httpscreen.ini` is the template; the installed copy is
`C:\IddSampleDriver\httpscreen.ini`.

| Section | Keys | Meaning |
|---------|------|---------|
| `[stream]` | `enabled`, `bind`, `port`, `fps`, `codec`, `bitrate_kbps`, `max_bitrate_kbps`, `keyframe_interval_ms`, `token` | Server binding, stream defaults, client limits, optional access token |
| `[tls]` | `enabled`, `cert`, `key`, `ca` | HTTPS/WSS certificates, paths relative to the config folder |
| `[dev]` | `width`, `height` | Source size for the ffmpeg dev server only |

The virtual monitor modes are read from `C:\IddSampleDriver\option.txt`. The
repository copy is `driver\IddSampleDriver\option.txt`; the first mode is the
preferred/default mode.

Certificate notes:

- `config\certs\` is gitignored and must never be committed.
- `scripts\make-cert.mjs` creates a local CA, server certificate, private key,
  and PFX for SChannel. It needs OpenSSL on the machine.
- Certificate SANs contain the machine's LAN IPs at generation time. If the IP
  changes, regenerate the certificates or access the host by a name that is in
  the SAN list.
- Private keys are readable only by the driver account after installation.

## Repository layout

```text
driver/IddSampleDriver/       IddCx/UMDF driver (based on ge9/IddSampleDriver, MIT)
  IddSampleDriver/            driver source, pipeline, encoder, stream server
  option.txt                  monitor mode list
scripts/                      build, install, uninstall, certificate generation
tools/devserver.mjs           standalone protocol-compatible dev server
tools/ws-framing-test.mjs     WebSocket framing test client
tools/spikes/                 AMF console spike
web/                          browser PWA client (HTML, JS, icons, manifest, SW)
third_party/amf/              AMD AMF SDK headers (MIT)
config/httpscreen.ini         configuration template
docs/                         English architecture and protocol notes
AGENTS.md                     operational guide for agents and maintainers
```

## Known limitations

- AMD AMF is the only encoder backend. NVIDIA/Intel encoders are not implemented.
- Test-signed development driver only; installing it requires disabling Secure
  Boot and enabling test signing, with the usual security implications.
- Designed for a trusted LAN. TLS is implemented, but this is not an
  internet-facing remote desktop product.
- View-only; keyboard/mouse input injection is not implemented.
- The UI text is German; documentation is English.
- Multi-client behavior uses a simple effective maximum rather than independent
  per-client streams.

## License and third-party notices

httpscreen is released under the MIT License; see [LICENSE](LICENSE).

The driver is based on [ge9/IddSampleDriver](https://github.com/ge9/IddSampleDriver)
(MIT / CC0 / public domain, as stated by its author). The AMD AMF headers in
`third_party/amf/` are distributed under the MIT license; see
`third_party/amf/LICENSE.txt`. H.264 patent licensing and codec royalties are
the responsibility of the user; see the AMF license notice.

## AI assistance

Development of this project was assisted by AI models, including Qwen 4 35B and
smaller amounts of DeepSeek V4.1 Flash and Claude Sonnet 5.5 on low/free tiers.
All code was reviewed and tested by the project maintainer on real hardware.
