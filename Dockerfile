# armhf (32-bit ARM) image for the PPCS->RTSP bridge.
# Runs natively on an arm64 host whose kernel has CONFIG_COMPAT=y (no qemu).
# You must place your own patched libPPCS_API.so in libs/ before building
# (it is NOT shipped in this repo — see README).
FROM arm32v7/debian:bookworm-slim

RUN apt-get update && apt-get install -y --no-install-recommends \
        ffmpeg libstdc++6 ca-certificates build-essential tzdata \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY libs/libPPCS_API.so /app/libs/libPPCS_API.so
COPY src/bridge.c /app/bridge.c
COPY entrypoint.sh /app/entrypoint.sh

RUN gcc -O2 -rdynamic -o /app/bridge /app/bridge.c -ldl -lpthread \
 && chmod +x /app/entrypoint.sh

# bionic DT_NEEDED names resolved to glibc via a compat symlink dir
RUN mkdir -p /app/compat \
 && LIBC=$(ls /lib/*/libc.so.6 | head -1) && LD=$(dirname "$LIBC") \
 && STDCPP=$(ls /usr/lib/*/libstdc++.so.6 | head -1) \
 && ln -sf "$LIBC"          /app/compat/libc.so \
 && ln -sf "$LD/libm.so.6"  /app/compat/libm.so \
 && ln -sf "$LD/libdl.so.2" /app/compat/libdl.so \
 && ln -sf "$LIBC"          /app/compat/liblog.so \
 && ln -sf "$STDCPP"        /app/compat/libstdc++.so

ENTRYPOINT ["/app/entrypoint.sh"]
