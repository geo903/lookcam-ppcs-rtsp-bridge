# lookcam-ppcs-rtsp-bridge

Turn a **ThroughTek / CS2 "PPCS" P2P-only** WiFi camera (the cheap "LookCam" /
`com.view.ppcs` family) into a plain **RTSP** stream you can feed into Frigate,
Home Assistant, VLC, or any NVR.

These cameras speak **no RTSP/ONVIF** — only ThroughTek PPCS P2P. This project runs
the camera's own PPCS client library, logs in, starts the live video, and
re-publishes it as local RTSP. It is meant for integrating **your own** camera into
**your own** network.

> You bring two things the repo deliberately does **not** contain: the camera's
> vendor library (`libPPCS_API.so`, extracted from the app you already have) and
> your camera's own ID / keys (kept in a git-ignored `bridge.env`).

---

## How it works

```
camera ──PPCS P2P (via ThroughTek relay)──┐
                                           ▼
   lookcam-bridge container (armhf):   libPPCS_API.so  (the camera's own Android
     · PPCS_Initialize + PPCS_ConnectByServer                      armeabi-v7a lib,
     · LoginDev / AppointDev / OpenVideo (JSON over PPCS channel 1)  run on arm64
     · taps recvfrom(), strips the 8-byte PPCS transport header,     under a tiny
       reassembles channel-0 video frames, emits H.264 Annex-B       bionic→glibc
     · ffmpeg -c copy ──RTSP publish──►  MediaMTX (:18554)           shim)
                                           ▼
                                   rtsp://HOST:18554/<name>  ──►  Frigate / NVR
```

The Android `.so` is 32-bit ARM (armeabi-v7a) and **bionic**-linked. It runs on a
64-bit ARM host because the kernel executes 32-bit ARM natively (`CONFIG_COMPAT=y`),
and a small shim (compiled into `bridge`) maps the handful of bionic-only symbols to
glibc. Two header-only ELF tweaks (`scripts/patch-lib.py`) let a glibc loader accept
the lib. The lib's own `PPCS_Read` demux does not work under the shim, so the bridge
reads the video straight out of `recvfrom` and de-frames it itself (the wire payload
is unencrypted).

## Requirements

- **ARM64 Linux host** whose kernel has 32-bit compat (`zcat /proc/config.gz | grep CONFIG_COMPAT` → `=y`; most SBCs like Orange/Raspberry Pi qualify). x86-64 is **not** supported (the only available lib is 32-bit ARM).
- **Docker** + Docker Compose.
- The camera reachable over the internet (it registers with ThroughTek relays, like the phone app).
- Python 3 (host) for the one-time lib patch.

## Install

### 1. Get and patch the vendor library

From the LookCam Android APK you already use, extract `lib/armeabi-v7a/libPPCS_API.so`
(an APK is a zip — `unzip app.apk 'lib/armeabi-v7a/libPPCS_API.so'`), then patch it:

```bash
python3 scripts/patch-lib.py  libPPCS_API.so  libs/libPPCS_API.so
```

`libs/` is git-ignored — the binary stays local.

### 2. Find your camera's real DID

The id on the sticker / in the app is a **display UID**; PPCS needs the real TUTK
DID. The app maps it like this (first character → 4-char prefix, drop that first
char, then `UID[1:7]`-`UID[7:]`):

| 1st char | prefix |   | 1st char | prefix |
|---------:|:-------|---|---------:|:-------|
| `9`      | `AHCC` |   | `I`      | `IHBB` |
| `B`      | `BHCC` |   | `J`      | `JHBB` |
| `C`      | `CHCC` |   | `K`      | `KHBB` |
| `F`      | `FHBB` |   | `T`      | `THBB` |
| `G`      | `GHBB` |   | `X`      | `XHBB` |
| `H`      | `HHBB` |   |          |        |

`realDID = PREFIX + "-" + UID[1:7] + "-" + UID[7:]` (uppercase the UID, remove dashes
first). UIDs already starting with `PPCS-` or `RTOS-` are used as-is. Prefixes
beginning `…HBB` use the **Mykj** server cluster; `…HCC` use the **Ppcs** cluster.

### 3. Get the InitStrings

Two PPCS `InitString` JSON values come from the app (they are license strings, not
device-specific). Decompile the APK (e.g. `apktool`) and read the enum
`lp/s.smali` (class `…protocol…` with `getServerString`): it holds the **Mykj** and
**Ppcs** InitStrings. The global one is passed to `PPCS_Initialize` (search smali for
`PPCS_Initialize` / `"InitString"`). Put the cluster that matches your prefix into
`SERVER`, and the global one into `INIT_STRING`.

### 4. Configure

```bash
cp bridge.env.example bridge.env
$EDITOR bridge.env      # fill in DID, SERVER, INIT_STRING, RTSP_URL, etc.
```

### 5. Run

```bash
docker compose up -d --build
```

### 6. Verify

```bash
ffprobe -rtsp_transport tcp rtsp://127.0.0.1:18554/mycam
```

You should see an `h264` stream. Logs: `docker logs -n 50 lookcam-bridge`
(look for `streaming` / `keepalive; frames=` climbing).

## Add to Frigate

In Frigate's `config.yml` (replace `HOST` with the bridge host IP, and `mycam`
with your `RTSP_URL` path):

```yaml
go2rtc:
  streams:
    mycam:
      - rtsp://HOST:18554/mycam

cameras:
  mycam:
    enabled: true
    ffmpeg:
      input_args: preset-rtsp-restream
      inputs:
        - path: rtsp://localhost:8554/mycam
          roles: [record, detect]
    detect:
      enabled: true
      width: 1280      # match your stream (see "Quality")
      height: 720
      fps: 5
```

To keep a camera visible to admins only, just don't add it to any non-admin role's
camera list (Frigate's `auth.roles`).

## Quality / `STREAM`

`STREAM` selects the camera's encode in the `OpenVideo` command. It is
model-dependent; a common layout is `1` = HD main, `2` = sub, `0` = none. Probe by
changing `STREAM`, restarting (`docker compose up -d`), and re-running `ffprobe` to
read the resolution. Set Frigate's `detect` `width`/`height` to match.

## Notes & troubleshooting

- **No video, but it "connects":** many of these cameras are **client-gated** — a
  wrong password still streams. If yours stays silent, set the real `PASSWORD`.
- **Connects to a dead relay:** if the host is on the same VPN/LAN as the camera, the
  PPCS stack may pick an internal path that does not carry video. Run the bridge in a
  plain NAT'd/public path (as the phone does) so it uses the public relay.
- **Lib won't load (`version 'LIBC' not found` / wrong float ABI):** re-run
  `scripts/patch-lib.py` on the original `.so`.
- Audio is not forwarded.

## Legal

This is an **interoperability** tool for connecting a camera **you own** to software
**you run**. It ships none of the vendor's binaries, firmware, keys, or trademarks —
you supply those from the app you already have. Respect your local laws and the
camera/app terms. No warranty (see `LICENSE`).
