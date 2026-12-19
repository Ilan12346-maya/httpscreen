/*++

Copyright (c) httpscreen

Abstract:

    Implementierung des asynchronen Loggers (siehe Logger.h, claude3.md §4).

    Heisse-Regeln:
    - Der Producer-Pfad (LoggerWrite/LoggerAggregate) macht KEIN Datei-I/O und
      blockiert nie: formatieren auf dem Stack, Kopie in einen statischen
      Ring-Puffer (try_lock). Voll/contended => Eintrag verwerfen + Counter.
    - Ein Worker-Thread (BELOW_NORMAL) schreibt die Datei in Batches,
      rotiert bei > 5 MB nach httpscreen.log.1 und meldet periodisch
      verworfene Eintraege ("N log entries dropped").
    - Fehlt das Log-Verzeichnis oder ist es nicht beschreibbar, oeffnet der
      Worker die Datei nicht; der Logger laeuft dann als reiner
      OutputDebugString-Logger weiter (Retry-Versuch pro Tick). Kein Crash,
      kein Blockieren, keine nach aussen durchschlagende Exception.

    Encoding-Konvention:
    - Die Logdatei ist UTF-8 (ohne BOM). Nachricht-Formatstrings muessen
      ASCII sein; Modul-/Key-Namen duerfen Wide-Zeichen enthalten und werden
      fuer die Dateiausgabe nach UTF-8 konvertiert.
    - OutputDebugStringW bekommt die Zeile als UTF-16 (MultiByteToWideChar,
      CP_UTF8); Schlug die Konvertierung fehl, wird OutputDebugStringA
      verwendet.

    Zeitstempel/Thread-ID werden im Producer erfasst (Ereignis-Zeit), nicht
    im Worker - so bleibt das Log Zeilen-faithful auch bei Queue-Verzoege-rung.

Environment:

    Windows User-Mode Driver Framework 2 (UMDF), user-mode C++17, nur Win32.

--*/

#include "Logger.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <process.h> // _beginthreadex

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

namespace httpscreen
{
    namespace
    {
        constexpr size_t kQueueCapacity = 1024;              // Ring-Puffer-Slots
        constexpr size_t kMaxLogBytes = 5ull * 1024ull * 1024ull; // ~5 MB
        constexpr DWORD kWorkerTickMs = 200;                 // Worker-Schlafrhythmus
        constexpr ULONGLONG kReportWindowMs = 1000;          // Drop-/Aggregat-Fenster
        constexpr size_t kAggMaxSlots = 32;                  // Aggregations-Tabelle
        const wchar_t kLogFileName[] = L"httpscreen.log";

        // Ein Log-Eintrag, vollständig im Producer erfasst (Stack, kein Heap).
        struct LogEntry
        {
            char timestamp[32];  // "2026-12-18T12:12:18.135" (lokal, ISO-8601)
            unsigned long tid;   // Producer-Thread
            wchar_t module[24];
            char message[448];
        };

        // Aggregations-Slot: zaehlt Ereignisse pro (module, key).
        struct AggSlot
        {
            bool used;
            wchar_t module[24];
            wchar_t key[48];
            long long count;        // nur unter g_aggMutex
            ULONGLONG lastLoggedMs; // nur unter g_aggMutex
        };

        // ---------------- Zustand ----------------

        std::wstring g_logDir = L"C:\\IddSampleDriver\\logs";
        std::mutex g_stateMutex; // schuetzt g_logDir + Worker-Lifecycle
        HANDLE g_wakeEvent = nullptr;
        HANDLE g_workerThread = nullptr;
        volatile long g_workerRunning = 0;    // Interlocked
        volatile long g_shutdownRequested = 0; // Interlocked

        // Statischer Ring-Puffer: kein Heap im Hot Path, begrenzte Memories.
        struct RingQueue
        {
            LogEntry items[kQueueCapacity];
            size_t head;
            size_t count;
        };
        RingQueue g_ring = {};

        std::mutex g_queueMutex; // Producer: NUR try_lock; Worker: kurz halten
        volatile long g_dropped = 0;     // verworfene Log-Eintraege
        volatile long g_aggDropped = 0;  // verworfene Aggregat-Ereignisse

