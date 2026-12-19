/*++

Copyright (c) httpscreen

Abstract:

    Asynchroner, thread-sicherer Datei-Logger fuer den httpscreen-Treiber
    (claude3.md §4: der Hot Path darf NIE auf Datei-I/O warten).

    Architektur:
    - LoggerWrite/LoggerAggregate formatieren am Aufrufer (Stack, kein Heap)
      und reihen den Eintrag in einen STATISCHEN RING-Puffer (1024 Slots) ein.
      Der Puffer-Zugriff erfolgt per try_lock: volle oder geblockte Situation
      => Eintrag verwerfen + Counter inkrementieren (nie blockieren).
    - Ein separater Worker-Thread schreibt die Datei asynchron (Batch-I/O,
      Rotation bei > 5 MB nach httpscreen.log.1, Ueberschreiben).
    - Verlorene Eintraege zaehlt der Logger und laesst sie periodisch (>= 1 s)
      als "N log entries dropped" ausgeben.
    - Falls das Log-Verzeichnis fehlt oder nicht beschreibbar ist, laeuft der
      Logger weiter und schreibt NUR per OutputDebugStringW (still, kein
      Crash, kein Blockieren, keine Exception).

    Zeilenformat (unveraendert):
        [ISO-8601-lokal.mmm] [TID <tid>] [<Modul>] <Nachricht>\n
      Zeitstempel + Thread-ID werden im Producer erfasst (Ereignis-Zeit),
      jede Zeile geht zusaetzlich per OutputDebugStringW (DebugView).

    Encoding: Logdatei ist UTF-8 (ohne BOM). fmt/Argumente muessen ASCII
    (bzw. UTF-8) sein; Modul- und Key-Namen duerfen Wide-Zeichen enthalten.

    Verwendung im Treiber:

        #include "Logger.h"
        ...
        httpscreen::LoggerInit(L"C:\\IddSampleDriver\\logs");  // einmal, D0Entry
        LOG(L"StreamServer", "Client connected: %s", ip);      // einmalige Ereignisse
        LOGHRESULT(L"AmfH264", hr);                            // HRESULT/AMF_RESULT
        LOGAGG(L"stream", L"dropped frames");                  // pro Frame/Drop:
                                                               //   max. 1 Log/Sekunde
        ...
        httpscreen::LoggerShutdown();                          // beim Unload/Stop

--*/

#pragma once

#include <string>

namespace httpscreen
{
    // Initialisiert den Logger. Erstellt das Verzeichnis (inkl. Elternpfad),
    // startet den Worker-Thread genau einmal. IDEMPOTENT + fehlertolerant:
    // Fehlt das Verzeichnis oder ist es nicht beschreibbar, bleibt
    // der Logger funktionsfaehig und beschraenkt sich auf OutputDebugString.
    // Default-Verzeichnis ohne Aufruf: C:\IddSampleDriver\logs.
    void LoggerInit(const std::wstring& logDir);

    // Fahrt den Worker-Thread sauber herunter (leert die Queue, schliesst die
    // Datei). Idempotent. Nach LoggerShutdown schreibt LoggerWrite nur noch
    // per OutputDebugString, bis LoggerInit erneut aufgerufen wird. Im Treiber
    // beim Device-Stop/Unload aufrufen (kein Thread-Ueberleben nach Unload).
    void LoggerShutdown();

    // Kern-API (Hot-Path-tauglich): formatiert am Aufrufer, reiht in den
    // Ring-Puffer ein (try_lock, nie blockierend) und gibt die Zeile sofort
    // per OutputDebugStringW aus. Bei vollem Puffer: Eintrag verwerfen +
    // Counter (der Worker meldet periodisch "N log entries dropped").
    // Fuer wiederkehrende Ereignisse pro Frame bitte LoggerAggregate/LOGAGG
    // verwenden (aggregiert pro Sekunde), NICHT LOG pro Frame!
    void LoggerWrite(const wchar_t* module, const char* fmt, ...);

    // Aggregations-Hilfe fuer wiederkehrende Ereignisse (Frame-Drops,
    // IDR-Requests, ...): zaehlt Ereignisse pro (module, eventKey) und
    // rauscht Hoechstens einmal pro Sekunde mit der Anzahl, z.B.
    //     LOGAGG(L"stream", L"dropped frames");   ->
    //     "[stream] dropped frames: 47 in last 1s"
    // Non-blocking (try_lock); ohne freien Slot wird das Ereignis mitgezaehlt
    // (verworfene Aggregat-Ereignisse gehen im Drop-Report ein).
    void LoggerAggregate(const wchar_t* module, const wchar_t* eventKey);
}

// Bequemes Makro: LOG(ModulWideLiteral, printfFormat, ...)
#define LOG(module, ...) ::httpscreen::LoggerWrite(module, __VA_ARGS__)

// fuer HRESULT / AMF_RESULT: loggt den Wert als Hex (z.B. HRESULT=0x80070005).
#define LOGHRESULT(module, hr) \
    ::httpscreen::LoggerWrite(module, "HRESULT=0x%08X", static_cast<unsigned long>(hr))

// Aggregiert Zaehlung pro Sekunde fuer wiederkehrende Ereignisse (kein
// Per-Frame-Logging!). Beispiel: LOGAGG(L"enc", L"idr requests");
#define LOGAGG(module, eventKey) ::httpscreen::LoggerAggregate(module, eventKey)
