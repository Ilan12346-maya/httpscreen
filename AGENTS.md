# AGENTS.md

Operational guide for an AI coding agent or a maintainer who has to get
httpscreen building, installed, and running on a Windows machine.

Read this before changing driver behavior. Most failures in this project are
environment issues (WDK, test signing, certificates, stale build artifacts,
monitor modes), not missing application code.

## Ground rules

1. Treat administrator actions as user actions. Do not silently run UAC,
   `bcdedit`, `pnputil`, `devcon`, driver installation, or a reboot. Prepare the
   command and let the user execute or confirm it. `install-driver.bat` and
   `scripts\install-dev.ps1 -Install` need elevation.
2. Never run `taskkill /IM node.exe /F`. It kills every Node.js process on the
   machine. Kill only the PID you started.
3. Never commit or print `config\certs\`, `*.key`, `*.pfx`, or tokens. The
   installer generates a random token in `C:\IddSampleDriver\httpscreen.ini`.
4. Do not invent success. Verify with `/health`, `/log`, the Windows display
   list, and curl against the running server. A successful build does not prove
   that the driver loaded or that the monitor is visible.
5. This is a test-signed development driver. Enabling test signing requires
   Secure Boot to be off and usually a reboot. Do not change firmware settings
   automatically.
6. Be careful with display mode changes in `Driver.cpp`. Mode-list and
   monitor/target timing experiments have caused the virtual monitor to stop
   appearing after installation. Revert driver code to the last known working
   state if the monitor disappears.
7. Keep the compositor path non-blocking. Any work added to the swap-chain path
   must not stall the Windows compositor; GPU copies stay synchronous, encoding
   and networking stay asynchronous.
8. Fixed target resolution has priority over percentage scaling. The encoder
   input must be exactly the requested size, clamped to a valid even size.

## Prerequisites

Target environment used during development: one Windows 11 Pro x64 PC with an
AMD Radeon RX 9070 and AMF runtime `amfrt64.dll`, Visual Studio 2022, WDK,
Node.js 26, ffmpeg 7.1. This is the only configuration that has been tested.
NVIDIA/Intel GPUs are not supported by the current encoder backend and require
a port behind `IH264Encoder`; forks are welcome.

Install prerequisites (PowerShell):

```powershell
winget install Microsoft.WindowsWDK.10.0.26100
# Visual Studio 2022 with "Desktop development with C++"
winget install OpenJS.NodeJS.LTS
winget install Gyan.FFmpeg
```

Check tools:

```powershell
node --version
ffmpeg -version
& "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -products * -property installationPath
Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\Include\wdf" -ErrorAction SilentlyContinue
Test-Path C:\Windows\System32\amfrt64.dll
```

Notes:

- The AMF runtime is installed with AMD graphics drivers. If `amfrt64.dll` is
  missing or the active render GPU is not AMD, encoder creation will fail.
- `amfrt64.dll` must operate on the D3D11 device of the IddCx render adapter,
  not on an arbitrary adapter on multi-GPU systems.
- Secure Boot must be off for test signing mode.

## Build the driver

From the repository root:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build-driver.ps1
```

Expected result:

```text
IddSampleDriver.vcxproj -> L:\...\driver\IddSampleDriver\x64\Release\IddSampleDriver.dll
0 Fehler
```

The script finds MSBuild through `vswhere`, selects the WDK build folder under
`Windows Kits\10\build`, and pins a complete Windows SDK version. If MSBuild
fails with MSB8020, the WDK VS toolset is missing; if it fails with MSB8036, the
selected Windows SDK version is incomplete. Install the WDK and the matching
Windows SDK.

### Stale incremental builds

MSBuild may skip compilation if copied source files have older timestamps than
existing object files. This happened after extracting a source zip archive.
If the resulting DLL timestamp or size does not change after editing `.cpp`
files, touch the edited files or clean the build:

```powershell
(Get-Item driver\IddSampleDriver\IddSampleDriver\StreamServer.cpp).LastWriteTime = Get-Date
(Get-Item driver\IddSampleDriver\IddSampleDriver\AmfH264Encoder.cpp).LastWriteTime = Get-Date
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build-driver.ps1
```

Locate the build output:

```powershell
Get-Item driver\IddSampleDriver\x64\Release\IddSampleDriver.dll |
  Select-Object Length, LastWriteTime
```

## Test without the driver (dev server)

The Node.js reference server implements the same protocol and streams an
ffmpeg test pattern. It is the fastest way to test the web client and protocol
changes.

```powershell
node tools\devserver.mjs
```

HTTPS is enabled from the INI by default and certificates are generated with
`scripts\make-cert.mjs` if they are missing. If OpenSSL is unavailable, install
it or use plain HTTP on localhost for a quick test:

```powershell
$env:HTSCREEN_TLS = "0"
$env:HTSCREEN_PORT = "9901"
node tools\devserver.mjs
```

