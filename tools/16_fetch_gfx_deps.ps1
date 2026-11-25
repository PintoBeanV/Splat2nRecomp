# 16_fetch_gfx_deps.ps1: downloads the third-party graphics/input libraries into deps\ (git-ignored), once.
#   deps\Vulkan-Headers   Khronos Vulkan-Headers (Apache-2.0 / MIT), headers only; the loader is the driver's vulkan-1.dll
#   deps\glslang          glslang 16.6.0 Windows release (include\, lib\): GLSL -> SPIR-V, built into splat_glslang.dll
#   deps\SDL3             SDL3 VC development package (zlib): controllers (later)
# Usage: powershell -ExecutionPolicy Bypass -File tools\16_fetch_gfx_deps.ps1
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Deps = Join-Path $Root 'deps'
New-Item -ItemType Directory -Force $Deps | Out-Null
$ProgressPreference = 'SilentlyContinue'
$items = @(
    @{ name = 'Vulkan-Headers'; url = 'https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/vulkan-sdk-1.4.341.0.zip'; check = 'include\vulkan\vulkan.h' },
    @{ name = 'glslang'; url = 'https://github.com/KhronosGroup/glslang/releases/download/16.6.0/glslang-16.6.0-windows-x86_64-release.zip'; check = 'include\glslang\Include\glslang_c_interface.h' },
    @{ name = 'SDL3'; url = 'https://github.com/libsdl-org/SDL/releases/download/release-3.2.26/SDL3-devel-3.2.26-VC.zip'; check = 'include\SDL3\SDL.h' }
)
foreach ($it in $items) {
    $dst = Join-Path $Deps $it.name
    if (Test-Path (Join-Path $dst $it.check)) { Write-Host "$($it.name): present"; continue }
    $zip = Join-Path $Deps "$($it.name).zip"
    $tmp = Join-Path $Deps "$($it.name)_unpack"
    Write-Host "$($it.name): downloading $($it.url)"
    try { Invoke-WebRequest -Uri $it.url -OutFile $zip -UseBasicParsing } catch { Write-Host "  FAILED: $_"; continue }
    if (Test-Path $tmp) { Remove-Item -Recurse -Force $tmp }
    Expand-Archive -Path $zip -DestinationPath $tmp
    # the archive has one top folder (or none): find the folder that holds the check file
    $top = Get-ChildItem $tmp -Recurse -Directory | Where-Object { Test-Path (Join-Path $_.FullName $it.check) } | Select-Object -First 1
    $src = if (Test-Path (Join-Path $tmp $it.check)) { Get-Item $tmp } else { $top }
    if (-not $src) { Write-Host "  FAILED: $($it.check) not in the archive"; continue }
    if (Test-Path $dst) { Remove-Item -Recurse -Force $dst }
    Move-Item $src.FullName $dst
    if (Test-Path $tmp) { Remove-Item -Recurse -Force $tmp }
    Remove-Item $zip
    Write-Host "  -> $dst"
}
Write-Host '==== deps ===='
foreach ($it in $items) { Write-Host ("  {0,-15} {1}" -f $it.name, $(if (Test-Path (Join-Path (Join-Path $Deps $it.name) $it.check)) { 'ok' } else { 'MISSING' })) }
