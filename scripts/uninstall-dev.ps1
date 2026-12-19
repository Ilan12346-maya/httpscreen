#requires -Version 5.1
<#
.SYNOPSIS
  httpscreen – Dev-Deinstallation: Treiber-Geraet + Treiberpaket entfernen,
  Firewall-Regel loeschen, optional C:\IddSampleDriver loeschen.
  Gegenstueck zu scripts\install-dev.ps1.

.DESCRIPTION
  Idempotentes Uninstall-Skript fuer den httpscreen-Dev-Betrieb.
  Ausfuehren als ADMINISTRATOR (devcon, pnputil, netsh und das Loeschen von
  C:\IddSampleDriver brauchen Admin-Rechte).

  Ohne -Uninstall werden die Schritte NUR ANGEZEIGT (Trockenlauf, wie
  install-dev.ps1 ohne -Install – CLAUDE.md §2: keine Aenderung ohne
  explizite Entscheidung).

  Mit -Uninstall passiert (jeder Schritt prueft zuerst, ob ueberhaupt etwas
  vorhanden ist; mehrfaches Ausfuehren ist sauber):
    1. Treiber-Geraet entfernen: devcon remove "root\IddSampleDriver"
       (Fallback, falls devcon fehlt: pnputil /remove-device).
       Hinweis: Windows stoppt dabei den WUDFHost-Prozess -> der eingebaute
       Server und Port 9900 sind danach weg.
       Erfolg wird NICHT an $LASTEXITCODE gemessen (devcon liefert manchmal
       Exit 1 trotz Erfolg), sondern daran, dass das Geraet danach nicht mehr
       existiert.
    2. Treiber-Paket aus dem Driver Store entfernen: pnputil /enum-drivers
       nach IddSampleDriver.inf durchsuchen und fuer jeden Treffer
       pnputil /delete-driver <oemXX.inf> /uninstall /force.
    3. Firewall-Regel "httpscreen TCP 9900" (Name uebernommen aus
       install-dev.ps1) entfernen – nur wenn vorhanden.
    4. Optional (nicht bei -KeepFiles): C:\IddSampleDriver entfernen.
       Der Ordner hat einen ACL-Lockdown (install-dev.ps1, CLAUDE.md §5.9):
       zuerst icacls /setowner + /grant Administratoren:F (SID-basiert),
       dann Remove-Item -Recurse -Force.
    5. testsigning wird NICHT automatisch abgeschaltet. Am Ende wird der
       manuelle Befehl genannt: bcdedit /deletevalue testsigning (Admin)
       + Reboot, optional Entfernen der WDKTestCert-/httpscreen-dev-
       Zertifikate aus LocalMachine\Root / TrustedPublisher.

  Token/INI: Gelesen wird nur der Port aus der installierten ini
  (C:\IddSampleDriver\httpscreen.ini) fuer den Firewall-Regelnamen.
  Token-Inhalte werden nie geloggt.

.PARAMETER ConfigDir  Installationsverzeichnis von install-dev.ps1.
                      Default: C:\IddSampleDriver
.PARAMETER Uninstall   Echt ausfuehren; ohne Schalter nur anzeigen.
.PARAMETER KeepFiles   C:\IddSampleDriver (inkl. Logs und Zertifikate) behalten.
.PARAMETER Force       Sicherheits-Rueckfrage ueberspringen.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\uninstall-dev.ps1
  Trockenlauf: zeigt nur, was passieren wuerde.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\uninstall-dev.ps1 -Uninstall
  (oder Doppelklick auf uninstall-driver.bat im Repo-Root)

.NOTES
  Voraussetzungen: Administrator-Rechte. Installiert wurde der Treiber ueber
  scripts\install-dev.ps1 -Install bzw. install-driver.bat.
#>
param(
  [string]$ConfigDir = 'C:\IddSampleDriver',
  [switch]$Uninstall,
  [switch]$KeepFiles,
  [switch]$Force
)

$ErrorActionPreference = 'Stop'

# --- Hilfsfunktionen ----------------------------------------------------------

function Assert-Admin {
  $principal = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
  if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Bitte als Administrator ausführen (Rechtsklick -> "Als Administrator ausführen").'
  }
}