Then open `http://127.0.0.1:9901/`. Stop the server with Ctrl+C or kill only
its specific PID.

Health and log endpoints (HTTPS):

```powershell
curl.exe -sk https://127.0.0.1:9900/health
curl.exe -sk "https://127.0.0.1:9900/log?lines=200"
```

## Certificates

Generate local CA and server certificates:

```powershell
node scripts\make-cert.mjs
```

Outputs are written to `config\certs\` and are gitignored:
`ca.crt`, `server.crt`, `server.key`, `server.pfx`.

Important:

- Never commit, paste, or log private keys or PFX files.
- The certificate SAN list contains the host's LAN IPs at generation time.
  If the LAN IP changes, regenerate the certificates or use a hostname that is
  present in the SANs.
- On phones/tablets, install `ca.crt` as a trusted root CA before opening
  `https://<host-ip>:9900/`. Otherwise the browser may block WebCodecs because
  the certificate is untrusted.
- `scripts\install-dev.ps1` imports the CA into the Windows trust stores and
  deploys only what the driver account needs to `C:\IddSampleDriver\`.

## Install the driver

Build first. Install requires an elevated shell or UAC confirmation from the
user.

```powershell
.\install-driver.bat
```

Equivalent direct command:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\install-dev.ps1 -Install
```

What the installer does:

1. Deploys `IddSampleDriver.dll`, INF, web assets, `option.txt`, certificates,
   and `httpscreen.ini` to `C:\IddSampleDriver\`.
2. Generates a random access token if the INI does not have one.
3. Applies ACLs: the driver account can read config/web/certs and write only
   `logs\`; private keys are restricted.
4. Adds the inbound firewall rule `httpscreen TCP 9900`.
5. Enables test signing if needed and installs the root-enumerated device
   `root\IddSampleDriver`.
6. Requests a reboot if test signing was newly enabled.

During installation the virtual monitor may disappear briefly and reappear.
If the monitor is missing after installation, check that the driver instance is
present and that the driver loaded without a WUDFHost error (see
Troubleshooting). `devcon update root\IddSampleDriver` is often more reliable
than reinstalling the device from scratch.

Verify after installation:

```powershell
Add-Type -AssemblyName System.Windows.Forms
[System.Windows.Forms.Screen]::AllScreens |
  ForEach-Object { "$($_.DeviceName) $($_.Bounds.Width)x$($_.Bounds.Height)" }
