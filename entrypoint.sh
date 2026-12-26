#!/bin/sh
# Run the PPCS->H.264 bridge and publish RTSP to the bundled MediaMTX.
# Supervised loop with backoff so a transient failure does not hammer the camera.
export LD_LIBRARY_PATH=/app/compat
export PPCS_LIB=/app/libs/libPPCS_API.so
export TZ="${TZ:-UTC}"

: "${RTSP_URL:?set RTSP_URL in bridge.env}"
: "${DID:?set DID in bridge.env}"
export MODE=stream DID PASSWORD CODE STREAM LAN SERVER INIT_STRING

echo "[entrypoint] bridge start; DID=$DID -> $RTSP_URL"
while true; do
    ./bridge | ffmpeg -hide_banner -loglevel warning \
        -fflags +genpts -use_wallclock_as_timestamps 1 \
        -f h264 -i pipe:0 -c:v copy -an \
        -f rtsp -rtsp_transport tcp "$RTSP_URL"
    echo "[entrypoint] pipeline exited ($?); restarting in 5s"
    sleep 5
done