function Invoke-Tool {
  <#
    Führt ein externes Tool aus und gibt @{ ExitCode; Output } zurück.
    $ErrorActionPreference wird vorübergehend auf 'Continue' gesetzt, damit
    "2>&1" (stderr zusammenfuehren) nicht schon am ersten stderr-Blocker
    scheitert – native Tools liefern unter Windows manchmal Text auf stderr,
    obwohl sie erfolgreich waren (z. B. devcon: Exit 1 trotz Erfolg).
  #>
  param(
    [Parameter(Mandatory)][string]$Exe,
    [string[]]$Arguments = @()
  )
  $prev = $ErrorActionPreference
  $ErrorActionPreference = 'Continue'
  try {
    $output = & $Exe @Arguments 2>&1
    return [pscustomobject]@{
      ExitCode = $LASTEXITCODE
      Output   = @($output | ForEach-Object { [string]$_ })
    }
  } finally {
    $ErrorActionPreference = $prev
  }
}

function Get-IddDevices {
  <# Alle Geraete-Instanzen unter root\IddSampleDriver (case-insensitiv). #>
  @(Get-PnpDevice -ErrorAction SilentlyContinue |
    Where-Object { $_.InstanceId -like 'root\IddSampleDriver*' })
}

function Get-IddDriverStorePackages {
  <#
    Liefert die oemXX.inf-Namen aller Treiberpakete, deren Original-INF
    "IddSampleDriver.inf" ist. Lokalisationssicher: es wird nur nach den
    Dateinamen gemustert (oemNN.inf + IddSampleDriver.inf), nicht nach
    englischen/deutschen Feldnamen wie "Published Name".
  #>
  $res = Invoke-Tool pnputil @('/enum-drivers')
  if ($res.ExitCode -ne 0) {
    Write-Host "WARNUNG: pnputil /enum-drivers fehlgeschlagen (Exit $($res.ExitCode))." -ForegroundColor Yellow
    return @()
  }
  # Ausgabe in Bloecke (durch Leerzeilen getrennt) zerlegen.
  $blocks = New-Object System.Collections.ArrayList
  $current = New-Object System.Collections.ArrayList
  foreach ($line in $res.Output) {
    if ([string]::IsNullOrWhiteSpace($line)) {
      if ($current.Count -gt 0) { [void]$blocks.Add(($current -join "`n")); $current.Clear() }
    } else {
      [void]$current.Add($line)
    }
  }
  if ($current.Count -gt 0) { [void]$blocks.Add(($current -join "`n")) }

  $found = @()
  foreach ($b in $blocks) {
    if ($b -match 'IddSampleDriver\.inf') {
      $pubs = [regex]::Matches($b, 'oem\d+\.inf') | ForEach-Object { $_.Value } | Select-Object -Unique
      foreach ($p in $pubs) { if ($found -notcontains $p) { $found += $p } }
    }
  }
  return $found
}

function Show-ToolOutput {
  param([string[]]$Lines)
  foreach ($l in $Lines) { Write-Host "    $l" -ForegroundColor DarkGray }
}

# --- 0) Preconditions ----------------------------------------------------------

Assert-Admin

$auto   = New-Object System.Collections.ArrayList  # was automatisch geschah
$manual = New-Object System.Collections.ArrayList  # was der User manuell tun muss
$plan   = New-Object System.Collections.ArrayList  # Trockenlauf: was passieren wuerde

Write-Host '=== httpscreen Dev-Deinstallation ===' -ForegroundColor Cyan
Write-Host "Ziel:  $ConfigDir"
if (-not $Uninstall) {
  Write-Host 'Modus:  TROCKENLAUF – es wird nichts geaendert (nur angezeigt).' -ForegroundColor Yellow
}
if ($KeepFiles) {
  Write-Host "Hinweis: -KeepFiles – $ConfigDir bleibt erhalten." -ForegroundColor Yellow
}
Write-Host ''

# Sicherheits-Rueckfrage (nur bei echtem Lauf ohne -Force)
if ($Uninstall -and -not $Force) {
  $antwort = ''
  try { $antwort = Read-Host 'Alles wirklich deinstallieren? [j/N]' } catch { $antwort = '' }
  if ($antwort -notmatch '^\s*[jJyY]') {
    Write-Host 'Abgebrochen – nichts geaendert.' -ForegroundColor Yellow
    return
  }
}