curl.exe -sk https://127.0.0.1:9900/health
```

Expected: an extra display appears (for example `\\.\DISPLAY98 1280x720`) and
`/health` returns JSON with `"ok":true`, `"listenerActive":true`,
`"swapChain":1`, and encoder state consistent with connected clients.

## End-to-end verification

### PWA routes

```powershell
foreach ($u in '/', '/manifest.webmanifest', '/sw.js', '/icon-192.png', '/icon-512.png', '/icon-maskable-512.png', '/apple-touch-icon.png') {
  $code = curl.exe -sk -o NUL -w '%{http_code} %{content_type} %{size_download}' "https://127.0.0.1:9900$u"
  "$u -> $code"
}
```

All of these routes should return 200.

### Fixed encoder target resolution

Drivers from this version accept optional `width` and `height` in the `config`
message. Run this from the repo root. It connects to localhost (trusted, no
token), requests 1280x720, checks `/health`, then restores 50 % scaling
(960x540 from a 1920x1080 source).

```powershell
$f = Join-Path $env:TEMP 'hs_ws_test.mjs'
@'
const ws = new WebSocket("wss://127.0.0.1:9900/ws");
let phase = 0;
const timer = setTimeout(() => process.exit(1), 8000);
ws.addEventListener("open", () => {
  ws.send(JSON.stringify({ type: "config", fps: 60, bitrateKbps: 20000, scale: 1, width: 1280, height: 720 }));
});
ws.addEventListener("message", async (ev) => {
  if (typeof ev.data !== "string") return;
  const m = JSON.parse(ev.data);
  if (m.type !== "hello") return;
  console.log(`hello ${m.width}x${m.height}`);
  if (phase === 0 && m.width === 1280 && m.height === 720) {
    phase = 1;
    await new Promise(r => setTimeout(r, 500));
    const h = await (await fetch("https://127.0.0.1:9900/health")).json();
    console.log(`health fixed ${h.width}x${h.height} active=${h.encoderActive}`);
    ws.send(JSON.stringify({ type: "config", fps: 60, bitrateKbps: 20000, scale: 0.5, width: 0, height: 0 }));
  } else if (phase === 1 && m.width === 960 && m.height === 540) {
    clearTimeout(timer);
    ws.close();
    setImmediate(() => process.exit(0));
  }
});
'@ | Set-Content -Path $f -Encoding UTF8
$env:NODE_TLS_REJECT_UNAUTHORIZED = '0'
node $f
Remove-Item $f
```

Expected: `hello 1280x720`, `health fixed 1280x720 active=true`, then
`hello 960x540`.

Note: the driver currently applies the most recent client config to the shared
encoder. Testing with an extra client briefly changes the stream for existing
clients; restore the previous setting when done.

### Logs

Driver logs are written under `C:\IddSampleDriver\logs\` and exposed at
`/log?lines=N` (maximum 2000 lines). Useful markers:

- `first buffer acquired WxH`
- `EnsureEncoder: vendor=1 target=WxH@...`
- `encoder start WxH@...`
- `swapchain assigned` / `swapchain unassigned`
- `tls: Handshake ok` / `Handshake fehlgeschlagen`
- `SubmitInput failed=...`

## Troubleshooting

| Symptom | Likely cause | Action |
|---------|--------------|--------|
| `/health` returns `listenerActive:false` or connection refused | Driver not loaded, WUDFHost crashed, or port conflict | Check Device Manager / WUDFHost error, `option.txt` path, logs; verify firewall and port |
| Extra monitor does not appear | Driver instance missing or mode-list change broke startup | Check `Get-PnpDevice`, use `install-dev.ps1 -Install` / `devcon update`; revert recent `Driver.cpp` mode changes |
| Driver device shows Code 43 | WUDFHost runtime error, often TLS/certificate setup | Read `C:\IddSampleDriver\logs\`, verify cert files and ACLs, check recent driver changes |
| Encoder not active with client connected | AMF runtime missing, GPU mismatch, encoder init failed, no frames | Check `amfrt64.dll`, GPU vendor on render adapter, `/log` for `AMFInit` and `EnsureEncoder` errors |
| `SubmitInput failed=0x00000012` | AMF input queue rejected a surface during shutdown/reconfigure | Usually transient during teardown; if persistent, check encoder lifecycle |
| Browser says WebCodecs unavailable or `VideoDecoder` undefined | Not a secure context (plain HTTP on LAN) | Use HTTPS with trusted CA or localhost only |
| Browser certificate warning / TLS failure | CA not installed on client, IP not in SANs, cert expired/regenerated | Install `/ca.crt` on client, regenerate certs after IP change |
| PWA routes return 404 | Installed DLL lacks the PWA routes or install did not copy `web\` | Rebuild and reinstall; confirm `C:\IddSampleDriver\web\` exists and DLL is fresh |
| Build fails with MSB8020 / MSB8036 | Missing WDK toolset or incomplete Windows SDK | Install WDK and matching SDK; rerun build script |
| Changes do not appear after rebuild | Stale timestamps skipped compilation | Touch changed `.cpp` files or clean build; check DLL timestamp/size |
| Static stream gives no new frames | Windows only delivers frame callbacks on desktop changes | Expected; keep last converted frame and force IDR on client connect; client receives cached frame |
| Stream resolution does not match selected fixed size | Old installed driver or Windows display scaling confusion | Reinstall latest driver, check `/health` `width`/`height`; remember Windows may scale desktop mode separately from active signal mode |
| `taskkill` would kill unrelated Node processes | Multiple dev servers/agents on the same machine | Find PID with `Get-NetTCPConnection -LocalPort 9901` and stop only that PID |

## Protocol and stream behavior checklist

- Protocol version 1 is documented in `docs/protocol.md`.
- `hello` is sent after WebSocket upgrade and re-broadcast on effective stream
  changes. `width`/`height` reflect the real encoded target; `codec` is derived
  from the actual SPS when available.
- Client `config` message fields: `fps`, `bitrateKbps`, `scale`, and optional
  `width`/`height`. `width > 0 && height > 0` selects a fixed encoder target and
  overrides `scale`; `0/0` selects percentage scaling. Missing `width`/`height`
  preserve an active fixed target.
- SPS/PPS must be present in-band in every IDR. The encoder output is Annex-B.
- Backpressure is time-based (roughly 200-300 ms of stream data), never an 8 MB
  buffer. On drop, set the client to `awaitingKey`; recovery happens at the next
  keyframe/IDR. The dev server cannot force ffmpeg IDR, so dev-server clients
  wait for the next GOP keyframe.
- No client means no encoder. Do not start encoding just because the driver is
  loaded; only the listen socket stays open.

## Handoff checklist

1. Build succeeded with 0 errors and the DLL timestamp is new.
2. Installer ran as administrator; test signing/reboot handled by the user.
3. Virtual monitor is visible in Windows display settings.
4. `/health` reports `ok`, `listenerActive`, `swapChain: 1`.
5. `/` returns 200 and the browser decodes frames.
6. PWA routes return 200.
7. A fixed target request changes `/health` `width`/`height` to the exact even
   requested dimensions and then can be switched back to percentage scaling.
8. No secrets, certificates, logs, or build artifacts are staged for commit.
