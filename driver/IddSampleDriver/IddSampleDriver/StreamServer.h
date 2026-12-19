#pragma once

// httpscreen - HTTP/1.1 + WebSocket server. The driver IS the server (no separate process).
//
// Lifecycle (claude3 §2.1): the listener is active only while Windows actually uses the
// monitor — started on the first AssignSwapChain, stopped after a grace period
// (inactive_grace_ms, default 5000) without any swap-chain. Mode changes briefly revoke +
// reassign the swap-chain; the grace period keeps clients connected through that.
// On-demand: the encoder is gated by HasClients() (handled by the pipeline, not here).
//
// Stage A (claude3 §6.4): plaintext HTTP/WS, testable only via http://127.0.0.1:9900.
// Stage B: TLS (SChannel + server.pfx). TLS is wired but Stage A ships plaintext first.
//
// Security (CLAUDE §6): token (constant-time), Origin check, size/client/count limits,
// handshake + idle timeouts. Routes: /, /health, /status, /ca.crt, /ws only.

#define NOMINMAX
#include <windows.h>
#include <string>
#include <vector>
#include <functional>
#include <memory>
#include <cstdint>

#include "Config.h"

namespace httpscreen
{
    // A client's requested per-device settings (sent as a `config` JSON text frame).
    struct ClientConfig
    {
        bool   valid = false;
        int    fps = 0;          // 0 = not set
        int    bitrateKbps = 0;  // 0 = not set
        double scale = 0.0;      // 0 = not set
        int    width = 0;        // >0 zusammen mit height = feste Zielaufloesung (Encoder-Input)
        int    height = 0;
        bool   hasSize = false;  // width/height im config-JSON vorhanden? (0/0 = Prozent-Modus)
    };

    // Read-only server status for the /status endpoint (claude3 §2.2).
    // NOTE: the token is never included here nor logged (claude3 §5).
    struct StatusInfo
    {
        int         clients = 0;
        bool        tls = false;           // tatsaechlich aktiver Transport (Stufe A: immer false = Klartext)
        bool        tlsConfigured = false; // ini [tls] enabled=1 — nur Konfig, Stufe B noch nicht implementiert
        int         swapChain = 0;          // aktuell zugewiesene SwapChains (0 = Monitor nicht erweitert)
        bool        listenerActive = false;
        bool        encoderActive = false;
        int         width = 0;
        int         height = 0;
        int         fps = 0;
        uint64_t    framesSent = 0;
        uint64_t    framesDropped = 0;
    };

    class StreamServer
    {
    public:
        StreamServer();
        ~StreamServer();

        StreamServer(const StreamServer&) = delete;
        StreamServer& operator=(const StreamServer&) = delete;

        // Callbacks — set before Start(). Invoked on server threads (never block them long).
        std::function<void()>                    onConnect;        // a WS client connected
        std::function<void()>                    onDisconnect;     // a WS client left
        std::function<void(const ClientConfig&)> onConfig;         // client sent `config`
        std::function<void()>                    onKeyframeNeeded; // a client needs an IDR (new / after drop)
        // Builds the `hello` text-frame JSON (protocol §hello). The pipeline supplies it
        // (codec derived from SPS, width/height/fps/bitrate + config caps). Sent to a client
        // right after the WS 101, and re-broadcast to all on effective config/resolution change.
        std::function<std::string()>             getHelloJson;

        // --- Lifecycle (claude3 §2.1). Driver calls these from Assign/UnassignSwapChain. ---
        // They must NOT block: they only flip state + signal a worker (grace timer runs there).
        void OnSwapChainAssigned();
        void OnSwapChainUnassigned();
        void ForceStop();   // D0Exit / device removal: stop immediately, no grace period.

        // --- Serve ---
        // cfg supplies port, tls, webRoot, certDir, token, inactive_grace_ms.
        bool Start(const Config& cfg);
        void Stop();

        bool IsListenerActive() const;
        bool HasClients() const;   // >=1 WS client connected (encoder on-demand gate)

        // Broadcast one Annex-B access unit to all WS clients (binary frame =
        // [key?1:0,0,0,0] + AU). Backpressure: per-client queue ~250 ms; on overflow the
        // frame is DROPPED (live) and onKeyframeNeeded fires (rate-limited) so the client
        // recovers. Returns number of clients it was queued to.
        size_t Broadcast(const uint8_t* annexb, size_t len, bool keyframe);

        // Send the current `hello` JSON (via getHelloJson) to all WS clients. Called by the
        // pipeline after an effective config/resolution change (protocol §Stream-Config).
        void BroadcastHello();

        // Request a keyframe from all clients (e.g. after resolution change / new client).
        void RequestKeyframes();

        // Status + stream info for /status (claude3 §2.2).
        StatusInfo GetStatus() const;
        void SetStreamInfo(int width, int height, int fps);
        void SetEncoderActive(bool active);

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;   // pimpl: winsock / SChannel / threads stay in the .cpp
    };
}
