#!/usr/bin/env node
/*
 * httpscreen – lokale CA + Server-Zertifikat erzeugen (self-signed, ohne Admin)
 * ---------------------------------------------------------------------------
 * Ausgabe: config/certs/  (ca.crt fürs Tablet, server.crt/server.key für den Server,
 * server.pfx = PKCS#12 für den TLS-Server via SChannel, concept.md §13.2)
 *
 * Tablet-Einrichtung (Android/Chrome):
 *   1. ca.crt aufs Tablet kopieren (oder per https://<ip>:<port>/ca.crt laden)
 *   2. Einstellungen → Sicherheit → Verschlüsselung & Anmeldedaten
 *      → Zertifikat installieren → CA-Zertifikat → ca.crt auswählen
 *   3. https://<ip>:<port> öffnen → gültiges Zertifikat → WebCodecs läuft
 */
import { spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const OUT = path.join(ROOT, "config", "certs");
fs.mkdirSync(OUT, { recursive: true });

function findOpenssl() {
  const candidates = [
    process.env.OPENSSL,
    "openssl",
    "C:\\Program Files\\Git\\usr\\bin\\openssl.exe",
    "C:\\Program Files\\Git\\mingw64\\bin\\openssl.exe",
    "C:\\Program Files\\OpenSSL-Win64\\bin\\openssl.exe",
    "/usr/bin/openssl",
  ].filter(Boolean);
  for (const c of candidates) {
    try {
      const r = spawnSync(c, ["version"], { encoding: "utf8" });
      if (r.status === 0) return c;
    } catch (_) { /* try next */ }
  }
  return null;
}

const openssl = findOpenssl();
if (!openssl) {
  console.error("openssl nicht gefunden (Git for Windows enthält es unter C:\\Program Files\\Git\\usr\\bin\\openssl.exe).");
  process.exit(1);
}

function run(args) {
  const r = spawnSync(openssl, args, { cwd: OUT, encoding: "utf8" });
  if (r.status !== 0) {
    console.error("openssl " + args.join(" "));
    console.error(r.stderr || r.stdout || "");
    process.exit(1);
  }
}

// SANs: localhost, Hostname, 127.0.0.1 + alle IPv4-Adressen der Netzwerk-Interfaces
const ips = new Set(["127.0.0.1"]);
for (const list of Object.values(os.networkInterfaces())) {
  for (const n of list || []) if (n.family === "IPv4") ips.add(n.address);
}
const san = ["DNS:localhost", "DNS:" + os.hostname(), ...Array.from(ips).map((ip) => "IP:" + ip)].join(",");

// 1) Lokale CA
run([
  "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-sha256", "-days", "3650",
  "-keyout", "ca.key", "-out", "ca.crt",
  "-subj", "/CN=httpscreen Local CA",
  "-addext", "basicConstraints=critical,CA:TRUE",
  "-addext", "keyUsage=critical,keyCertSign,cRLSign",
]);

// 2) Server-Key + CSR
run(["genrsa", "-out", "server.key", "2048"]);
run(["req", "-new", "-key", "server.key", "-out", "server.csr", "-subj", "/CN=httpscreen"]);

// 3) Server-Zertifikat von der CA signieren (mit SANs)
fs.writeFileSync(path.join(OUT, "server.ext"), [
  "basicConstraints=CA:FALSE",
  "keyUsage=digitalSignature,keyEncipherment",
  "extendedKeyUsage=serverAuth",
  "subjectAltName=" + san,
  "",
].join("\n"));

run([
  "x509", "-req", "-in", "server.csr", "-CA", "ca.crt", "-CAkey", "ca.key",
  "-CAcreateserial", "-out", "server.crt", "-days", "825", "-sha256",
  "-extfile", "server.ext",
]);

// 4) PFX/PKCS#12-Export (concept.md §13.2: SChannel liest nur PFX, kein PEM)
//    Festes Passwort "httpscreen" – der Treiber-TLS-Server (Stufe B) lädt das
//    Zertifikat per PFXImportCertStore aus dieser Datei.
//    Idempotent: alte Datei vorher löschen, damit openssl nie interaktiv
//    nachfragen oder an einer geschützten/angelegten Datei scheitern kann.
const PFX_PASS = "httpscreen";
fs.rmSync(path.join(OUT, "server.pfx"), { force: true });
run([
  "pkcs12", "-export",
  "-out", "server.pfx",
  "-inkey", "server.key",
  "-in", "server.crt",
  "-passout", "pass:" + PFX_PASS,
]);

// 5) Aufräumen
for (const f of ["server.csr", "server.ext", "ca.srl"]) {
  fs.rmSync(path.join(OUT, f), { force: true });
}

console.log("OK – Zertifikate in " + OUT);
console.log("  SANs: " + san);
console.log("  Tablet: config\\certs\\ca.crt kopieren → Einstellungen → Sicherheit → CA-Zertifikat installieren");
console.log("  Server-TLS (SChannel, Stufe B): config\\certs\\server.pfx (Passwort: " + PFX_PASS + ")");
