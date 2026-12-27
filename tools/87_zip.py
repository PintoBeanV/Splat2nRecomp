# tools/87_zip.py (2026-12-27): zips the release folder with standard zip paths (forward slashes). PowerShell 5.1's
# Compress-Archive writes backslashes, which other tools (RecompLauncher, Linux unzip) can misread.
# Run: python -I tools\87_zip.py <release folder> <out.zip>
import os, sys, zipfile

src, out = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
if os.path.exists(out): os.remove(out)
n = 0
with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for root, dirs, files in os.walk(src):
        dirs.sort()
        for f in sorted(files):
            p = os.path.join(root, f)
            z.write(p, os.path.relpath(p, src).replace(os.sep, '/')); n += 1
with zipfile.ZipFile(out) as z:
    bad = [i for i in z.namelist() if '\\' in i]
    top = 'recomplauncher.json' in z.namelist()
print('zip: %s (%d files, %.0f MB); backslash paths: %d; recomplauncher.json at the top: %s'
      % (out, n, os.path.getsize(out) / 2 ** 20, len(bad), 'yes' if top else 'NO'))
sys.exit(1 if bad or not top else 0)
