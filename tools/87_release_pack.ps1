# SPDX-License-Identifier: GPL-3.0-or-later
# tools/87 (2026-12-26): makes the release folder + zip from an ALLOWLIST (memory: release-allowlist-only; RELEASE_PLAN.md
# section 2). Nothing is copied unless it is named here; tools/88_release_check.ps1 then checks the result.
#   powershell -ExecutionPolicy Bypass -File tools/87_release_pack.ps1 [-NoZip] [-SkipHelper]
# Output: release\Splat2nRecomp-v<ver>-Windows-x64\ (+ .zip). Downloads (once, kept in release\_downloads): the official
# embeddable Python from python.org and the oead + lz4 wheels from PyPI (pip download). Needs: the dev tree built
# (Splat2nRecomp.exe, build\splat2\bin), C:\llvm-9.0.0 (the clang that compiles the game: same version = same code),
# the .NET 10 SDK (shader helper, self-contained). Time: ~2-4 min.
param([switch]$NoZip, [switch]$SkipHelper, [string]$Llvm = 'C:\llvm-9.0.0', [string]$PyVer = '3.12.10')
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root
$ver = (Select-String -Path games\splat2\splat2_version.h -Pattern 'SPLAT2NRECOMP_VERSION\s+"([^"]+)"').Matches[0].Groups[1].Value
if (-not $ver) { $ver = '0.7' }
$name = "Splat2nRecomp-v$ver-Windows-x64"
$R = Join-Path $Root "release\$name"
$dl = Join-Path $Root 'release\_downloads'
New-Item -ItemType Directory -Force $dl | Out-Null
if (Test-Path $R) { Remove-Item -Recurse -Force $R }
New-Item -ItemType Directory -Force $R | Out-Null
$log = Join-Path $Root 'logs\87_release_pack.txt'; "release pack $name $(Get-Date)" | Set-Content $log
function Put([string]$src, [string]$dst) {      # one file, allowlisted
    $to = Join-Path $R $dst; New-Item -ItemType Directory -Force (Split-Path $to) | Out-Null
    if (-not (Test-Path $src -PathType Leaf)) { throw "missing: $src" }
    Copy-Item $src $to -Force; "file $dst" | Add-Content $log
}
function PutDir([string]$src, [string]$dst, [string[]]$include = @('*')) {      # a folder's files of the given kinds
    Get-ChildItem $src -Recurse -File -Include $include | Where-Object { $_.FullName -notmatch '\\__pycache__\\' } | ForEach-Object {
        Put $_.FullName (Join-Path $dst $_.FullName.Substring((Resolve-Path $src).Path.Length + 1)) }
}

