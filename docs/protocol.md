# httpscreen protocol v1

Transport: HTTPS/WSS (TLS 1.2/1.3) on `https://<host>:9900/` and
`wss://<host>:9900/ws`. HTTP/1.1 and RFC 6455 WebSocket, binary video frames.

TLS is required for LAN clients because WebCodecs (`VideoDecoder`) is only
available in a secure context. The local CA and server certificate are created
by `scripts/make-cert.mjs` (output in `config/certs/`).

## HTTP endpoints

| Method / path | Response |
|---------------|----------|
| `GET /` | Web client (`web/index.html`) |
| `GET /health` | Status JSON, see below |
| `GET /status` | Alias for `/health` |
| `GET /debug` | Diagnostic JSON (threads, clients, encoder, stream state; no secrets) |
| `GET /log?lines=N` | Tail of the driver log, loopback only, max 2000 lines |
| `GET /ca.crt` | Local CA certificate (`application/x-x509-ca-cert`), only with TLS enabled |
| `GET /manifest.webmanifest` | PWA manifest |
| `GET /sw.js` | Service worker |
| `GET /icon-192.png`, `/icon-512.png`, `/icon-maskable-512.png`, `/apple-touch-icon.png` | PWA icons |

Example `/health`:

```json
{
  "ok": true,
  "clients": 2,
  "tls": true,
  "tlsConfigured": true,
  "swapChain": 1,
  "listenerActive": true,
  "encoderActive": true,
  "width": 1920,
  "height": 1080,
  "fps": 60,
  "framesSent": 648,
  "framesDropped": 1
}
```

`width` and `height` are the actual encoder input dimensions after fixed-target
or percentage scaling.

## Authentication and limits

- `/health`, `/debug`, and the public PWA assets are reachable without a token.
- Non-trusted source networks must provide the token configured in
  `[stream] token` either as `/ws?token=<TOKEN>` or the
  `X-Httpscreen-Token` request header. The comparison is constant-time.
- The development installer treats loopback and configured LAN/VPN prefixes as
  trusted sources; review `IsTrustedSourceIp` in `StreamServer.cpp` before
  exposing the server beyond a trusted LAN.
- WebSocket connections validate `Origin`, require an upgrade request, cap
  clients (currently 4), cap header size, cap individual WebSocket frames
  (16 MiB), and close on invalid opcodes or unsupported fragmentation.

## WebSocket endpoint

`/ws` (optionally `?token=...`). Messages are JSON text control messages and
binary H.264 frame messages.

### Server to client: `hello` (text)

Sent immediately after the WebSocket upgrade and re-broadcast to all clients
on every effective stream configuration change.

```json
{
  "type": "hello",
  "width": 1920,
  "height": 1080,
  "fps": 60,
  "codec": "avc1.640032",
  "format": "annexb",
  "bitrateKbps": 20000,
  "keyframeIntervalMs": 2000,
  "maxFps": 60,
  "maxBitrateKbps": 50000,
  "scale": 1,
  "source": "driver"
}
```

- `width` / `height`: actual encoded resolution, including fixed-target or
  percentage scaling, rounded to even numbers.
- `fps` / `bitrateKbps`: effective stream values (maximum across connected
  clients, limited by config).
- `maxFps` / `maxBitrateKbps`: limits from the config.
- `codec`: derived from the actual SPS, not hardcoded. Format is `avc1.` followed
  by `profile_idc`, constraint flags, and `level_idc` as hex. The driver uses
  High Profile Level 5.0 (`avc1.640032`), which covers modes up to 1920x1200@60.
- `scale`: `1` for fixed-target or native scaling, otherwise the percentage
  factor (`0.75`, `0.5`).
- `source`: `"driver"` or `"devserver"`.

### Server to client: `stats` (text, once per second)

```json
{ "type": "stats", "fps": 59, "kbps": 18340 }
```

### Server to client: video frame (binary)

