# make_sd_package.ps1 - lays out everything safir needs on the SD card, ready to copy in one go:
#   sd_package\switch\.overlays\safir.ovl
#   sd_package\switch\safir\dict.bin, VOCR6.2_S_w8.vocr, VOCR6.2_N_w8g2.vocr, textspot8_t64n8c16_w8.vtsp
#   sd_package\switch\safir\names.bin    (people, places and game characters, when it is built)
#   sd_package\switch\safir\hooks\       (text-hook scripts, 0xDC00/scripts, MIT, and LunaHook, GPL-3.0)
#   sd_package\config\safir\config.ini   (every option)
# Copy the config and switch folders in sd_package onto the SD card root, replacing existing
# files. Only files whose contents changed are rewritten, so timestamps show what is new.
#
# Run from the repo root: powershell -ExecutionPolicy Bypass -File .\tools\make_sd_package.ps1
param([switch]$Quiet) # -Quiet: no file list (build_switch.ps1 prints its own summary)
$ErrorActionPreference = "Stop"
Set-Location (Split-Path $PSScriptRoot -Parent)

foreach ($f in "dist\safir.ovl", "dist\dict.bin", "dist\VOCR6.2_S_w8.vocr", "dist\VOCR6.2_N_w8g2.vocr", "dist\textspot8_t64n8c16_w8.vtsp") {
    if (-not (Test-Path $f)) { Write-Host "MISSING: $f (run build_switch.ps1 first)" -ForegroundColor Red; exit 1 }
}

$pkg = "sd_package"
New-Item -ItemType Directory -Force "$pkg\switch\.overlays", "$pkg\switch\safir", "$pkg\config\safir" | Out-Null
# Files are copied only when their contents differ, so unchanged ones keep their timestamps
# and show what is new.
$script:changed = @()
function Sync-File($src, $dst) {
    if ((Test-Path $dst) -and (Get-Item $src).Length -eq (Get-Item $dst).Length -and
        (Get-FileHash $src).Hash -eq (Get-FileHash $dst).Hash) { return }
    Copy-Item -Force $src $dst
    $script:changed += (Split-Path $dst -Leaf)
}
Sync-File dist\safir.ovl "$pkg\switch\.overlays\safir.ovl"
Sync-File dist\dict.bin "$pkg\switch\safir\dict.bin"
python tools/build_pitch.py
if ($LASTEXITCODE) { throw "Pitch index build failed" }
Sync-File .cache\models\VOCR6.2_L_w8_2l.vocr "$pkg\switch\safir\VOCR6.2_L_w8_2l.vocr"
Sync-File dist\pitch.bin "$pkg\switch\safir\pitch.bin"
Sync-File tools\pitch-license.txt "$pkg\switch\safir\pitch-license.txt"
Sync-File dist\unidic-license.txt "$pkg\switch\safir\unidic-license.txt"
Sync-File tools\dictionary-license.txt "$pkg\switch\safir\dictionary-license.txt"
if (Test-Path dist\names.bin) { # people, places and game characters: python tools\build_names.py
    Sync-File dist\names.bin "$pkg\switch\safir\names.bin"
    Sync-File tools\names-license.txt "$pkg\switch\safir\names-license.txt"
} else { Write-Host "NOTE: no dist\names.bin (python tools\build_names.py): the package has no name dictionary" -ForegroundColor Yellow }
Sync-File dist\VOCR6.2_S_w8.vocr "$pkg\switch\safir\VOCR6.2_S_w8.vocr"
Sync-File dist\VOCR6.2_N_w8g2.vocr "$pkg\switch\safir\VOCR6.2_N_w8g2.vocr"
Sync-File dist\textspot8_t64n8c16_w8.vtsp "$pkg\switch\safir\textspot8_t64n8c16_w8.vtsp"
if (-not (Test-Path dist\hooks\index.txt)) { Write-Host "MISSING: dist\hooks (run build_switch.ps1 first)" -ForegroundColor Red; exit 1 }
New-Item -ItemType Directory -Force "$pkg\switch\safir\hooks" | Out-Null
$before = $script:changed.Count
Get-ChildItem -File -LiteralPath dist\hooks | ForEach-Object { Sync-File $_.FullName (Join-Path "$pkg\switch\safir\hooks" $_.Name) }
$nh = $script:changed.Count - $before
if ($nh -gt 0) { $script:changed = @($script:changed | Select-Object -First $before) + "hooks ($nh files)" }

$config = @"
[safir]
; Buttons pressed together to scan the screen (opens/closes safir).
; Names: L R ZL ZR LS RS DUP DDOWN DLEFT DRIGHT A B X Y MINUS PLUS
scan_combo=ZL+ZR
; Popup width in screen pixels: auto (widest that fits in memory) or 480-1024.
; The popup is drawn 1:1 (sharp); 384 px tall. 640 = 0.98 MB, 768 = 1.18 MB.
popup_width=auto
; OCR model: auto (Normal when the overlay memory has room, else Small), small, normal or large. Large needs extra loader memory.
; Normal (VOCR6.2_N_w8g2.vocr) makes about half the mistakes and needs ~220 KB more memory.
ocr_model=auto
; Line finder: textspot8 (trained spotter, reads small two-line panels) or classic.
line_finder=textspot8
; 1: touching the screen with two fingers also opens Safir and scans (for games that use ZL+ZR).
touch_scan=1
; 1: the OCR model borrows the popup's memory during a scan instead of its own (saves
; ~0.4-0.7 MB; the popup is hidden while scanning). Experimental.
share_popup_memory=0
; 1: text hooks. For games with a script in sdmc:/switch/safir/hooks/ Safir reads the text
; from the game itself, so opening it shows the words at once. Uses ~230 KB. Off with cheats.
text_hook=1
; Show hooked dialogue directly in Safir's own textbox.
hook_panel=0
; Show pitch contours. Click the right stick to cycle alternate accents.
pitch_accent=0

"@
$cfgPath = Join-Path (Get-Location) "$pkg\config\safir\config.ini"
$cfgText = $config.Replace("`r`n", "`n")
if (-not (Test-Path $cfgPath) -or [IO.File]::ReadAllText($cfgPath) -ne $cfgText) {
    [IO.File]::WriteAllText($cfgPath, $cfgText, (New-Object Text.UTF8Encoding $false))
    $script:changed += "config.ini"
}

$root = (Resolve-Path $pkg).Path
if (Test-Path "$pkg\safir_sd.zip") { Remove-Item -Force "$pkg\safir_sd.zip" } # no zip any more: plain files
if ($script:changed.Count -eq 0) { Write-Output "package: unchanged" }
else { Write-Output ("package: updated " + ($script:changed -join ", ")) }

if (-not $Quiet) {
    Get-ChildItem -Recurse -File -Force $pkg | ForEach-Object {
        "{0,-45} {1,12:N0} bytes" -f $_.FullName.Substring($root.Length + 1), $_.Length
    }
    Write-Host "SD package ready: copy the config and switch folders in $pkg\ to the SD card root." -ForegroundColor Green
}