        AggSlot g_aggSlots[kAggMaxSlots] = {};
        std::mutex g_aggMutex;

        // ---------------- kleine Helfer ----------------

        void CopyWideTrunc(wchar_t* dst, size_t dstChars, const wchar_t* src)
        {
            if (dstChars == 0)
            {
                return;
            }
            dst[0] = L'\0';
            if (src == nullptr)
            {
                return;
            }
            size_t i = 0;
            for (; i + 1 < dstChars && src[i] != L'\0'; ++i)
            {
                dst[i] = src[i];
            }
            dst[i] = L'\0';
        }

        void BuildTimestamp(char* buf, size_t bufSize)
        {
            SYSTEMTIME st = {};
            GetLocalTime(&st);
            snprintf(buf, bufSize, "%04u-%02u-%02dT%02u:%02u:%02u.%03u",
                     static_cast<unsigned>(st.wYear),
                     static_cast<unsigned>(st.wMonth),
                     static_cast<unsigned>(st.wDay),
                     static_cast<unsigned>(st.wHour),
                     static_cast<unsigned>(st.wMinute),
                     static_cast<unsigned>(st.wSecond),
                     static_cast<unsigned>(st.wMilliseconds));
        }

        // Baut die komplette Zeile (UTF-8, mit \n) aus einem Eintrag.
        void AssembleLine(char* buf, size_t bufSize, const LogEntry& e)
        {
            char mod[160];
            mod[0] = '\0';
            if (e.module[0] != L'\0')
            {
                if (WideCharToMultiByte(CP_UTF8, 0, e.module, -1,
                                        mod, sizeof(mod), nullptr, nullptr) <= 0)
                {
                    mod[0] = '\0';
                }
            }
            snprintf(buf, bufSize, "[%s] [TID %lu] [%s] %s\n",
                     e.timestamp, e.tid, mod, e.message);
        }

        // Gibt eine Zeile immer per OutputDebugString aus (Fallback-Pfad).
        void OutputDebugLine(const LogEntry& e)
        {
            char line[1024];
            AssembleLine(line, sizeof(line), e);
            wchar_t wide[1024];
            const int wn = MultiByteToWideChar(CP_UTF8, 0, line, -1, wide, ARRAYSIZE(wide));
            if (wn > 0)
            {
                OutputDebugStringW(wide);
            }
            else
            {
                OutputDebugStringA(line);
            }
        }

        // Erzeugt alle Verzeichniskomponenten von `path` (Fehler ignoriert).
        void EnsureDirectoryExists(const std::wstring& path)
        {
            if (path.empty())
            {
                return;
            }

            std::wstring tmp = path;
            while (tmp.size() > 1 && (tmp.back() == L'\\' || tmp.back() == L'/'))
            {
                tmp.pop_back();
            }

            for (size_t i = 1; i < tmp.size(); ++i)
            {
                if (tmp[i] == L'\\' || tmp[i] == L'/')
                {
                    const wchar_t saved = tmp[i];
                    tmp[i] = L'\0';
                    CreateDirectoryW(tmp.c_str(), nullptr);
                    tmp[i] = saved;
                }
            }
            CreateDirectoryW(tmp.c_str(), nullptr);
        }

        std::wstring GetLogPathFor(const std::wstring& dir)
        {
            std::wstring d = dir;
            while (d.size() > 1 && (d.back() == L'\\' || d.back() == L'/'))
            {
                d.pop_back();
            }
            return d + L"\\" + kLogFileName;
        }

        // ---------------- Ring-Puffer (Producer-Seite) ----------------

        // Non-blocking: try_lock; bei Vollheit/Konflikt werfen + zaehlen.
        void EnqueueEntry(const LogEntry& e)
        {
            if (InterlockedCompareExchange(&g_workerRunning, 0, 0) == 0)
            {
                return; // kein Worker (nie initiiert / nach Shutdown) -> nur ODS
            }
            try
            {
                std::unique_lock<std::mutex> lk(g_queueMutex, std::try_to_lock);
                if (!lk.owns_lock())
                {
                    InterlockedIncrement(&g_dropped);
                    return;
                }
                if (g_ring.count >= kQueueCapacity)
                {
                    InterlockedIncrement(&g_dropped);
                    return;
                }
                g_ring.items[(g_ring.head + g_ring.count) % kQueueCapacity] = e;
                ++g_ring.count;
                lk.unlock();
                SetEvent(g_wakeEvent);
            }
            catch (...)
            {
                InterlockedIncrement(&g_dropped);
            }
        }

