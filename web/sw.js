/* httpscreen Service Worker – bewusst minimal.
 * Zweck: Installierbarkeit (Android "Zur Startseite") + App-Shell offline startbar
 * (zeigt dann "OFFLINE/Verbinde…" statt Browser-Fehlerseite).
 * Niemals gecacht: /ws, /status, /health, /debug, /log, /ca.crt (Live-/Diagnosedaten). */
const CACHE = "httpscreen-shell-v1";
const SHELL = ["/", "/manifest.webmanifest", "/icon-192.png", "/icon-512.png", "/apple-touch-icon.png"];

self.addEventListener("install", (e) => {
  e.waitUntil(caches.open(CACHE).then((c) => c.addAll(SHELL)).catch(() => {}));
  self.skipWaiting();
});

self.addEventListener("activate", (e) => {
  e.waitUntil(
    caches.keys()
      .then((keys) => Promise.all(keys.filter((k) => k !== CACHE).map((k) => caches.delete(k))))
      .then(() => self.clients.claim())
  );
});

self.addEventListener("fetch", (e) => {
  const req = e.request;
  if (req.method !== "GET") return;
  const url = new URL(req.url);
  if (url.origin !== location.origin) return;
  const p = url.pathname;

  // Seite: Netz zuerst (Updates sofort), bei Fehler Shell aus dem Cache.
  if (req.mode === "navigate") {
    e.respondWith(
      fetch(req).then((r) => {
        if (r.ok && (p === "/" || p === "/index.html")) {
          const copy = r.clone();
          caches.open(CACHE).then((c) => c.put("/", copy)).catch(() => {});
        }
        return r;
      }).catch(() => caches.match("/").then((r) => r || Response.error()))
    );
    return;
  }

  // Statische PWA-Assets: Cache zuerst.
  if (SHELL.includes(p)) {
    e.respondWith(caches.match(p).then((r) => r || fetch(req)));
  }
  // alles andere: nicht anfassen (kein respondWith -> normaler Netzwerkpfad)
});
