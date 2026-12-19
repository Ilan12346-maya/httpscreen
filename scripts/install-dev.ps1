#requires -Version 5.1
<#
.SYNOPSIS
  httpscreen – Dev-Installation: Deploy nach C:\IddSampleDriver, Token, ACLs,
  Firewall und (optional, nur mit -Install) Testsigning + Treiber-Installation.

.DESCRIPTION
  Idempotentes Setup-Skript für den httpscreen-Dev-Betrieb.
  Ausführen als ADMINISTRATOR. Verbindliche Entscheidungen: claude2.md §2
  (Token, PFX/ACLs, Web-Client), CLAUDE.md §5.9 (ACLs auf C:\IddSampleDriver\).

  Automatisch (auch ohne Schalter):
    1. Optional: DLL + Katalog neu signieren (-SkipSign überspringt das;
       die Baseline-DLL ist bereits test-signiert, siehe claude2.md §1).
    2. Deploy nach C:\IddSampleDriver\:
         driver\    IddSampleDriver.dll + .inf (+ .cat falls vorhanden)
         certs\     ca.crt, server.crt, server.key, server.pfx
                    (ca.key = CA-Privatschlüssel bleibt IM Repo und wird nie
                    deployed; config\certs\ ist gitignored, CLAUDE.md §2)
         web\       index.html + Assets
         logs\      leer (Treiber-Logging, CLAUDE.md §5.10)
         option.txt flach ins Wurzelverzeichnis – der Treiber liest sie
                    hartkodiert von dort (Driver.cpp: loadOptions)
         httpscreen.ini  kopiert, [tls]-Pfade umgeschrieben, Token eingesetzt
    3. Token (claude2.md §2 #2): zufällig ≥ 128 Bit (hier 256), Base64url,
       in [stream] token = geschrieben. Wird nie geloggt, nur Konsole + ini.
       Bei erneutem Lauf wird ein vorhandenes Token wiederverwendet.
    4. ACLs: Das Treiber-Konto (LOCAL SERVICE, s. Abschnitt 7) darf lesen
       (ini, web, certs, option.txt, driver\) und NUR in logs\ schreiben.
       Private Keys (server.key, *.pfx): nur Treiber-Konto + SYSTEM/Admins,
       Vererbung deaktiviert → für alle anderen Benutzer kein Zugriff.
    5. Firewall: Inbound-Regel "httpscreen TCP 9900", idempotent
       (vorhandene Rule wird nicht dupliziert).
    6. Ausgabe: Tablet-URL mit Token.

  Nur mit -Install (ohne -Install werden die Schritte NUR ANGEZEIGT, damit der
  User sie bewusst ausführt – CLAUDE.md §2: kein UAC/testsigning/Reboot ohne
  explizite Entscheidung):
    a) bcdedit /set testsigning on     (falls noch aus; Secure Boot muss AUS sein)
    b) pnputil /add-driver <deployte INF> /install
    b2) devcon install <deployte INF> root\IddSampleDriver
                                       (Root-Geraet-Instanz erzeugen – pnputil
                                        staged nur, erzeugt kein Geraet!)
    c) Restart-Computer                (nur wenn testsigning zuerst aktiviert
                                        wurde; mit Rückfrage, da ein Reboot
                                        nicht rückgängig zu machen ist)

.PARAMETER ConfigDir  Zielverzeichnis. Default: C:\IddSampleDriver
.PARAMETER SkipSign   Signieren überspringen (Baseline-DLL ist bereits test-signiert).
.PARAMETER Install    Testsigning + Treiber-Install + ggf. Reboot ausführen.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\install-dev.ps1
  Nur Deploy + Token + ACLs + Firewall; die Installationsschritte werden nur
  angezeigt.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\install-dev.ps1 -Install
  Zusätzlich: testsigning an, pnputil-Installation, Reboot-Rückfrage.

.NOTES
  Voraussetzungen: WDK installiert, Build erfolgreich (scripts\build-driver.ps1),
  Secure Boot AUS, Administrator-Rechte.
  Frühere Version: -SkipInstall (Installation war ohne Schalter Default).
  Jetzt inverse Semantik: nur mit -Install wird installiert, sonst nur angezeigt.
#>
param(
  [string]$ConfigDir = 'C:\IddSampleDriver',
  [switch]$SkipSign,
  [switch]$Install
)

$ErrorActionPreference = 'Stop'

# --- Hilfsfunktionen ----------------------------------------------------------

function Assert-Admin {
  $principal = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
  if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Bitte als Administrator ausführen (Rechtsklick -> "Als Administrator ausführen").'
  }
}