# Port aus der installierten ini lesen (nur fuer den Firewall-Regelnamen;
# Token wird dabei nie ausgegeben). Default wie install-dev.ps1: 9900.
$port = '9900'
$iniDst = Join-Path $ConfigDir 'httpscreen.ini'
if (Test-Path $iniDst) {
  $iniText = ([System.IO.File]::ReadAllLines($iniDst)) -join "`n"
  if ($iniText -match '(?m)^\s*port\s*=\s*(\d+)') { $port = $Matches[1] }
}

# --- 1) Treiber-Geraet entfernen -----------------------------------------------
# devcon-Pfad wie in install-dev.ps1: erst PATH, dann WDK-Verzeichnis.
$devconExe = $null
$dcmd = Get-Command devcon -ErrorAction SilentlyContinue
if ($dcmd) { $devconExe = $dcmd.Source }
if (-not $devconExe) {
  $dc = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\Tools\*\x64\devcon.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1
  if ($dc) { $devconExe = $dc.FullName }
}

Write-Host '--- 1) Treiber-Geraet entfernen (root\IddSampleDriver) ---------------' -ForegroundColor Cyan
$devices = @(Get-IddDevices)
if ($devices.Count -eq 0) {
  Write-Host 'Kein Geraet root\IddSampleDriver gefunden – nichts zu tun.' -ForegroundColor Green
} else {
  foreach ($d in $devices) { Write-Host "  Geraet: $($d.InstanceId)  [$($d.FriendlyName)]" }
  if (-not $Uninstall) {
    if ($devconExe) {
      Write-Host "Wuerde entfernen:  devcon remove root\IddSampleDriver   ($devconExe)" -ForegroundColor Yellow
    } else {
      Write-Host 'Wuerde entfernen:  pnputil /remove-device (devcon.exe nicht gefunden)' -ForegroundColor Yellow
    }
    [void]$plan.Add('Treiber-Geraet root\IddSampleDriver entfernen (devcon remove / pnputil /remove-device)')
  } else {
    $removed = $false
    if ($devconExe) {
      Write-Host "devcon remove root\IddSampleDriver ..." -ForegroundColor Cyan
      $res = Invoke-Tool $devconExe @('remove', 'root\IddSampleDriver')
      Show-ToolOutput $res.Output
      # Erfolg NICHT an $LASTEXITCODE messen: devcon liefert manchmal Exit 1
      # trotz Erfolg -> stattdessen pruefen, ob das Geraet noch existiert.
      $left = @(Get-IddDevices)
      if ($left.Count -eq 0) {
        $removed = $true
        Write-Host 'Treiber-Geraet entfernt (devcon).' -ForegroundColor Green
        [void]$auto.Add('Treiber-Geraet root\IddSampleDriver entfernt (devcon remove)')
      } else {
        Write-Host "WARNUNG: devcon meldete Exit $($res.ExitCode), Geraet(n) noch vorhanden – pnputil-Fallback." -ForegroundColor Yellow
      }
    } else {
      Write-Host 'WARNUNG: devcon.exe nicht gefunden – pnputil /remove-device als Fallback.' -ForegroundColor Yellow
    }

    if (-not $removed -and $Uninstall) {
      $left = @(Get-IddDevices)
      foreach ($d in $left) {
        $r2 = Invoke-Tool pnputil @('/remove-device', $d.InstanceId)
        Show-ToolOutput $r2.Output
      }
      $left2 = @(Get-IddDevices)
      if ($left2.Count -eq 0) {
        Write-Host 'Treiber-Geraet entfernt (pnputil /remove-device).' -ForegroundColor Green
        [void]$auto.Add('Treiber-Geraet root\IddSampleDriver entfernt (pnputil /remove-device)')
      } else {
        Write-Host 'WARNUNG: Geraet konnte nicht automatisch entfernt werden.' -ForegroundColor Yellow
        [void]$manual.Add('Geraet root\IddSampleDriver manuell entfernen: Geraet-Manager > "Geraet entfernen". (Das Treiber-Paket wird in Schritt 2 per pnputil entfernt.)')
      }
    }

    if ($removed -or ((@(Get-IddDevices)).Count -eq 0)) {
      Write-Host 'Hinweis: Windows hat dabei den WUDFHost-Prozess gestoppt – der eingebaute' -ForegroundColor Cyan
      Write-Host 'Server und Port 9900 sind damit nicht mehr aktiv.' -ForegroundColor Cyan
    }
  }
}

