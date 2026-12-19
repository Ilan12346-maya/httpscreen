#!/usr/bin/env node
/*
 * httpscreen dev server
 * ---------------------------------------------------------------------------
 * - serviert web/index.html auf https://<bind>:<port> (bzw. http, s. [tls])
 * - streamt ein ffmpeg-Testbild als H.264/Annex-B über wss://<bind>:<port>/ws
 * - spricht exakt das Protokoll aus docs/protocol.md
 * - /status + /health: JSON-Status im Feldshape des Treiber-StreamServers
 *   (claude3 §2.2), Backpressure zeitbasiert ~250 ms (CLAUDE.md §5.3):
 *   Überlauf ⇒ Frame droppen, Client auf awaitingKey, nächstes GOP-Keyframe
 * - Settings vom Client ({"type":"config","fps","bitrateKbps","scale"}) werden
 *   pro Client gemerkt; der Stream läuft mit dem Maximum aller Clients
 *   (beschränkt durch die Config-Werte = Obergrenzen).
 *
 * Damit ist der komplette Stack (TLS, Protokoll, WebCodecs-Client, Settings)
 * ohne Treiber testbar. Später ersetzt der Treiber die Frame-Quelle + Sockets.
 */
import http from "node:http";
import https from "node:https";
import { createHash } from "node:crypto";
import { spawn, spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const CONFIG_DIR = path.join(ROOT, "config");
const WEB = path.join(ROOT, "web");
const WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
const AUD = Buffer.from([0x00, 0x00, 0x00, 0x01, 0x09]);
const SC = Buffer.from([0x00, 0x00, 0x01]);

/* ----------------------------- config ---------------------------------- */

function readIni(file) {
  const out = {};
  let sec = out;
  for (const raw of fs.readFileSync(file, "utf8").split(/\r?\n/)) {
    const line = raw.trim();
    if (!line || line.startsWith(";") || line.startsWith("#")) continue;
    if (line.startsWith("[")) {
      sec = out[line.slice(1, -1).trim()] ??= {};
      continue;
    }
    const i = line.indexOf("=");
    if (i > 0) sec[line.slice(0, i).trim()] = line.slice(i + 1).trim();
  }
  return out;
}

const ini = readIni(path.join(CONFIG_DIR, "httpscreen.ini"));
const S = ini.stream || {};
const D = ini.dev || {};
const TLS = ini.tls || {};

const BIND = S.bind || "0.0.0.0";
const PORT = Number(process.env.HTSCREEN_PORT || S.port || 9900);
const MAX_FPS = Number(S.fps || 60);
const BITRATE_DEFAULT_KBPS = Number(S.bitrate_kbps || 20000);
const MAX_BITRATE_KBPS = Number(S.max_bitrate_kbps || 50000);
const KEYFRAME_MS = Number(S.keyframe_interval_ms || 2000);
const TOKEN = S.token || "";
const BASE_WIDTH = Number(D.width || 1920);
const BASE_HEIGHT = Number(D.height || 1080);
const TLS_ENABLED = String(TLS.enabled ?? "0") === "1" && process.env.HTSCREEN_TLS !== "0";

const CERT_DIR = path.join(CONFIG_DIR, "certs");
const CERT_PATH = path.resolve(CONFIG_DIR, TLS.cert || "certs/server.crt");
const KEY_PATH = path.resolve(CONFIG_DIR, TLS.key || "certs/server.key");
const CA_PATH = path.resolve(CONFIG_DIR, TLS.ca || "certs/ca.crt");

let tlsOptions = null;
if (TLS_ENABLED) {
  if (!fs.existsSync(CERT_PATH) || !fs.existsSync(KEY_PATH)) {
    console.log("[tls] Zertifikate fehlen - erzeuge sie mit scripts/make-cert.mjs ...");
    const r = spawnSync(process.execPath, [path.join(ROOT, "scripts", "make-cert.mjs")], { stdio: "inherit" });
    if (r.status !== 0) {
      console.error("[tls] make-cert.mjs fehlgeschlagen");
      process.exit(1);
    }
  }
  tlsOptions = { key: fs.readFileSync(KEY_PATH), cert: fs.readFileSync(CERT_PATH) };
  if (fs.existsSync(CA_PATH)) tlsOptions.ca = fs.readFileSync(CA_PATH);
}

// High Profile, Level 5.0 (wie der Treiber) → deckt bis 1920x1200 ab
const CODEC = "avc1.640032";

/* --------------------------- stream config ----------------------------- */

let WIDTH = BASE_WIDTH;
let HEIGHT = BASE_HEIGHT;
let FPS = MAX_FPS;
let BITRATE_KBPS = BITRATE_DEFAULT_KBPS;
let active = { fps: FPS, bitrateKbps: BITRATE_KBPS, scale: 1 };

const even = (n) => Math.max(2, Math.round(n / 2) * 2);

/* --------------------------- ws helpers -------------------------------- */

function wsFrame(opcode, payload) {
  const len = payload.length;
  let head;
  if (len < 126) {
    head = Buffer.alloc(2);
    head[1] = len;
  } else if (len < 65536) {
    head = Buffer.alloc(4);
    head[1] = 126;
    head.writeUInt16BE(len, 2);
  } else {
    head = Buffer.alloc(10);
    head[1] = 127;
    head.writeBigUInt64BE(BigInt(len), 2);
  }
  head[0] = 0x80 | opcode;
  return Buffer.concat([head, payload]);
}

const text = (s) => wsFrame(0x1, Buffer.from(s, "utf8"));
const binary = (b) => wsFrame(0x2, b);

const clients = new Set();
let framesTotal = 0;    // Frames von der Quelle (→ /health "frames")
let bytesTotal = 0;     // Bytes von der Quelle (→ stats kbps)
let framesSent = 0;     // an Clients gesendete Frames (→ /status, wie Treiber: pro Client gezählt)
let framesDropped = 0;  // wegen Backpressure gedroppte Frames (→ /status)

/* Backpressure (CLAUDE.md §5.3, docs/protocol.md): zeitbasiert statt 8 MB.
 * Schwelle = ~250 ms Stream-Daten bei aktueller Bitrate
 * (20 Mbit/s → ~625 KB; die alten 8 MB ≈ 3 s Latenz).
 */
const BACKPRESSURE_MS = 250;
const backpressureBytes = () =>
  Math.ceil(((BITRATE_KBPS * 1000) / 8) * (BACKPRESSURE_MS / 1000));

/* Steuer-/Textnachrichten (hello, stats): klein, werden nie gedropt. */
function send(c, buf) {
  const s = c.sock;
  if (s.destroyed || s.writableEnded) return;
  s.write(buf);
}

/* Stream-Frame (binär): Socket-Backlog über Schwelle ⇒ Frame droppen.
 * Drop ⇒ Decoder-Kette unbrauchbar: Client geht auf awaitingKey und bekommt
 * das nächste GOP-Keyframe. Ein IDR on-demand kann der Devserver nicht
 * erzwingen (ffmpeg liefert feste GOPs; der Treiber erzwingt es mit AMF
 * ForceIdr). Die IDR-Anforderung ist hier trotzdem rate-limited (max. 1×/s),
 * damit das Verhalten dem Treiber-StreamServer entspricht.
 */
function sendStreamFrame(c, buf) {
  const s = c.sock;
  if (s.destroyed || s.writableEnded) return;
  if (s.writableLength > backpressureBytes()) {
    c.awaitingKey = true;
    framesDropped++;
    const now = Date.now();
    if (!c.lastIdrReq || now - c.lastIdrReq >= 1000) {
      c.lastIdrReq = now;
      console.warn(`[bp] Backlog > ${Math.round(backpressureBytes() / 1024)} KB → Frame gedroppt, Client wartet auf nächstes Keyframe`);
    }
    return;
  }
  framesSent++;
  s.write(buf);
}

function broadcast(buf) {
  for (const c of clients) send(c, buf);
}

function helloMessage() {
  return JSON.stringify({
    type: "hello",
    width: WIDTH,
    height: HEIGHT,
    fps: FPS,
    codec: CODEC,
    format: "annexb",
    bitrateKbps: BITRATE_KBPS,
    keyframeIntervalMs: KEYFRAME_MS,
    maxFps: MAX_FPS,
    maxBitrateKbps: MAX_BITRATE_KBPS,
    scale: active.scale,
    source: "devserver",
  });
}

/* ----------------------- per-client settings ---------------------------- */

function clampDesired(raw, base) {
  const fpsReq = Number(raw.fps ?? base.fps);
  const fps = fpsReq >= 60 && MAX_FPS >= 60 ? 60 : 30;

  let bitrate = Number(raw.bitrateKbps ?? base.bitrateKbps);
  if (!Number.isFinite(bitrate)) bitrate = base.bitrateKbps;
  bitrate = Math.max(1000, Math.min(MAX_BITRATE_KBPS, Math.round(bitrate)));

  // width/height > 0 = feste Zielaufloesung (Encoder-Input), 0/0 = Prozent-Scale.
  const hasSize = raw.width !== undefined || raw.height !== undefined;
  const widthReq = Math.round(Number(raw.width ?? 0) || 0);
  const heightReq = Math.round(Number(raw.height ?? 0) || 0);
  const fixed = widthReq > 0 && heightReq > 0;
  let width = 0, height = 0, scale = 1;
  if (hasSize && fixed) {
    const clampEven = (v, lo, hi) => even(Math.max(lo, Math.min(hi, v)));
    width = clampEven(widthReq, 160, 3840);
    height = clampEven(heightReq, 160, 2160);
  } else if (!hasSize && base.width > 0 && base.height > 0 && raw.scale === undefined) {
    // Partielle Config ohne Groessenangabe: feste Aufloesung behalten.
    width = base.width;
    height = base.height;
  } else {
    const scaleReq = Number(raw.scale ?? base.scale ?? 1);
    scale = [1, 0.75, 0.5].reduce(
      (best, v) => (Math.abs(v - scaleReq) < Math.abs(best - scaleReq) ? v : best),
      1
    );
  }

  return { fps, bitrateKbps: bitrate, scale, width, height };
}

function targetOf(d) {
  if (d.width > 0 && d.height > 0) return { w: d.width, h: d.height, scale: 1 };
  return { w: even(BASE_WIDTH * d.scale), h: even(BASE_HEIGHT * d.scale), scale: d.scale };
}

function handleClientMessage(c, m) {
  if (!m || typeof m !== "object") return;
  if (m.type === "config") {
    const base = c.desired || { fps: MAX_FPS, bitrateKbps: BITRATE_DEFAULT_KBPS, scale: 1, width: 0, height: 0 };
    c.desired = clampDesired(m, base);
    const tgt = c.desired.width
      ? `${c.desired.width}x${c.desired.height} (fest)`
      : `${even(BASE_WIDTH * c.desired.scale)}x${even(BASE_HEIGHT * c.desired.scale)} (scale ${c.desired.scale})`;
    console.log(`[cfg] Client-Wunsch: ${c.desired.fps} fps, ${c.desired.bitrateKbps} kbit/s, Ziel ${tgt}`);
    applyEffective();
  }
  // "keyframe" wird bei der Dev-Quelle ignoriert (ffmpeg liefert feste GOPs)
}

/*
 * Effektiver Stream = Maximum über alle verbundenen Clients, ohne Clients = Config-Defaults.
 * On-Demand: Ohne Clients läuft kein ffmpeg/Encoding – nur der Listen-Socket ist offen.
 */
let sourceKickTimer = null;
let kickScheduled = false;

function resetToDefaults() {
  FPS = MAX_FPS;
  BITRATE_KBPS = BITRATE_DEFAULT_KBPS;
  WIDTH = BASE_WIDTH;
  HEIGHT = BASE_HEIGHT;
  active = { fps: FPS, bitrateKbps: BITRATE_KBPS, scale: 1 };
}

function applyEffective() {
  clearTimeout(sourceKickTimer);
  sourceKickTimer = null;
  kickScheduled = false;

  if (clients.size === 0) {
    // Kein Client → kein Encoder/Encoding, keine GPU-/CPU-Last. Nur der Port bleibt belegt.
    stopSource();
    resetToDefaults();
    return;
  }

  const list = [...clients].map((c) => c.desired).filter(Boolean);
  const maxOf = (key) => (list.length ? Math.max(...list.map((d) => d[key])) : null);

  const fps = Math.min(MAX_FPS, maxOf("fps") ?? MAX_FPS);
  const bitrate = Math.min(MAX_BITRATE_KBPS, maxOf("bitrateKbps") ?? BITRATE_DEFAULT_KBPS);
  // Zielgroesse = Maximum ueber alle Clients (Flaeche); feste Aufloesung oder BASE*scale.
  let target = { w: even(BASE_WIDTH), h: even(BASE_HEIGHT), scale: 1 };
  if (list.length) {
    target = list.map(targetOf).reduce((best, t) => (t.w * t.h > best.w * best.h ? t : best));
  }
  const scale = target.scale;
  const w = even(target.w);
  const h = even(target.h);

  const changed = fps !== FPS || bitrate !== BITRATE_KBPS || w !== WIDTH || h !== HEIGHT;
  if (!changed && ffmpeg) return; // läuft schon mit genau diesen Werten

  if (changed) {
    FPS = fps;
    BITRATE_KBPS = bitrate;
    WIDTH = w;
    HEIGHT = h;
    active = { fps, bitrateKbps: bitrate, scale };
    console.log(`[cfg] Stream → ${WIDTH}x${HEIGHT} @ ${FPS} fps, ${BITRATE_KBPS} kbit/s`);
    for (const c of clients) c.awaitingKey = true;
    broadcast(text(helloMessage()));
  }
  startSource();
}

/* Erster Client: kurz (150 ms) auf dessen config-Nachricht warten, statt doppelt zu starten. */
function scheduleEffective() {
  if (kickScheduled) return;
  kickScheduled = true;
  sourceKickTimer = setTimeout(applyEffective, 150);
}

/* ----------------------- H.264 stream splitting ------------------------ */

function isKeyframe(au) {
  let i = 0;
  for (;;) {
    i = au.indexOf(SC, i);
    if (i < 0) return false;
    const nal = au[i + 3] & 0x1f;
    if (nal === 5) return true;
    i += 3;
  }
}

let pending = Buffer.alloc(0);

function onSourceData(chunk) {
  pending = pending.length ? Buffer.concat([pending, chunk]) : chunk;

  for (;;) {
    const first = pending.indexOf(AUD);
    if (first < 0) {
      if (pending.length > 1 << 20) pending = pending.subarray(pending.length - 4);
      return;
    }
    if (first > 0) pending = pending.subarray(first);

    const next = pending.indexOf(AUD, AUD.length);
    if (next < 0) return;

    const au = pending.subarray(0, next);
    pending = pending.subarray(next);

    const key = isKeyframe(au);
    const packet = Buffer.concat([Buffer.from([key ? 1 : 0, 0, 0, 0]), au]);

    framesTotal++;
    bytesTotal += au.length;

    for (const c of clients) {
      if (c.awaitingKey) {
        if (!key) continue;
        c.awaitingKey = false;
      }
      sendStreamFrame(c, binary(packet));
    }
  }
}

/* --------------------------- ffmpeg source ----------------------------- */

let ffmpeg = null;
let encoderActive = false; // ffmpeg-Prozess läuft (→ /status.encoderActive)
let sourceRestartTimer = null;

function localIPv4() {
  const nets = os.networkInterfaces();
  for (const name of Object.keys(nets)) {
    for (const n of nets[name] || []) {
      if (n.family === "IPv4" && !n.internal) return n.address;
    }
  }
  return "127.0.0.1";
}

/* Testbild: animierter Gradient + Uhr (ms) + Host/Stream-Infos */
function testcardFilter() {
  const FONT = "C\\:/Windows/Fonts/arial.ttf";
  const FONTB = "C\\:/Windows/Fonts/arialbd.ttf";
  const host = `${os.hostname()} | ${localIPv4()}\\:${PORT}`;
  const res = `${WIDTH}x${HEIGHT} | ${FPS} fps | H.264 High 5.0 | ${Math.round(BITRATE_KBPS / 1000)} Mbit/s`;
  const scale = (sz) => Math.max(12, Math.round(sz * (HEIGHT / BASE_HEIGHT)));

  return [
    `drawtext=fontfile='${FONTB}':text='httpscreen':fontsize=${scale(160)}:fontcolor=0xE8ECF1:x=(w-text_w)/2:y=${Math.round(110 * HEIGHT / BASE_HEIGHT)}`,
    `drawtext=fontfile='${FONT}':text='${host}':fontsize=${scale(46)}:fontcolor=0x8B95A1:x=(w-text_w)/2:y=${Math.round(310 * HEIGHT / BASE_HEIGHT)}`,
    `drawtext=fontfile='${FONTB}':text='%{localtime\\:%H\\\\\\:%M\\\\\\:%S}':fontsize=${scale(250)}:fontcolor=0xF2F5F8:x=(w-text_w)/2:y=(h-text_h)/2-${Math.round(40 * HEIGHT / BASE_HEIGHT)}:box=1:boxcolor=black@0.30:boxborderw=${Math.round(40 * HEIGHT / BASE_HEIGHT)}`,
    `drawtext=fontfile='${FONT}':text='%{pts\\:hms}':fontsize=${scale(56)}:fontcolor=0x4CC2FF:x=(w-text_w)/2:y=h/2+${Math.round(250 * HEIGHT / BASE_HEIGHT)}`,
    `drawtext=fontfile='${FONT}':text='${res}':fontsize=${scale(38)}:fontcolor=0x8B95A1:x=(w-text_w)/2:y=h-${Math.round(150 * HEIGHT / BASE_HEIGHT)}`,
  ].join(",");
}

function stopSource() {
  clearTimeout(sourceRestartTimer);
  sourceRestartTimer = null;
  const p = ffmpeg;
  ffmpeg = null;
  encoderActive = false;
  if (p) {
    try { p.kill(); } catch (_) { /* schon weg */ }
  }
  pending = Buffer.alloc(0);
}

function startSource() {
  stopSource();

  const gop = Math.max(1, Math.round((FPS * KEYFRAME_MS) / 1000));
  const args = [
    "-hide_banner", "-loglevel", "error",
    "-re",
    "-f", "lavfi", "-i",
    `gradients=s=${WIDTH}x${HEIGHT}:r=${FPS}:speed=0.02:nb_colors=4:c0=0x0B0D10:c1=0x18242F:c2=0x101B26:c3=0x0E141C`,
    "-vf", testcardFilter(),
    "-pix_fmt", "yuv420p",
    "-c:v", "libx264",
    "-preset", "veryfast",
    "-tune", "zerolatency",
    "-profile:v", "high",
    "-level", "5.0",
    "-g", String(gop),
    "-bf", "0",
    "-b:v", `${BITRATE_KBPS}k`,
    "-x264-params", "aud=1",
    "-f", "h264", "pipe:1",
  ];

  console.log(`[src] ffmpeg ${WIDTH}x${HEIGHT}@${FPS} ${BITRATE_KBPS} kbit/s ...`);
  const p = spawn("ffmpeg", args, { stdio: ["ignore", "pipe", "inherit"] });
  ffmpeg = p;
  encoderActive = true;
  p.stdout.on("data", (d) => {
    if (ffmpeg === p) onSourceData(d);
  });

  const retry = (why) => {
    if (ffmpeg !== p) return; // bewusst gestoppt / ersetzt
    console.warn(`[src] ffmpeg ${why}, Neustart in 1 s ...`);
    sourceRestartTimer = setTimeout(startSource, 1000);
  };
  p.on("exit", (code) => retry(`beendet (${code})`));
  p.on("error", (e) => retry(`Fehler (${e.message})`));
}

/* ------------------------------- http ---------------------------------- */

/* /status – gleiche Feldshape wie der Treiber-StreamServer (GetStatusImpl),
 * claude3 §2.2: Server-Info schreibgeschützt aus dem Browser.
 * Im Dev-Server: clients = WS-Clients, encoderActive = ffmpeg läuft,
 * width/height/fps = aktueller Stream, framesSent/framesDropped = gezählte
 * Frames (pro Client, wie der Treiber). Token nötig, wenn in der Config gesetzt.
 */
function statusJson() {
  return JSON.stringify({
    ok: true,
    clients: clients.size,
    tls: TLS_ENABLED,
    listenerActive: server.listening,
    encoderActive,
    width: WIDTH,
    height: HEIGHT,
    fps: FPS,
    framesSent,
    framesDropped,
  });
}

function handleRequest(req, res) {
  const url = new URL(req.url, "http://localhost");

  if (url.pathname === "/status") {
    if (TOKEN) {
      const qToken = url.searchParams.get("token");
      const hToken = req.headers["x-httpscreen-token"];
      if (qToken !== TOKEN && hToken !== TOKEN) {
        res.writeHead(401, { "content-type": "text/plain; charset=utf-8" });
        res.end("unauthorized");
        return;
      }
    }
    res.writeHead(200, { "content-type": "application/json", "cache-control": "no-store" });
    res.end(statusJson());
    return;
  }

  if (url.pathname === "/health") {
    res.writeHead(200, { "content-type": "application/json" });
    res.end(JSON.stringify({ ok: true, clients: clients.size, frames: framesTotal, tls: TLS_ENABLED }));
    return;
  }

  // CA-Zertifikat zum Installieren aufs Tablet/Handy
  if (url.pathname === "/ca.crt" && TLS_ENABLED) {
    fs.readFile(CA_PATH, (err, data) => {
      if (err) {
        res.writeHead(404);
        res.end("ca.crt fehlt");
        return;
      }
      res.writeHead(200, {
        "content-type": "application/x-x509-ca-cert",
        "content-disposition": 'attachment; filename="httpscreen-ca.crt"',
        "cache-control": "no-store",
      });
      res.end(data);
    });
    return;
  }

  // PWA-Assets (Whitelist, ohne Token – wie im Treiber)
  const PWA = {
    "/manifest.webmanifest": ["manifest.webmanifest", "application/manifest+json"],
    "/sw.js": ["sw.js", "text/javascript; charset=utf-8"],
    "/icon-192.png": ["icon-192.png", "image/png"],
    "/icon-512.png": ["icon-512.png", "image/png"],
    "/icon-maskable-512.png": ["icon-maskable-512.png", "image/png"],
    "/apple-touch-icon.png": ["apple-touch-icon.png", "image/png"],
  };
  if (Object.prototype.hasOwnProperty.call(PWA, url.pathname)) {
    const [file, mime] = PWA[url.pathname];
    fs.readFile(path.join(WEB, file), (err, data) => {
      if (err) { res.writeHead(404); res.end(); return; }
      res.writeHead(200, { "content-type": mime, "cache-control": "no-cache" });
      res.end(data);
    });
    return;
  }

  if (url.pathname === "/" || url.pathname === "/index.html") {
    fs.readFile(path.join(WEB, "index.html"), (err, data) => {
      if (err) {
        res.writeHead(500);
        res.end("web/index.html fehlt");
        return;
      }
      res.writeHead(200, { "content-type": "text/html; charset=utf-8", "cache-control": "no-store" });
      res.end(data);
    });
    return;
  }

  res.writeHead(404);
  res.end("not found");
}

const server = TLS_ENABLED ? https.createServer(tlsOptions, handleRequest) : http.createServer(handleRequest);

server.on("upgrade", (req, sock) => {
  const url = new URL(req.url, "http://localhost");

  if (url.pathname !== "/ws") { sock.destroy(); return; }
  if (TOKEN && url.searchParams.get("token") !== TOKEN) {
    sock.end("HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n");
    return;
  }

  const key = req.headers["sec-websocket-key"];
  if (!key) { sock.destroy(); return; }

  const accept = createHash("sha1").update(key + WS_GUID).digest("base64");
  sock.write(
    "HTTP/1.1 101 Switching Protocols\r\n" +
    "Upgrade: websocket\r\n" +
    "Connection: Upgrade\r\n" +
    `Sec-WebSocket-Accept: ${accept}\r\n\r\n`
  );
  sock.setNoDelay(true);

  const client = { sock, awaitingKey: true, rbuf: Buffer.alloc(0), desired: null };
  clients.add(client);
  console.log(`[ws] client verbunden (${clients.size})`);

  send(client, text(helloMessage()));
  scheduleEffective();

  sock.on("data", (d) => parseClientFrames(client, d));
  const drop = () => {
    if (!clients.delete(client)) return;
    console.log(`[ws] client weg (${clients.size})`);
    applyEffective();
  };
  sock.on("close", drop);
  sock.on("error", drop);
});

function parseClientFrames(c, chunk) {
  c.rbuf = Buffer.concat([c.rbuf, chunk]);

  for (;;) {
    const b = c.rbuf;
    if (b.length < 2) return;

    const opcode = b[0] & 0x0f;
    const masked = (b[1] & 0x80) !== 0;
    let len = b[1] & 0x7f;
    let off = 2;

    if (len === 126) {
      if (b.length < 4) return;
      len = b.readUInt16BE(2);
      off = 4;
    } else if (len === 127) {
      if (b.length < 10) return;
      len = Number(b.readBigUInt64BE(2));
      off = 10;
    }

    const maskLen = masked ? 4 : 0;
    if (b.length < off + maskLen + len) return;

    let payload = b.subarray(off + maskLen, off + maskLen + len);
    if (masked) {
      const m = b.subarray(off, off + 4);
      payload = Buffer.from(payload);
      for (let i = 0; i < payload.length; i++) payload[i] ^= m[i & 3];
    }
    c.rbuf = b.subarray(off + maskLen + len);

    if (opcode === 0x8) {
      c.sock.end();
      clients.delete(c);
      applyEffective();
      return;
    }
    if (opcode === 0x9) c.sock.write(wsFrame(0x0a, payload));
    if (opcode === 0x1) {
      try { handleClientMessage(c, JSON.parse(payload.toString("utf8"))); } catch (_) { /* ignore */ }
    }
  }
}

/* ------------------------------- stats --------------------------------- */

let lastFrames = 0;
let lastBytes = 0;

setInterval(() => {
  const fps = framesTotal - lastFrames;
  const kbps = Math.round(((bytesTotal - lastBytes) * 8) / 1000);
  lastFrames = framesTotal;
  lastBytes = bytesTotal;

  if (clients.size > 0) {
    broadcast(text(JSON.stringify({ type: "stats", fps, kbps })));
  }
}, 1000);

/* ------------------------------- start --------------------------------- */

// On-Demand: kein ffmpeg beim Start – erst wenn ein Client verbunden ist.
console.log("[src] Encoder im Standby (kein Client verbunden)");

server.listen(PORT, BIND, () => {
  const scheme = TLS_ENABLED ? "https" : "http";
  const wsScheme = TLS_ENABLED ? "wss" : "ws";
  console.log(`httpscreen dev server → ${scheme}://${BIND}:${PORT}`);
  console.log(`  WS:    ${wsScheme}://${BIND}:${PORT}/ws`);
  if (TLS_ENABLED) console.log(`  CA:    ${scheme}://${BIND}:${PORT}/ca.crt  (aufs Tablet/Handy installieren)`);
  console.log(`  Test:  ${BASE_WIDTH}x${BASE_HEIGHT}@${MAX_FPS} (max), H.264 ${CODEC}, ${MAX_BITRATE_KBPS} kbit/s (max)`);
});

process.on("SIGINT", () => {
  stopSource();
  process.exit(0);
});
