# convert_nodoc.ps1
# Convert MP4 -> AVI (240x240, 15fps, MJPEG+PCM_U8 16kHz mono) — no Docker needed
# Downloads portable ffmpeg static build automatically if not found.
#
# Usage:
#   .\convert_nodoc.ps1                      # convert all *.mp4 in .\videos\
#   .\convert_nodoc.ps1 input.mp4            # convert one file
#   .\convert_nodoc.ps1 input.mp4 output.avi # custom output name

param(
    [string]$Input  = "",
    [string]$Output = ""
)

Set-StrictMode -Off
$ErrorActionPreference = "Stop"

# ── Locate or download ffmpeg ─────────────────────────────────────────────────
$ScriptDir  = Split-Path -Parent $MyInvocation.MyCommand.Definition
$FfmpegDir  = Join-Path $ScriptDir "ffmpeg_portable"
$FfmpegExe  = Join-Path $FfmpegDir "ffmpeg.exe"

function Find-Ffmpeg {
    # 1. Check local portable copy
    if (Test-Path $FfmpegExe) { return $FfmpegExe }
    # 2. Check system PATH
    $inPath = Get-Command ffmpeg -ErrorAction SilentlyContinue
    if ($inPath) { return $inPath.Source }
    return $null
}

function Download-Ffmpeg {
    Write-Host "[+] ffmpeg not found. Downloading portable static build..." -ForegroundColor Cyan
    # BtbN ffmpeg-release-essentials Windows x64 (small bundle, ~60 MB)
    $zipUrl = "https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-gpl.zip"
    $zipPath = Join-Path $env:TEMP "ffmpeg_portable.zip"

    Write-Host "    URL: $zipUrl"
    Write-Host "    Downloading to $zipPath ..."
    $ProgressPreference = "SilentlyContinue"
    Invoke-WebRequest -Uri $zipUrl -OutFile $zipPath -UseBasicParsing
    $ProgressPreference = "Continue"

    Write-Host "    Extracting..."
    $extractDir = Join-Path $env:TEMP "ffmpeg_extract"
    if (Test-Path $extractDir) { Remove-Item $extractDir -Recurse -Force }
    Expand-Archive -Path $zipPath -DestinationPath $extractDir -Force

    # Find ffmpeg.exe inside extracted folder
    $found = Get-ChildItem -Path $extractDir -Filter "ffmpeg.exe" -Recurse | Select-Object -First 1
    if (-not $found) { throw "Could not find ffmpeg.exe in downloaded archive." }

    New-Item -ItemType Directory -Path $FfmpegDir -Force | Out-Null
    Copy-Item $found.FullName $FfmpegExe -Force
    Write-Host "    ffmpeg saved to: $FfmpegExe" -ForegroundColor Green

    # Cleanup
    Remove-Item $zipPath -Force -ErrorAction SilentlyContinue
    Remove-Item $extractDir -Recurse -Force -ErrorAction SilentlyContinue
}

$Ffmpeg = Find-Ffmpeg
if (-not $Ffmpeg) {
    Download-Ffmpeg
    $Ffmpeg = Find-Ffmpeg
}
if (-not $Ffmpeg) { Write-Error "ffmpeg not available after download attempt." ; exit 1 }
Write-Host "[i] Using ffmpeg: $Ffmpeg" -ForegroundColor DarkGray

# ── FFmpeg conversion function ────────────────────────────────────────────────
$FfmpegArgs = @(
    "-vf", "scale=240:240:force_original_aspect_ratio=decrease,pad=240:240:(ow-iw)/2:(oh-ih)/2",
    "-r", "15",
    "-c:v", "mjpeg",
    "-q:v", "7",
    "-acodec", "pcm_u8",
    "-ar", "16000",
    "-ac", "1",
    "-y"
)

function Convert-File($src, $dst) {
    if (-not (Test-Path $src)) { Write-Warning "  File not found: $src"; return }
    if (Test-Path $dst) {
        Write-Host "  [skip] Already exists: $dst" -ForegroundColor DarkGray
        return
    }
    Write-Host "[>] $([System.IO.Path]::GetFileName($src)) -> $([System.IO.Path]::GetFileName($dst))" -ForegroundColor Yellow
    & $Ffmpeg -i $src @FfmpegArgs $dst
    if ($LASTEXITCODE -eq 0) {
        Write-Host "    OK" -ForegroundColor Green
    } else {
        Write-Warning "    ffmpeg exited with code $LASTEXITCODE"
    }
}

# ── Main ──────────────────────────────────────────────────────────────────────
if ($Input -ne "") {
    # Single file mode
    $src = $Input
    if ($Output -ne "") {
        $dst = $Output
    } else {
        $dst = [System.IO.Path]::ChangeExtension($src, ".avi")
    }
    Convert-File $src $dst
} else {
    # Batch mode: convert all *.mp4 in ./videos/
    $VideosDir = Join-Path $ScriptDir "videos"
    if (-not (Test-Path $VideosDir)) {
        Write-Host "[i] No 'videos' folder found at $VideosDir, creating it..." -ForegroundColor Cyan
        New-Item -ItemType Directory -Path $VideosDir | Out-Null
        Write-Host "    Place .mp4 files into: $VideosDir"
        Write-Host "    Then run this script again."
        exit 0
    }

    $mp4Files = Get-ChildItem -Path $VideosDir -Filter "*.mp4"
    if ($mp4Files.Count -eq 0) {
        Write-Host "[i] No .mp4 files found in: $VideosDir" -ForegroundColor Yellow
        Write-Host "    Place MP4 files there and run again."
        exit 0
    }

    Write-Host "[i] Found $($mp4Files.Count) MP4 file(s) to convert." -ForegroundColor Cyan
    foreach ($f in $mp4Files) {
        $dst = Join-Path $f.DirectoryName ([System.IO.Path]::ChangeExtension($f.Name, ".avi"))
        Convert-File $f.FullName $dst
    }
    Write-Host ""
    Write-Host "[done] Batch conversion complete." -ForegroundColor Green
}
