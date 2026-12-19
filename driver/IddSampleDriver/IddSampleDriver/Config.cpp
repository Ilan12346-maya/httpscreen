#include "Config.h"

#define NOMINMAX
#include <windows.h>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cctype>

namespace httpscreen
{
    namespace
    {
        // File-scope Mutex synchronisiert Reload()/Snapshot(); Config selbst bleibt kopierbar.
        std::mutex s_configMutex;

        std::wstring Trim(const std::wstring& s)
        {
            size_t b = 0, e = s.size();
            while (b < e && iswspace(s[b])) ++b;
            while (e > b && iswspace(s[e - 1])) --e;
            return s.substr(b, e - b);
        }

        std::wstring ToLower(const std::wstring& s)
        {
            std::wstring r = s;
            std::transform(r.begin(), r.end(), r.begin(), ::towlower);
            return r;
        }

        bool GetInt(const std::wstring& v, int& out)
        {
            try { out = std::stoi(Trim(v)); return true; } catch (...) { return false; }
        }
        bool GetDouble(const std::wstring& v, double& out)
        {
            try { out = std::stod(Trim(v)); return true; } catch (...) { return false; }
        }
        bool GetBool(const std::wstring& v, bool& out)
        {
            std::wstring t = ToLower(Trim(v));
            if (t == L"1" || t == L"true" || t == L"yes" || t == L"on") { out = true; return true; }
            if (t == L"0" || t == L"false" || t == L"no" || t == L"off") { out = false; return true; }
            return false;
        }

        // Entfernt fuehrende BOM.
        void StripBom(std::wstring& s)
        {
            if (!s.empty() && s[0] == 0xFEFF) s.erase(s.begin());
        }
    }

    bool ReadFileText(const std::wstring& path, std::wstring& out)
    {
        // Erst als ANSI/UTF-8 lesen, dann nach UTF-16 wandeln (einfach, robust).
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return false;
        std::ostringstream ss;
        ss << ifs.rdbuf();
        std::string bytes = ss.str();
        int n = MultiByteToWideChar(CP_UTF8, 0, bytes.c_str(), (int)bytes.size(), nullptr, 0);
        if (n <= 0)
        {
            // Fallback: als UTF-16 lesen
            std::wifstream wifs(path);
            std::wstringstream ws;
            ws << wifs.rdbuf();
            out = ws.str();
            StripBom(out);
            return true;
        }
        out.resize(n);
        MultiByteToWideChar(CP_UTF8, 0, bytes.c_str(), (int)bytes.size(), &out[0], n);
        StripBom(out);
        return true;
    }

    bool Config::LoadFile(const std::wstring& path, Config& out)
    {
        std::wstring text;
        if (!ReadFileText(path, text))
            return false; // Datei fehlt -> Defaults behalten

        std::wstring section;
        std::wstringstream ss(text);
        std::wstring line;
        while (std::getline(ss, line))
        {
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            std::wstring t = Trim(line);
            if (t.empty() || t[0] == L'#' || t[0] == L';') continue;
            if (t.front() == L'[' && t.back() == L']')
            {
                section = ToLower(t.substr(1, t.size() - 2));
                continue;
            }
            size_t eq = t.find(L'=');
            if (eq == std::wstring::npos) continue;
            std::wstring key = ToLower(Trim(t.substr(0, eq)));
            std::wstring val = Trim(t.substr(eq + 1));

            if (section == L"stream")
            {
                int iv; double dv;
                if (key == L"port" && GetInt(val, iv)) out.stream.port = iv;
                else if (key == L"fps" && GetInt(val, iv)) out.stream.fps = iv;
                else if (key == L"bitrate" && GetInt(val, iv)) out.stream.bitrateKbps = iv;
                else if (key == L"bitrate_kbps" && GetInt(val, iv)) out.stream.bitrateKbps = iv;
                else if (key == L"max_bitrate_kbps" && GetInt(val, iv)) out.stream.maxBitrateKbps = iv;
                else if (key == L"scale" && GetDouble(val, dv)) out.stream.scale = dv;
                else if (key == L"gop" && GetInt(val, iv)) out.stream.gopFrames = iv;
                else if (key == L"gop_frames" && GetInt(val, iv)) out.stream.gopFrames = iv;
                else if (key == L"token") out.stream.token = val;
                else if (key == L"inactive_grace_ms" && GetInt(val, iv)) out.stream.inactiveGraceMs = iv;
            }
            else if (section == L"tls")
            {
                bool bv;
                if (key == L"enabled" && GetBool(val, bv)) out.tls.enabled = bv;
                else if (key == L"cert") out.tls.cert = val;
                else if (key == L"key") out.tls.key = val;
                else if (key == L"ca") out.tls.ca = val;
            }
            else if (section == L"paths" || section == L"dirs")
            {
                if (key == L"web") out.webRoot = val;
                else if (key == L"certs") out.certDir = val;
            }
        }

        out.iniPath = path;
        // Defaults fuer Pfade, falls nicht gesetzt: neben der ini.
        if (out.webRoot.empty()) out.webRoot = L"C:\\IddSampleDriver\\web";
        if (out.certDir.empty()) out.certDir = L"C:\\IddSampleDriver\\certs";
        return true;
    }

    bool Config::Reload()
    {
        Config fresh;
        bool ok = LoadFile(iniPath, fresh);
        std::lock_guard<std::mutex> lk(s_configMutex);
        if (ok)
        {
            stream = fresh.stream;
            tls = fresh.tls;
            webRoot = fresh.webRoot;
            certDir = fresh.certDir;
        }
        return ok;
    }

    Config Config::Snapshot() const
    {
        std::lock_guard<std::mutex> lk(s_configMutex);
        Config c;
        c.stream = stream;
        c.tls = tls;
        c.webRoot = webRoot;
        c.certDir = certDir;
        c.iniPath = iniPath;
        return c;
    }
}
