// ws-framing-test.mjs — P0.2: RFC-6455-Framing-Test gegen den Treiber (Stage A).
//
// Aufruf:  node tools\ws-framing-test.mjs          (Default: ws://127.0.0.1:9900/ws)
//          $env:HT_PORT="9900"; node tools\ws-framing-test.mjs
// Exit-Code 0 = alle Checks gruen, 1 = mindestens einer rot.
//
// Abdeckung (siehe todo.md P0.2):
//   A) Server->Client mit einem ECHTEN WS-Client: hello (Text, ~205 B => 126-Pfad)
//      + Binary-Frames ([key,0,0,0] + Annex-B). Gibt es einen Frame > 65535 B,
//      ist zusaetzlich der 127-Pfad abgedeckt. P-Frames (~<64 KB) den 126-Pfad.
//      Ein Ping->Pong (C2) deckt den 1-Byte-Laengepfad (<126) ab.
//      Hinweis: Exakte Groessen 125/126/127/65535/65536 serverseitig zu erzwingen
//      gabe eine Debug-Echo-Funktion noetig — die dient CLAUDE.md §6 (minimale
//      Service-Flaeche: /, /health, /ca.crt, /ws) nicht und ist KEINE Protokoll-
//      änderung wert. Deshalb (vom todo erlaubt) auf die real vorkommenden
//      Groessen beschraenkt; Client->Server-Groessen stehen in B.
//   B) Client->Server: Text-Frames mit genau 125, 126, 127, 65535, 65536 Byte
//      (Payload 'A'… => kein '{' => Server ignoriert sie als Config). Der Server
//      darf die Verbindung nach keinem davon abreissen.
//   C) Raw-Socket-Negativtests:
//      C1) Laenge-Feld > kMaxWsFrame (16 MiB + 1) => Server muss sauber schliessen.
//      C2) Maskierter Ping "hi" => Pong 0x8A 0x02 "hi" (Empfang-Decoding +
//          Sende-Pfad fuer kleine Frames).
//      C3) Danach /health muss weiter ok:true liefern (Treiber/Monitor lebt).
//
// Client-Bibliothek: bevorzugt `ws` (npm i ws, node_modules ist gitignored);
// faellt auf Node's eingebauten WebSocket zurueck (beide sind vollstaendige
// RFC-6455-Implementierungen — der eingebaut hat den Little-Endian-Bug zuvor
// korrekt mit CLOSE 1006 abgelehnt).

import net from "node:net";
import crypto from "node:crypto";

const HOST = process.env.HT_HOST || "127.0.0.1";
const PORT = Number(process.env.HT_PORT || 9900);
const URL = `ws://${HOST}:${PORT}/ws`;

let WebSocketImpl = null;
let libName = "built-in";
try {
  const m = await import("ws");
  WebSocketImpl = m.default ?? m.WebSocket ?? m;
  libName = "ws";
} catch {
  WebSocketImpl = globalThis.WebSocket;
}
if (!WebSocketImpl) { console.error("KEINE WebSocket-Implementierung verfuegbar"); process.exit(1); }

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const results = [];
function check(name, ok, info = "") {
  results.push({ name, ok });
  console.log(`${ok ? "PASS" : "FAIL"}  ${name}${info ? "  — " + info : ""}`);
}

function waitOpen(ws, timeoutMs = 5000) {
  return new Promise((resolve, reject) => {
    if (ws.readyState === 1) return resolve();
    const t = setTimeout(() => reject(new Error("open-Timeout")), timeoutMs);
    ws.addEventListener("open", () => { clearTimeout(t); resolve(); }, { once: true });
    ws.addEventListener("error", () => { clearTimeout(t); reject(new Error("open-Fehler")); }, { once: true });
    ws.addEventListener("close", () => { clearTimeout(t); reject(new Error("closed vor open")); }, { once: true });
  });
}

