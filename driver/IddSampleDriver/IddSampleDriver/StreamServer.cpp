#include "StreamServer.h"
#include "Logger.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <cstring>
#include <cstdlib>

// WSAPoll-Konstanten (die Socket-Header definieren sie unter Windows oft nicht).
#ifndef POLLIN
#define POLLIN  0x0001
#endif
#ifndef POLLOUT
#define POLLOUT 0x0002
#endif
#ifndef POLLERR
#define POLLERR 0x0008
#endif
#ifndef POLLHUP
#define POLLHUP 0x0010
#endif
#ifndef POLLNVAL
#define POLLNVAL 0x0020
#endif

#include <deque>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <vector>
#ifndef SECURITY_WIN32
#define SECURITY_WIN32   // sspi.h verlangt eine der SECURITY_*-Defines (Win32)
#endif
#include <schannel.h>
#include <sspi.h>        // CredHandle/CtxtHandle + SSPI-Prototypen (liegt in shared\)
#include <wincrypt.h>    // DATA_BLOB, PFXImportCertStore, CertEnumCertificatesInStore

// Link-libs (MSVC automagically via #pragma; vcxproj kann sie zusaetzlich listen).
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "secur32.lib")   // SChannel (TLS Stufe B)

namespace httpscreen
{
    using namespace std::chrono_literals;

    namespace
    {
        const wchar_t* kWsGuid = L"258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        const size_t   kMaxClients = 4;
        const size_t   kMaxConns   = 16;    // Gesamtzahl laufender TCP-Conn (inkl. idle Sockets)
        // Backpressure: ~250 ms bei 20 Mbit/s ~ 625 KB; wir begrenzen auf Frames/Bytes konservativ.
        const size_t   kMaxQueueBytes = 512 * 1024;   // ~2 Mbit*2s; Drop darüber (live)
        const uint64_t kMaxWsFrame    = 16ull * 1024 * 1024; // max. WS-Frame-Größe (claude3 §6)
        const int      kPollTimeoutMs = 20;

        // PWA-Assets: oeffentliche statische Dateien aus webRoot (feste Whitelist, keine Secrets,
        // kein Pfad aus der Anfrage -> keine Traversal-Gefahr). Ohne Token abrufbar, weil der Browser
        // Manifest/Service-Worker/Icons ohne Custom-Header und ohne ?token holt.
        struct PwaAsset { const char* path; const wchar_t* file; const char* mime; const char* cache; };
        const PwaAsset kPwaAssets[] = {
            { "/manifest.webmanifest",    L"manifest.webmanifest",    "application/manifest+json",        "no-cache" },
            { "/sw.js",                   L"sw.js",                   "text/javascript; charset=utf-8",   "no-cache" },
            { "/icon-192.png",            L"icon-192.png",            "image/png",                        "public, max-age=86400" },
            { "/icon-512.png",            L"icon-512.png",            "image/png",                        "public, max-age=86400" },
            { "/icon-maskable-512.png",   L"icon-maskable-512.png",   "image/png",                        "public, max-age=86400" },
            { "/apple-touch-icon.png",    L"apple-touch-icon.png",    "image/png",                        "public, max-age=86400" },
        };
        const PwaAsset* FindPwaAsset(const std::string& p)
        {
            for (const auto& a : kPwaAssets) if (p == a.path) return &a;
            return nullptr;
        }

        // ---- kleine Helfer ----
        // RFC 6455 §5.2: WS-Frame-Header anhaengen (FIN+Opcode, Laenge BIG endian, unmaskiert
        // fuer Server->Client). Eine einzige Stelle fuer hello/pong UND Video-Frames, damit
        // beide Pfade identisch rahmen — fehlender Header liessen Clients den H.264-Payload
        // als Frame-Header parsen (Desync -> CLOSE 1006).
        void AppendWsHeader(std::vector<uint8_t>& f, uint8_t opcode, size_t len)
        {
            f.push_back(static_cast<uint8_t>(0x80 | opcode));
            if (len < 126) f.push_back(static_cast<uint8_t>(len));
            else if (len <= 0xFFFF) { f.push_back(126); f.push_back((len >> 8) & 0xFF); f.push_back(len & 0xFF); }
            else { f.push_back(127); for (int k = 7; k >= 0; --k) f.push_back((len >> (8*k)) & 0xFF); }
        }