function New-RandomToken {
  <#
    Zufälliges Token: 32 Bytes = 256 Bit (Anforderung >= 128 Bit, claude2.md §2 #2),
    Base64url ohne Padding: '+' -> '-', '/' -> '_', '='-Padding abgeschnitten.
    Ergebnis: 43 Zeichen.
  #>
  param([int]$Bytes = 32)
  $buf = New-Object byte[] $Bytes
  [System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($buf)
  return [Convert]::ToBase64String($buf).TrimEnd('=').Replace('+', '-').Replace('/', '_')
}

function Set-IniValue {
  <#
    Setzt "Key = Value" in der Sektion [Section] einer Ini-Zeilenarray.
    Exists der Key nicht, wird er direkt nach dem Sektions-Header eingefügt.
    Gibt das vollständige Zeilenarray zurück.
  #>
  param(
    # NICHT Mandatory: [Parameter(Mandatory)][string[]] wirft in PowerShell
    # "leere Zeichenfolge nicht erlaubt", sobald das Array LEERE ELEMENTE
    # enthält – und die ini hat Leerzeilen!
    [string[]]$Lines,
    [Parameter(Mandatory)][string]$Section,
    [Parameter(Mandatory)][string]$Key,
    [Parameter(Mandatory)][AllowEmptyString()][string]$Value
  )
  if ($null -eq $Lines -or $Lines.Count -eq 0) { throw 'Set-IniValue: Lines ist leer.' }
  $header = "[$Section]"
  $out = New-Object System.Collections.ArrayList
  $inSection = $false
  $keyFound = $false
  $afterHeaderPos = -1

  for ($i = 0; $i -lt $Lines.Count; $i++) {
    $line = $Lines[$i]
    if ($line -match '^\s*\[') {
      $inSection = ($line.Trim() -eq $header)
      [void]$out.Add($line)
      if ($inSection) { $afterHeaderPos = $out.Count }
      continue
    }
    if ($inSection -and ($line -match ('^\s*' + [regex]::Escape($Key) + '\s*='))) {
      [void]$out.Add("$Key = $Value")
      $keyFound = $true
      continue
    }
    [void]$out.Add($line)
  }

  if (-not $keyFound) {
    if ($afterHeaderPos -lt 0) { throw "Set-IniValue: Sektion [$Section] nicht gefunden." }
    [void]$out.Insert($afterHeaderPos, "$Key = $Value")
  }
  return [string[]]$out.ToArray()
}

function Get-LanIp {
  <# IPv4 der Schnittstelle mit Default-Route (grob: "die LAN-IP des Hosts"). #>
  $ip = $null
  try {
    $route = Get-NetRoute -DestinationPrefix '0.0.0.0/0' -AddressFamily IPv4 -ErrorAction Stop |
      Sort-Object RouteMetric | Select-Object -First 1
    if ($route) {
      $ip = (Get-NetIPAddress -InterfaceIndex $route.ifIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue |
        Where-Object { $_.IPAddress -notlike '169.254.*' } | Select-Object -First 1).IPAddress
    }
  } catch { }
  if (-not $ip) {
    $ip = (Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
      Where-Object {
        $_.IPAddress -notlike '127.*' -and
        $_.IPAddress -notlike '169.254.*' -and
        $_.PrefixOrigin -ne 'WellKnown'
      } | Select-Object -First 1).IPAddress
  }
  return $ip
}

function Invoke-Icacls {
  param([Parameter(Mandatory)][string[]]$Arguments)
  $output = & icacls @Arguments 2>&1
  if ($LASTEXITCODE -ne 0) {
    throw "icacls fehlgeschlagen (Exit $LASTEXITCODE):`n  icacls $($Arguments -join ' ')`n  $($output -join ' ')"
  }
}

# --- 0) Preconditions ----------------------------------------------------------

Assert-Admin

$root = Split-Path $PSScriptRoot -Parent
$proj = Join-Path $root 'driver\IddSampleDriver\IddSampleDriver'
# WDK/MSBuild legt OutDir (DLL/INF/CAT) solution-level ab (driver\IddSampleDriver\x64\Release),
# die Objekte (IntDir) projekt-level. BEIDES pruefen (robust gegen Pfad-Unterschiede).
$out = $null
foreach ($cand in @((Join-Path $root 'driver\IddSampleDriver\x64\Release'), (Join-Path $proj 'x64\Release'))) {
  if (Test-Path (Join-Path $cand 'IddSampleDriver.dll')) { $out = $cand; break }
}
if (-not $out) { $out = Join-Path $root 'driver\IddSampleDriver\x64\Release' }

$dll = Join-Path $out 'IddSampleDriver.dll'
$inf = Join-Path $out 'IddSampleDriver.inf'
$cat = Join-Path $out 'IddSampleDriver.cat'
if (-not (Test-Path $dll)) {
  throw "Build fehlt: $dll – erst scripts\build-driver.ps1 ausführen."
}

$auto   = New-Object System.Collections.ArrayList  # was automatisch geschah
$manual = New-Object System.Collections.ArrayList  # was der User manuell tun muss

Write-Host '=== httpscreen Dev-Install ===' -ForegroundColor Cyan
Write-Host "Repo:  $root"
Write-Host "Ziel:  $ConfigDir"
Write-Host ''

# --- 1) Signieren (optional, -SkipSign überspringen) ----------------------------
# Hinweis claude2.md §1: Die Baseline-DLL ist bereits test-signiert
# (CN="WDKTestCert <user>"). Dieser Schritt signiert zusätzlich/erneut mit einem
# eigenen Dev-Zertifikat und ist deshalb unkritisch wiederholbar.
if (-not $SkipSign) {
  $certDir = Join-Path $root '.certs'
  New-Item -ItemType Directory -Force $certDir | Out-Null
  $subject = 'CN=httpscreen-dev'
  $cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object { $_.Subject -eq $subject } | Select-Object -First 1
  if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject `
      -CertStoreLocation Cert:\LocalMachine\My -KeyExportPolicy Exportable `
      -NotAfter (Get-Date).AddYears(5)
    Write-Host 'Signatur-Zertifikat erstellt (CN=httpscreen-dev).' -ForegroundColor Green
  }
  $cer = Join-Path $certDir 'httpscreen-dev.cer'
  Export-Certificate -Cert $cert -FilePath $cer -Force | Out-Null
  # Import-Certificate nimmt -FilePath (nicht -Cert wie Export-Certificate).
  # '-Cert' wurde per Praefix auf '-CertStoreLocation' gematcht -> "mehrfach angegeben".
  Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
  Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher | Out-Null

  $kits = "${env:ProgramFiles(x86)}\Windows Kits\10"
  $signtool = Get-ChildItem "$kits\bin\*\x64\signtool.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1
  $inf2cat = Get-ChildItem "$kits\bin\*\x64\inf2cat.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1

  if ($signtool) {
    if ($inf2cat) {
      & $inf2cat.FullName /driver:"$proj" /os:10_x64 | Out-Host
    } else {
      Write-Host 'WARNUNG: inf2cat.exe nicht gefunden – kein Katalog (IddSampleDriver.cat) wird erzeugt.' -ForegroundColor Yellow
    }
    & $signtool.FullName sign /fd SHA256 /sha1 $cert.Thumbprint /s My $dll | Out-Host
    if (Test-Path $cat) {
      & $signtool.FullName sign /fd SHA256 /sha1 $cert.Thumbprint /s My $cat | Out-Host
    }
    Write-Host 'Signiert (DLL' + $(if (Test-Path $cat) { ' + Katalog' }) + ').' -ForegroundColor Green
    [void]$auto.Add('Signierung mit eigenem Dev-Zertifikat (signtool)')
  } else {
    Write-Host 'WARNUNG: signtool.exe nicht gefunden – Signierung übersprungen.' -ForegroundColor Yellow
    Write-Host '         Die Baseline-DLL ist bereits test-signiert (claude2.md §1); Deploy läuft trotzdem.' -ForegroundColor Yellow
  }
} else {
  Write-Host 'Signierung übersprungen (-SkipSign) – Baseline-DLL ist bereits test-signiert.' -ForegroundColor Yellow
}

# --- 1b) Signatur-Zertifikat vertrauen machen (unabhaengig von -SkipSign) ---------
# Der Build signiert die DLL mit WDKTestCert (Test-Zertifikat, self-signed). Damit
# Windows den Treiber auch im testsigning-Modus LADET, muss dieses Zertifikat im
# Vertrauensspeicher liegen – sonst "code integrity"-Fehler beim Laden (Treiber
# erscheint nicht / pnputil oder WUDFHost verweigert). WDKTestCert ist self-signed
# -> gehoert in "Trusted Root Certification Authorities". Idempotent (ueberspringt
# vorhandene). Laeuft AUCH bei -SkipSign, weil es das Vertrauen in die vorhandene
# Build-Signatur herstellt, nicht eine neue Signatur erzeugt.
$signCert = (Get-AuthenticodeSignature $dll -ErrorAction SilentlyContinue).SignerCertificate
if ($signCert) {
  Write-Host "Treiber-Signatur-Zertifikat: $($signCert.Subject)" -ForegroundColor Cyan
  foreach ($storeName in @('Root', 'TrustedPublisher')) {
    $store = New-Object System.Security.Cryptography.X509Certificates.X509Store($storeName, 'LocalMachine')
    try {
      $store.Open('ReadWrite')
      $exists = $store.Certificates | Where-Object { $_.Thumbprint -eq $signCert.Thumbprint }
      if (-not $exists) {
        $store.Add($signCert)
        Write-Host "  Zertifikat -> LocalMachine\$storeName eingefuegt." -ForegroundColor Green
      } else {
        Write-Host "  LocalMachine\$storeName : bereits vorhanden (idempotent)." -ForegroundColor Green
      }
    } finally {
      $store.Close()
    }
  }
  [void]$auto.Add("Signatur-Zertifikat ($($signCert.Subject)) vertraut (Root + TrustedPublisher)")
} else {
  Write-Host 'WARNUNG: keine Signatur der DLL gefunden – Zertifikat nicht importiert.' -ForegroundColor Yellow
  [void]$manual.Add('DLL ist unklar signiert; Treiber laedt ggf. nicht. Signer pruefen.')
}

# --- 2) Zielverzeichnis anlegen --------------------------------------------------

$dirDriver = Join-Path $ConfigDir 'driver'
$dirCerts  = Join-Path $ConfigDir 'certs'
$dirWeb    = Join-Path $ConfigDir 'web'
$dirLogs   = Join-Path $ConfigDir 'logs'
New-Item -ItemType Directory -Force -Path $ConfigDir, $dirDriver, $dirCerts, $dirWeb, $dirLogs | Out-Null
Write-Host "Verzeichnisse sichergestellt: driver\, certs\, web\, logs\" -ForegroundColor Green
[void]$auto.Add("Verzeichnisse in $ConfigDir (driver, certs, web, logs)")

# --- 3) Treiber deployen ---------------------------------------------------------

$deployedDriverFiles = @('IddSampleDriver.dll', 'IddSampleDriver.inf')
Copy-Item $dll $dirDriver -Force
Copy-Item $inf $dirDriver -Force
if (Test-Path $cat) {
  Copy-Item $cat $dirDriver -Force
  $deployedDriverFiles += 'IddSampleDriver.cat'
}

# option.txt: Der Treiber liest sie hartkodiert unter C:\IddSampleDriver\option.txt
# (Driver.cpp: loadOptions("C:\\IddSampleDriver\\option.txt")) – deshalb FLACH ins
# Wurzelverzeichnis, nicht in driver\.
$optionSrc = Join-Path $root 'driver\IddSampleDriver\option.txt'
if (Test-Path $optionSrc) {
  Copy-Item $optionSrc $ConfigDir -Force
} else {
  Write-Host "WARNUNG: option.txt fehlt ($optionSrc) – der Treiber fällt auf Standardoptionen zurück." -ForegroundColor Yellow
}

Write-Host "Treiber deployt: $($deployedDriverFiles -join ', ') -> $dirDriver" -ForegroundColor Green
[void]$auto.Add("Treiber ($($deployedDriverFiles -join ', ')) + option.txt")

# --- 4) Zertifikate erzeugen (falls fehlend/veraltete SANs) + deployen ------------
# WICHTIG: nur die aufgeführten Dateien. ca.key (CA-Privatschlüssel) bleibt IM
# Repo (config\certs\ ist gitignored, CLAUDE.md §2) und wird NIE deployed.
$repoCerts = Join-Path $root 'config\certs'
$certFiles = @('ca.crt', 'server.crt', 'server.key', 'server.pfx')
$needMakeCert = $false
foreach ($f in $certFiles) {
  if (-not (Test-Path (Join-Path $repoCerts $f))) { $needMakeCert = $true; break }
}
$lanIpForCert = Get-LanIp
if (-not $needMakeCert -and $lanIpForCert) {
  try {
    $srvCert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 (Join-Path $repoCerts 'server.crt')
    $sanExt = $srvCert.Extensions | Where-Object { $_.Oid.Value -eq '2.5.29.17' } | Select-Object -First 1
    $sanText = if ($sanExt) { $sanExt.Format($false) } else { '' }
    if ($sanText -notmatch [regex]::Escape($lanIpForCert)) {
      Write-Host "Zertifikat-SANs enthalten aktuelle LAN-IP ($lanIpForCert) nicht – erzeuge neu..." -ForegroundColor Yellow
      $needMakeCert = $true
    }
  } catch {
    $needMakeCert = $true
  }
}
if ($needMakeCert) {
  $nodeCmd = Get-Command node -ErrorAction SilentlyContinue
  $makeCert = Join-Path $root 'scripts\make-cert.mjs'
  if ($nodeCmd -and (Test-Path $makeCert)) {
    Write-Host 'Erzeuge lokale CA + Server-Zertifikat (scripts\make-cert.mjs)...' -ForegroundColor Cyan
    & $nodeCmd.Source $makeCert 2>&1 | Out-Host
    if ($LASTEXITCODE -ne 0) {
      Write-Host "WARNUNG: make-cert.mjs fehlgeschlagen (Exit $LASTEXITCODE)." -ForegroundColor Yellow
    } else {
      [void]$auto.Add("Zertifikate automatisch erzeugt (inkl. SAN $lanIpForCert)")
    }
  } else {
    Write-Host 'WARNUNG: node oder scripts\make-cert.mjs nicht gefunden – Zertifikate nicht erzeugt.' -ForegroundColor Yellow
  }
}

$missingCerts = @()
foreach ($f in $certFiles) {
  $src = Join-Path $repoCerts $f
  if (Test-Path $src) {
    Copy-Item $src $dirCerts -Force
  } else {
    $missingCerts += $f
  }
}
if ($missingCerts.Count -gt 0) {
  Write-Host "WARNUNG: Diese Certs fehlen in $repoCerts : $($missingCerts -join ', ')" -ForegroundColor Yellow
  Write-Host '         Erst "node scripts\make-cert.mjs" ausführen und erneut laufen.' -ForegroundColor Yellow
  [void]$manual.Add("Fehlende Zertifikate erzeugen: node scripts\make-cert.mjs")
}
$deployedCerts = $certFiles | Where-Object { Test-Path (Join-Path $dirCerts $_) }
if ($deployedCerts) {
  Write-Host "Zertifikate deployt: $($deployedCerts -join ', ') -> $dirCerts" -ForegroundColor Green
  [void]$auto.Add("Zertifikate ($($deployedCerts -join ', ')); ca.key bleibt im Repo")
}

# --- 4b) TLS-CA vertraut machen (Idempotent per Thumbprint) -------------------------
# Browser, curl und iPads vertrauen https://<host>:<port> erst, wenn die TLS-CA im
# Root-Store liegt. Bisher fehlte dieser Import komplett (nur das Code-Signatur-
# Zertifikat CN=httpscreen-dev wurde importiert) -> Chain-Verifikation scheiterte
# (curl exit 60, Browser-Warnung). CA-Wechsel (neue make-cert-Laeufe) werden per
# Thumbprint erkannt und dann erneut importiert.
try {
  $caPath = Join-Path $repoCerts 'ca.crt'
  if (Test-Path $caPath) {
    $caCert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 $caPath
    $inMachineRoot = [bool](Get-ChildItem Cert:\LocalMachine\Root -ErrorAction SilentlyContinue |
      Where-Object { $_.Thumbprint -eq $caCert.Thumbprint })
    if (-not $inMachineRoot) {
      Import-Certificate -FilePath $caPath -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
      Write-Host "TLS-CA importiert: LocalMachine\Root (Thumb $($caCert.Thumbprint))." -ForegroundColor Green
      [void]$auto.Add("TLS-CA ($($caCert.Subject)) im Root-Store vertraut")
    } else {
      Write-Host "TLS-CA bereits im Root-Store (idempotent, Thumb $($caCert.Thumbprint))." -ForegroundColor Green
    }
    $inUserRoot = [bool](Get-ChildItem Cert:\CurrentUser\Root -ErrorAction SilentlyContinue |
      Where-Object { $_.Thumbprint -eq $caCert.Thumbprint })
    if (-not $inUserRoot) {
      Import-Certificate -FilePath $caPath -CertStoreLocation Cert:\CurrentUser\Root | Out-Null
    }
  }
} catch {
  Write-Host "WARNUNG: TLS-CA-Import fehlgeschlagen: $($_.Exception.Message)" -ForegroundColor Yellow
}

# --- 5) Web-Client deployen ------------------------------------------------------
# claude2.md §2 #4: Datei aus C:\IddSampleDriver\web\ (eingebetteter Minimal-
# Fallback kommt erst nach Stufe B – hier nur die Datei).
$webSrc = Join-Path $root 'web'
if (Test-Path (Join-Path $webSrc 'index.html')) {
  Copy-Item (Join-Path $webSrc '*') $dirWeb -Recurse -Force
  Write-Host "Web-Client deployt -> $dirWeb" -ForegroundColor Green
  [void]$auto.Add("Web-Client (index.html + Assets) -> $dirWeb")
} else {
  Write-Host "WARNUNG: web\index.html fehlt – Web-Client nicht deployed." -ForegroundColor Yellow
  [void]$manual.Add('web\index.html fehlt im Repo – Web-Client fehlt unter C:\IddSampleDriver\web\')
}

# --- 6) Config: httpscreen.ini + Token ------------------------------------------

$iniSrc = Join-Path $root 'config\httpscreen.ini'
$iniDst = Join-Path $ConfigDir 'httpscreen.ini'
if (-not (Test-Path $iniSrc)) { throw "Config fehlt: $iniSrc" }

$lines = [System.IO.File]::ReadAllLines($iniSrc)  # UTF-8 (ohne BOM), wie im Repo

# Token (claude2.md §2 #2): Default an, zufällig >= 128 Bit, Base64url.
# Idempotent: ein in der ZIEL-ini vorhandenes Token wird wiederverwendet,
# damit ein erneuter Lauf die Tablet-URL nicht ändert.
# Nie loggen – nur Konsole (am Ende) + ini.
$existingToken = ''
if (Test-Path $iniDst) {
  $inStream = $false
  foreach ($l in [System.IO.File]::ReadAllLines($iniDst)) {
    if ($l -match '^\s*\[') { $inStream = ($l.Trim() -eq '[stream]'); continue }
    if ($inStream -and $l -match '^\s*token\s*=\s*(\S+)') { $existingToken = $Matches[1]; break }
  }
}
if ($existingToken) {
  $token = $existingToken
  Write-Host "Token aus vorhandener $iniDst übernommen (idempotent)." -ForegroundColor Green
} else {
  $token = New-RandomToken
  Write-Host 'Neues Zufalls-Token erzeugt (256 Bit, Base64url).' -ForegroundColor Green
}
$lines = Set-IniValue -Lines $lines -Section 'stream' -Key 'token' -Value $token

# [tls]-Pfade absolut auf das Installationsverzeichnis umschreiben.
# (Die Repo-ini erlaubt relative Pfade; absolut ist eindeutig und funktioniert,
#  egal ob der Treiber relativ oder absolut auflöst.)
$lines = Set-IniValue -Lines $lines -Section 'tls' -Key 'enabled' -Value '1'
$lines = Set-IniValue -Lines $lines -Section 'tls' -Key 'cert' -Value (Join-Path $dirCerts 'server.crt')
$lines = Set-IniValue -Lines $lines -Section 'tls' -Key 'key'  -Value (Join-Path $dirCerts 'server.key')
$lines = Set-IniValue -Lines $lines -Section 'tls' -Key 'ca'   -Value (Join-Path $dirCerts 'ca.crt')

# Ohne BOM zurückschreiben (INI-Parser in Treiber/Devserver könnten am BOM scheitern)
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllLines($iniDst, $lines, $utf8NoBom)
Write-Host "Config geschrieben: $iniDst (Token gesetzt, [tls]-Pfade absolut)" -ForegroundColor Green
[void]$auto.Add("httpscreen.ini (Token + absolute [tls]-Pfade) -> $iniDst")

# Port für URL/Firewall-Hinweis aus der finalen ini lesen
$iniText = $lines -join "`n"
$port = '9900'
if ($iniText -match '(?m)^\s*port\s*=\s*(\d+)') { $port = $Matches[1] }

# --- 7) ACLs (CLAUDE.md §5.9, claude2.md §2 #3) ----------------------------------
# Konto-Modell:
#   UMDF-2.x-Treiber laufen im Prozess WUDFHost.exe, gestartet vom Dienst
#   "Windows Driver Foundation - User-mode Driver Framework" (Dienstname: wudfsvc).
#   Dessen Standard-Konto ist  NT AUTHORITY\LOCAL SERVICE  (SID S-1-5-19) –
#   das ist hier das "Treiber-Konto". Nachprüfen:  sc.exe qc wudfsvc
#   (Zeile SERVICE_START_NAME). Falls ein anderer konfiguriert ist, die SID
#   $sidLocalService anpassen.
#
#   Bewusst SID-basiert (*S-1-5-...), damit das Skript auf jeder Sprachversion
#   von Windows funktioniert (kontolocale Namen wären fragil).
#
# ACL-Setzung:
#   C:\IddSampleDriver\       SYSTEM=F, Administrators=F, LOCAL SERVICE=RX
#                             (nur traversal, OHNE Vererbung auf Kinder)
#                             → Andere Benutzer/Gruppen haben gar keinen ACE.
#   option.txt, httpscreen.ini  LOCAL SERVICE=R   (Treiber liest Config)
#   driver\                   LOCAL SERVICE=(OI)(CI)RX
#                             (WUDFHost lädt die Treiber-DLL ALS LocalService –
#                              ohne Leserecht schlägt das Laden fehl!)
#   web\, certs\              LOCAL SERVICE=(OI)(CI)RX  (lesen: ini/web/certs)
#   logs\                     LOCAL SERVICE=(OI)(CI)M   (schreiben: nur logs\)
#   certs\server.key/.pfx     Vererbung AUS + nur SYSTEM=F, Admins=F, LS=R
#                             → "private keys nur für das Treiber-Konto,
#                                andere Users denied" (claude2.md §2 #3: der
#                                echte Schutz ist die ACL, nicht das PFX-Passwort)
$sidSystem       = '*S-1-5-18'     # NT AUTHORITY\SYSTEM
$sidAdmins       = '*S-1-5-32-544' # BUILTIN\Administrators
$sidLocalService = '*S-1-5-19'     # NT AUTHORITY\LOCAL SERVICE == Treiber-Konto (WUDFHost)

# Reihenfolge: ERST alle Kinder-ACLs, Wurzel-Lockdown ZULETZT. So bleibt bei
# erneutem Lauf (und in jedem Kontext mit Admin-Rechten) über die vererbten
# ACEs Zugriff auf alle Kinder; die Wurzel wird erst dichtgemacht, wenn alle
# expliziten ACEs gesetzt sind.

# Einzelne Dateien, die der Treiber liest:
foreach ($f in @((Join-Path $ConfigDir 'option.txt'), $iniDst)) {
  if (Test-Path $f) {
    Invoke-Icacls @($f, '/grant:r', "${sidLocalService}:R")
  }
}

# Treiber-DLL/INF: LOCAL SERVICE muss laden können (läuft als LocalService).
Invoke-Icacls @($dirDriver, '/grant:r', "${sidLocalService}:(OI)(CI)RX")

# Lesen: web\ + certs\
Invoke-Icacls @($dirWeb,   '/grant:r', "${sidLocalService}:(OI)(CI)RX")
Invoke-Icacls @($dirCerts, '/grant:r', "${sidLocalService}:(OI)(CI)RX")

# Schreiben: NUR logs\
Invoke-Icacls @($dirLogs, '/grant:r', "${sidLocalService}:(OI)(CI)M")

# Private Keys hart zusperren: Vererbung aus + ausschließlich diese drei Konten
# -> für alle anderen Benutzer/Gruppen (z. B. Users) ist damit KEIN Zugriff
# mehr möglich ("andere Users denied").
foreach ($keyFile in @('server.key', 'server.pfx')) {
  $p = Join-Path $dirCerts $keyFile
  if (Test-Path $p) {
    Invoke-Icacls @($p, '/inheritance:r', '/grant:r',
      "${sidSystem}:F", "${sidAdmins}:F", "${sidLocalService}:R")
  }
}

# Zuletzt: Wurzel verriegeln – vorhandene Vererbungs-ACEs (z. B. von C:\ mit
# Users-Lesezugriff) entfernen, dann nur die drei Konten setzen.
# LOCAL SERVICE bekommt RX OHNE (OI)(CI): traversieren ja, aber nichts
# zusätzlich vererben – die Kinder-ACLs oben sind die bewusste Ausnahme.
Invoke-Icacls @($ConfigDir, '/inheritance:r', '/grant:r',
  "${sidSystem}:(OI)(CI)F", "${sidAdmins}:(OI)(CI)F", "${sidLocalService}:RX")

Write-Host 'ACLs gesetzt (Treiber-Konto = LOCAL SERVICE: lesen; logs\: schreiben;' -ForegroundColor Green
Write-Host 'private Keys nur LOCAL SERVICE/SYSTEM/Admins). Verifizieren: icacls C:\IddSampleDriver' -ForegroundColor Green
[void]$auto.Add('ACLs: LS liest (ini/web/certs/option.txt/driver), schreibt nur logs\; private Keys abgeschottet')

# --- 8) Firewall: TCP 9900 inbound (idempotent) ----------------------------------
# Port-Regel statt Programm-Regel: WUDFHost.exe variiert in Pfad/Konto je nach
# Windows-Build; der Socket bound im Treiberprozess – die Port-Regel gilt ihm
# automatisch. Profil Any: Dev-Gerät im LAN (Stufe A/B).
$fwName = 'httpscreen TCP 9900'
$fwPort = 9900
if ($port -ne "$fwPort") {
  Write-Host "HINWEIS: ini-Port ist $port, die Firewall-Regel deckt aber nur TCP $fwPort ab – ini-Port anpassen." -ForegroundColor Yellow
}
if (Get-Command Get-NetFirewallRule -ErrorAction SilentlyContinue) {
  $rule = Get-NetFirewallRule -DisplayName $fwName -ErrorAction SilentlyContinue
  if (-not $rule) {
    New-NetFirewallRule -DisplayName $fwName -Direction Inbound -Action Allow `
      -Protocol TCP -LocalPort $fwPort -Profile Any | Out-Null
    Write-Host "Firewall-Regel '$fwName' (TCP $fwPort inbound) angelegt." -ForegroundColor Green
    [void]$auto.Add("Firewall-Regel '$fwName' angelegt")
  } elseif ($rule.Enabled -ne 'True') {
    Set-NetFirewallRule -DisplayName $fwName -Enabled True | Out-Null
    Write-Host "Firewall-Regel '$fwName' war deaktiviert – aktiviert." -ForegroundColor Yellow
    [void]$auto.Add("Firewall-Regel '$fwName' aktiviert")
  } else {
    Write-Host "Firewall-Regel '$fwName' existiert bereits (nichts zu tun)." -ForegroundColor Green
    [void]$auto.Add("Firewall-Regel '$fwName' bereits vorhanden (idempotent)")
  }
} else {
  # Fallback für Systeme ohne NetSecurity-Modul
  $existing = netsh advfirewall firewall show rule name="$fwName" 2>$null
  if (-not $existing) {
    netsh advfirewall firewall add rule name="$fwName" dir=in action=allow protocol=TCP localport=$fwPort | Out-Null
    Write-Host "Firewall-Regel '$fwName' angelegt (netsh-Fallback)." -ForegroundColor Green
    [void]$auto.Add("Firewall-Regel '$fwName' angelegt (netsh)")
  } else {
    Write-Host "Firewall-Regel '$fwName' existiert bereits (nichts zu tun)." -ForegroundColor Green
    [void]$auto.Add("Firewall-Regel '$fwName' bereits vorhanden (idempotent)")
  }
}

# --- 9) Testsigning + Treiber-Install + Reboot (nur mit -Install) ----------------

$deployedInf = Join-Path $dirDriver 'IddSampleDriver.inf'

if (-not $Install) {
  Write-Host ''
  Write-Host '--- Manuelle Schritte (Admin-PowerShell) -------------------------------' -ForegroundColor Yellow
  Write-Host '  Ohne -Install werden NUR angezeigt. Automatisiert ausführen mit:' -ForegroundColor Yellow
  Write-Host '    powershell -ExecutionPolicy Bypass -File scripts\install-dev.ps1 -Install' -ForegroundColor Yellow
  Write-Host ''
  Write-Host '  1) Testsigning aktivieren (Secure Boot muss vorher AUS sein):' -ForegroundColor Yellow
  Write-Host '       bcdedit /set testsigning on' -ForegroundColor Yellow
  Write-Host '       -> danach Reboot!' -ForegroundColor Yellow
  Write-Host '  2) Treiber staged + Root-Geraet-Instanz erzeugen:' -ForegroundColor Yellow
  Write-Host "       pnputil /add-driver `"$deployedInf`" /install" -ForegroundColor Yellow
  Write-Host '       devcon install "' + $deployedInf + '" root\IddSampleDriver' -ForegroundColor Yellow
  Write-Host '       (pnputil erzeugt KEINE Geraete-Instanz fuer Root\... - devcon nicht weglassen!)' -ForegroundColor Yellow
  Write-Host '  3) Reboot (nur nötig, wenn testsigning in Schritt 1 ZUERST aktiviert wurde;' -ForegroundColor Yellow
  Write-Host '     für reine Treiber-Updates genügt oft Gerät disable/enable):' -ForegroundColor Yellow
  Write-Host '       Restart-Computer' -ForegroundColor Yellow
  Write-Host '-------------------------------------------------------------------------' -ForegroundColor Yellow
  [void]$manual.Add('bcdedit /set testsigning on   (Admin; Secure Boot muss AUS sein; danach Reboot)')
  [void]$manual.Add("pnputil /add-driver `"$deployedInf`" /install")
  [void]$manual.Add("devcon install `"$deployedInf`" root\IddSampleDriver   (Root-Geraet erzeugen!)")
  [void]$manual.Add('Restart-Computer   (nur wenn testsigning zuerst aktiviert wurde)')
} else {
  Write-Host ''
  Write-Host '--- -Install: Testsigning + Treiber-Installation ------------------------' -ForegroundColor Magenta

  # a) Testsigning
  $bcd = (bcdedit /enum '{current}') -join "`n"
  $tsAlreadyOn = $bcd -match 'testsigning\s+Yes'
  $needRebootForTs = $false
  if ($tsAlreadyOn) {
    Write-Host 'testsigning bereits aktiv – kein Reboot wegen testsigning nötig.' -ForegroundColor Green
  } else {
    bcdedit /set testsigning on | Out-Null
    if ($LASTEXITCODE -ne 0) {
      throw "bcdedit /set testsigning on fehlgeschlagen (Exit $LASTEXITCODE). Secure Boot aktiv?"
    }
    $needRebootForTs = $true
    Write-Host 'testsigning AKTIVIERT – dafür ist ein Reboot nötig.' -ForegroundColor Yellow
    [void]$auto.Add('testsigning aktiviert (bcdedit)')
  }

  # b) Treiber installieren (PnP-Staging + Installation aus der deployten INF)
  pnputil /add-driver "$deployedInf" /install | Out-Host
  $ppExit = $LASTEXITCODE
  if ($ppExit -ne 0) {
    # pnputil liefert manchmal Exit 259 (ERROR_NO_MORE_DATA), obwohl das Paket bereits
    # im Store liegt und das Geraet aktuell ist ("auf dem neuesten Stand"). Erfolg nicht
    # am Exit-Code messen (gleiche Regel wie bei devcon), sondern am Paket im Store.
    $enum = (pnputil /enum-drivers 2>&1 | Out-String)
    if ($enum -match 'IddSampleDriver\.inf') {
      Write-Host "pnputil Exit $ppExit, aber IddSampleDriver-Paket liegt im Driver Store - uebersprungen (idempotent)." -ForegroundColor Yellow
      [void]$auto.Add("Treiberpaket bereits im Driver Store (pnputil Exit $ppExit uebersprungen)")
    } else {
      throw "pnputil fehlgeschlagen (Exit $ppExit) und kein IddSampleDriver-Paket im Store."
    }
  } else {
    Write-Host 'Treiber installiert (pnputil).' -ForegroundColor Green
    [void]$auto.Add("Treiber via pnputil installiert ($deployedInf)")
  }

  # b2) Root-Geraete-Instanz ERZEUGEN (kritisch!).
  #     Der INF installiert auf Root\IddSampleDriver - ein Root-enumeriertes
  #     Software-Geraet (kein Physical-Hardware-ID). pnputil /add-driver STAGED nur
  #     das Paket in die Treiber-Datenbank, erzeugt aber KEINE Geraete-Instanz.
  #     Ohne Schritt erscheint kein virtueller Monitor -> kein SwapChain -> der
  #     eingebaute Server startet nie (Port 9900 bleibt frei). devcon install erzeugt
  #     das Root-Geraet und installiert den Treiber darauf.
  $devconExe = $null
  $dcmd = Get-Command devcon -ErrorAction SilentlyContinue
  if ($dcmd) { $devconExe = $dcmd.Source }
  if (-not $devconExe) {
    $dc = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\Tools\*\x64\devcon.exe" -ErrorAction SilentlyContinue |
      Sort-Object FullName -Descending | Select-Object -First 1
    if ($dc) { $devconExe = $dc.FullName }
  }
  #     WICHTIG (Idempotenz): 'devcon install' legt bei JEDEM Lauf eine NEUE Root-Instanz an
  #     (ROOT\DISPLAY\0001, \0002 ...) -> doppelte virtuelle Monitore in den Anzeigeeinstellungen.
  #     Daher: nur wenn noch KEINE Instanz mit unserer HWID existiert, 'devcon install' (anlegen);
  #     sonst 'devcon update' auf der bestehenden Instanz (Treiber-Update, kein neues Geraet).
  #     devcon liefert teils Exit 1 trotz Erfolg -> Erfolg an tatsaechlicher Geraeteexistenz messen.
  $existing = @()
  try {
    $existing = @(Get-CimInstance Win32_PnPEntity -ErrorAction Stop |
      Where-Object { $_.HardwareID -and (@($_.HardwareID | Where-Object { $_ -ieq 'root\iddsampledriver' }).Count -gt 0) })
  } catch { }
  if ($existing.Count -gt 0) {
    $ids = ($existing | ForEach-Object { $_.DeviceID }) -join ', '
    Write-Host "Vorhandene Geraete-Instanz(en): $ids -> KEIN devcon install (wuerde Doppel-Monitor anlegen)." -ForegroundColor Cyan
    if ($existing.Count -gt 1) {
      Write-Host "HINWEIS: $($existing.Count) Instanzen vorhanden ($ids) - ueberzaehlige im Geraete-Manager entfernen." -ForegroundColor Yellow
      [void]$manual.Add("Mehrere httpScreen-Instanzen vorhanden ($ids): ueberzaehlige im Geraete-Manager deinstallieren (scripts\uninstall-dev.ps1 -Uninstall räumt auf).")
    }
    if ($devconExe) {
      Write-Host "Treiber-Update auf bestehender Instanz: devcon update ... root\IddSampleDriver" -ForegroundColor Cyan
      & $devconExe update "$deployedInf" 'root\IddSampleDriver' 2>&1 | Out-Host
      # Update-Ergebnis unabhaengig vom Exit-Code pruefen (Geraet muss existieren).
      $still = @(Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue |
        Where-Object { $_.HardwareID -and (@($_.HardwareID | Where-Object { $_ -ieq 'root\iddsampledriver' }).Count -gt 0) })
      if ($still.Count -gt 0) {
        Write-Host 'Bestehendes Geraet mit neuem Treiber aktualisiert (kein neues Geraet).' -ForegroundColor Green
        [void]$auto.Add("Bestehendes Root-Geraet aktualisiert (devcon update, Instanz(en): " + (($still | ForEach-Object { $_.DeviceID }) -join ', ') + ")")
        # Geraet neu starten, damit WUDFHost die neue DLL laedt.
        & $devconExe restart '@root\iddsampledriver' 2>&1 | Out-Host
      } else {
        Write-Host 'WARNUNG: devcon update hat das Geraet nicht gefunden.' -ForegroundColor Yellow
        [void]$manual.Add('Treiber-Update fehlgeschlagen - Geraet im Geraete-Manager deinstallieren und install-dev.ps1 -Install erneut ausfuehren.')
      }
    } else {
      Write-Host 'WARNUNG: devcon.exe nicht gefunden - bestehende Instanz nicht aktualisiert.' -ForegroundColor Yellow
      [void]$manual.Add('devcon.exe fehlt - Treiber-Update manuell (Geraet-Manager: Treiber aktualisieren) oder Geraet deinstallieren + neu installieren.')
    }
  } elseif ($devconExe) {
    Write-Host 'Root-Gerat erzeugen: devcon install ... root\IddSampleDriver' -ForegroundColor Cyan
    & $devconExe install "$deployedInf" 'root\IddSampleDriver' 2>&1 | Out-Host
    # Erfolg an tatsaechlicher Geraeteexistenz pruefen (devcon Exit-Code ist unzuverlaessig).
    $created = @()
    try {
      $created = @(Get-CimInstance Win32_PnPEntity -ErrorAction Stop |
        Where-Object { $_.HardwareID -and (@($_.HardwareID | Where-Object { $_ -ieq 'root\iddsampledriver' }).Count -gt 0) })
    } catch { }
    if ($created.Count -gt 0) {
      Write-Host ("Root-Geraet erzeugt (" + (($created | ForEach-Object { $_.DeviceID }) -join ', ') + "). Virtueller Monitor sollte (nach ggf. Reboot) in den Anzeigeeinstellungen erscheinen.") -ForegroundColor Green
      [void]$auto.Add('Root-Geraet root\IddSampleDriver via devcon install erzeugt')
    } else {
      Write-Host "WARNUNG: devcon install fehlgeschlagen (Exit $LASTEXITCODE)." -ForegroundColor Yellow
      [void]$manual.Add('Root-Geraet via devcon NICHT erzeugt. Manuell: Geraet-Manager > Aktion > "Legacy-Hardware" > "Manuell auswaehlen" > "Von Datentraeger" > C:\IddSampleDriver\driver\IddSampleDriver.inf')
    }
  } else {
    Write-Host 'WARNUNG: devcon.exe nicht gefunden - Root-Geraet nicht automatisch erzeugt.' -ForegroundColor Yellow
    [void]$manual.Add('devcon.exe fehlt - Root-Geraet manuell: Geraet-Manager > "Legacy-Hardware" > deployte INF waehlen')
  }

  # c) Reboot – nur wenn testsigning gerade ZUERST aktiviert wurde; mit Rückfrage.
  if ($needRebootForTs) {
    Write-Host 'Reboot nötig, damit der test-signierte Treiber überhaupt lädt.' -ForegroundColor Yellow
    $antwort = ''
    try { $antwort = Read-Host 'Jetzt neu starten? [j/N]' } catch { $antwort = '' }
    if ($antwort -match '^\s*[jJyY]') {
      Write-Host 'Neustart...' -ForegroundColor Cyan
      Restart-Computer
    } else {
      [void]$manual.Add('Restart-Computer   (testsigning ist aktiv, aber erst nach Reboot wirksam)')
      Write-Host 'Ohne Reboot bleibt testsigning für den laufenden Boot inaktiv – der Treiber lädt dann nicht.' -ForegroundColor Yellow
    }
  } else {
    Write-Host 'Der virtuelle Monitor sollte jetzt in den Anzeigeeinstellungen erscheinen.' -ForegroundColor Green
    Write-Host 'Falls nicht: Gerät neu starten (disable/enable) oder Restart-Computer.' -ForegroundColor Yellow
  }
}

# --- Abschluss: Zusammenfassung + Tablet-URL mit Token ---------------------------

$lanIp = Get-LanIp
if (-not $lanIp) { Write-Host 'LAN-IP konnte nicht ermittelt werden – URL manuell einsetzen.' -ForegroundColor Yellow }
$hostPart = if ($lanIp) { $lanIp } else { '<LAN-IP>' }
# CLAUDE.md §6: Token nie loggen. install-driver.bat transkribiert die Konsole nach
# install-log.txt, deshalb wird die Tablet-URL hier OHNE Token ausgegeben (das Token
# steht in der ini, Hinweis am Ende).
$urlLan   = "https://${hostPart}:${port}/"
$urlCa    = "https://${hostPart}:${port}/ca.crt"
$urlToken = "https://${hostPart}:${port}/?token=<TOKEN aus der ini>"

Write-Host ''
Write-Host '=== Automatisch erledigt ===' -ForegroundColor Green
foreach ($a in $auto) { Write-Host "  + $a" -ForegroundColor Green }
if ($manual.Count -gt 0) {
  Write-Host '=== Manuell zu tun ===' -ForegroundColor Yellow
  foreach ($m in $manual) { Write-Host "  ! $m" -ForegroundColor Yellow }
}
Write-Host ''
Write-Host 'HTTPS-URL (LAN 192.168.0.x / VPN 10.10.10.x / localhost ohne Token):' -ForegroundColor Cyan
Write-Host "  $urlLan" -ForegroundColor Cyan
Write-Host "CA-Zertifikat fuer iPad/iOS/Android (einmalig installieren & vertrauen):" -ForegroundColor Cyan
Write-Host "  $urlCa" -ForegroundColor Cyan
Write-Host "Externe Netze (mit Token aus $iniDst):" -ForegroundColor Gray
Write-Host "  $urlToken" -ForegroundColor Gray