# Sonic MyLink — Android Auto on a 2016 Chevy Sonic factory head unit

A hobby project that puts **Android Auto video onto the original Windows CE 6.0 head unit** of a
2016 Chevrolet Sonic (Opel/Vauxhall "MyLink" family, 800×480, MIPSII) without touching the car's
harness.

**Status: paused.** The video path worked end to end. The remaining problem was bandwidth on the
head unit's USB network link, not software. This repo is the code and the findings so the work is
not lost.

---

## Architecture

```
phone ──(wireless AA: BT handshake + Wi-Fi)──▶ Orange Pi Zero 3
                                                │  OpenAutoCore/tap → H.264 over TCP 5700
                                                │  mlpi: decode → RGB565 → RFB (VNC) on :5900
                                                │
                                                │ USB gadget (NCM), 192.168.7.2
                                                ▼
                                     radio 192.168.7.44 (Windows CE 6.0)
                                     runs vncview.exe from the AppLink "Pandora" slot
```

Two pieces were built from scratch:

1. **`viewer/`** — a purpose-built VNC/RFB client for Windows CE 6.0 / MIPSII that paints an
   RGB565 framebuffer at 800×480 and integrates with the radio's AppLink IPC so the head unit
   can launch and terminate it like a stock app.
2. **`patches/mlpi-performance.diff`** — performance fixes for the Pi-side
   [mirror-link-pi](https://github.com/rsyrnicki/mirror-link-pi) server (`mlpi`) that serves the
   framebuffer.

The Android Auto side is **not** this repo's work: the Pi runs an OpenAuto-derived receiver and a
small local H.264 forwarder (`tap`) that hands access units to `mlpi` over TCP 5700. See
[Credits](#credits).

---

## What works

- The viewer connects to `192.168.7.2:5900`, negotiates 16 bpp RGB565 little-endian, requests
  Raw encoding only, and paints at 800×480 with touch forwarded back to the phone.
- **AppLink integration**: the radio launches it from the app table slot (deployed as
  `AppPdr.exe`), and on exit it reports `ALINK_TERMINATED` + `ALINK_FINALIZED`, which is what
  resets the launch status so the tile can start it again.
- The Pi side decodes Android Auto H.264 and serves it over the USB NCM link; measured
  ~1.15 of 4 CPU cores while navigating, 52–55 °C, no swap pressure.

## What does not

- **Throughput.** The head unit's TCP stack advertises a 32 KB window (`TcpWindowSize = 32768`,
  ROM default) with no RFC 1323 window scaling, against ~16.7 ms RTT. That caps the link at
  ~2 MB/s, i.e. **~2.6 fps for full-frame 800×480 RGB565**. The Pi is not the bottleneck; the
  radio's stack is. See `docs/handoff-2026-11-23.md` for the measurements and the registry
  experiments that were in progress.
- **Bluetooth Pandora emulation.** Making the Pi look like a phone with the Pandora SPP service
  was partially explored (`tools/pandora_sdp.c`); the head unit enumerates the app UUIDs over
  SDP but the connection did not stay up. Details in the handoff.

---

## Repository layout

```
viewer/            Windows CE MIPSII RFB client (Visual Studio 2008 solution)
tools/pandora_sdp.c       SDP/RFCOMM helper for the Pandora service experiment (Linux/BlueZ)
tools/RadioRestore.*      Windows CE tool that restores a backup tree onto the head unit
patches/                  mlpi (Pi-side) performance patch, applies to upstream with `git apply`
docs/                     handoff documents: measurements, radio internals, dead ends
analysis/                 small PE/MIPS disassembly helpers used while reverse-engineering
```

---

## Building

### Viewer (Windows CE 6.0 / MIPSII)

Requires Visual Studio 2008 with the **Standard SDK 500** (MIPSII target).

```
devenv.com viewer\vncview.sln /Build "Debug|STANDARDSDK_500 (MIPSII)"
```

Output: `viewer\vncview\STANDARDSDK_500 (MIPSII)\Debug\vncview.exe`. Copy it to the radio's
`\Storage Card\System\` under the name of the AppLink slot you want to replace (back up the
original first).

### Pi-side patch

```bash
git clone <mirror-link-pi upstream>
cd mirror-link-pi
git apply /path/to/mlpi-performance.diff
```

The patch touches `video.py` (dirty-row scan without per-row allocations), `avdecode.py`
(zero-copy frame hand-off), `rfb.py` (no second full-frame copy per update, no per-frame
logging), `screen.py` (skip redraw while video is active) and `runner.py` (wire the predicate).

### Tools

`pandora_sdp.c` (Linux):

```bash
apt install -y libbluetooth-dev
gcc -O2 -o pandora_sdp pandora_sdp.c -lbluetooth
./pandora_sdp 7
```

`RadioRestore` is a single-file Windows CE project (`tools/RadioRestore.vcproj`), built with the
same toolchain as the viewer.

---

## Key findings

- AppLink's client protocol is **direction-dependent**: `0x66` means SHOW to an app and
  `ALINK_TERMINATED` from it. Only `ALINK_TERMINATED` resets the launch status, and without it
  the tile refuses to relaunch ("not terminated app_%d").
- The app table is `\Storage Card\System\ClientAppInfo.bin`: 25 records × 508 bytes; the
  Pandora record is the only BT-only entry used here, and the MirrorLink record is the only
  USB/Wi-Fi one.
- The stock MirrorLink client (`AppTm.exe`) is itself a VNC client — the radio's intended
  architecture is exactly the one this project abuses.
- The head unit's BT stack is a Jungo `USBware` NCM host plus an LG Bluetooth stack; the
  `AppClient_*` IPC is a plain window-message protocol via `CmnDll.dll`.

Details, addresses and measurements: `docs/`.

---

## Credits

This project stands on other people's work. None of the following is vendored here except the
zlib sources, which carry their own licence.

| Component | Used for | Author / link | Licence |
|---|---|---|---|
| **OpenAuto** + **aasdk** | Android Auto head-unit emulation on the Pi: the receiver that speaks the AA protocol, decodes nothing itself, and feeds the H.264 stream to the local `tap` forwarder | Michal Szwaj / f1x.studio — https://github.com/f1xpl/openauto | GPL-3.0 |
| **tap** (local H.264 forwarder) | Takes access units from the OpenAuto side and republishes them on `127.0.0.1:5700` as length-prefixed messages for `mlpi` | part of the Pi setup, not in this repo | — |
| **mirror-link-pi** (`mlpi`) | MirrorLink/VNC server on the Pi; `patches/mlpi-performance.diff` is a patch against it | Robert Syrnicki — https://github.com/rsyrnicki/mirror-link-pi | GPL-3.0 |
| **zlib** | `inflate` sources shipped in `viewer/vncview/` from an earlier compressed-encoding attempt | Jean-loup Gailly & Mark Adler — https://zlib.net | zlib |
| **BlueZ** | Bluetooth stack used by `tools/pandora_sdp.c` and the experiments in `docs/` | https://www.bluez.org | LGPL-2.1 |

Android Auto is a trademark of Google LLC. OpenAuto and this project are not affiliated with or
endorsed by Google, GM, Chevrolet, LG or Pandora.

## Legal / provenance

- No proprietary firmware, system binaries, application binaries or data files from the head
  unit are included. `docs/` contains analysis notes only.
- The Pi-side patch is a derivative of the GPLv3 `mirror-link-pi` project, so this repository is
  **GPL-3.0**. See `LICENSE`.
- Not affiliated with GM, Chevrolet, LG, Pandora or the Car Connectivity Consortium. Do this at
  your own risk; the radio can be bricked.