        bool Sha1(const uint8_t* data, size_t len, uint8_t out[20])
        {
            BCRYPT_ALG_HANDLE alg = nullptr;
            if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) != 0)
                return false;
            BCRYPT_HASH_HANDLE hash = nullptr;
            bool ok = false;
            if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0 &&
                BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0 &&
                BCryptFinishHash(hash, out, 20, 0) == 0)
                ok = true;
            if (hash) BCryptDestroyHash(hash);
            BCryptCloseAlgorithmProvider(alg, 0);
            return ok;
        }

        std::string Base64(const uint8_t* data, size_t len)
        {
            DWORD cb = 0;
            CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &cb);
            if (cb == 0) return {};
            std::string s(cb, '\0');
            if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, s.data(), &cb))
                return {};
            s.resize(cb);
            return s;
        }

        bool ConstTimeEquals(const std::string& a, const std::string& b)
        {
            if (a.size() != b.size()) return false;
            uint8_t d = 0;
            for (size_t i = 0; i < a.size(); ++i) d |= static_cast<uint8_t>(a[i] ^ b[i]);
            return d == 0;
        }

        // IP-Allowlist (Benutzer-Entscheidung): LAN (192.168.0.x), VPN (10.10.10.x) und
        // localhost (127.x) brauchen KEIN Token; alle anderen Quellen (z.B. Internet) schon.
        // TCP-Quell-IP ist nicht spoofbar (Handshake), also fuer diese Freigabe verlaesslich.
        // Prefix-Match genuegt fuer die genannten /24s. Bei Netzwechsel_anpassen.
        bool IsTrustedSourceIp(const std::string& ip)
        {
            return ip.rfind("192.168.0.", 0) == 0 ||   // LAN  192.168.0.x
                   ip.rfind("10.10.10.", 0)  == 0 ||   // VPN  10.10.10.x
                   ip.rfind("127.", 0)       == 0 ||   // localhost (IPv4)
                   ip == "::1";                        // localhost (IPv6)
        }

        std::string ToLowerStr(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
            return s;
        }

        bool ReadFileBytes(const std::wstring& path, std::vector<uint8_t>& out)
        {
            std::ifstream f(path, std::ios::binary);
            if (!f) return false;
            std::ostringstream ss;
            ss << f.rdbuf();
            std::string b = ss.str();
            out.assign(b.begin(), b.end());
            return true;
        }

        // Minimal-JSON:zahle aus {"fps":60,...} holen.
        bool JsonNumber(const std::string& j, const std::string& key, double& out)
        {
            std::string pat = "\"" + key + "\"";
            size_t p = j.find(pat);
            if (p == std::string::npos) return false;
            p = j.find(':', p);
            if (p == std::string::npos) return false;
            ++p;
            while (p < j.size() && (j[p] == ' ' || j[p] == '\t')) ++p;
            char* end = nullptr;
            double v = std::strtod(j.c_str() + p, &end);
            if (end == j.c_str() + p) return false;
            out = v;
            return true;
        }

        std::string HttpDate()
        {
            SYSTEMTIME st; GetSystemTime(&st);
            wchar_t buf[64];
            swprintf(buf, 64, L"%04u-%02u-%02u %02u:%02u:%02u GMT", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
            std::string s(n > 0 ? n - 1 : 0, '\0');
            WideCharToMultiByte(CP_UTF8, 0, buf, -1, s.data(), n, nullptr, nullptr);
            return s;
        }

        void DbgLog(const std::string& msg)
        {
            LOG(L"stream", "%s", msg.c_str());
        }
    }

    // Vorwaertsdeklaration (Definition steht nach der Impl-Klasse).
    static std::string WideToUtf8(const std::wstring& w);

    // ---------------- Client ----------------
    struct Client
    {
        SOCKET        sock = INVALID_SOCKET;
        std::atomic<bool> running{true};
        std::atomic<bool> isWS{false};
        std::atomic<bool> awaitingKey{true};

        // Sende-Queue (Broadcast fuegt hinzu; Client-Thread drainet).
        std::mutex    sendMtx;
        std::condition_variable sendCv;
        std::deque<std::vector<uint8_t>> sendQueue;
        size_t        queueBytes = 0;
        std::vector<uint8_t> sendCur;   // frame, gerade am Senden (partial-send)
        size_t        sendOff = 0;

        std::string   remote;
        ClientConfig  cfg;
        std::chrono::steady_clock::time_point lastIdrReq{};
        // TLS (Stufe B): Handshake durch? Kontext + Decrypt-/Encrypt-Scratch.
        bool                   tlsOn = false;
        bool                   ctxValid = false;
        CtxtHandle             ctx = {};
        SecPkgContext_StreamSizes tlsSizes = {};
        std::vector<uint8_t>   decBuf;    // empfangener Chiffre-Text (Record-Puffer)
        size_t                 decOff = 0;
        std::vector<uint8_t>   sendEnc;   // chiffriertes aktuelles Frame (DrainSend)

        // Perf: WsLoop schlief bisher in WSAPoll(POLLIN, 20 ms) und wurde von Enqueue() nie
        // geweckt (sendCv hatte keinen Waiter) -> jeder Frame wartete bis zu 20 ms in der Queue,
        // und nach WSAEWOULDBLOCK wurde erst nach dem naechsten Timeout weitergesendet.
        // Jetzt: wakeEvent (auto-reset, von Enqueue/SendWsFrame/Stop gesetzt) + sockEvent
        // (FD_READ|FD_WRITE|FD_CLOSE). Beide Handles leben so lang wie der Client (shared_ptr),
        // damit ein Broadcast nie auf ein bereits geschlossenes Handle schreibt.
        HANDLE    wakeEvent = nullptr;
        WSAEVENT  sockEvent = WSA_INVALID_EVENT;
        Client()  { wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
        void Wake() { if (wakeEvent) SetEvent(wakeEvent); }

        ~Client()
        {
            if (ctxValid) { DeleteSecurityContext(&ctx); ctxValid = false; }
            if (sockEvent != WSA_INVALID_EVENT) { WSACloseEvent(sockEvent); sockEvent = WSA_INVALID_EVENT; }
            if (wakeEvent) { CloseHandle(wakeEvent); wakeEvent = nullptr; }
        }
        // Client-Position im Stream (1..kMaxClients流), Überlauf-Clients (pos > cap) bleiben
        // verbunden, bekommen aber KEINE Frames — UI zeigt "n/cap, ueberlauf".
        int           pos = 0;
        std::atomic<bool> streaming{true};

        // Diagnose (/debug): was macht der WS-Thread?
        std::atomic<bool>     wslStarted{false};
        std::atomic<uint64_t> bytesSent{0};
        std::atomic<uint64_t> framesPopped{0};
        std::atomic<int>      lastSendErr{0};
        std::atomic<size_t>   queueBytesSnap{0};

        bool Enqueue(std::vector<uint8_t>&& frame)
        {
            const size_t sz = frame.size();
            {
                std::lock_guard<std::mutex> lk(sendMtx);
                if (queueBytes + sz > kMaxQueueBytes)
                    return false; // drop (live) — Aufrufer zaehlt Drop
                queueBytes += sz;     // VOR dem Move: danach ist frame leer!
                sendQueue.push_back(std::move(frame));
                queueBytesSnap.store(queueBytes);
            }
            sendCv.notify_one();
            Wake();   // WsLoop sofort aus dem Wait holen (kein 20-ms-Timeout abwarten)
            return true;
        }
        bool QueueFull()
        {
            std::lock_guard<std::mutex> lk(sendMtx);
            return queueBytes >= kMaxQueueBytes;
        }
    };

    // ---------------- StreamServer::Impl ----------------
    class StreamServer::Impl
    {
    public:
        StreamServer* self = nullptr;

        // Konfig
        int         port = 9900;
        bool        tlsEnabled = false;
        std::wstring webRoot, certDir;
        std::wstring logsDir = L"C:\\IddSampleDriver\\logs";   // fuer /log (Tail der Logdatei)
        std::string token;
        int         graceMs = 5000;

        // Listener
        SOCKET      listener = INVALID_SOCKET;
        SOCKET      listener6 = INVALID_SOCKET;   // Dual-Stack: localhost loest oft zuerst auf ::1 auf
        std::thread acceptThread;
        // TLS-Credential (einmal geladen; PFX aus certDir, Passwort wie make-cert.mjs)
        std::mutex       tlsMtx;
        CredHandle       tlsCred = {};
        bool             tlsCredOk = false;
        std::vector<PCCERT_CONTEXT> tlsCerts;   // duplizierte Cert-Kontexte aus PFX
        HCERTSTORE       tlsStore = nullptr;      // Store bleibt fuer CredHandle alive
        std::atomic<bool> running{false};
        std::atomic<bool> listenerActive{false};
        std::atomic<bool> wsaReady{false};

        // Clients
        mutable std::mutex            clientsMtx;
        std::vector<std::shared_ptr<Client>> clients;

        // Lebenszyklus (claude3 §2.1)
        std::atomic<int>  swapChainCount{0};
        std::thread       graceThread;
        std::mutex        graceMtx;
        std::condition_variable graceCv;
        std::atomic<bool> gracePending{false};
        std::atomic<bool> forceStop{false};

        // Status
        std::atomic<int>  curW{0}, curH{0}, curFps{0};
        std::atomic<bool> encoderActive{false};
        std::atomic<uint64_t> framesSent{0}, framesDropped{0};

        // Letzte maxLines Zeilen der Logdatei (fuer /log; nur vom Loopback-Handler gerufen).
        std::string ReadLogTail(int maxLines) const
        {
            std::vector<uint8_t> bytes;
            if (!ReadFileBytes(logsDir + L"\\httpscreen.log", bytes))
                return std::string("(Logdatei nicht lesbar: ") + WideToUtf8(logsDir) + "\\httpscreen.log)\n";
            std::string all(bytes.begin(), bytes.end());
            size_t pos = all.size();
            int nl = 0;
            while (pos > 0)
            {
                --pos;
                if (all[pos] == '\n')
                {
                    ++nl;
                    if (nl > maxLines) { ++pos; break; }
                }
            }
            return all.substr(pos);
        }

        ~Impl()
        {
            StopListener();
            if (tlsCredOk) { FreeCredentialsHandle(&tlsCred); tlsCredOk = false; }
            for (auto c : tlsCerts) if (c) CertFreeCertificateContext(c);
            tlsCerts.clear();
            if (tlsStore) { CertCloseStore(tlsStore, 0); tlsStore = nullptr; }
        }

        void StartListener()
        {
            if (!wsaReady)
            {
                WSADATA wsa;
                if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) wsaReady = true;
                else { DbgLog("WSAStartup failed"); return; }
            }
            if (listenerActive) return;

            listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (listener == INVALID_SOCKET) { DbgLog("socket() failed"); return; }

            BOOL noDelay = TRUE;
            setsockopt(listener, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = INADDR_ANY;
            addr.sin_port = htons(static_cast<u_short>(port));
            if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
                listen(listener, SOMAXCONN) != 0)
            {
                DbgLog("bind/listen failed");
                closesocket(listener); listener = INVALID_SOCKET; return;
            }

            // Dual-Stack: "localhost" loest auf Windows oft zuerst auf ::1 auf; lauscht der Server
            // nur IPv4, bekommen Browser (Chrome!) fuer ws://localhost:... ECONNREFUSED, obwohl
            // 127.0.0.1 klappt. Zweiter Socket auf [::] mit V6ONLY=1 (sonst wuerde er den Port
            // mit dem IPv4-Socket teilen koennen und dieser verliere ihn). Schlaegt der IPv6-Bind
            // fehl, bleibt IPv4 wie bisher aktiv.
            listener6 = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
            if (listener6 != INVALID_SOCKET)
            {
                setsockopt(listener6, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
                int v6only = 1;
                setsockopt(listener6, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
                sockaddr_in6 addr6{};
                addr6.sin6_family = AF_INET6;
                addr6.sin6_addr = in6addr_any;
                addr6.sin6_port = htons(static_cast<u_short>(port));
                if (bind(listener6, reinterpret_cast<sockaddr*>(&addr6), sizeof(addr6)) != 0 ||
                    listen(listener6, SOMAXCONN) != 0)
                {
                    closesocket(listener6); listener6 = INVALID_SOCKET;
                    DbgLog("IPv6 bind/listen failed - nur IPv4 aktiv");
                }
                else { DbgLog("IPv6-Listener zusaetzlich aktiv ([::] port " + std::to_string(port) + ")"); }
            }

            // IMMER HTTPS (User-Entscheidung): ohne Credential startet der Listener NICHT —
            // kein Klartext-Fallback, kein "HTTPS-Teil". Diagnose dazu ueber /log + Device-Manager.
            if (tlsEnabled && !LoadTlsCredential())
            {
                DbgLog("tls: Credential fehlt — Listener startet NICHT (kein Klartext-Fallback)");
                closesocket(listener); listener = INVALID_SOCKET;
                if (listener6 != INVALID_SOCKET) { closesocket(listener6); listener6 = INVALID_SOCKET; }
                return;
            }

            running = true;
            listenerActive = true;
            acceptThread = std::thread([this]{ AcceptLoop(); });
            DbgLog("listener active on port " + std::to_string(port) + (tlsEnabled ? " (TLS)" : " (Klartext)"));
        }

        void StopListener()
        {
            if (!listenerActive) return;
            listenerActive = false;
            running = false;
            // M4: AcceptLoop ZUERST joinen, dann den Listener-Socket schliessen. MSDN: Socket
            // nicht schliessen, während ein anderer Thread in select() darauf wartet (UB/Hang).
            // AcceptLoop prüft running&&listenerActive und endet spatestens nach dem 200ms-select.
            if (acceptThread.joinable()) acceptThread.join();
            if (listener != INVALID_SOCKET) { closesocket(listener); listener = INVALID_SOCKET; }
            if (listener6 != INVALID_SOCKET) { closesocket(listener6); listener6 = INVALID_SOCKET; }
            // Alle Clients schliessen: Sockets zu -> detached Threads enden von selbst.
            std::vector<std::shared_ptr<Client>> old;
            { std::lock_guard<std::mutex> lk(clientsMtx); old.swap(clients); }
            for (auto& c : old) { c->running = false; c->sendCv.notify_all(); c->Wake(); if (c->sock != INVALID_SOCKET) { shutdown(c->sock, SD_BOTH); closesocket(c->sock); c->sock = INVALID_SOCKET; } }
            DbgLog("listener stopped");
        }

        void AcceptLoop() try
        {
            while (running && listenerActive)
            {
                fd_set rs; FD_ZERO(&rs); FD_SET(listener, &rs);
                if (listener6 != INVALID_SOCKET) FD_SET(listener6, &rs);
                timeval tv{0, 200000};
                int r = select(0, &rs, nullptr, nullptr, &tv);
                if (r <= 0) continue;
                SOCKET s = INVALID_SOCKET;
                if (FD_ISSET(listener, &rs))       s = accept(listener, nullptr, nullptr);
                else if (listener6 != INVALID_SOCKET && FD_ISSET(listener6, &rs)) s = accept(listener6, nullptr, nullptr);
                if (s == INVALID_SOCKET) continue;
                // M5/protocol §Backpressure: TCP_NODELAY auf JEDEM Client-Socket (wird nicht
                // vom Listener geerbt). Ohne ihn added Nagle Latenz/Jitter auf kleinen P-Frames.
                { BOOL nd = TRUE; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof(nd)); }
                auto cl = std::make_shared<Client>();
                cl->sock = s;
                char ip[64] = {0};
                sockaddr_storage from{}; int fl = sizeof(from);
                if (getpeername(s, reinterpret_cast<sockaddr*>(&from), &fl) == 0)
                {
                    if (from.ss_family == AF_INET)
                    {
                        const auto& a4 = reinterpret_cast<const sockaddr_in&>(from);
                        inet_ntop(AF_INET, &a4.sin_addr, ip, 64);
                    }
                    else if (from.ss_family == AF_INET6)
                    {
                        const auto& a6 = reinterpret_cast<const sockaddr_in6&>(from);
                        // IPv4-mapped (::ffff:a.b.c.d) als IPv4-String melden, damit Allowlist-
                        // und Loopback-Checks (127.x / ::1) fuer beide Familien funktionieren.
                        const uint8_t* b = reinterpret_cast<const uint8_t*>(&a6.sin6_addr);   // 16 Bytes, portabel
                        bool v4mapped = b[10] == 0xFF && b[11] == 0xFF;
                        for (int i = 0; i < 10 && v4mapped; ++i) if (b[i] != 0) v4mapped = false;
                        if (v4mapped) inet_ntop(AF_INET, b + 12, ip, 64);
                        else          inet_ntop(AF_INET6, &a6.sin6_addr, ip, 64);
                    }
                }
                cl->remote = ip;
                {
                    std::lock_guard<std::mutex> lk(clientsMtx);
                    // Deckel fuer ALLE laufenden Conns: Browser halten idle Preconnect-/
                    // Keep-Alive-Sockets offen (sie leben erst nach dem 5s-Recv-Timeout). Der
                    // echte Stream-Cap (kMaxClients) wird beim WS-Upgrade unten gezaehlt —
                    // sonst blockieren idle Sockets echte Clients ("geht nur EIN Client").
                    if (clients.size() >= kMaxConns) { closesocket(s); continue; }
                    clients.push_back(cl);
                }
                // Detached; der Thread haelt eine shared_ptr-Kopie, damit der Client
                //zaemlich bis zum Thread-Ende lebt (kein Self-Join, kein Use-After-Free).
                std::thread([this, cl]{ HandleClient(cl.get()); }).detach();
            }
        }
        catch (...)
        {
            DbgLog("stream: exception in AcceptLoop");
        }

        bool SendAll(SOCKET s, const uint8_t* d, size_t n)
        {
            size_t off = 0;
            while (off < n)
            {
                int w = send(s, reinterpret_cast<const char*>(d) + off, static_cast<int>(n - off), 0);
                if (w == SOCKET_ERROR) return false;
                off += static_cast<size_t>(w);
            }
            return true;
        }

        // ---------------- TLS (Stufe B, SChannel) ----------------
        // Credential einmal laden: server.pfx aus certDir, Passwort wie make-cert.mjs.
        // Schluessel nur im Speicher (PKCS12_NO_PERSIST_KEY); Memory-Store bleibt alive.
        bool LoadTlsCredential() try
        {
            std::lock_guard<std::mutex> lk(tlsMtx);
            if (tlsCredOk) return true;
            const std::wstring pfxPath = certDir + L"\\server.pfx";
            std::vector<uint8_t> blob;
            if (!ReadFileBytes(pfxPath, blob))
            { DbgLog("tls: server.pfx nicht lesbar: " + WideToUtf8(pfxPath)); return false; }
            DATA_BLOB pfxBlob = { static_cast<DWORD>(blob.size()), const_cast<PBYTE>(blob.data()) };
            // WICHTIG: SChannel verwirft ephemere Schluessel (PKCS12_NO_PERSIST_KEY) auf diesem
            // System mit SEC_E_NO_CREDENTIALS (reproduziert in .scratch/tlstest). Der Schluessel
            // wird deshalb im Profil des Treiber-Kontos (LOCAL SERVICE) persistiert;
            // ALLOW_OVERWRITE_KEY macht wiederholtes Laden idempotent.
            tlsStore = PFXImportCertStore(&pfxBlob, L"httpscreen", PKCS12_ALLOW_OVERWRITE_KEY);
            if (!tlsStore) { DbgLog("tls: PFXImportCertStore failed err=" + std::to_string(GetLastError())); return false; }
            // Zertifikate mit Private-Key bevorzugen; sonst alle dupliziert sammeln.
            // WICHTIG: pPrevCertContext = c (nicht nullptr!), sonst Endlosschleife + OOM!
            std::vector<PCCERT_CONTEXT> withKey;
            std::vector<PCCERT_CONTEXT> allCerts;
            for (PCCERT_CONTEXT c = CertEnumCertificatesInStore(tlsStore, nullptr); c;
                 c = CertEnumCertificatesInStore(tlsStore, c))
            {
                PCCERT_CONTEXT dup = CertDuplicateCertificateContext(c);
                if (!dup) continue;
                allCerts.push_back(dup);
                DWORD cb = 0;
                if (CertGetCertificateContextProperty(dup, CERT_KEY_PROV_INFO_PROP_ID, nullptr, &cb) ||
                    CertGetCertificateContextProperty(dup, CERT_KEY_CONTEXT_PROP_ID, nullptr, &cb))
                    withKey.push_back(dup);
            }
            if (allCerts.empty()) { DbgLog("tls: keine Zertifikate im PFX"); return false; }
            tlsCerts = std::move(allCerts);
            std::vector<PCCERT_CONTEXT>& credCerts = withKey.empty() ? tlsCerts : withKey;
            SCHANNEL_CRED sc = {};
            sc.dwVersion = SCHANNEL_CRED_VERSION;
            sc.cCreds = static_cast<DWORD>(credCerts.size());
            sc.paCred = credCerts.data();
            TimeStamp exp = {};
            const SECURITY_STATUS ss = AcquireCredentialsHandle(nullptr,
                L"Microsoft Unified Security Protocol Provider", SECPKG_CRED_INBOUND,
                nullptr, &sc, nullptr, nullptr, &tlsCred, &exp);
            tlsCredOk = (ss == SEC_E_OK);
            if (tlsCredOk) DbgLog("tls: Credential geladen (PFX server.pfx, certs=" + std::to_string(credCerts.size()) + ")");
            else DbgLog("tls: AcquireCredentialsHandle failed ss=" + std::to_string(static_cast<long>(ss)));
            return tlsCredOk;
        }
        catch (...)
        {
            DbgLog("tls: exception in LoadTlsCredential");
            return false;
        }

        // TLS-Handshake (Server-Seite), Deadline 10 s. Token ueber select+recv und
        // AcceptSecurityContext; Output-Token sofort zurueck an den Client.
        bool TlsHandshake(Client* cl) try
        {
            if (!LoadTlsCredential()) return false;
            const ULONGLONG deadline = GetTickCount64() + 10000;
            std::vector<uint8_t> inRaw;
            std::vector<uint8_t> outBuf(32768);
            bool started = false;   // ab dem 2. Aufruf: phContext = bestehender Kontext
            const DWORD reqFlags = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT |
                                   ASC_REQ_CONFIDENTIALITY | ASC_REQ_EXTENDED_ERROR |
                                   ASC_REQ_STREAM;
            for (;;)
            {
                if (GetTickCount64() > deadline) { DbgLog("tls: Handshake-Timeout"); return false; }
                fd_set rs; FD_ZERO(&rs); FD_SET(cl->sock, &rs);
                timeval tv{0, 200000};
                const int pr = select(0, &rs, nullptr, nullptr, &tv);
                if (pr > 0)
                {
                    char tmp[16384];
                    const int n = recv(cl->sock, tmp, sizeof(tmp), 0);
                    if (n <= 0) return false;
                    inRaw.insert(inRaw.end(), tmp, tmp + n);
                }
                if (inRaw.empty()) continue;
                SecBuffer inBufs[2] = {
                    { static_cast<unsigned long>(inRaw.size()), SECBUFFER_TOKEN, inRaw.data() },
                    { 0, SECBUFFER_EMPTY, nullptr },
                };
                SecBufferDesc inDesc = { SECBUFFER_VERSION, 2, inBufs };
                SecBuffer outSb = { static_cast<unsigned long>(outBuf.size()), SECBUFFER_TOKEN, outBuf.data() };
                SecBufferDesc outDesc = { SECBUFFER_VERSION, 1, &outSb };
                DWORD attr = 0; TimeStamp exp = {};
                // WICHTIG: phContext muss beim 2. Call der bestehende Kontext sein —
                // sonst startet SChannel jedes Mal einen NEUEN Kontext und der
                // Handshake kommt nie zustande (curl: "failed to receive handshake").
                const SECURITY_STATUS ss = AcceptSecurityContext(&tlsCred,
                                                                 started ? &cl->ctx : nullptr, &inDesc, reqFlags, 0,
                                                                 &cl->ctx, &outDesc, &attr, &exp);
                if (ss == SEC_E_INCOMPLETE_MESSAGE)
                {
                    // Noch nicht genug Bytes fuer einen vollstaendigen Handshake-Record: weiter recv.
                    continue;
                }
                started = true;
                cl->ctxValid = true;
                if (outSb.cbBuffer > 0 && !SendAll(cl->sock, outBuf.data(), outSb.cbBuffer)) return false;

                // Uebrig gebliebene Bytes (SECBUFFER_EXTRA) behalten (z.B. pipelined App-Data).
                if (inBufs[1].BufferType == SECBUFFER_EXTRA && inBufs[1].cbBuffer > 0 &&
                    inBufs[1].cbBuffer <= inRaw.size())
                {
                    const size_t extra = inBufs[1].cbBuffer;
                    inRaw.erase(inRaw.begin(), inRaw.end() - static_cast<long>(extra));
                }
                else
                {
                    inRaw.clear();
                }

                if (ss == SEC_E_OK)
                {
                    const SECURITY_STATUS qss = QueryContextAttributes(&cl->ctx, SECPKG_ATTR_STREAM_SIZES, &cl->tlsSizes);
                    if (FAILED(qss))
                    {
                        DbgLog("tls: QueryContextAttributes(STREAM_SIZES) failed ss=" + std::to_string(static_cast<long>(qss)));
                        return false;
                    }
                    if (!inRaw.empty())
                    {
                        cl->decBuf.insert(cl->decBuf.end(), inRaw.begin(), inRaw.end());
                    }
                    cl->tlsOn = true;
                    DbgLog("tls: Handshake ok");
                    return true;
                }
                if (FAILED(ss)) { DbgLog("tls: Handshake fehlgeschlagen ss=" + std::to_string(static_cast<long>(ss))); return false; }
            }
        }
        catch (...)
        {
            DbgLog("tls: exception in TlsHandshake");
            return false;
        }

        // Lesen: Klartext an out. Rueckgabe: -1 fatal, 0 noch nichts, 1 Daten.
        int TlsRecv(Client* cl, std::string& out) try
        {
            char tmp[16384];
            const int n = recv(cl->sock, tmp, sizeof(tmp), 0);
            if (n < 0)
            {
                const int e = WSAGetLastError();
                if (e != WSAEWOULDBLOCK) return -1;
                if (!cl->tlsOn || cl->decOff >= cl->decBuf.size()) return 0;
            }
            else if (n == 0)
            {
                return -1;
            }
            else
            {
                if (!cl->tlsOn)
                {
                    out.append(tmp, n);
                    return 1;
                }
                cl->decBuf.insert(cl->decBuf.end(), tmp, tmp + n);
            }

            bool got = false;
            while (cl->decOff < cl->decBuf.size())
            {
                const size_t avail = cl->decBuf.size() - cl->decOff;
                // SChannel DecryptMessage arbeitet IN-PLACE mit 4 SecBuffern:
                // [SECBUFFER_DATA, SECBUFFER_EMPTY, SECBUFFER_EMPTY, SECBUFFER_EMPTY].
                // Zwei SECBUFFER_DATA-Buffer fuehrten auf diesem System zu SEC_E_INVALID_TOKEN.
                SecBuffer bufs[4] = {
                    { static_cast<unsigned long>(avail), SECBUFFER_DATA, cl->decBuf.data() + cl->decOff },
                    { 0, SECBUFFER_EMPTY, nullptr },
                    { 0, SECBUFFER_EMPTY, nullptr },
                    { 0, SECBUFFER_EMPTY, nullptr },
                };
                SecBufferDesc desc = { SECBUFFER_VERSION, 4, bufs };
                TimeStamp exp = {};
                DWORD qop = 0;
                const SECURITY_STATUS ss = DecryptMessage(&cl->ctx, &desc, 0, &qop);
                if (ss == SEC_E_INCOMPLETE_MESSAGE) { break; }
                if (ss == SEC_I_CONTEXT_EXPIRED) { return -1; }
                if (ss == SEC_E_OK || ss == SEC_I_RENEGOTIATE)
                {
                    size_t extraBytes = 0;
                    for (int k = 0; k < 4; ++k)
                    {
                        if (bufs[k].BufferType == SECBUFFER_DATA && bufs[k].cbBuffer > 0 && bufs[k].pvBuffer)
                        {
                            out.append(reinterpret_cast<const char*>(bufs[k].pvBuffer),
                                       static_cast<size_t>(bufs[k].cbBuffer));
                            got = true;
                        }
                        else if (bufs[k].BufferType == SECBUFFER_EXTRA)
                        {
                            extraBytes = bufs[k].cbBuffer;
                        }
                    }
                    if (extraBytes > 0 && extraBytes <= avail)
                        cl->decOff += (avail - extraBytes);
                    else
                        cl->decOff += avail;
                    if (ss == SEC_I_RENEGOTIATE)
                    {
                        DbgLog("tls: Renegotiate nicht unterstuetzt -> close");
                        return -1;
                    }
                }
                else
                {
                    DbgLog("tls: DecryptMessage fehlgeschlagen ss=" + std::to_string(static_cast<long>(ss)));
                    return -1;
                }
            }
            if (cl->decOff >= cl->decBuf.size()) { cl->decBuf.clear(); cl->decOff = 0; }
            else if (cl->decOff > 65536) { cl->decBuf.erase(cl->decBuf.begin(), cl->decBuf.begin() + static_cast<long>(cl->decOff)); cl->decOff = 0; }
            return got ? 1 : 0;
        }
        catch (...)
        {
            DbgLog("tls: exception in TlsRecv");
            return -1;
        }

        // Frame chiffrieren nach sendEnc (SChannel-Records max. cbMaximumMessage gross).
        bool TlsEncryptFrame(Client* cl, const std::vector<uint8_t>& plain) try
        {
            cl->sendEnc.clear();
            if (plain.empty()) return true;
            const size_t maxMsg = cl->tlsSizes.cbMaximumMessage > 0 ? cl->tlsSizes.cbMaximumMessage : 16384;
            const size_t hdrSz  = cl->tlsSizes.cbHeader;
            const size_t trlSz  = cl->tlsSizes.cbTrailer;

            // Perf: direkt in sendEnc verschluesseln (Worst-Case-Groesse einmal reservieren), statt
            // pro Record einen temporaeren vector anzulegen und danach nochmal umzukopieren.
            // Records werden lueckenlos hintereinander geschrieben (outOff += tatsaechliche Laenge).
            const size_t nRec = (plain.size() + maxMsg - 1) / maxMsg;
            cl->sendEnc.resize(plain.size() + nRec * (hdrSz + trlSz));

            size_t off = 0, outOff = 0;
            while (off < plain.size())
            {
                const size_t chunk = (std::min)(maxMsg, plain.size() - off);
                uint8_t* rec = cl->sendEnc.data() + outOff;
                memset(rec, 0, hdrSz);
                memcpy(rec + hdrSz, plain.data() + off, chunk);
                memset(rec + hdrSz + chunk, 0, trlSz);
                SecBuffer bufs[4] = {
                    { static_cast<unsigned long>(hdrSz), SECBUFFER_STREAM_HEADER, rec },
                    { static_cast<unsigned long>(chunk), SECBUFFER_DATA, rec + hdrSz },
                    { static_cast<unsigned long>(trlSz), SECBUFFER_STREAM_TRAILER, rec + hdrSz + chunk },
                    { 0, SECBUFFER_EMPTY, nullptr },
                };
                SecBufferDesc desc = { SECBUFFER_VERSION, 4, bufs };
                const SECURITY_STATUS ss = EncryptMessage(&cl->ctx, 0, &desc, 0);
                if (FAILED(ss))
                {
                    DbgLog("tls: EncryptMessage fehlgeschlagen ss=" + std::to_string(static_cast<long>(ss)));
                    cl->sendEnc.clear();
                    return false;
                }
                const size_t total = static_cast<size_t>(bufs[0].cbBuffer) +
                                     static_cast<size_t>(bufs[1].cbBuffer) +
                                     static_cast<size_t>(bufs[2].cbBuffer);
                outOff += total;
                off += chunk;
            }
            cl->sendEnc.resize(outOff);
            return true;
        }
        catch (...)
        {
            DbgLog("tls: exception in TlsEncryptFrame");
            return false;
        }

        bool TlsSendRaw(Client* cl, const uint8_t* d, size_t n)
        {
            if (!cl->tlsOn) return SendAll(cl->sock, d, n);
            const std::vector<uint8_t> plain(d, d + n);
            if (!TlsEncryptFrame(cl, plain)) return false;
            const bool ok = SendAll(cl->sock, cl->sendEnc.data(), cl->sendEnc.size());
            cl->sendEnc.clear();
            cl->sendOff = 0;
            return ok;
        }

        void HandleClient(Client* cl) try
        {
            // Handshake-Phase: Blocking-recv mit Timeout bis \r\n\r\n.
            DWORD ioTimeout = 5000;
            setsockopt(cl->sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ioTimeout), sizeof(ioTimeout));

            if (tlsEnabled)
            {
                // Erst TLS: HTTP/WS erst nach erfolgreichem Handshake, sonst Verbindung zu.
                if (!TlsHandshake(cl)) { CloseClient(cl); return; }
            }

            std::string req;
            bool headersDone = false;
            while (req.find("\r\n\r\n") == std::string::npos)
            {
                const int r = TlsRecv(cl, req);
                if (r < 0) { CloseClient(cl); return; }
                if (r == 0) continue;
                if (req.size() > 16384) { CloseClient(cl); return; } // Header-Limit
                headersDone = true;
            }
            (void)headersDone;

            // Request-Line + Header parsen.
            std::istringstream rs(req);
            std::string line1, path = "/", query, method, version;
            std::getline(rs, line1);
            if (!line1.empty() && line1.back() == '\r') line1.pop_back();
            {
                std::istringstream rl(line1);
                rl >> method >> path >> version;
            }
            size_t q = path.find('?');
            if (q != std::string::npos) { query = path.substr(q + 1); path = path.substr(0, q); }

            std::string wsKey, origin, headerToken, upgrade, hostHeader;
            std::string hl;
            while (std::getline(rs, hl))
            {
                if (!hl.empty() && hl.back() == '\r') hl.pop_back();
                if (hl.empty()) break;
                size_t c = hl.find(':');
                if (c == std::string::npos) continue;
                std::string k = ToLowerStr(hl.substr(0, c));
                std::string v = hl.substr(c + 1);
                size_t b = v.find_first_not_of(" \t"); if (b != std::string::npos) v = v.substr(b);
                size_t e = v.find_last_not_of(" \t"); if (e != std::string::npos) v = v.substr(0, e + 1);
                if (k == "sec-websocket-key") wsKey = v;
                else if (k == "origin") origin = v;
                else if (k == "x-httpscreen-token") headerToken = v;
                else if (k == "upgrade") upgrade = ToLowerStr(v);
                else if (k == "host") hostHeader = v;
            }

            // Token pruefen (Query oder Header), konstanter Zeitvergleich.
            std::string tokParam;
            {
                std::istringstream qs(query);
                std::string pair;
                while (std::getline(qs, pair, '&'))
                {
                    size_t eq = pair.find('=');
                    if (eq != std::string::npos && pair.substr(0, eq) == "token") tokParam = pair.substr(eq + 1);
                }
            }
            // /health bleibt offen (ohne Token) — Liveness-/Status-Probe fuer Head + Debugging.
            // (claude3 §6: Token nur fuer /ws und /; /health ist reiner Status-Endpoint.)
            // IP-Allowlist (Benutzer-Entscheidung): LAN (192.168.0.x) / VPN (10.10.10.x) /
            // localhost brauchen KEIN Token; andere Quellen (z.B. Internet) schon.
            bool trustedSrc = IsTrustedSourceIp(cl->remote);
            if (!token.empty() && path != "/health" && !FindPwaAsset(path) && !trustedSrc)
            {
                // M9/claude3 §6: BEIDE Zweige (Query + Header) in konstanter Zeit vergleichen
                // (== short-circuitet => Timing-Seitenkanal auf den Token-Inhalt).
                bool ok = ConstTimeEquals(tokParam, token) || ConstTimeEquals(headerToken, token);
                if (!ok) { const char* r = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(r), strlen(r)); CloseClient(cl); return; }
            }

            bool isUpgrade = (ToLowerStr(upgrade).find("websocket") != std::string::npos);

            if (path == "/ws" && isUpgrade && !wsKey.empty())
            {
                // Origin-Check (claude3 §6): wenn Origin gesetzt ist, muss dessen Autorität zum
                // Host-Header passen (Same-Origin) — verhindert das Abzweigen durch eine fremde Seite.
                if (!origin.empty() && !hostHeader.empty())
                {
                    std::string oh = origin;
                    size_t sep = oh.find("://");
                    if (sep != std::string::npos) oh = oh.substr(sep + 3);
                    size_t slash = oh.find('/');
                    if (slash != std::string::npos) oh = oh.substr(0, slash);
                    if (oh != hostHeader)
                    {
                        const char* r403 = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                        TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(r403), strlen(r403));
                        CloseClient(cl);
                        return;
                    }
                }
                // Stream-Cap (claude3 §6: max. 4): UEberschuss-Clients werden NICHT mehr
                // abgewiesen, sondern als "ueberlauf" markiert (streaming=false, keine Frames).
                // Sieconnecten, erhalten clientinfo und koennen "5/4 — ueberlauf" anzeigen.
                {
                    std::lock_guard<std::mutex> lk(clientsMtx);
                    int ws = 0;
                    for (auto& c : clients) if (c->isWS && c->running) ws++;
                    cl->pos = ws + 1;
                }
                cl->streaming = cl->pos <= static_cast<int>(kMaxClients);
                std::string acceptIn = wsKey;
                acceptIn += WideToUtf8(kWsGuid);
                uint8_t sha[20];
                if (!Sha1(reinterpret_cast<const uint8_t*>(acceptIn.c_str()), acceptIn.size(), sha))
                { CloseClient(cl); return; }
                std::string accept = Base64(sha, 20);
                std::string resp =
                    "HTTP/1.1 101 Switching Protocols\r\n"
                    "Upgrade: websocket\r\n"
                    "Connection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
                if (!TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(resp.c_str()), resp.size())) { CloseClient(cl); return; }

                cl->isWS = true;
                cl->awaitingKey = true;
                // Reihenfolge: erst onConnect (Pipeline setzt eff.width/height + startet Encoder),
                // dann hello, dann Keyframe-Anstoss. So meldet hello die echte Aufloesung.
                if (self && self->onConnect) self->onConnect();
                // hello (protocol §hello): der Client baut seinen WebCodecs-Decoder ERST bei
                // empfangenem hello (codec/width/height/format). Ohne hello verwirft er alle
                // Bild-Frames -> schwarzer Bildschirm. MUSS vor dem ersten Bild-Frame im Client eintreffen.
                if (self && self->getHelloJson)
                {
                    std::string hj = self->getHelloJson();
                    if (!hj.empty())
                        SendWsFrame(cl, 0x1, reinterpret_cast<const uint8_t*>(hj.c_str()), hj.size());
                }
                SendClientInfo(cl);       // eigene Position / Ueberlauf-Status
                BroadcastClientInfo();    // Counter bei allen bereits verbundenen Clients aktualisieren
                if (self && self->onKeyframeNeeded) self->onKeyframeNeeded(); // neuer Client -> IDR
                WsLoop(cl);
                return;
            }

            // HTTP-Routen.
            if (path == "/health" || path == "/status")
            {
                StatusInfo si = GetStatusImpl();
                std::string json = "{";
                json += "\"ok\":true,\"clients\":" + std::to_string(si.clients);
                json += ",\"tls\":" + std::string(si.tls ? "true" : "false");
                json += ",\"tlsConfigured\":" + std::string(si.tlsConfigured ? "true" : "false");
                json += ",\"swapChain\":" + std::to_string(si.swapChain);
                json += ",\"listenerActive\":" + std::string(si.listenerActive ? "true" : "false");
                json += ",\"encoderActive\":" + std::string(si.encoderActive ? "true" : "false");
                json += ",\"width\":" + std::to_string(si.width) + ",\"height\":" + std::to_string(si.height) + ",\"fps\":" + std::to_string(si.fps);
                json += ",\"framesSent\":" + std::to_string(si.framesSent) + ",\"framesDropped\":" + std::to_string(si.framesDropped);
                json += "}\r\n";
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nContent-Length: " + std::to_string(json.size()) + "\r\nConnection: close\r\n\r\n";
                TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(hdr.c_str()), hdr.size());
                TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(json.c_str()), json.size());
                CloseClient(cl); return;
            }
            // /debug: strukturierter Zustand fuer die Fehlersuche (Head/Agent curlt das).
            // Kein Token/keine Secrets. Offen wie /health (nur Status, keine Streams/Dateien).
            if (path == "/debug")
            {
                StatusInfo si = GetStatusImpl();
                std::string json = "{";
                json += "\"ok\":true,\"stage\":\"A-plaintext\"";
                json += ",\"tls\":" + std::string(si.tls ? "true" : "false");
                json += ",\"tlsConfigured\":" + std::string(si.tlsConfigured ? "true" : "false");
                json += ",\"tokenRequired\":" + std::string((!token.empty() && !trustedSrc) ? "true" : "false");
                json += ",\"listenerActive\":" + std::string(si.listenerActive ? "true" : "false");
                json += ",\"swapChain\":" + std::to_string(si.swapChain);
                json += ",\"clients\":" + std::to_string(si.clients);
                json += ",\"encoderActive\":" + std::string(si.encoderActive ? "true" : "false");
                json += ",\"width\":" + std::to_string(si.width) + ",\"height\":" + std::to_string(si.height) + ",\"fps\":" + std::to_string(si.fps);
                json += ",\"framesSent\":" + std::to_string(si.framesSent) + ",\"framesDropped\":" + std::to_string(si.framesDropped);
                json += ",\"forceStop\":" + std::string(forceStop.load() ? "true" : "false");
                json += ",\"remote\":\"" + cl->remote + "\"";
                // Per-Client-Diagnose (was macht der WS-Thread?): kein Token/Secret.
                {
                    std::string ws = "[";
                    bool first = true;
                    std::lock_guard<std::mutex> lk(clientsMtx);
                    for (auto& c : clients)
                    {
                        if (!c->isWS) continue;   // nur WS-Clients (HTTP-Requests sind fluechtig)
                        if (!first) ws += ",";
                        first = false;
                        ws += "{\"remote\":\"" + c->remote + "\"";
                        ws += ",\"isWS\":" + std::string(c->isWS ? "true" : "false");
                        ws += ",\"running\":" + std::string(c->running ? "true" : "false");
                        ws += ",\"wslStarted\":" + std::string(c->wslStarted ? "true" : "false");
                        ws += ",\"queueBytes\":" + std::to_string(c->queueBytesSnap.load());
                        ws += ",\"framesPopped\":" + std::to_string(c->framesPopped.load());
                        ws += ",\"bytesSent\":" + std::to_string(c->bytesSent.load());
                        ws += ",\"lastSendErr\":" + std::to_string(c->lastSendErr.load());
                        ws += "}";
                    }
                    ws += "]";
                    json += ",\"wsClients\":" + ws;
                }
                json += "}\r\n";
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nContent-Length: " + std::to_string(json.size()) + "\r\nConnection: close\r\n\r\n";
                TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(hdr.c_str()), hdr.size());
                TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(json.c_str()), json.size());
                CloseClient(cl); return;
            }
            // /log?lines=N: Tail der Treiber-Logdatei (text/plain). NUR Loopback (127.x / ::1) —
            // das Log enthaelt Diagnose (IPs, FFIusw.) und darf nie im LAN landen.
            if (path == "/log")
            {
                bool loopback = (cl->remote.rfind("127.", 0) == 0 || cl->remote == "::1");
                if (!loopback)
                {
                    const char* r403 = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                    TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(r403), strlen(r403));
                    CloseClient(cl); return;
                }
                int lines = 200;
                {
                    std::istringstream qs2(query);
                    std::string pair;
                    while (std::getline(qs2, pair, '&'))
                    {
                        size_t eq = pair.find('=');
                        if (eq != std::string::npos && pair.substr(0, eq) == "lines")
                        {
                            int v = std::atoi(pair.substr(eq + 1).c_str());
                            if (v > 0) lines = v;
                        }
                    }
                }
                if (lines > 2000) lines = 2000;
                std::string tail = ReadLogTail(lines);
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\nContent-Length: " + std::to_string(tail.size()) + "\r\nConnection: close\r\n\r\n";
                TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(hdr.c_str()), hdr.size());
                TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(tail.c_str()), tail.size());
                CloseClient(cl); return;
            }
            if (const PwaAsset* pa = FindPwaAsset(path))
            {
                std::vector<uint8_t> body;
                if (ReadFileBytes(webRoot + L"\\" + pa->file, body))
                {
                    std::string hdr = std::string("HTTP/1.1 200 OK\r\nContent-Type: ") + pa->mime +
                        "\r\nCache-Control: " + pa->cache +
                        "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
                    TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(hdr.c_str()), hdr.size());
                    TlsSendRaw(cl, body.data(), body.size());
                }
                else { const char* r = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(r), strlen(r)); }
                CloseClient(cl); return;
            }
            if (path == "/ca.crt")
            {
                std::vector<uint8_t> ca;
                if (ReadFileBytes(certDir + L"\\ca.crt", ca))
                {
                    std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/x-x509-ca-cert\r\nContent-Length: " + std::to_string(ca.size()) + "\r\nConnection: close\r\n\r\n";
                    TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(hdr.c_str()), hdr.size());
                    TlsSendRaw(cl, ca.data(), ca.size());
                }
                else { const char* r = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(r), strlen(r)); }
                CloseClient(cl); return;
            }
            if (path == "/" || path == "/index.html")
            {
                std::vector<uint8_t> html;
                if (ReadFileBytes(webRoot + L"\\index.html", html))
                {
                    std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " + std::to_string(html.size()) + "\r\nConnection: close\r\n\r\n";
                    TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(hdr.c_str()), hdr.size());
                    TlsSendRaw(cl, html.data(), html.size());
                }
                else { const char* r = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(r), strlen(r)); }
                CloseClient(cl); return;
            }
            { const char* r = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; TlsSendRaw(cl, reinterpret_cast<const uint8_t*>(r), strlen(r)); }
            CloseClient(cl);
        }
        catch (...)
        {
            DbgLog("stream: exception in HandleClient");
            CloseClient(cl);
        }

        // WS-Frame-Loop (recv) + Sende-Queue-Drain in einem Thread (WSAPoll, non-blocking).
        void WsLoop(Client* cl)
        {
            u_long nonBlock = 1;
            ioctlsocket(cl->sock, FIONBIO, &nonBlock);
            cl->wslStarted = true;
            LOG(L"stream", "wsl start sock=%llu remote=%s", static_cast<unsigned long long>(cl->sock), cl->remote.c_str());

            std::vector<uint8_t> rb;   // recv-accumulate

            // Event-getriebener Loop (siehe Client::wakeEvent). WSAEventSelect schaltet den Socket
            // ohnehin non-blocking. Faellt die Einrichtung aus, bleibt es beim 20-ms-Takt (wie vorher).
            cl->sockEvent = WSACreateEvent();
            bool evSel = (cl->sockEvent != WSA_INVALID_EVENT) && cl->wakeEvent &&
                         WSAEventSelect(cl->sock, cl->sockEvent, FD_READ | FD_WRITE | FD_CLOSE) == 0;
            HANDLE waitH[2] = { cl->sockEvent, cl->wakeEvent };

            while (cl->running && listenerActive)
            {
                // Senden: Queue drainen (non-blocking, partial-send-faehig).
                DrainSend(cl);
                if (!cl->running) break;

                bool peerClosed = false;
                if (evSel)
                {
                    // Wacht auf: Socket lesbar/beschreibbar/zu, neuer Frame in der Queue (Wake) oder
                    // Timeout (20 ms = Sicherheitsnetz, z.B. fuer FD_READ-Re-Arm-Randfaelle).
                    const DWORD wr = WaitForMultipleObjects(2, waitH, FALSE, kPollTimeoutMs);
                    if (wr == WAIT_FAILED) break;
                    // Nur Wake (neuer Frame): sofort zurueck nach oben und senden. sockEvent bleibt dabei
                    // unangetastet (kein WSAEnumNetworkEvents), damit kein FD_READ verschluckt wird.
                    if (wr == 1) continue;   // Index 1 = wakeEvent (WAIT_OBJECT_0 ist im UMDF-Build STATUS_WAIT_0 und nicht deklariert)
                    WSANETWORKEVENTS ne{};
                    if (WSAEnumNetworkEvents(cl->sock, cl->sockEvent, &ne) != 0) break;   // setzt sockEvent zurueck
                    if (ne.lNetworkEvents & FD_CLOSE) peerClosed = true;
                }
                else
                {
                    WSAPOLLFD pfd{}; pfd.fd = cl->sock; pfd.events = POLLIN; pfd.revents = 0;
                    int pr = WSAPoll(&pfd, 1, kPollTimeoutMs);
                    if (pr == 0) continue;
                    if (pr == SOCKET_ERROR) break;
                    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
                    if (!(pfd.revents & POLLIN)) continue;
                }

                // Lesepass (billig, wenn nichts da ist: TlsRecv liefert dann 0 bei WSAEWOULDBLOCK).
                {
                    std::string chunk;
                    for (;;)
                    {
                        const int r = TlsRecv(cl, chunk);
                        if (r < 0) { cl->running = false; break; }
                        if (r == 0) break;   // noch nichts / unvollstaendiger Record
                        rb.insert(rb.end(), chunk.begin(), chunk.end());
                        chunk.clear();
                    }
                    if (!cl->running) break;
                    ParseWsFrames(cl, rb);
                }
                if (peerClosed) break;
            }
            CloseClient(cl);
        }

        void DrainSend(Client* cl)
        {
            for (;;)
            {
                const std::vector<uint8_t>& ab = cl->tlsOn ? cl->sendEnc : cl->sendCur;
                if (cl->sendOff < ab.size())
                {
                    int w = send(cl->sock, reinterpret_cast<const char*>(ab.data()) + cl->sendOff,
                                 static_cast<int>(ab.size() - cl->sendOff), 0);
                    if (w == SOCKET_ERROR)
                    {
                        int e = WSAGetLastError();
                        cl->lastSendErr = e;
                        if (e == WSAEWOULDBLOCK) return;   // spaeter weitersenden
                        LOG(L"stream", "drain send error=%d running=false", e);
                        cl->running = false; return;
                    }
                    cl->sendOff += static_cast<size_t>(w);
                    cl->bytesSent.fetch_add(static_cast<uint64_t>(w), std::memory_order_relaxed);
                    if (cl->sendOff >= ab.size()) { cl->sendCur.clear(); cl->sendEnc.clear(); cl->sendOff = 0; }
                    continue;
                }
                std::vector<uint8_t> next;
                {
                    std::lock_guard<std::mutex> lk(cl->sendMtx);
                    if (cl->sendQueue.empty()) return;
                    next = std::move(cl->sendQueue.front());
                    cl->sendQueue.pop_front();
                    cl->queueBytes -= next.size();
                    cl->queueBytesSnap.store(cl->queueBytes);
                    cl->framesPopped.fetch_add(1, std::memory_order_relaxed);
                }
                cl->sendCur = std::move(next);
                cl->sendOff = 0;
                cl->sendEnc.clear();
                if (cl->tlsOn && !TlsEncryptFrame(cl, cl->sendCur)) { cl->running = false; return; }
            }
        }

        // WS-Frames aus rb parsen (Annahme: ganze Frames, LAN). Handling: text=config, ping->pong, close.
        void ParseWsFrames(Client* cl, std::vector<uint8_t>& rb)
        {
            size_t i = 0;
            while (i + 2 <= rb.size())
            {
                uint8_t b0 = rb[i], b1 = rb[i + 1];
                uint8_t op = static_cast<uint8_t>(b0 & 0x0F);
                // claude3 §6: RSV-Bits muessen 0 sein, FIN muss gesetzt sein (keine
                // Fragmentierung in v1), nur bekannte Opcodes (text/binary/close/ping/pong).
                // Sonst Verbindung schliessen.
                if ((b0 & 0x70) || !(b0 & 0x80) ||
                    (op != 0x1 && op != 0x2 && op != 0x8 && op != 0x9 && op != 0xA))
                { cl->running = false; break; }
                bool masked = (b1 & 0x80) != 0;
                uint64_t len = b1 & 0x7F;
                size_t hdr = 2;
                // RFC 6455 §5.2: Laenge immer NETWORK byte order (big endian) — auch im Empfang.
                if (len == 126) { if (i + 4 > rb.size()) break; len = (static_cast<uint64_t>(rb[i+2]) << 8) | rb[i+3]; hdr = 4; }
                else if (len == 127) { if (i + 10 > rb.size()) break; len = 0; for (int k = 0; k < 8; ++k) len = (len << 8) | static_cast<uint64_t>(rb[i+2+k]); hdr = 10; }
                if (len > kMaxWsFrame) { cl->running = false; break; }   // Frame zu groß -> Verbindung schließen (claude3 §6)
                uint8_t mask[4] = {0,0,0,0};
                if (masked) { if (i + hdr + 4 > rb.size()) break; memcpy(mask, &rb[i+hdr], 4); hdr += 4; }
                if (i + hdr + len > rb.size()) break;   // Frame noch unvollstaendig
                uint8_t* payload = &rb[i + hdr];
                std::vector<uint8_t> data(payload, payload + len);
                if (masked) for (uint64_t k = 0; k < len; ++k) data[k] ^= mask[k % 4];

                if (op == 0x8) { cl->running = false; }         // close
                else if (op == 0x9) { SendWsFrame(cl, 0xA, data.data(), data.size()); } // ping -> pong
                else if (op == 0x1) {                            // text
                    std::string s(data.begin(), data.end());
                    if (s.rfind("{", 0) == 0) HandleConfig(cl, s);
                }
                // op==0x2 (binary) vom Client: ignorieren (upload nicht Teil von Phase 1)
                i += hdr + static_cast<size_t>(len);
            }
            rb.erase(rb.begin(), rb.begin() + static_cast<long>(i));
        }

        void HandleConfig(Client* cl, const std::string& s)
        {
            ClientConfig cc; cc.valid = true;
            double d;
            if (JsonNumber(s, "fps", d)) cc.fps = static_cast<int>(d);
            if (JsonNumber(s, "bitrateKbps", d)) cc.bitrateKbps = static_cast<int>(d);
            if (JsonNumber(s, "scale", d)) cc.scale = d;
            if (JsonNumber(s, "width", d)) { cc.width = static_cast<int>(d); cc.hasSize = true; }
            if (JsonNumber(s, "height", d)) { cc.height = static_cast<int>(d); cc.hasSize = true; }
            cl->cfg = cc;
            if (self && self->onConfig) self->onConfig(cc);
        }

        bool SendWsFrame(Client* cl, uint8_t opcode, const uint8_t* payload, size_t len)
        {
            std::vector<uint8_t> f;
            AppendWsHeader(f, opcode, len);   // RFC 6455 §5.2: big endian, unmaskiert
            f.insert(f.end(), payload, payload + len);
            std::lock_guard<std::mutex> lk(cl->sendMtx);
            if (cl->queueBytes + f.size() > kMaxQueueBytes) return false;
            cl->queueBytes += f.size();   // VOR dem Move (f.size() waere danach 0!)
            cl->sendQueue.push_back(std::move(f));
            cl->queueBytesSnap.store(cl->queueBytes);
            cl->sendCv.notify_one();
            cl->Wake();
            return true;
        }

        void CloseClient(Client* cl)
        {
            cl->running = false;
            bool wasWS = cl->isWS.exchange(false);
            if (cl->sock != INVALID_SOCKET) { shutdown(cl->sock, SD_BOTH); closesocket(cl->sock); cl->sock = INVALID_SOCKET; }
            {
                std::lock_guard<std::mutex> lk(clientsMtx);
                clients.erase(std::remove_if(clients.begin(), clients.end(),
                    [cl](const std::shared_ptr<Client>& c){ return c.get() == cl; }), clients.end());
            }
            if (wasWS && self && self->onDisconnect) self->onDisconnect();
            if (wasWS) BroadcastClientInfo();   // Counter fuer die uebrigen Clients aktualisieren
            // Thread ist detached; der Client lebt weiter, bis der Client-Thread (mit seiner
            // shared_ptr-Kopie) zurueckkehrt. Kein Self-Join, kein Use-After-Free.
        }

        StatusInfo GetStatusImpl() const
        {
            StatusInfo si;
            si.clients = static_cast<int>(ClientCount());
            si.tls = tlsEnabled && tlsCredOk;   // ehrlich: true nur, wenn der Listener TLS spricht
            si.tlsConfigured = tlsEnabled;  // was in der ini steht
            si.swapChain = swapChainCount.load();
            si.listenerActive = listenerActive.load();
            si.encoderActive = encoderActive.load();
            si.width = curW.load(); si.height = curH.load(); si.fps = curFps.load();
            si.framesSent = framesSent.load(); si.framesDropped = framesDropped.load();
            return si;
        }

        size_t ClientCount() const
        {
            std::lock_guard<std::mutex> lk(clientsMtx);
            return clients.size();
        }

        // Send the current hello JSON to every WS client (config/resolution change).
        void SendHelloToAll()
        {
            if (!listenerActive || !self || !self->getHelloJson) return;
            std::string hj = self->getHelloJson();
            if (hj.empty()) return;
            std::vector<std::shared_ptr<Client>> snapshot;
            { std::lock_guard<std::mutex> lk(clientsMtx); for (auto& c : clients) if (c->isWS && c->running) snapshot.push_back(c); }
            for (auto& sp : snapshot)
                SendWsFrame(sp.get(), 0x1, reinterpret_cast<const uint8_t*>(hj.c_str()), hj.size());
        }

        // clientinfo: eigene Position + Ueberlauf-Status (Text-Frame). Das Frontend zeigt
        // daraus den Counter "n/max" an; ueberlaufende Clients (pos > cap) zeigen "voll".
        void SendClientInfo(Client* cl)
        {
            if (!cl || !cl->isWS || !cl->running) return;
            int ws = 0;
            { std::lock_guard<std::mutex> lk(clientsMtx); for (auto& c : clients) if (c->isWS && c->running) ws++; }
            std::string j = "{\"type\":\"clientinfo\",\"position\":" + std::to_string(cl->pos) +
                            ",\"clients\":" + std::to_string(ws) +
                            ",\"maxClients\":" + std::to_string(static_cast<int>(kMaxClients)) +
                            ",\"streaming\":" + std::string(cl->streaming ? "true" : "false") + "}";
            SendWsFrame(cl, 0x1, reinterpret_cast<const uint8_t*>(j.c_str()), j.size());
        }

        void BroadcastClientInfo()
        {
            if (!listenerActive) return;
            std::vector<std::shared_ptr<Client>> snapshot;
            { std::lock_guard<std::mutex> lk(clientsMtx); for (auto& c : clients) if (c->isWS && c->running) snapshot.push_back(c); }
            for (auto& sp : snapshot) SendClientInfo(sp.get());
        }
    };

    static std::string WideToUtf8(const std::wstring& w)
    {
        if (w.empty()) return {};
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
        return s;
    }

    // ---------------- StreamServer ----------------
    StreamServer::StreamServer() : m_impl(std::make_unique<Impl>()) { m_impl->self = this; }
    StreamServer::~StreamServer() { Stop(); }

    void StreamServer::OnSwapChainAssigned()
    {
        int c = ++m_impl->swapChainCount;
        m_impl->gracePending = false;
        DbgLog("swapchain assigned (count=" + std::to_string(c) + ")");
        // Listener sofort aktiv (claude3 §2.1: bei AssignSwapChain starten).
        m_impl->StartListener();
    }

    void StreamServer::OnSwapChainUnassigned()
    {
        int c = --m_impl->swapChainCount;
        if (c < 0) c = 0;
        m_impl->swapChainCount = c;
        DbgLog("swapchain unassigned (count=" + std::to_string(c) + ")");
        // DESIGN-ENTSCHIEDUNG (Benutzer): Der Listener BLEIBT aktiv, solang das Geraet aktiv ist
        // (bis ForceStop/D0Exit) — auch wenn die SwapChain weifaellt (Screen-off nach Inaktivitaet,
        // Aufloesungs-/Mode-Wechsel). Grund: sonst starb der Server bei Screen-off/Mode-Wechsel und
        // der Browser lief in einen Reconnect-Loop ("spinnt"); stattdessen bleibt er verbunden und
        // zeigt "kein Bild". Der Encoder bleibt on-demand (keine Frames -> kein Encoding, ~0% GPU);
        // ein idle Listen-Socket ist billig (CLAUDE §1.4: im Idle "nur Listen-Socket offen").
        // Der fruehere Grace-Thread (StopListener nach inactive_grace_ms) ist bewusst ENTFERNT.
        // (gracePending/graceCv/graceMs bleiben erhalten — ForceStop/Stop nutzen graceCv.notify,
        //  sind aber fuer kein Stop-Timeout mehr funktional.)
    }

    void StreamServer::ForceStop()
    {
        m_impl->forceStop = true;
        m_impl->gracePending = false;
        m_impl->graceCv.notify_all();
        m_impl->StopListener();
    }

    bool StreamServer::Start(const Config& cfg)
    {
        auto& I = *m_impl;
        I.port = cfg.stream.port;
        I.tlsEnabled = cfg.tls.enabled;
        I.webRoot = cfg.webRoot;
        I.certDir = cfg.certDir;
        // Log-Verzeichnis aus dem ini-Pfad ableiten (gleiches Verzeichnis wie die ini + \logs).
        if (!cfg.iniPath.empty())
        {
            size_t p = cfg.iniPath.find_last_of(L"\\/");
            if (p != std::wstring::npos) I.logsDir = cfg.iniPath.substr(0, p) + L"\\logs";
        }
        if (I.tlsEnabled)
            DbgLog("TLS: immer HTTPS (SChannel + PFX server.pfx) — kein Klartext-Modus.");
        I.token = WideToUtf8(cfg.stream.token);
        I.graceMs = cfg.stream.inactiveGraceMs;
        I.StartListener();
        return I.listenerActive.load();
    }

    void StreamServer::Stop()
    {
        m_impl->forceStop = true;
        m_impl->gracePending = false;
        m_impl->graceCv.notify_all();
        m_impl->StopListener();
    }

    bool StreamServer::IsListenerActive() const { return m_impl->listenerActive.load(); }
    bool StreamServer::HasClients() const { return m_impl->ClientCount() > 0; }

    size_t StreamServer::Broadcast(const uint8_t* annexb, size_t len, bool keyframe)
    {
        auto& I = *m_impl;
        if (!I.listenerActive) return 0;
        // WS-Binary-Frame (RFC 6455): 0x82 + Laenge (big endian) + Payload [key?1:0,0,0,0] + Annex-B.
        // Der WS-Header ist PFLICHT — ohne ihn parst der Client den H.264-Payload als
        // Frame-Header (Desync -> CLOSE 1006, Browser landet im Reconnect-Loop).
        const size_t payloadLen = 4 + len;
        std::vector<uint8_t> header;
        header.reserve(payloadLen + 10);
        AppendWsHeader(header, 0x2, payloadLen);
        header.push_back(keyframe ? 1 : 0);
        header.push_back(0); header.push_back(0); header.push_back(0);
        header.insert(header.end(), annexb, annexb + len);

        size_t sent = 0;
        std::vector<std::shared_ptr<Client>> snapshot;
        { std::lock_guard<std::mutex> lk(I.clientsMtx); for (auto& c : I.clients) if (c->isWS) snapshot.push_back(c); }
        // Perf: der letzte ausgelieferte Client bekommt den Frame per move statt per Kopie.
        size_t lastEligible = static_cast<size_t>(-1);
        for (size_t i = 0; i < snapshot.size(); ++i)
            if (snapshot[i]->running && snapshot[i]->streaming) lastEligible = i;
        for (size_t si = 0; si < snapshot.size(); ++si)
        {
            Client* c = snapshot[si].get();
            if (!c->running) continue;
            if (!c->streaming) continue;   // Ueberlauf-Client (pos > cap): keine Frames
            // Semantik framesSent/framesDropped: PRO CLIENT GEZAHLT (jeder Client, der den
            // Frame in die Queue bekommt, zaehlt mit). Mit 2 Clients => framesSent waechst
            // 2x pro encodiertem Frame. Bewusst: misst Delivery-Versuche, nicht Encoder-Durchsatz.
            if (c->QueueFull())
            {
                I.framesDropped.fetch_add(1);
                LOGAGG(L"stream", L"dropped frames");   // aggregiert pro Sekunde (claude3 §4: keine Pro-Frame-Logs)
                // Drop => Client braucht IDR (rate-limited 1x/s).
                auto now = std::chrono::steady_clock::now();
                if (now - c->lastIdrReq >= 1s && I.self && I.self->onKeyframeNeeded)
                {
                    c->lastIdrReq = now;
                    I.self->onKeyframeNeeded();
                }
                continue;
            }
            if (!c->Enqueue(si == lastEligible ? std::move(header) : std::vector<uint8_t>(header)))
            {
                // Enqueue kann trotz QueueFull-Check ablehnen (Race mit parallelem Drain/Push).
                I.framesDropped.fetch_add(1);
                auto now = std::chrono::steady_clock::now();
                if (now - c->lastIdrReq >= 1s && I.self && I.self->onKeyframeNeeded)
                {
                    c->lastIdrReq = now;
                    I.self->onKeyframeNeeded();
                }
                continue;
            }
            sent++;
            I.framesSent.fetch_add(1);
        }
        return sent;
    }

    void StreamServer::RequestKeyframes()
    {
        if (m_impl->self && m_impl->self->onKeyframeNeeded) m_impl->self->onKeyframeNeeded();
    }

    void StreamServer::BroadcastHello()
    {
        m_impl->SendHelloToAll();
    }

    StatusInfo StreamServer::GetStatus() const { return m_impl->GetStatusImpl(); }
    void StreamServer::SetStreamInfo(int w, int h, int fps) { m_impl->curW = w; m_impl->curH = h; m_impl->curFps = fps; }
    void StreamServer::SetEncoderActive(bool a) { m_impl->encoderActive = a; }
}