# --- 2) Treiber-Paket aus dem Driver Store entfernen -----------------------------

Write-Host ''
Write-Host '--- 2) Treiber-Paket aus dem Driver Store entfernen ------------------' -ForegroundColor Cyan
$pkgs = @(Get-IddDriverStorePackages)
if ($pkgs.Count -eq 0) {
  Write-Host 'Kein IddSampleDriver-Paket im Driver Store gefunden – nichts zu tun.' -ForegroundColor Green
} else {
  foreach ($p in $pkgs) { Write-Host "  Paket: $p" }
  if (-not $Uninstall) {
    foreach ($p in $pkgs) {
      Write-Host "Wuerde entfernen:  pnputil /delete-driver $p /uninstall /force" -ForegroundColor Yellow
    }
    [void]$plan.Add("Treiberpaket $($pkgs -join ', ') aus dem Driver Store (pnputil /delete-driver /uninstall /force)")
  } else {
    foreach ($p in $pkgs) {
      Write-Host "pnputil /delete-driver $p /uninstall /force ..." -ForegroundColor Cyan
      $res = Invoke-Tool pnputil @('/delete-driver', $p, '/uninstall', '/force')
      Show-ToolOutput $res.Output
      if ($res.ExitCode -ne 0) {
        Write-Host "WARNUNG: pnputil /delete-driver fuer $p meldete Exit $($res.ExitCode)." -ForegroundColor Yellow
      }
    }
    # Verifizieren: nochmal nachlesen, ob noch Pakete uebrig sind.
    $left = @(Get-IddDriverStorePackages)
    if ($left.Count -eq 0) {
      Write-Host 'Treiberpaket(e) aus dem Driver Store entfernt.' -ForegroundColor Green
      [void]$auto.Add("Treiberpaket $($pkgs -join ', ') aus dem Driver Store entfernt (pnputil /delete-driver)")
    } else {
      Write-Host "WARNUNG: Noch vorhanden im Driver Store: $($left -join ', ')" -ForegroundColor Yellow
      [void]$manual.Add("Paket $($left -join ', ') nicht entfernt. Manuell (Admin):  pnputil /delete-driver <oemXX.inf> /uninstall /force")
    }
  }
}

# --- 3) Firewall-Regel entfernen -------------------------------------------------
# Name uebernommen aus install-dev.ps1: "httpscreen TCP 9900". Falls die ini
# einen anderen Port hat, wird zusaetzlich "httpscreen TCP <port>" versucht.
$fwNames = @('httpscreen TCP 9900')
if ($port -ne '9900') { $fwNames += "httpscreen TCP $port" }