// ---------------------------------------------------------------- Teil A
async function partA() {
  const ws = new WebSocketImpl(URL);
  ws.binaryType = "arraybuffer";
  const st = { text: 0, bin: 0, binBytes: 0, maxBin: 0, key: 0, badAnnexB: 0, hello: null, errored: "", closeCode: null };
  ws.onmessage = (ev) => {
    if (typeof ev.data === "string") {
      st.text++;
      if (!st.hello) { try { const m = JSON.parse(ev.data); if (m.type === "hello") st.hello = m; } catch { /* falsches JSON */ } }
      return;
    }
    const u = Buffer.from(ev.data);
    st.bin++; st.binBytes += u.length;
    if (u.length > st.maxBin) st.maxBin = u.length;
    if (u.length > 0 && u[0] === 1) st.key++;
    // Nach dem 4-Byte-App-Header [key,0,0,0] muss ein Annex-B-Startcode folgen.
    if (u.length >= 8) {
      const sc3 = u[4] === 0 && u[5] === 0 && u[6] === 1;
      const sc4 = u[4] === 0 && u[5] === 0 && u[6] === 0 && u[7] === 1;
      if (!sc3 && !sc4) st.badAnnexB++;
    }
  };
  ws.onerror = () => { st.errored = "error-Event"; };
  ws.onclose = (ev) => { st.closeCode = ev?.code ?? null; };

  await waitOpen(ws);
  await sleep(4000);   //-genug fuer hello + mind. 1 Frame (Heartbeat ~1 fps auch bei statischem Desktop)

  check("A1: WS-Verbindung bleibt offen (kein 1006/Protokollfehler)", !st.errored && st.closeCode === null,
    st.errored || st.closeCode !== null ? `errored=${st.errored} close=${st.closeCode}` : "");
  check("A2: hello-Text-Frame empfangen (126-Pfad, ~205 B)", !!st.hello,
    st.hello ? `${st.hello.width}x${st.hello.height} codec=${st.hello.codec}` : "kein hello");
  check("A3: >=1 Binary-Frame empfangen", st.bin >= 1, `bin=${st.bin} bytes=${st.binBytes}`);
  check("A4: alle Binary-Frames mit Annex-B-Startcode", st.badAnnexB === 0, `bad=${st.badAnnexB}`);
  const path127 = st.maxBin > 65535;
  console.log(`      Info: maxBin=${st.maxBin} B => 127-Pfad ${path127 ? "abgedeckt" : "NICHT abgedeckt (kein Frame > 64 KiB im Fenster)"}, keyframes=${st.key}`);

  try { ws.close(1000); } catch { /* egal */ }
  await sleep(150);
  try { ws.terminate?.(); } catch { /* egal */ }
}

// ---------------------------------------------------------------- Teil B
async function partB() {
  const ws = new WebSocketImpl(URL);
  ws.binaryType = "arraybuffer";
  const st = { errored: false, closed: false, results: [] };
  ws.onerror = () => { st.errored = true; };
  ws.onclose = () => { st.closed = true; };
  ws.onmessage = () => { /* eingehende Video-Frames ignorieren */ };

  await waitOpen(ws);
  for (const n of [125, 126, 127, 65535, 65536]) {
    ws.send("A".repeat(n));
    await sleep(400);
    st.results.push({ n, open: ws.readyState === 1 });
    if (st.closed || st.errored) break;
  }
  const allOpen = st.results.length === 5 && st.results.every((r) => r.open);
  check("B1: Client->Server-Text 125/126/127/65535/65536 B — Verbindung bleibt offen", allOpen && !st.errored && !st.closed,
    st.results.map((r) => `${r.n}:${r.open ? "ok" : "CLOSED"}`).join(" "));

  try { ws.close(1000); } catch { /* egal */ }
  await sleep(150);
  try { ws.terminate?.(); } catch { /* egal */ }
}

// ---------------------------------------------------------------- Raw-Helfer
function rawHandshake(timeoutMs = 5000) {
  return new Promise((resolve, reject) => {
    const key = crypto.randomBytes(16).toString("base64");
    const sock = net.connect(PORT, HOST, () => {
      sock.write(
        `GET /ws HTTP/1.1\r\nHost: ${HOST}:${PORT}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n` +
        `Sec-WebSocket-Key: ${key}\r\nSec-WebSocket-Version: 13\r\n\r\n`);
    });
    let head = Buffer.alloc(0);
    const to = setTimeout(() => { sock.destroy(); reject(new Error("handshake-Timeout")); }, timeoutMs);
    const onData = (b) => {
      head = Buffer.concat([head, b]);
      const i = head.indexOf("\r\n\r\n");
      if (i < 0) return;
      clearTimeout(to);
      sock.off("data", onData);
      const status = head.subarray(0, i).toString("latin1");
      if (!status.startsWith("HTTP/1.1 101")) { sock.destroy(); reject(new Error("kein 101: " + status.slice(0, 60))); return; }
      resolve({ sock, rest: head.subarray(i + 4) });
    };
    sock.on("data", onData);
    sock.on("error", (e) => { clearTimeout(to); reject(e); });
  });
}