| Byte | Meaning |
|------|---------|
| 0 | Flags: bit 0 set = keyframe (IDR), clear = delta frame |
| 1-3 | Reserved, zero |
| 4... | H.264 Access Unit in Annex-B format (`00 00 00 01 ...`) |

Rules:

- The first frame sent to a client is always a keyframe. The server may wait
  for or force an IDR if needed.
- One binary WebSocket message equals exactly one Access Unit (one frame).
- SPS and PPS are in-band: every IDR includes SPS and PPS in the bitstream.
  The browser decoder is configured with `format: "annexb"` and no separate
  `description`.
- Backpressure is time-based, not size-based. If a client's socket backlog
  exceeds roughly 200-300 ms of stream data (about 2-3 frames at 20 Mbit/s),
  frames are dropped, never buffered for later. `TCP_NODELAY` is enabled on
  client sockets.
- Dropping a frame sets the client to `awaitingKey` and requests an IDR,
  rate-limited to at most once per second. The driver can force an IDR through
  AMF (`ForceIdr`); the Node dev server cannot force ffmpeg IDR generation and
  therefore lets the client wait for the next GOP keyframe.
- The browser decodes with `VideoDecoder` and draws each `VideoFrame` to a
  canvas with `drawImage`.

### Client to server: keyframe request

```json
{ "type": "keyframe" }
```

Requests an IDR, for example after a tab switch. Rate-limited to at most once
per second together with drop recovery. RFC 6455 Ping is answered with Pong.

### Client to server: stream configuration

```json
{ "type": "config", "fps": 30, "bitrateKbps": 5000, "scale": 0.75, "width": 0, "height": 0 }
```

Fixed encoder target instead of percentage scaling:

```json
{ "type": "config", "fps": 60, "bitrateKbps": 20000, "scale": 1, "width": 1280, "height": 720 }
```

- Fields are optional/partial; missing fields keep their previous values.
- The web client sends this on WebSocket open (from `localStorage`) and on every
  settings-panel change.
- `fps` is clamped to {30, 60}; `scale` to the nearest of {1, 0.75, 0.5};
  `bitrateKbps` is clamped to [1000, `maxBitrateKbps`] (default maximum
  50000 kbit/s = 50 Mbit/s; the frontend offers 1/5/10/20/50 Mbit/s).
- Fixed target: `width` and `height` greater than zero (for example 1280x720,
  854x480, 640x360, 1920x1080, 1920x1200) sets the encoder input to exactly
  that size and overrides `scale`. Values are rounded to even numbers and
  clamped server-side (minimum 160 px, maximum 3840x2160).
  `width: 0, height: 0` explicitly selects percentage scaling via `scale`.
  If both fields are omitted, an active fixed target is preserved.
- Scaling to the fixed or percentage target happens in the D3D11 VideoProcessor
  on the GPU before the encoder receives the NV12 frame.

### Configuration semantics

- Each client has a desired configuration.
- The effective stream is the maximum across all connected clients, bounded by
  the config values (`fps`, `bitrate_kbps`, `max_bitrate_kbps`); with no clients
  the stream falls back to config defaults. For fixed targets the effective
  target is the largest requested area.
- When the effective configuration changes, the encoder/source is reconfigured
  or restarted, all clients are marked `awaitingKey` (next frame is a keyframe),
  and a fresh `hello` is broadcast to all clients.
- A client whose decoder configuration (`codec`, `width`, `height`) changes
  recreates its decoder and waits for the next keyframe.
- On-demand: with no connected clients there is no encoding; only the listening
  socket remains open.

## Reconnect

Clients reconnect with exponential backoff from 0.5 s up to 5 s. After a new
`hello` the client recreates the decoder if necessary and resumes decoding from
the next keyframe. The server keeps the last converted frame so a newly
connected client on a static desktop can receive an IDR immediately.

## Compatibility

- Chrome/Edge 94+ and Firefox 130+ with WebCodecs H.264 Annex-B support.
- A later fallback could use MSE with fMP4 for older browsers, but it is not
  implemented.