Write-Host ''
Write-Host '--- 3) Firewall-Regel entfernen ---------------------------------------' -ForegroundColor Cyan
$hasNetSecurity = [bool](Get-Command Get-NetFirewallRule -ErrorAction SilentlyContinue)
foreach ($fwName in $fwNames) {
  if ($hasNetSecurity) {
    $rule = Get-NetFirewallRule -DisplayName $fwName -ErrorAction SilentlyContinue
    if (-not $rule) {
      Write-Host "Firewall-Regel '$fwName' nicht vorhanden – nichts zu tun." -ForegroundColor Green
      continue
    }
    if (-not $Uninstall) {
      Write-Host "Firewall-Regel '$fwName' vorhanden – wuerde entfernt." -ForegroundColor Yellow
      [void]$plan.Add("Firewall-Regel '$fwName' entfernen")
    } else {
      Remove-NetFirewallRule -DisplayName $fwName
      Write-Host "Firewall-Regel '$fwName' entfernt." -ForegroundColor Green
      [void]$auto.Add("Firewall-Regel '$fwName' entfernt")
    }
  } else {
    # Fallback fuer Systeme ohne NetSecurity-Modul (wie install-dev.ps1)
    $existing = netsh advfirewall firewall show rule name="$fwName" 2>$null
    if (-not $existing) {
      Write-Host "Firewall-Regel '$fwName' nicht vorhanden – nichts zu tun." -ForegroundColor Green
      continue
    }
    if (-not $Uninstall) {
      Write-Host "Firewall-Regel '$fwName' vorhanden – wuerde entfernt (netsh-Fallback)." -ForegroundColor Yellow
      [void]$plan.Add("Firewall-Regel '$fwName' entfernen (netsh)")
    } else {
      $res = Invoke-Tool netsh @('advfirewall', 'firewall', 'delete', 'rule', "name=$fwName")
      Show-ToolOutput $res.Output
      if ($res.ExitCode -eq 0) {
        Write-Host "Firewall-Regel '$fwName' entfernt (netsh)." -ForegroundColor Green
        [void]$auto.Add("Firewall-Regel '$fwName' entfernt (netsh)")
      } else {
        Write-Host "WARNUNG: netsh delete rule '$fwName' fehlgeschlagen (Exit $($res.ExitCode))." -ForegroundColor Yellow
        [void]$manual.Add("Firewall-Regel '$fwName' manuell entfernen:  netsh advfirewall firewall delete rule name=`"$fwName`"")
      }
    }
  }
}

# --- 4) C:\IddSampleDriver entfernen (optional, -KeepFiles ueberspringt) ---------
# ACL-Lockdown aus install-dev.ps1 (CLAUDE.md §5.9): Die Wurzel hat nur
# explizite ACEs (Vererbung entfernt), Admins haben nur auf KINDER vollen
# Zugriff – zum Loeschen muss erst der Owner gesetzt und Admins:F erteilt
# werden. SID-basiert (*S-1-5-32-544), damit das Sprachunabhaengig laeuft.
$sidAdmins = '*S-1-5-32-544'  # BUILTIN\Administrators

Write-Host ''
Write-Host "--- 4) Installationsverzeichnis ($ConfigDir) -----------------" -ForegroundColor Cyan
if (-not (Test-Path $ConfigDir)) {
  Write-Host 'Verzeichnis existiert nicht – nichts zu tun.' -ForegroundColor Green
} elseif ($KeepFiles) {
  Write-Host "Bleibt erhalten (-KeepFiles): $ConfigDir" -ForegroundColor Green
  Write-Host '  (enthelt ggf. Logs und private Keys – selbst loeschen, wenn gewuenscht)' -ForegroundColor Gray
} elseif (-not $Uninstall) {
  Write-Host 'Wuerde entfernen (inkl. ACL-Lockdown-Umgehung):' -ForegroundColor Yellow
  Write-Host "    icacls `"$ConfigDir`" /setowner $sidAdmins /t" -ForegroundColor Yellow
  Write-Host "    icacls `"$ConfigDir`" /grant ${sidAdmins}:F /t" -ForegroundColor Yellow
  Write-Host "    Remove-Item `"$ConfigDir`" -Recurse -Force" -ForegroundColor Yellow
  [void]$plan.Add("$ConfigDir entfernen (Owner/ACL via icacls, dann Remove-Item)")
} else {
  Write-Host "ACLs oeffnen (Owner + Administratoren:F, rekursiv) ..." -ForegroundColor Cyan
  # /c = bei Einzelfehlern fortfahren, /q = Erfolgsmeldungen unterdruecken.
  # Fehler werden ignoriert; Remove-Item unten ist die eigentliche Pruefung.
  [void](Invoke-Tool icacls @($ConfigDir, '/setowner', $sidAdmins, '/t', '/c', '/q'))
  [void](Invoke-Tool icacls @($ConfigDir, '/grant', "${sidAdmins}:F", '/t', '/c', '/q'))
  try {
    Remove-Item $ConfigDir -Recurse -Force -ErrorAction Stop
    Write-Host "$ConfigDir entfernt." -ForegroundColor Green
    [void]$auto.Add("$ConfigDir entfernt (inkl. ACL-Lockdown-Umgehung via icacls)")
  } catch {
    Write-Host "WARNUNG: $ConfigDir konnte nicht vollstaendig entfernt werden: $($_.Exception.Message)" -ForegroundColor Yellow
    [void]$manual.Add("$ConfigDir manuell loeschen. Falls ACLs/immer wieder blockieren (Admin-Konsole):  takeown /f `"$ConfigDir`" /r /d y  +  icacls `"$ConfigDir`" /grant Administratoren:F /t  +  Remove-Item `"$ConfigDir`" -Recurse -Force")
  }
}

# --- 5) testsigning + Zertifikate: NUR Hinweis (absichtliche Luecke) --------------
# testsigning und die Vertrauens-Zertifikate bleiben absichtlich bestehen –
# sie stoeren die Deinstallation nicht und sollen bei einer spateren erneuten
# Installation wieder da sein. Der User entscheidet manuell.

Write-Host ''
Write-Host '--- 5) testsigning + Zertifikate (manuell, bewusst NICHT automatisiert) --' -ForegroundColor Cyan
$tsActive = $false
try {
  $bcd = (bcdedit /enum '{current}') -join "`n"
  $tsActive = $bcd -match 'testsigning\s+Yes'
} catch { }
if ($tsActive) {
  Write-Host 'testsigning ist auf diesem System noch AKTIV.' -ForegroundColor Yellow
  Write-Host '  Abschalten (Admin-PowerShell, danach Reboot):' -ForegroundColor Yellow
  Write-Host '    bcdedit /deletevalue testsigning' -ForegroundColor Yellow
  Write-Host '    Restart-Computer' -ForegroundColor Yellow
  [void]$manual.Add('Optional: testsigning abschalten:  bcdedit /deletevalue testsigning  (Admin) + Restart-Computer')
} else {
  Write-Host 'testsigning ist nicht aktiv – nichts zu tun.' -ForegroundColor Green
}
Write-Host 'Zertifikate (optional manuell entfernen, certlm.msc):' -ForegroundColor Yellow
Write-Host '  LocalMachine\Root + LocalMachine\TrustedPublisher:' -ForegroundColor Yellow
Write-Host '    CN=WDKTestCert ... (Build-Signatur) und CN=httpscreen-dev (install-dev.ps1)' -ForegroundColor Yellow
Write-Host '    sowie LocalMachine\My: CN=httpscreen-dev (das eigene Signatur-Zertifikat).' -ForegroundColor Yellow
[void]$manual.Add('Optional: WDKTestCert-/httpscreen-dev-Zertifikate aus LocalMachine\Root, TrustedPublisher und My entfernen (certlm.msc)')

# --- Abschluss: Zusammenfassung ---------------------------------------------------

Write-Host ''
if (-not $Uninstall) {
  Write-Host '=== Trockenlauf – nichts geaendert ===' -ForegroundColor Yellow
  if ($plan.Count -gt 0) {
    Write-Host 'Wuerde erledigt:' -ForegroundColor Yellow
    foreach ($p in $plan) { Write-Host "  - $p" -ForegroundColor Yellow }
  } else {
    Write-Host 'Es war nichts zu tun.' -ForegroundColor Green
  }
  Write-Host ''
  Write-Host 'Echt ausfuehren mit:' -ForegroundColor Cyan
  Write-Host '  powershell -ExecutionPolicy Bypass -File scripts\uninstall-dev.ps1 -Uninstall' -ForegroundColor Cyan
  Write-Host '  (oder Doppelklick auf uninstall-driver.bat im Repo-Root)' -ForegroundColor Cyan
  return
}

Write-Host '=== Automatisch erledigt ===' -ForegroundColor Green
if ($auto.Count -gt 0) {
  foreach ($a in $auto) { Write-Host "  + $a" -ForegroundColor Green }
} else {
  Write-Host '  (nichts – war alles schon weg)' -ForegroundColor Green
}
if ($manual.Count -gt 0) {
  Write-Host '=== Manuell zu tun / Hinweise ===' -ForegroundColor Yellow
  foreach ($m in $manual) { Write-Host "  ! $m" -ForegroundColor Yellow }
}
Write-Host ''
Write-Host 'Der virtuelle Monitor ist nicht mehr aktiv. Ein Reboot ist nicht zwingend noetig,' -ForegroundColor Cyan
Write-Host 'kann aber aufraeumen (empfohlen, falls testsigning abgeschaltet wird).' -ForegroundColor Cyan