# 1. the launcher + the game program (no pdb / map / lib / exp; no game DLL: the player's PC builds that)
Put 'Splat2nRecomp.exe' 'Splat2nRecomp.exe'
[IO.File]::WriteAllText((Join-Path $R 'VERSION.txt'), "$ver`n")      # the problem report reads it
Put 'prepare\problem_report.py' 'prepare\problem_report.py'      # Options > GAME > Problem report
Put 'CHANGELOG.md' 'CHANGELOG.md'
Put 'games\splat2\recomplauncher.json' 'recomplauncher.json'      # RecompLauncher's setup file (RELEASE_PLAN.md section 3)
# the game program built as a RELEASE (link.py --release: -DRECOMP_RELEASE = no Mods, no Campaign Kettle, no Testing tab, no debug keys)
$ErrorActionPreference = 'Continue'
& python -I recompiler\build\link.py --game splat2 --obj build\splat2\obj_O2 --gen build\splat2\gen --out build\splat2\release_bin --clang "$Llvm\bin\clang.exe" --exe splat2nrecomp.exe --host-only --release 2>&1 | ForEach-Object { [string]$_ } | Add-Content $log
$ErrorActionPreference = 'Stop'
if ($LASTEXITCODE -ne 0) { throw 'release exe build failed (logs\87_release_pack.txt)' }
Put 'build\splat2\release_bin\splat2nrecomp.exe' 'build\splat2\bin\splat2nrecomp.exe'
foreach ($f in 'SDL3.dll', 'splat_glslang.dll') { Put "build\splat2\bin\$f" "build\splat2\bin\$f" }
PutDir 'build\splat2\bin\assets\kenney_input' 'build\splat2\bin\assets\kenney_input'
New-Item -ItemType Directory -Force (Join-Path $R 'build\splat2\config') | Out-Null      # the game writes its defaults there
PutDir 'runtime\fonts_open' 'runtime\fonts_open' @('*.ttf', '*.txt', '*.md')      # open-source stand-ins for the console's system fonts (Apache-2.0 / OFL-1.1 / GPL; README there)
# the launcher's layout (tools/90_ui_editor.py) + the pictures it names: only art made for the project (games\splat2\ui\README.md)
# the seed list (perf pass 2026-12-27, E091): our PC's pipeline keys + stage variant hashes (no game code or data); a new PC
# copies it into its cache at the first start and makes those pipelines ahead (runtime/nvn/nvn_vk_m4.c vkc_seed)
python -I tools\87_seed_hb.py cache\vk cache\vk\drawn_hb.bin | Write-Host
python -I tools\87_seed_sharcb.py cache\vk cache\vk\sharcb_stages.txt | Write-Host
foreach ($s in 'pipes.bin', 'pipes_novi.bin', 'pipes_hot.bin', 'drawn_hb.bin', 'sharcb_stages.txt') { if (Test-Path "cache\vk\$s") { Put "cache\vk\$s" "build\splat2\bin\assets\vk_seed\$s" } }
if (Test-Path 'games\splat2\ui\layout.ini') { Put 'games\splat2\ui\layout.ini' 'build\splat2\bin\assets\ui\layout.ini' }
if (Test-Path 'games\splat2\ui\img') { PutDir 'games\splat2\ui\img' 'build\splat2\bin\assets\ui\img' @('*.png', '*.jpg', '*.jpeg', '*.bmp') }
# 2. the shader helper (Ryujinx's translator), self-contained: no .NET install needed
if (-not $SkipHelper) {
    $ErrorActionPreference = 'Continue'
    & powershell -ExecutionPolicy Bypass -File tools\33_build_shader_helper.ps1 -SelfContained -Out (Join-Path $R 'build\splat2\bin\shader_helper') | Add-Content $log
    $ErrorActionPreference = 'Stop'
    if (-not (Test-Path (Join-Path $R 'build\splat2\bin\shader_helper\splat_shader_helper.exe'))) { throw 'shader helper build failed (logs\33_shader_helper_build.log)' }
}
# 3. the build step: the prepare script, the recompiler (readable Python), the runtime headers the game code needs
Put 'prepare\splat2nrecomp_prepare.py' 'prepare\splat2nrecomp_prepare.py'
PutDir 'recompiler' 'recompiler' @('*.py')
Get-ChildItem runtime -File -Filter *.h | ForEach-Object { Put $_.FullName "runtime\$($_.Name)" }
Get-ChildItem runtime\nvn -File -Filter *.h | ForEach-Object { Put $_.FullName "runtime\nvn\$($_.Name)" }
Put 'runtime\game_shim.c' 'runtime\game_shim.c'
PutDir 'runtime\nocrt' 'runtime\nocrt' @('*.c', '*.h')
foreach ($f in '51_bnsh_extract.py', '52_mode_packs.py', '45_pick_actordb.py') { Put "tools\$f" "tools\$f" }
# the lifter's function list: ADDRESSES ONLY (the first column), no names; shipping it OK'd by the user 2026-12-27
$roots = Join-Path $R 'games\splat2\function_roots_592C7051.tsv'; New-Item -ItemType Directory -Force (Split-Path $roots) | Out-Null
Get-Content analysis\ghidra_main_functions.tsv | Where-Object { $_ -match '^[0-9a-fA-F]{10}\t' } | ForEach-Object { $_.Split("`t")[0] } | Set-Content $roots -Encoding ascii
$gj = Get-Content games\splat2\game.json -Raw | ConvertFrom-Json
$gj.extra_roots = @('games/splat2/function_roots_592C7051.tsv'); $gj._comment = 'Splat2nRecomp lifter config for Splatoon 2 v5.5.2 main (build ID 592C7051A4E620563D0296096D8F0AC5). Paths are relative to this folder.'
$gj | ConvertTo-Json | Set-Content (Join-Path $R 'games\splat2\game.json') -Encoding ascii
# 4. tools: hactool (reads NSP / XCI), clang + lld-link + clang's own headers (LLVM 9: the version the game is tested with)
Put 'tools\bin\hactool\hactool.exe' 'prepare\bin\hactool.exe'
function Lic([string]$url, [string]$file, [string]$dst) {      # a licence text from the project's own repository (kept in _downloads)
    $p = Join-Path $dl $file
    if (-not (Test-Path $p)) { try { Invoke-WebRequest $url -OutFile $p -UseBasicParsing } catch { Write-Host "NOTE: could not download $url" -ForegroundColor Yellow; return } }
    Put $p $dst
}
Lic 'https://raw.githubusercontent.com/SciresM/hactool/master/LICENSE' 'hactool_LICENSE.txt' 'prepare\bin\HACTOOL_LICENSE.txt'
Put "$Llvm\bin\clang.exe" 'prepare\llvm\bin\clang.exe'
Put "$Llvm\bin\lld-link.exe" 'prepare\llvm\bin\lld-link.exe'
$cv = (Get-ChildItem "$Llvm\lib\clang" -Directory | Select-Object -First 1).Name
PutDir "$Llvm\lib\clang\$cv\include" "prepare\llvm\lib\clang\$cv\include" @('*.h')
Lic 'https://raw.githubusercontent.com/llvm/llvm-project/release/9.x/llvm/LICENSE.TXT' 'llvm9_LICENSE.txt' 'prepare\llvm\LICENSE.TXT'
# 5. the official embeddable Python + oead + lz4 + zstandard (.nup input: zstd-compressed files)
$pz = Join-Path $dl "python-$PyVer-embed-amd64.zip"
if (-not (Test-Path $pz)) { Write-Host "downloading Python $PyVer (embeddable, python.org)..."; Invoke-WebRequest "https://www.python.org/ftp/python/$PyVer/python-$PyVer-embed-amd64.zip" -OutFile $pz -UseBasicParsing }
$wd = Join-Path $dl 'wheels'
$pyshort = ($PyVer.Split('.')[0..1] -join '')
if (-not (Get-ChildItem $wd -Filter 'oead-*.whl' -ErrorAction SilentlyContinue) -or -not (Get-ChildItem $wd -Filter 'lz4-*.whl' -ErrorAction SilentlyContinue) -or -not (Get-ChildItem $wd -Filter 'zstandard-*.whl' -ErrorAction SilentlyContinue)) {
    Write-Host 'downloading the oead + lz4 + zstandard wheels (PyPI)...'
    $ErrorActionPreference = 'Continue'      # pip's notices go to stderr
    & python -m pip download oead lz4 zstandard --only-binary=:all: --platform win_amd64 --python-version $pyshort -d $wd -q --disable-pip-version-check 2>&1 | ForEach-Object { [string]$_ } | Add-Content $log
    $ErrorActionPreference = 'Stop'
}
$py = Join-Path $R 'python'; New-Item -ItemType Directory -Force $py | Out-Null
Expand-Archive $pz -DestinationPath $py -Force
$sp = Join-Path $py 'Lib\site-packages'; New-Item -ItemType Directory -Force $sp | Out-Null
$ErrorActionPreference = 'Continue'      # pip installs the wheels as Python would (a wheel's .data parts, e.g. oead's C++ runtime DLL)
& python -m pip install --target $sp --no-deps --no-index --find-links $wd --platform win_amd64 --python-version $pyshort --only-binary=:all: --disable-pip-version-check --no-compile -q oead lz4 zstandard 2>&1 | ForEach-Object { [string]$_ } | Add-Content $log
$ErrorActionPreference = 'Stop'
Get-ChildItem $sp -Directory -Filter 'bin' | Remove-Item -Recurse -Force      # pip's script folder (not needed)
$pth = Get-ChildItem $py -Filter 'python*._pth' | Select-Object -First 1
(Get-Content $pth.FullName) + 'Lib\site-packages' | Set-Content $pth.FullName -Encoding ascii
"python: $((Get-ChildItem $py -Recurse -File | Measure-Object).Count) files" | Add-Content $log
# 6. licence, credits, readme; the licences of what the game program has inside (SDL3, Dear ImGui, glslang)
Put 'deps\SDL3\LICENSE.txt' 'build\splat2\bin\licenses\SDL3_LICENSE.txt'
Put 'deps\imgui-1.91.9b\LICENSE.txt' 'build\splat2\bin\licenses\IMGUI_LICENSE.txt'
Lic 'https://raw.githubusercontent.com/KhronosGroup/glslang/main/LICENSE.txt' 'glslang_LICENSE.txt' 'build\splat2\bin\licenses\GLSLANG_LICENSE.txt'
Put 'LICENSE' 'LICENSE.txt'
if (Test-Path 'README.md') { Put 'README.md' 'README.md' }
if (Test-Path 'CREDITS.md') { Put 'CREDITS.md' 'CREDITS.md' }
Get-ChildItem $R -Recurse -Directory -Filter '__pycache__' | Remove-Item -Recurse -Force      # compiled caches hold this PC's paths
# 7. check, then zip
& powershell -ExecutionPolicy Bypass -File tools\88_release_check.ps1 -Dir $R
$ok = $LASTEXITCODE -eq 0
$files = Get-ChildItem $R -Recurse -File
"{0}: {1} files, {2:N0} MB" -f $name, $files.Count, (($files | Measure-Object Length -Sum).Sum / 1MB)
if ($ok -and -not $NoZip) {
    $zip = Join-Path $Root "release\$name.zip"; if (Test-Path $zip) { Remove-Item $zip }
    & python -I (Join-Path $PSScriptRoot '87_zip.py') $R $zip      # standard zip paths (Compress-Archive writes backslashes)
if ($LASTEXITCODE) { throw 'zip failed' }
    "zip: $zip ({0:N0} MB)" -f ((Get-Item $zip).Length / 1MB)
}
if (-not $ok) { Write-Host 'RESULT: release check FAILED (no zip made)' -ForegroundColor Red; exit 1 }
Write-Host "RESULT: OK (full list: $log)" -ForegroundColor Green
