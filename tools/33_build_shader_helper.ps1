# Splat2nRecomp tools/33_build_shader_helper.ps1
# Builds the shader helper (libs\ryu_shader_helper: Ryujinx's MIT shader translator as a child process of the game, used
# for stages our translator would emit as a dispatcher loop) inside refs\ryujinx-src\src, and copies it to
# build\splat2\bin\shader_helper\ (plus Ryujinx's LICENSE). Needs the .NET 10 SDK. Time: ~1 min.
# Run   : powershell -ExecutionPolicy Bypass -File "C:\ClaudeMods\Splatoon 2\tools\33_build_shader_helper.ps1"
# -SelfContained -Out <dir> (tools/87 release pack): with the .NET runtime inside, so players need no .NET install.
param([string]$Out = '', [switch]$SelfContained)
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Src = Join-Path $Root 'libs\ryu_shader_helper'
$Dst = Join-Path $Root 'refs\ryujinx-src\src\Splat.ShaderHelper'
if (-not $Out) { $Out = Join-Path $Root 'build\splat2\bin\shader_helper' }
New-Item -ItemType Directory -Force $Dst | Out-Null
Copy-Item (Join-Path $Src '*') $Dst -Force
$log = Join-Path $Root 'logs\33_shader_helper_build.log'
& dotnet publish (Join-Path $Dst 'Splat.ShaderHelper.csproj') -c Release -o $Out --nologo -v q @(if ($SelfContained) { '-r', 'win-x64', '--self-contained', 'true', '-p:SatelliteResourceLanguages=en' }) *> $log
if ($LASTEXITCODE -ne 0) { "FAILED (dotnet publish), see $log"; Get-Content $log -Tail 15; exit 1 }
Copy-Item (Join-Path $Root 'refs\ryujinx-src\LICENSE.txt') (Join-Path $Out 'RYUJINX_LICENSE.txt') -Force
"built: $(Join-Path $Out 'splat_shader_helper.exe')"