        // Leert den Ring in `out` (nur Worker; Lock wird kurz gehalten).
        void DrainRing(std::vector<LogEntry>& out)
        {
            std::lock_guard<std::mutex> lk(g_queueMutex);
            while (g_ring.count > 0)
            {
                out.push_back(g_ring.items[g_ring.head]);
                g_ring.head = (g_ring.head + 1) % kQueueCapacity;
                --g_ring.count;
            }
        }

        // ---------------- Aggregat (Producer + Worker) ----------------

        // g_aggMutex muss gehalten sein.
        AggSlot* FindOrAddAggSlot(const wchar_t* module, const wchar_t* key)
        {
            AggSlot* firstFree = nullptr;
            for (AggSlot& slot : g_aggSlots)
            {
                if (!slot.used)
                {
                    if (firstFree == nullptr)
                    {
                        firstFree = &slot;
                    }
                    continue;
                }
                if (wcscmp(slot.module, module) == 0 && wcscmp(slot.key, key) == 0)
                {
                    return &slot;
                }
            }
            if (firstFree == nullptr)
            {
                return nullptr; // Tabelle voll -> Ereignis zaehlen als dropped
            }
            firstFree->used = true;
            firstFree->count = 0;
            firstFree->lastLoggedMs = 0;
            CopyWideTrunc(firstFree->module, sizeof(firstFree->module) / sizeof(wchar_t), module);
            CopyWideTrunc(firstFree->key, sizeof(firstFree->key) / sizeof(wchar_t), key);
            return firstFree;
        }

        // Claimt ein Faelliges und baut den Melde-Eintrag.
        // g_aggMutex muss gehalten sein.
        LogEntry BuildAggEntry(AggSlot& slot, ULONGLONG now)
        {
            const long long n = slot.count;
            slot.count = 0;
            slot.lastLoggedMs = now;

            LogEntry e = {};
            BuildTimestamp(e.timestamp, sizeof(e.timestamp));
            e.tid = GetCurrentThreadId();
            CopyWideTrunc(e.module, sizeof(e.module) / sizeof(wchar_t), slot.module);
            char keyUtf8[128];
            keyUtf8[0] = '\0';
            if (WideCharToMultiByte(CP_UTF8, 0, slot.key, -1,
                                    keyUtf8, sizeof(keyUtf8), nullptr, nullptr) <= 0)
            {
                keyUtf8[0] = '\0';
            }
            snprintf(e.message, sizeof(e.message), "%s: %lld in last 1s", keyUtf8, n);
            return e;
        }

        // Sammelt alle Aggregat-Slots, deren 1s-Fenster abgelaufen ist.
        // Nur Worker.
        void FlushExpiredAggregates(ULONGLONG now, std::vector<LogEntry>& out)
        {
            std::lock_guard<std::mutex> lk(g_aggMutex);
            for (AggSlot& slot : g_aggSlots)
            {
                if (slot.used && slot.count > 0 &&
                    now - slot.lastLoggedMs >= kReportWindowMs)
                {
                    out.push_back(BuildAggEntry(slot, now));
                }
            }
        }

        // ---------------- Datei-Seite (nur Worker-Thread) ----------------

        HANDLE OpenLogFile(const std::wstring& dir)
        {
            EnsureDirectoryExists(dir); // idempotent; Fehler ignorieren
            const std::wstring path = GetLogPathFor(dir);
            return CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }

