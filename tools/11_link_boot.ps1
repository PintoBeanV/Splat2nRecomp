# Splat2nRecomp tools/11_link_boot.ps1
# Runtime bootstrap: links the lifted objects (build\splat2\obj_O1, from tools/10 -Opt -O1) + runtime\game_shim.c into
# build\splat2\bin\splat2_game.dll, links the host exe (runtime\*.c + games\splat2\*.c) into splat2nrecomp.exe, then does a
# first boot run: map main at 0x7100000000, nninitStartup -> static constructors -> nnMain, until it crashes, traps,
# hangs (killed after -Timeout seconds) or exits. Unimplemented imports return 0 and are counted.
# Output: logs\run\summary.log (read this first), unimplemented.txt, imports.log, crash.txt, boot.log, game.log.
# -Phase 1 stops after nninitStartup, -Phase 2 after the constructors. -Strict stops at the first import with no handler.
# -NoRun only links.  Time: DLL link unknown (guess 1-5 min for ~200 MB of objects), boot run up to -Timeout.
# Run   : powershell -ExecutionPolicy Bypass -File "C:\ClaudeMods\Splatoon 2\tools\11_link_boot.ps1"
param([string]$Clang = 'C:\llvm-9.0.0\bin\clang.exe', [string]$Obj = '', [int]$Phase = 0,
      [int]$Timeout = 60, [int]$Grace = 20, [switch]$Strict, [switch]$NoRun)
# 2026-11-27: the -O2 objects (tools/10 -Opt -O2) once that build is complete, else -O1
if (-not $Obj) { $Obj = if (Test-Path (Join-Path (Split-Path -Parent $PSScriptRoot) 'build\splat2\obj_O2\complete.txt')) { 'build\splat2\obj_O2' } else { 'build\splat2\obj_O1' } }

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root
$LogDir = Join-Path $Root 'logs\11_link'
New-Item -ItemType Directory -Force $LogDir | Out-Null
if (-not (Test-Path $Clang)) { Write-Host "FAILED: clang not found at $Clang" -ForegroundColor Red; exit 1 }
if (-not (Test-Path (Join-Path $Obj 'table.obj'))) { Write-Host "FAILED: no objects in $Obj (run tools/10 -Opt -O1 -KeepO0 c_01b2.c)" -ForegroundColor Red; exit 1 }
if (-not (Test-Path 'dump\elf\main.elf')) { Write-Host 'FAILED: dump\elf\main.elf missing' -ForegroundColor Red; exit 1 }

Write-Host "Linking (game DLL from $Obj + host exe). The DLL link can take a few minutes..."
$t0 = Get-Date
$old = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
& python -I recompiler\build\link.py --game splat2 --obj $Obj --gen build\splat2\gen --out build\splat2\bin --clang $Clang --exe splat2nrecomp.exe 2>&1 |
    ForEach-Object { "$_" } | Tee-Object -FilePath (Join-Path $LogDir 'link.log') | Select-Object -Last 12 | ForEach-Object { Write-Host $_ }
$rc = $LASTEXITCODE; $ErrorActionPreference = $old
Write-Host ("link: {0:N1} min, full log logs\11_link\link.log" -f ((Get-Date) - $t0).TotalMinutes)
if ($rc -ne 0) { Write-Host 'FAILED: link step (see above)' -ForegroundColor Red; exit 1 }
if ($NoRun) { exit 0 }

$Run = Join-Path $Root 'logs\run'
if (Test-Path $Run) { Remove-Item -Recurse -Force $Run }
New-Item -ItemType Directory -Force $Run | Out-Null
$runArgs = @('--phase', "$Phase", '--logs', 'logs\run') + @(if ($Strict) { '--strict' })
$env:SPLAT_HIDE = '1'      # test runs keep the window off-screen (tools/20 shows it)
$env:SPLAT_WATCHDOG = [string]([Math]::Max(5, $Timeout - $Grace))   # the exe writes hang.txt, the exit reports (graphics: pipeline cache save) and exits (7) before the kill
Write-Host "Boot run (phase limit $Phase, timeout $Timeout s)..."
$p = Start-Process -FilePath 'build\splat2\bin\splat2nrecomp.exe' -ArgumentList $runArgs -NoNewWindow -PassThru `
        -RedirectStandardOutput (Join-Path $Run 'stdout.txt') -RedirectStandardError (Join-Path $Run 'stderr.txt')
$null = $p.Handle      # keep the handle open, or ExitCode reads empty
if (-not $p.WaitForExit($Timeout * 1000)) {
    Stop-Process -Id $p.Id -Force
    Write-Host "TIMEOUT: still running after $Timeout s (hang or busy loop); killed" -ForegroundColor Yellow
    $exit = 'timeout'
} else { $exit = $p.ExitCode }

Write-Host "==== Summary (exit $exit; 2 trap, 3 unimpl insn, 4 host exception, 5 strict, 7 watchdog) ===="
Get-Content (Join-Path $Run 'stdout.txt') -ErrorAction SilentlyContinue | Select-Object -Last 8 | ForEach-Object { Write-Host "  $_" }
if (Test-Path (Join-Path $Run 'crash.txt')) { Write-Host '-- crash.txt (head):'; Get-Content (Join-Path $Run 'crash.txt') -TotalCount 3 | ForEach-Object { Write-Host "  $_" } }
if (Test-Path (Join-Path $Run 'unimplemented.txt')) {
    $u = @(Get-Content (Join-Path $Run 'unimplemented.txt'))
    Write-Host "-- unimplemented imports called: $($u.Count) (top 8 by calls):"
    $u | Select-Object -First 8 | ForEach-Object { Write-Host "  $_" }
} else { Write-Host '-- no unimplemented.txt (killed before exit: see imports.log for the STUB lines)' }
if (Test-Path (Join-Path $Run 'nvn_calls.txt')) {
    $n = @(Get-Content (Join-Path $Run 'nvn_calls.txt'))
    Write-Host "-- NVN placeholder functions called: $($n.Count) (top 5):"
    $n | Sort-Object { [long]($_.Trim() -split '\s+')[0] } -Descending | Select-Object -First 5 | ForEach-Object { Write-Host "  $_" }
}
$opens = @(Select-String -Path (Join-Path $Run 'fs.log') -Pattern ' open .* -> ' -ErrorAction SilentlyContinue).Count
$miss = @(Select-String -Path (Join-Path $Run 'fs.log') -Pattern 'not found' -ErrorAction SilentlyContinue).Count
Write-Host "-- fs: $opens files opened, $miss not found (fs.log)"
$stubs = @(Select-String -Path (Join-Path $Run 'imports.log') -Pattern '^STUB' -ErrorAction SilentlyContinue).Count
Write-Host "-- imports.log: $stubs first-call STUB lines; send me summary.log + crash.txt if short"
