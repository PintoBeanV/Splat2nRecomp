# Splat2nRecomp tools/59_make_launcher.ps1 (2026-12-10): builds Splat2nRecomp.exe in the project folder, the double-click way in
# (games/splat2/launcher/splat2nrecomp_launcher.c: no console, opens the launcher's main menu, starts the last build like Play.bat).
# Needs: clang + llvm-rc (LLVM), python with Pillow (the icon). Run: powershell -ExecutionPolicy Bypass -File tools\59_make_launcher.ps1
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root
$B = Join-Path $Root 'build\launcher'
New-Item -ItemType Directory -Force $B | Out-Null
$rcexe = (Get-Command llvm-rc -ErrorAction SilentlyContinue).Source
if (-not $rcexe) { $rcexe = 'C:\llvm-9.0.0\bin\llvm-rc.exe' }
& python -I tools\59_launcher_icon.py (Join-Path $B 'splat2nrecomp.ico')
if ($LASTEXITCODE) { Write-Host 'FAILED: icon' -ForegroundColor Red; exit 1 }
@'
#include <winver.h>
1 ICON "splat2nrecomp.ico"
VS_VERSION_INFO VERSIONINFO
FILEVERSION 0,1,0,0
PRODUCTVERSION 0,1,0,0
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904B0"
    BEGIN
      VALUE "FileDescription", "Splat2nRecomp launcher"
      VALUE "ProductName", "Splat2nRecomp"
      VALUE "FileVersion", "0.1"
      VALUE "ProductVersion", "0.1"
      VALUE "OriginalFilename", "Splat2nRecomp.exe"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x409, 1200
  END
END
'@ | Set-Content -Encoding ascii (Join-Path $B 'splat2nrecomp.rc')
Push-Location $B
& $rcexe /nologo /fo splat2nrecomp.res splat2nrecomp.rc
$rc = $LASTEXITCODE
Pop-Location
if ($rc) { Write-Host 'FAILED: resources (llvm-rc)' -ForegroundColor Red; exit 1 }
$exe = Join-Path $Root 'Splat2nRecomp.exe'
& clang -O2 -municode -o $exe games\splat2\launcher\splat2nrecomp_launcher.c (Join-Path $B 'splat2nrecomp.res') `
    -luser32 '-Wl,/SUBSYSTEM:WINDOWS' 2>&1 | Out-File -Encoding utf8 (Join-Path $B 'build.log')
if ($LASTEXITCODE -or -not (Test-Path $exe)) { Write-Host "FAILED: compile (see build\launcher\build.log)" -ForegroundColor Red; Get-Content (Join-Path $B 'build.log') -TotalCount 15; exit 1 }
Write-Host ("Built Splat2nRecomp.exe ({0:N0} KB): double-click it to play. Icon preview: build\launcher\splat2nrecomp.png" -f ((Get-Item $exe).Length / 1KB)) -ForegroundColor Green
