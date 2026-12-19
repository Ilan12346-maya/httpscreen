#requires -Version 5.1
<#
  httpscreen – Treiber bauen (VS 2022 + WDK)

  Voraussetzungen:
    winget install Microsoft.WindowsWDK.10.0.26100
    (VS 2022 mit "Desktop development with C++" + WDK-VS-Extension)

  Beispiel:
    .\scripts\build-driver.ps1
    .\scripts\build-driver.ps1 -Configuration Debug
#>
param(
  [ValidateSet('Debug', 'Release')]
  [string]$Configuration = 'Release',
  [ValidateSet('x64', 'ARM64')]
  [string]$Platform = 'x64'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent

# --- Visual Studio / MSBuild finden ---------------------------------------
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$candidates = @()
if (Test-Path $vswhere) {
  $candidates = @(& $vswhere -products * -requires Microsoft.Component.MSBuild -property installationPath)
}
if (-not $candidates -or $candidates.Count -eq 0) {
  $candidates = @('Community', 'Professional', 'Enterprise', 'BuildTools') |
    ForEach-Object { "C:\Program Files\Microsoft Visual Studio\2022\$_" } |
    Where-Object { Test-Path (Join-Path $_ 'MSBuild\Current\Bin\MSBuild.exe') }
}
if (-not $candidates -or $candidates.Count -eq 0) {
  throw 'Keine VS-Installation mit MSBuild gefunden.'
}
$vsPath = $candidates[0]

# Bevorzugt eine Instanz mit installiertem WDK-Toolset (WindowsUserModeDriver10.0),
# sonst schlaegt MSBuild mit MSB8020 fehl.
foreach ($c in $candidates) {
  $toolset = Join-Path $c 'MSBuild\Microsoft\VC\v170\Platforms\x64\PlatformToolsets\WindowsUserModeDriver10.0'
  if (Test-Path $toolset) { $vsPath = $c; break }
}

$msbuild = Join-Path $vsPath 'MSBuild\Current\Bin\MSBuild.exe'
if (-not (Test-Path $msbuild)) {
  throw "MSBuild nicht gefunden: $msbuild"
}

# --- WDK prüfen ------------------------------------------------------------
$kitsRoot = ${env:ProgramFiles(x86)} + '\Windows Kits\10'
$wdk = Get-ChildItem (Join-Path $kitsRoot 'Include\wdf') -ErrorAction SilentlyContinue
if (-not $wdk) {
  Write-Warning 'WDK nicht gefunden. Installieren mit: winget install Microsoft.WindowsWDK.10.0.26100'
}

# --- WDK-Build-Ordner ermitteln ---------------------------------------------
# MSBuild leitet WDKBuildFolder aus der neuesten Windows-SDK-Version ab.
# Existiert fuer diese Version kein WDK-Build-Ordner (haeufig, wenn die
# neueste SDK neuer ist als das installierte WDK-Kit), werden die WDK-Props
# nie importiert -> fehlende UMDF-/IddCx-Header (Fehler C1083). Deshalb den
# tatsaechlich installierten WDK-Build-Ordner explizit als globale Property
# durchreichen.
$wdkBuildFolders = Get-ChildItem (Join-Path $kitsRoot 'build') -Directory -ErrorAction SilentlyContinue |
  Where-Object { Test-Path (Join-Path $_.FullName 'WindowsDriver.Default.props') } |
  Sort-Object Name
if (-not $wdkBuildFolders) {
  throw "Kein WDK-Build-Ordner unter '$kitsRoot\build' gefunden. WDK installieren: winget install Microsoft.WindowsWDK.10.0.26100"
}
$wdkBuildFolder = @($wdkBuildFolders)[-1].Name
Write-Host "WDK-Build-Ordner: $wdkBuildFolder" -ForegroundColor Cyan

# --- Windows-SDK-Version ermitteln ------------------------------------------
# Das WDK setzt WindowsTargetPlatformVersion sonst auf seine eigene Kit-Version
# (10.0.26100.0). Ist diese SDK-Version nicht vollstaendig installiert (nur
# WDK-Teile im SDK-Verzeichnis), scheitert der Build mit MSB8036. Dann die
# neueste vollstaendig installierte SDK-Version verwenden (Kennzeichen:
# shared\sdkddkver.h + Lib-Verzeichnis vorhanden) und nur die WDK-Build-
# Property auf das WDK-Kit pinnen.
$sdkVersions = @(Get-ChildItem (Join-Path $kitsRoot 'Include') -Directory -ErrorAction SilentlyContinue |
  Where-Object {
    (Test-Path (Join-Path $_.FullName 'shared\sdkddkver.h')) -and
    (Test-Path (Join-Path $kitsRoot "Lib\$($_.Name)\um"))
  } | Sort-Object Name)
if (-not $sdkVersions) {
  throw 'Keine vollstaendig installierte Windows-SDK-Version gefunden.'
}
$sdkVersion = $sdkVersions[-1].Name
if ([version]$sdkVersion -lt [version]$wdkBuildFolder) {
  Write-Warning "SDK $sdkVersion ist aelter als das WDK-Kit $wdkBuildFolder - MSB8036 moeglich. Windows SDK $wdkBuildFolder installieren."
}
Write-Host "Windows-SDK: $sdkVersion" -ForegroundColor Cyan

# --- IddCx-Pfade -------------------------------------------------------------
# Die WDK-Props leiten IDDCX_INC_PATH/IDDCX_LIB_PATH von der SDK-Version ab
# (Include\<SDK>\um\iddcx\...). Die IddCx-Dateien liegen jedoch nur im
# WDK-Kit-Verzeichnis. Pfade explizit setzen, sonst C1083 auf IddCx.h.
$vcxproj = Join-Path $root 'driver\IddSampleDriver\IddSampleDriver\IddSampleDriver.vcxproj'
$vcxText = Get-Content $vcxproj -Raw
$iddcxMajor = if ($vcxText -match '<IDDCX_VERSION_MAJOR>\s*(\d+)\s*</IDDCX_VERSION_MAJOR>') { $Matches[1] } else { '1' }
$iddcxMinor = if ($vcxText -match '<IDDCX_VERSION_MINOR>\s*(\d+)\s*</IDDCX_VERSION_MINOR>') { $Matches[1] } else { '0' }
$iddcxVersion = "$iddcxMajor.$iddcxMinor"
$iddcxInc = Join-Path $kitsRoot "Include\$wdkBuildFolder\um\iddcx\$iddcxVersion"
# trailing '/' statt '\': die WDK-Targets haengen 'IddCxStub.lib' direkt an den
# Pfad; ein trailing '\' wuerde beim PowerShell->MSBuild-Argument-Passing
# (Quote-Escaping) zu kaputten Argumenten fuehren.
$iddcxLib = (Join-Path $kitsRoot "Lib\$wdkBuildFolder\um\$Platform\iddcx\$iddcxVersion") + '/'
if (-not (Test-Path $iddcxInc)) {
  Write-Warning "IddCx-Header nicht gefunden: $iddcxInc"
}

# --- WDK-Bin-Verzeichnis ------------------------------------------------------
# Die WDK-Tools (stampinf, inf2cat, binplace, drvcat...) leiten ihren Pfad
# aus WDKBinRoot = bin\$(TargetPlatformVersion) ab. Da hier eine neuere
# SDK-Version als Target-Plattform dient, muss WDKBinRoot explizit auf das
# WDK-Kit-Verzeichnis gezeigt werden, sonst MSB6004 (stampinf.exe fehlt).
$wdkBinRoot = Join-Path $kitsRoot "bin\$wdkBuildFolder"
if (-not (Test-Path (Join-Path $wdkBinRoot 'x86\stampinf.exe'))) {
  Write-Warning "WDK-Tools nicht gefunden: $wdkBinRoot"
}

# --- SDK-Bin-Tools (tracewpp, signtool) ---------------------------------------
# tracewpp.exe und signtool.exe fehlen im WDK-Kit-Bin, liegen aber im SDK-Bin
# der installierten SDK-Version. Pfade explizit setzen (trailing '/' wegen
# PowerShell-Quoting).
$sdkBinX86 = (Join-Path $kitsRoot "bin\$sdkVersion\x86") + '/'
if (-not (Test-Path (Join-Path $kitsRoot "bin\$sdkVersion\x86\tracewpp.exe"))) {
  Write-Warning "tracewpp.exe nicht gefunden in: bin\$sdkVersion\x86"
}
if (-not (Test-Path (Join-Path $kitsRoot "bin\$sdkVersion\x86\signtool.exe"))) {
  Write-Warning "signtool.exe nicht gefunden in: bin\$sdkVersion\x86"
}

# --- WDK-Kit-Lib-Verzeichnis ---------------------------------------------------
# WDK_UM_LIB_PATH wird von MSBuild aus der Target-Plattform-Version abgeleitet
# (lib\<SDK>\um\<Plattform>) und so z.B. wpprecorderum.lib eingebunden. Die
# WDK-eigenen Libs liegen aber nur im WDK-Kit-Verzeichnis -> auf das Kit pinnen
# (trailing '/' wegen PowerShell-Quoting; IDDCX_LIB_PATH leitet sich daraus ab).
$wdkUmLibPath = (Join-Path $kitsRoot "Lib\$wdkBuildFolder\um\$Platform") + '/'
if (-not (Test-Path $wdkUmLibPath)) {
  Write-Warning "WDK-UM-Libs nicht gefunden: $wdkUmLibPath"
}

# --- Build -----------------------------------------------------------------
$sln = Join-Path $root 'driver\IddSampleDriver\IddSampleDriver.sln'
if (-not (Test-Path $sln)) {
  throw "Solution nicht gefunden: $sln"
}

Write-Host "Build: $Configuration|$Platform" -ForegroundColor Cyan
# Hinweis: Das WDK 26100 validiert zusaetzlich, dass fuer die Target-Plattform-
# Version ein passendes WDK-Kit (Include\<Version>\km\ntddk.h) existiert. Das
# ist nur der Fall, wenn Windows SDK und WDK die gleiche Version haben. Hier
# ist das SDK neuer (10.0.28000.0) als das WDK-Kit (10.0.26100.0). Fuer diesen
# UMDF-Benutzertreiber werden die Kernel-Mode-Teile nicht benoetigt; die
# Vorhandenseins-Pruefung des WDK-Kit erfolgt oben (WDK-Build-Ordner).
# Sauberer Dauerfix: Windows SDK 10.0.26100.0 installieren (gleiches Kit wie
# das WDK) und WindowsTargetPlatformVersion im Projekt auf 10.0.26100.0 setzen.
$msbuildArgs = @(
  $sln, '/m', '/nologo',
  "/p:Configuration=$Configuration",
  "/p:Platform=$Platform",
  '/p:PreferredToolArchitecture=x64',
  "/p:WindowsTargetPlatformVersion=$sdkVersion",
  "/p:WDKBuildFolder=$wdkBuildFolder",
  "/p:WDKBinRoot=$wdkBinRoot",
  "/p:TraceWppToolPath=$sdkBinX86",
  "/p:DriverSignToolPath=$sdkBinX86",
  "/p:WDK_UM_LIB_PATH=$wdkUmLibPath",
  # INF-Paketverifikation (DPVerifierTask) braucht build\<WDK>\bin\x86\
  # InfVerif.dll, die in dieser WDK-Installation fehlt (nur x64/arm64
  # vorhanden). Officialer Escape-Hatch des WDK; INF wird trotzdem gebaut.
  '/p:SkipPackageVerification=true',
  "/p:IDDCX_INC_PATH=$iddcxInc",
  "/p:IDDCX_LIB_PATH=$iddcxLib",
  '/p:MatchingWdkPresent=true'
)
& $msbuild @msbuildArgs
if ($LASTEXITCODE -ne 0) {
  throw "Build fehlgeschlagen (ExitCode $LASTEXITCODE)"
}

# --- Katalog (.cat) erzeugen + signieren --------------------------------------
# Der INF verlangt CatalogFile=IddSampleDriver.cat; pnputil lehnt einen Treiber
# ohne (signierten) Katalog ab. MSBuild signiert hier nur die DLL, erzeugt aber
# keinen Katalog. Deshalb nach dem Build: Inf2Cat erzeugt den Katalog aus dem
# Build-Verzeichnis (hasht die im INF referenzierten Dateien, hier die DLL),
# signtool signiert ihn mit demselben Zertifikat wie die DLL (WDKTestCert).
# Best-Effort: scheitert ein Tool, wird nur gewarnt (DLL/INF sind das Hauptresultat).
$outDir   = Join-Path $root "driver\IddSampleDriver\$Platform\$Configuration"
$infPath  = Join-Path $outDir 'IddSampleDriver.inf'
$dllPath  = Join-Path $outDir 'IddSampleDriver.dll'
$binRoot  = Join-Path $kitsRoot 'bin'
$inf2cat  = Get-ChildItem $binRoot -Recurse -Filter 'Inf2Cat.exe' -ErrorAction SilentlyContinue |
  Where-Object { $_.FullName -match '\\(x64|x86)\\' } | Sort-Object FullName -Descending | Select-Object -First 1
$signtool = Get-ChildItem $binRoot -Recurse -Filter 'signtool.exe' -ErrorAction SilentlyContinue |
  Where-Object { $_.FullName -match '\\x64\\' } | Sort-Object FullName -Descending | Select-Object -First 1

if ((Test-Path $infPath) -and $inf2cat -and $signtool) {
  Write-Host 'Katalog: Inf2Cat ...' -ForegroundColor Cyan
  & $inf2cat.FullName "/driver:$outDir" '/os:10_X64' | Out-Null
  # Inf2Cat schreibt den Namen kleingeschrieben -> an die im INF genau so genannte
  # Datei anpassen (CatalogFile=IddSampleDriver.cat).
  $catLower = Join-Path $outDir 'iddsampledriver.cat'
  $catPath  = Join-Path $outDir 'IddSampleDriver.cat'
  if (Test-Path $catLower) { Move-Item $catLower $catPath -Force }
  if (Test-Path $catPath) {
    $dllCert = (Get-AuthenticodeSignature $dllPath -ErrorAction SilentlyContinue).SignerCertificate
    if (-not $dllCert) {
      $dllCert = Get-ChildItem Cert:\CurrentUser\My -ErrorAction SilentlyContinue |
        Where-Object { $_.Subject -like '*WDKTestCert*' } | Select-Object -First 1
    }
    if ($dllCert) {
      & $signtool.FullName sign /fd SHA256 /sha1 $dllCert.Thumbprint /s My $catPath | Out-Null
      if ($LASTEXITCODE -eq 0) {
        Write-Host "Katalog signiert: IddSampleDriver.cat ($($dllCert.Subject))" -ForegroundColor Green
      } else {
        Write-Warning "signtool fuer .cat fehlgeschlagen (Exit $LASTEXITCODE) - Katalog bleibt unsigniert."
      }
    } else {
      Write-Warning 'Kein Signatur-Zertifikat (WDKTestCert) gefunden - .cat bleibt unsigniert.'
    }
  } else {
    Write-Warning 'Inf2Cat lief durch, aber .cat wurde nicht erzeugt.'
  }
} else {
  Write-Warning "Katalog-Erzeugung uebersprungen (Inf2Cat/signtool/INF nicht gefunden: inf2cat=$([bool]$inf2cat) signtool=$([bool]$signtool) inf=$(Test-Path $infPath))."
}

Write-Host 'Build OK.' -ForegroundColor Green
# OutDir liegt am Solution-Verzeichnis (driver\IddSampleDriver), nicht am
# Projekt-Unterordner.
Write-Host "Output: driver\IddSampleDriver\$Platform\$Configuration"
