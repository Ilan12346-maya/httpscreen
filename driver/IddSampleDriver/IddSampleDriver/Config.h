#pragma once

// httpscreen - Treiber-Konfiguration
// Liest C:\IddSampleDriver\httpscreen.ini (INI, abschnitte [stream]/[tls]/[dev]).
// Dependency-frei, thread-sicher lesbar (Loader schreibt unter Lock, Server liest Copy).

#include <string>
#include <mutex>
#include <cstdint>

namespace httpscreen
{
    struct StreamConfig
    {
        int      port        = 9900;   // HTTPS/WSS Port
        int      fps         = 60;     // Ziel-FPS (Default, wird per Client-config ueberschrieben)
        int      bitrateKbps = 20000;  // Default-Bitrate in kbit/s
        int      maxBitrateKbps = 50000; // Obergrenze fuer Client-Wuensche (max_bitrate_kbps)
        double   scale       = 1.0;    // Skalierung der Ausgabeschromzeit (1.0 = native)
        int      gopFrames   = 120;    // IDR-Periode in Frames
        std::wstring token;               // Auth-Token ([stream] token=); leer = keine Auth (nur Dev)
        int      inactiveGraceMs = 5000;  // Gnadenfrist ohne SwapChain, bevor Listener stoppt (claude3 §2.1)
    };

    struct TlsConfig
    {
        bool        enabled = true;   // immer HTTPS (User-Entscheidung); Klartext nur wenn ini enabled=false
        std::wstring cert;             // Pfad zum Server-Zertifikat (PEM oder PFX)
        std::wstring key;              // Pfad zum Private Key (PEM), falls getrennt
        std::wstring ca;               // Pfad zur CA (zum Ausliefern an Clients)
    };

    struct Config
    {
        StreamConfig stream;
        TlsConfig    tls;

        std::wstring iniPath;          // geladener Pfad (fuer Reload)
        std::wstring webRoot;          // Verzeichnis mit index.html / ca.crt
        std::wstring certDir;          // Verzeichnis mit certs (fuer /ca.crt)

        // Laedt die Konfig aus path. Bei Fehlern -> false, Defaults bleiben.
        static bool LoadFile(const std::wstring& path, Config& out);

        // Instanz-Methode: liest/aktualisiert aus iniPath (thread-sicher).
        bool Reload();

        // Thread-sicherer Zugriff auf die aktuelle Konfig (Kopie).
        Config Snapshot() const;
    };

    // Utility: lies ganze Datei als UTF-8/UTF-16 String (leer wenn nicht vorhanden).
    bool ReadFileText(const std::wstring& path, std::wstring& out);
}
