# Run MiniTV Video Server natively with screen capture enabled.
# (Docker cannot access the host display, so screen capture must run natively.)

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $scriptDir

Write-Host "=== MiniTV Video Server (with Screen Capture) ===" -ForegroundColor Cyan

# Check Python
if (-not (Get-Command python -ErrorAction SilentlyContinue)) {
    Write-Host "ERROR: Python not found in PATH" -ForegroundColor Red
    exit 1
}

# Create venv if needed
if (-not (Test-Path "venv")) {
    Write-Host "Creating virtual environment..." -ForegroundColor Yellow
    python -m venv venv
}

# Activate venv
& "$scriptDir\venv\Scripts\Activate.ps1"

# Install/update dependencies
Write-Host "Installing dependencies..." -ForegroundColor Yellow
pip install -q flask opencv-python-headless numpy mss

# Create movies dir if missing
if (-not (Test-Path "movies")) { New-Item -ItemType Directory -Path "movies" | Out-Null }

# Start server with screen capture enabled
Write-Host ""
Write-Host "Starting server on http://0.0.0.0:8888" -ForegroundColor Green
Write-Host "Screen capture: ENABLED" -ForegroundColor Green
Write-Host "Press Ctrl+C to stop" -ForegroundColor DarkGray
Write-Host ""

$env:ENABLE_SCREEN = "1"
python app.py
