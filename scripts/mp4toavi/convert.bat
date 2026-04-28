@echo off
REM Convert all MP4 files in current directory to AVI (240x240, 24fps, MJPEG+PCM)
REM Usage: Place MP4 files in a folder, then run:
REM   docker run --rm -v "%cd%:/data" mp4toavi
REM
REM Or convert a single file:
REM   docker run --rm -v "%cd%:/data" mp4toavi input.mp4 -vf "scale=240:240:force_original_aspect_ratio=decrease,pad=240:240:(ow-iw)/2:(oh-ih)/2" -r 24 -c:v mjpeg -q:v 3 -acodec pcm_u8 -ar 16000 -ac 1 output.avi

if "%~1"=="" (
    echo Usage: convert.bat input.mp4 [output.avi]
    echo.
    echo Docker usage:
    echo   Build:  docker build -t mp4toavi .
    echo   Run:    docker run --rm -v "%%cd%%:/data" mp4toavi input.mp4 -vf "scale=240:240:force_original_aspect_ratio=decrease,pad=240:240:(ow-iw)/2:(oh-ih)/2" -r 15 -c:v mjpeg -q:v 7 -acodec pcm_u8 -ar 16000 -ac 1 output.avi
    exit /b 1
)

set INPUT=%~1
if "%~2"=="" (
    set OUTPUT=%~n1.avi
) else (
    set OUTPUT=%~2
)

docker run --rm -v "%cd%:/data" mp4toavi "%INPUT%" -vf "scale=240:240:force_original_aspect_ratio=decrease,pad=240:240:(ow-iw)/2:(oh-ih)/2" -r 15 -c:v mjpeg -q:v 7 -acodec pcm_u8 -ar 16000 -ac 1 -y "%OUTPUT%"
