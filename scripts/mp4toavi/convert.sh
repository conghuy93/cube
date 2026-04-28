#!/bin/bash
# Convert MP4 to AVI (240x240, 24fps, MJPEG+PCM) for MiniTV player
#
# Build:  docker build -t mp4toavi .
# Usage:  ./convert.sh input.mp4 [output.avi]
# Batch:  for f in *.mp4; do ./convert.sh "$f"; done

if [ -z "$1" ]; then
    echo "Usage: $0 input.mp4 [output.avi]"
    exit 1
fi

INPUT="$1"
OUTPUT="${2:-${INPUT%.mp4}.avi}"

docker run --rm -v "$(pwd):/data" mp4toavi "$INPUT" \
    -vf "scale=240:240:force_original_aspect_ratio=decrease,pad=240:240:(ow-iw)/2:(oh-ih)/2" \
    -r 15 -c:v mjpeg -q:v 7 \
    -acodec pcm_u8 -ar 16000 -ac 1 \
    -y "$OUTPUT"