function buildMaskedFrame(op, payload) {
  const mask = crypto.randomBytes(4);
  const len = payload.length;
  let header;
  if (len < 126) header = Buffer.from([0x80 | op, 0x80 | len]);
  else if (len <= 0xffff) { header = Buffer.alloc(4); header[0] = 0x80 | op; header[1] = 0x80 | 126; header.writeUInt16BE(len, 2); }
  else { header = Buffer.alloc(10); header[0] = 0x80 | op; header[1] = 0x80 | 127; header.writeBigUInt64BE(BigInt(len), 2); }
  const body = Buffer.from(payload);
  for (let i = 0; i < body.length; i++) body[i] ^= mask[i % 4];
  return Buffer.concat([header, mask, body]);
}

// ---------------------------------------------------------------- Teil C1
async function partC1() {
  const { sock } = await rawHandshake();
  let closed = false;
  sock.on("close", () => { closed = true; });
  sock.on("end", () => { closed = true; });
  // Gehoecherte Laenge > kMaxWsFrame (16 MiB + 1), 127-Pfad, maskiert (RFC-konform fuer Client).
  const hdr = Buffer.alloc(14);
  hdr[0] = 0x81; hdr[1] = 0xFF;                 // FIN+Text, Laenge-Feld = 127, Maskierungs-Bit
  hdr.writeBigUInt64BE(BigInt(16 * 1024 * 1024 + 1), 2);
  crypto.randomBytes(4).copy(hdr, 10);          // Maske (Inhalt egal — Server schliesst am Laenge-Check)
  sock.write(hdr);
  await sleep(2000);
  sock.destroy();
  check("C1: Frame mit Laenge > kMaxWsFrame => Server schliesst sauber", closed, closed ? "" : "Verbindung blieb offen");
}

// ---------------------------------------------------------------- Teil C2
async function partC2() {
  const { sock, rest } = await rawHandshake();
  let acc = rest;
  let pong = false;
  const done = sleep(4000).then(() => false);
  const onData = (b) => {
    acc = Buffer.concat([acc, b]);
    // Frames ueberspringen/pruefen (Server->Client ist unmaskiert).
    let p = 0;
    while (p + 2 <= acc.length) {
      const b0 = acc[p], b1 = acc[p + 1];
      const op = b0 & 0x0f;
      let len = b1 & 0x7f, hdr = 2;
      if (len === 126) { if (p + 4 > acc.length) break; len = acc.readUInt16BE(p + 2); hdr = 4; }
      else if (len === 127) { if (p + 10 > acc.length) break; len = Number(acc.readBigUInt64BE(p + 2)); hdr = 10; }
      if ((b1 & 0x80) !== 0) hdr += 4;
      if (p + hdr + len > acc.length) break;
      if (op === 0x0a && acc.subarray(p + hdr, p + hdr + len).equals(Buffer.from("hi"))) pong = true;
      p += hdr + len;
    }
    if (p > 0) acc = acc.subarray(p);
  };
  sock.on("data", onData);
  await sleep(200);
  sock.write(buildMaskedFrame(0x9, Buffer.from("hi")));   // Ping "hi"
  const found = await Promise.race([
    sleep(3000).then(() => pong),
    done,
  ]);
  sock.destroy();
  check("C2: maskierter Ping -> Pong mit gleichem Payload (kleiner Frame, 1-Byte-Laengepfad)", found, found ? "" : "kein Pong 'hi'");
}

// ---------------------------------------------------------------- Teil C3
async function partC3() {
  try {
    const r = await fetch(`http://${HOST}:${PORT}/health`);
    const j = await r.json();
    check("C3: /health ok nach Negativtests (Server/Monitor lebt)", j.ok === true, JSON.stringify({ ok: j.ok, swapChain: j.swapChain }));
  } catch (e) {
    check("C3: /health ok nach Negativtests (Server/Monitor lebt)", false, e.message);
  }
}

// ---------------------------------------------------------------- Main
console.log(`ws-framing-test gegen ${URL}  (Client-Bibliothek: ${libName})`);
try { await partA(); } catch (e) { check("A: Laufzeitfehler", false, e.message); }
try { await partB(); } catch (e) { check("B: Laufzeitfehler", false, e.message); }
try { await partC1(); } catch (e) { check("C1: Laufzeitfehler", false, e.message); }
try { await partC2(); } catch (e) { check("C2: Laufzeitfehler", false, e.message); }
await partC3();

const failed = results.filter((r) => !r.ok);
console.log(`\n${results.length - failed.length}/${results.length} Checks gruen.`);
process.exit(failed.length ? 1 : 0);