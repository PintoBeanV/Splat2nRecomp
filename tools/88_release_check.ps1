# SPDX-License-Identifier: GPL-3.0-or-later
# tools/88 (2026-12-26): checks a release folder (tools/87 makes it) before anything is published. FAILS on:
#  - game files, keys, dumps (nsp/xci/nca/nsz/keys, Nintendo formats), the built game (splat2_game.dll, gen, obj)
#  - debug + dev files (pdb, map, lib, exp, obj) and dev folders (logs, saves, cache, dump, analysis, ghidra, refs, mods,
#    recordings, mockups, bug pics, ...): the release is an allowlist (memory: release-allowlist-only)
#  - personal details in ANY file (text or binary, ASCII or UTF-16): this PC's user name, the git email, the user
#    profile path, and each line of config\release_check_private.txt (git-ignored; e.g. a real name) when it exists
#   powershell -ExecutionPolicy Bypass -File tools/88_release_check.ps1 -Dir release\Splat2nRecomp-v0.7-Windows-x64
param([Parameter(Mandatory = $true)][string]$Dir)
$Root = Split-Path -Parent $PSScriptRoot
$Dir = (Resolve-Path $Dir).Path
$bad = New-Object System.Collections.Generic.List[string]
$badExt = '.nsp', '.xci', '.nca', '.nsz', '.xcz', '.nro', '.nso', '.keys', '.tik', '.cert', '.szs', '.sarc', '.bfres', '.bntx', '.byml', '.bymlz', '.zs', '.bnsh', '.pack', '.bfsar', '.elf',
          '.pdb', '.map', '.lib', '.exp', '.ilk', '.obj', '.o', '.dmp', '.log'
$badDir = 'dump', 'logs', 'saves', 'saves_old', 'cache', 'cachedecrypted', 'analysis', 'ghidra', 'refs', 'mods', 'recordings', 'mockups', 'bug pics', 'webrips',
          'recompdata', 'gen', 'obj_o0', 'obj_o1', 'obj_o2', 'obj_host', 'ryujinx', '.claude', '.git', 'pieces', 'deps', 'romfs', 'exefs', 'dlc_romfs', 'decrypted', 'overlay_scene'
$files = Get-ChildItem $Dir -Recurse -File
foreach ($f in $files) {
    $rel = $f.FullName.Substring($Dir.Length + 1)
    $parts = $rel.ToLower().Split('\')
    foreach ($p in $parts[0..($parts.Count - 2)]) { if ($badDir -contains $p) { $bad.Add("dev/game folder: $rel"); break } }
    if ($badExt -contains $f.Extension.ToLower()) { $bad.Add("file type $($f.Extension): $rel") }
    if ($f.Name -match '_game\.dll$') { $bad.Add("the built game: $rel") }
    if ($f.Name -match '^(stdout|stderr|crash|hang).*\.txt$|_flash\.txt$|_stalls\.txt$|^setup\.ini$') { $bad.Add("a run's output: $rel") }
}
# personal details (never written into this file: read at run time)
$needles = New-Object System.Collections.Generic.List[string]
if ($env:USERNAME -and $env:USERNAME.Length -ge 3) { $needles.Add($env:USERNAME) }
if ($env:USERPROFILE) { $needles.Add($env:USERPROFILE) }
$em = (& git -C $Root config user.email 2>$null); if ($em) { $needles.Add($em.Trim()) }
$priv = Join-Path $Root 'config\release_check_private.txt'
if (Test-Path $priv) { Get-Content $priv | Where-Object { $_.Trim().Length -ge 3 -and -not $_.StartsWith('#') } | ForEach-Object { $needles.Add($_.Trim()) } }
$needles = @($needles | Sort-Object -Unique)
$latin = [Text.Encoding]::GetEncoding(28591)
foreach ($f in $files) {
    if ($f.Length -gt 400MB) { $bad.Add("too big to scan: $($f.Name)"); continue }
    $txt = $latin.GetString([IO.File]::ReadAllBytes($f.FullName))
    foreach ($n in $needles) {
        $w = ($n.ToCharArray() | ForEach-Object { [string]$_ + [char]0 }) -join ''      # UTF-16LE
        if ($txt.IndexOf($n, [StringComparison]::OrdinalIgnoreCase) -ge 0 -or $txt.IndexOf($w, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
            $bad.Add("personal detail (#$([array]::IndexOf($needles, $n))) in $($f.FullName.Substring($Dir.Length + 1))")
        }
    }
}
$out = Join-Path $Root 'logs\88_release_check.txt'
New-Item -ItemType Directory -Force (Split-Path $out) | Out-Null
@("release check $Dir  $(Get-Date)", "$($files.Count) files; $($needles.Count) personal strings checked (not listed here)") + $bad | Set-Content $out
"release check: $($files.Count) files, $($needles.Count) personal strings checked: $($bad.Count) problems (list: logs\88_release_check.txt)"
$bad | Select-Object -First 15 | ForEach-Object { "  $_" }
if ($bad.Count) { exit 1 } else { exit 0 }