        // > 5 MB: vorhandene Datei nach .1 umbenennen (overwrite), neu anlegen.
        // Schlaegt das umbenennen fehl, wird die aktuelle Datei truncate-und-
        // weitergeschrieben (kein Datenstau, kein Blockieren).
        void RotateLogFile(HANDLE& hFile, const std::wstring& dir)
        {
            const std::wstring path = GetLogPathFor(dir);
            CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;

            const std::wstring rotated = path + L".1";
            if (MoveFileExW(path.c_str(), rotated.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))
            {
                hFile = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
            if (hFile == INVALID_HANDLE_VALUE)
            {
                hFile = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                    TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
        }

        void WriteEntryToFile(HANDLE& hFile, const std::wstring& dir, const LogEntry& e)
        {
            LARGE_INTEGER size = {};
            if (GetFileSizeEx(hFile, &size) &&
                size.QuadPart > static_cast<LONGLONG>(kMaxLogBytes))
            {
                RotateLogFile(hFile, dir);
                if (hFile == INVALID_HANDLE_VALUE)
                {
                    return;
                }
            }

            char line[1024];
            AssembleLine(line, sizeof(line), e);

            // Wichtig: WriteFile schreibt am aktuellen Datei-Pointer; frisch
            // geoeffnete Handles starten bei Offset 0 -> ans Ende springen.
            LARGE_INTEGER end = {};
            if (!SetFilePointerEx(hFile, end, nullptr, FILE_END))
            {
                return;
            }

            DWORD written = 0;
            WriteFile(hFile, line, static_cast<DWORD>(strlen(line)), &written, nullptr);
        }

        // Erzeugt einen Eintrag fuer Worker-eigene Meldungen (Drop-Report etc.).
        LogEntry MakeWorkerEntry(const char* message)
        {
            LogEntry e = {};
            BuildTimestamp(e.timestamp, sizeof(e.timestamp));
            e.tid = GetCurrentThreadId();
            CopyWideTrunc(e.module, sizeof(e.module) / sizeof(wchar_t), L"Logger");
            snprintf(e.message, sizeof(e.message), "%s", message);
            return e;
        }

        void ReportDropsAndEmit(HANDLE& hFile, const std::wstring& dir,
                                long dropped, long aggDropped)
        {
            if (dropped <= 0 && aggDropped <= 0)
            {
                return;
            }
            char msg[160];
            if (aggDropped > 0)
            {
                snprintf(msg, sizeof(msg), "%ld log entries dropped (%ld aggregated events dropped)",
                         dropped, aggDropped);
            }
            else
            {
                snprintf(msg, sizeof(msg), "%ld log entries dropped", dropped);
            }
            const LogEntry e = MakeWorkerEntry(msg);
            OutputDebugLine(e);
            if (hFile != INVALID_HANDLE_VALUE)
            {
                WriteEntryToFile(hFile, dir, e);
            }
        }

        // ---------------- Worker-Thread ----------------

        unsigned __stdcall LoggerWorkerProc(void*)
        {
            HANDLE hFile = INVALID_HANDLE_VALUE;
            std::wstring openDir;
            std::vector<LogEntry> batch;
            batch.reserve(256);
            ULONGLONG lastDropReportMs = 0;
            ULONGLONG lastAggSweepMs = GetTickCount64();
            bool startupReported = false;

            // Startmarker (nur ODS; Datei steht noch nicht).
            OutputDebugLine(MakeWorkerEntry("logger worker started (async file logging)"));

            for (;;)
            {
                if (InterlockedCompareExchange(&g_shutdownRequested, 0, 0) != 0)
                {
                    break;
                }

                WaitForSingleObject(g_wakeEvent, kWorkerTickMs);
                ResetEvent(g_wakeEvent);

                try
                {
                    // Aktuelles Verzeichnis holen (LoggerInit darf es geaendert
                    // haben); bei Wechsel Handle schliessen, naechster Öffnung
                    // oeffnet neu.
                    std::wstring dir;
                    {
                        std::lock_guard<std::mutex> lk(g_stateMutex);
                        dir = g_logDir;
                    }
                    if (dir != openDir)
                    {
                        if (hFile != INVALID_HANDLE_VALUE)
                        {
                            CloseHandle(hFile);
                            hFile = INVALID_HANDLE_VALUE;
                        }
                        openDir = dir;
                    }
                    if (hFile == INVALID_HANDLE_VALUE)
                    {
                        // Kann fehlschlagen (Verzeichnis fehlt/nicht
                        // beschreibbar): dann laeuft der Logger weiter als
                        // reiner ODS-Logger; naechster Tick probiert erneut.
                        hFile = OpenLogFile(openDir);
                    }

                    // Startmarker in die Datei, sobald sie erfolgreich geoeffnet
                    // wurde (hilft bei der Spike-Diagnose).
                    if (!startupReported && hFile != INVALID_HANDLE_VALUE)
                    {
                        startupReported = true;
                        const LogEntry e =
                            MakeWorkerEntry("logger started (async file logging)");
                        WriteEntryToFile(hFile, openDir, e);
                    }

                    // Queue leeren und schreiben.
                    batch.clear();
                    DrainRing(batch);
                    for (const LogEntry& e : batch)
                    {
                        if (hFile != INVALID_HANDLE_VALUE)
                        {
                            WriteEntryToFile(hFile, openDir, e);
                        }
                        else
                        {
                            InterlockedIncrement(&g_dropped);
                        }
                    }

                    const ULONGLONG now = GetTickCount64();

                    // Aggregat-Sweep ~1x/s: faellige Fenster melden.
                    if (now - lastAggSweepMs >= kReportWindowMs)
                    {
                        lastAggSweepMs = now;
                        batch.clear();
                        FlushExpiredAggregates(now, batch);
                        for (const LogEntry& e : batch)
                        {
                            OutputDebugLine(e);
                            if (hFile != INVALID_HANDLE_VALUE)
                            {
                                WriteEntryToFile(hFile, openDir, e);
                            }
                            else
                            {
                                InterlockedIncrement(&g_aggDropped);
                            }
                        }
                    }

                    // Drop-Report (throttled auf >= 1 s).
                    const long peekDropped = InterlockedCompareExchange(&g_dropped, 0, 0);
                    if (peekDropped > 0 && now - lastDropReportMs >= kReportWindowMs)
                    {
                        lastDropReportMs = now;
                        const long dropped = InterlockedExchange(&g_dropped, 0);
                        const long aggDropped = InterlockedExchange(&g_aggDropped, 0);
                        ReportDropsAndEmit(hFile, openDir, dropped, aggDropped);
                    }
                }
                catch (...)
                {
                    // Der Worker darf durch keine Exception sterben.
                }
            }

            // Shutdown: Rest-Queue final schreiben, Aggregat-Fluss, Report.
            try
            {
                std::wstring dir;
                {
                    std::lock_guard<std::mutex> lk(g_stateMutex);
                    dir = g_logDir;
                }
                if (hFile == INVALID_HANDLE_VALUE)
                {
                    hFile = OpenLogFile(dir);
                }
                batch.clear();
                DrainRing(batch);
                for (const LogEntry& e : batch)
                {
                    if (hFile != INVALID_HANDLE_VALUE)
                    {
                        WriteEntryToFile(hFile, dir, e);
                    }
                }
                FlushExpiredAggregates(GetTickCount64(), batch);
                for (const LogEntry& e : batch)
                {
                    if (hFile != INVALID_HANDLE_VALUE)
                    {
                        WriteEntryToFile(hFile, dir, e);
                    }
                }
                const long dropped = InterlockedExchange(&g_dropped, 0);
                const long aggDropped = InterlockedExchange(&g_aggDropped, 0);
                ReportDropsAndEmit(hFile, dir, dropped, aggDropped);
            }
            catch (...)
            {
            }

            if (hFile != INVALID_HANDLE_VALUE)
            {
                CloseHandle(hFile);
            }
            InterlockedExchange(&g_workerRunning, 0);
            return 0;
        }
    } // namespace

    // ---------------- oeffentliche API ----------------

    void LoggerInit(const std::wstring& logDir)
    {
        std::wstring dir;
        try
        {
            std::lock_guard<std::mutex> lk(g_stateMutex);
            if (!logDir.empty())
            {
                g_logDir = logDir;
            }
            dir = g_logDir;

            if (InterlockedCompareExchange(&g_workerRunning, 0, 0) != 0)
            {
                return; // Worker laeuft schon: Verzeichnis-Wechsel uebernimmt er selbst.
            }

            InterlockedExchange(&g_shutdownRequested, 0);
            if (g_wakeEvent == nullptr)
            {
                g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            }
            if (g_wakeEvent == nullptr)
            {
                return; // ODS-only-Modus
            }

            unsigned threadId = 0;
            HANDLE t = reinterpret_cast<HANDLE>(
                _beginthreadex(nullptr, 0, LoggerWorkerProc, nullptr, 0, &threadId));
            if (t == nullptr || t == INVALID_HANDLE_VALUE)
            {
                if (t != nullptr && t != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(t);
                }
                return; // ODS-only-Modus
            }
            SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
            g_workerThread = t;
            InterlockedExchange(&g_workerRunning, 1);
        }
        catch (...)
        {
            return;
        }

        // Ausserhalb des Locks: Verzeichnis anlegen. Schlaegt das fehl (oder
        // ist es nicht beschreibbar), bleibt der ODS-Fallback aktiv; der Worker
        // versucht bei jedem Tick erneut zu oeffnen.
        EnsureDirectoryExists(dir);
    }

    void LoggerShutdown()
    {
        HANDLE t = nullptr;
        try
        {
            std::lock_guard<std::mutex> lk(g_stateMutex);
            const bool everStarted =
                InterlockedCompareExchange(&g_shutdownRequested, 0, 0) != 0 ||
                InterlockedCompareExchange(&g_workerRunning, 0, 0) != 0;
            if (!everStarted)
            {
                return;
            }
            InterlockedExchange(&g_shutdownRequested, 1);
            t = g_workerThread;
            g_workerThread = nullptr;
        }
        catch (...)
        {
            return;
        }

        if (g_wakeEvent != nullptr)
        {
            SetEvent(g_wakeEvent);
        }
        if (t != nullptr)
        {
            // Der Worker leert die Queue und beendet sich selbst; max. ~2 s
            // warten, dann aufraeumen (Thread wird nicht/gefaehrlich
            // terminiert, er laeuft hoechstens noch den aktuellen Batch aus).
            WaitForSingleObject(t, 2000);
            CloseHandle(t);
        }
    }

    void LoggerWrite(const wchar_t* module, const char* fmt, ...)
    {
        if (fmt == nullptr)
        {
            return;
        }
        try
        {
            LogEntry e = {};
            BuildTimestamp(e.timestamp, sizeof(e.timestamp));
            e.tid = GetCurrentThreadId();
            CopyWideTrunc(e.module, sizeof(e.module) / sizeof(wchar_t), module);

            va_list args;
            va_start(args, fmt);
            vsnprintf(e.message, sizeof(e.message), fmt, args);
            va_end(args);
            e.message[sizeof(e.message) - 1] = '\0';

            OutputDebugLine(e); // immer sofort, auch ohne Worker
            EnqueueEntry(e);    // No-op ohne Worker; bei Vollheit: Count++
        }
        catch (...)
        {
            // Logger wirft nie.
        }
    }

    void LoggerAggregate(const wchar_t* module, const wchar_t* eventKey)
    {
        if (module == nullptr || eventKey == nullptr)
        {
            return;
        }
        try
        {
            std::unique_lock<std::mutex> lk(g_aggMutex, std::try_to_lock);
            if (!lk.owns_lock())
            {
                InterlockedIncrement(&g_aggDropped);
                return;
            }

            AggSlot* slot = FindOrAddAggSlot(module, eventKey);
            if (slot == nullptr)
            {
                InterlockedIncrement(&g_aggDropped);
                return;
            }
            ++slot->count;

            const ULONGLONG now = GetTickCount64();
            if (slot->count > 0 && now - slot->lastLoggedMs >= kReportWindowMs)
            {
                // Fenster abgelaufen: zaehlen, melden, Lock frueh freigeben.
                LogEntry e = BuildAggEntry(*slot, now);
                lk.unlock();
                OutputDebugLine(e);
                EnqueueEntry(e);
            }
        }
        catch (...)
        {
            InterlockedIncrement(&g_aggDropped);
        }
    }
} // namespace httpscreen
