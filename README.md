# `snd_fifine` — Native FreeBSD / GhostBSD Driver for Fifine Headset (`3142:0080`)

A native FreeBSD and GhostBSD kernel loadable module (**KLD**) built specifically for the **Fifine USB Headset (`ID 3142:0080`)**, derived directly from the hardware's USB 1.10, UAC 1.0 Audio Control/Streaming, and HID descriptors.

---

## About the Driver & What Changes

While FreeBSD ships with the generic `snd_uaudio(4)` driver, `snd_fifine` provides a dedicated, hardware-tailored implementation for `3142:0080` with several key improvements:

- **Native Hardware Volume & Mute Control (`/dev/mixerX`)**:
  - Maps FreeBSD's OSS mixer directly to the headset's real UAC 1.0 Feature Units using the exact `1/256 dB` hardware ranges reported by the device:
    - **Headphones (`vol`)** → **Feature Unit 49**: independent Left/Right hardware volume (`-63.00 dB` to `0.00 dB`) and master mute.
    - **Microphone (`mic`)** → **Feature Unit 50**: hardware capture gain (`0.00 dB` to `+31.00 dB`) and mute.
    - **Sidetone / Monitor (`monitor`)** → **Feature Unit 51**: hardware microphone monitoring routed into Mixer Unit 65 (`0.00 dB` to `+31.00 dB`), **muted by default** on attach to avoid unwanted feedback.
- **Inline Cable HID Buttons + Desktop Volume Sync**:
  - Claims and polls the headset's HID interface (**Interface 3, EP `0x83`**) for the inline controller buttons: **Volume Up**, **Volume Down**, **Mute**, **Play/Pause**, **Next Track**, **Previous Track**, **Stop**, and **Hook Switch**.
  - Pressing **Volume +**, **Volume -**, or **Mute** adjusts the hardware Feature Unit immediately (unmuting automatically on Volume +) and emits `FIFINE/HID` `devctl` events carrying the exact `pcm` unit, volume percentage, and mute state.
  - With the included `devd(8)` rule (`devd/fifine_headset.conf`), `/dev/mixerX` is synchronized automatically via `mixer(8)`, keeping GhostBSD/FreeBSD desktop volume sliders and OSDs (MATE, XFCE, etc.) in sync without double-stepping.
- **Dedicated Device Priority (`BUS_PROBE_SPECIFIC`)**:
  - Claims `VID 0x3142 / PID 0x0080` with higher probe priority than generic `snd_uaudio` (`BUS_PROBE_GENERIC`) and cleanly owns all four USB interfaces (Audio Control, Playback, Capture, and HID) under a single driver.
- **Exact Audio Formats & Bandwidth Management**:
  - Full-duplex, double-buffered isochronous streaming supporting **16-bit (`S16_LE`)** and **24-bit (`S24_LE`, 3-byte packed)** PCM for both playback (`48 kHz`, stereo) and capture (`48 / 96 / 192 kHz`, mono).
  - Automatically switches streaming interfaces back to **Alt 0 (zero-bandwidth)** when audio stops to release USB bus bandwidth.
- **Lock-Safe Architecture & Cross-Version Compatibility**:
  - Offloads all sleepable USB control requests (sampling rate selection, alternate setting switches, and mixer updates) to a dedicated kernel `taskqueue` so PCM/mixer locks are never held across sleeping USB I/O.
  - Supports **FreeBSD 13.x, 14.x (including 14.3+), 15.x**, and **GhostBSD** by automatically handling both the classic `pcm_register()` and the newer `pcm_init()` + `pcm_register()` `sound(4)` KPIs.

---

## Hardware Specification (`3142:0080`)

| Interface | Class / Subclass | Function | Details |
| :--- | :--- | :--- | :--- |
| **IF 0** | Audio / Control (UAC 1.0) | Topology & Hardware Mixer | `IT 1` (USB Play), `IT 2` (Mic), `FU 49` (Headphone Vol/Mute `-63..0 dB`), `FU 50` (Mic Capture `0..+31 dB`), `FU 51` (Mic Sidetone `0..+31 dB`), `MU 65` (Mixer), `SU 33` (Selector) |
| **IF 1** | Audio / Streaming | **Playback** (`EP 0x01` OUT Isoch Sync) | **Alt 1:** `S16_LE`, 2ch, 48 kHz (`192 B/ms`)<br>**Alt 2:** `S24_LE` (3-byte subframe), 2ch, 48 kHz (`288 B/ms`) |
| **IF 2** | Audio / Streaming | **Capture** (`EP 0x82` IN Isoch Async) | **Alt 1:** `S16_LE`, 1ch Mono, 48 / 96 / 192 kHz (max `384 B/ms`)<br>**Alt 2:** `S24_LE` (3-byte subframe), 1ch Mono, 48 / 96 / 192 kHz (max `576 B/ms`) |
| **IF 3** | HID | **Inline Controls** (`EP 0x83` IN Interrupt, 4 B) | Volume +, Volume -, Mute, Play/Pause, Next, Prev, Stop, Hook Switch |

---

## Repository Layout

- `fifine_reg.h` — USB IDs, UAC 1.0 unit IDs (`FU 49/50/51`), endpoint definitions, hardware dB ranges, HID report bitmasks, and shared driver structs.
- `fifine_usb.c` — Core USB driver (`fifine_usb` on `uhub`): probe/attach/detach, isochronous TX/RX callbacks, UAC 1.0 control transfers, HID button handler with `devctl_notify`, `sysctl` knobs, and `pcm` child creation.
- `fifine_pcm.c` — FreeBSD `sound(4)`/`newpcm` child driver (`pcm` on `fifine_usb`) exposing `/dev/dspX` and `/dev/mixerX`.
- `Makefile` — Native FreeBSD `<bsd.kmod.mk>` kernel module build file producing `snd_fifine.ko`.
- `devd/fifine_headset.conf` — `devd(8)` rules for automatic module loading on plug-in and inline HID volume/mute synchronization with `mixer(8)`.

---

## Build & Installation (FreeBSD / GhostBSD)

### 1. Prerequisites (Kernel Sources in `/usr/src`)

On **GhostBSD**:
```sh
sudo pkg install -y GhostBSD-src
```

On **FreeBSD** (verify `/usr/src/sys` is present):
```sh
ls /usr/src/sys/conf/kmod.mk
```

### 2. Build & Install `snd_fifine.ko`

```sh
make
sudo make install
sudo make install-devd
```

### 3. Load the Driver

```sh
sudo kldload snd_fifine
```

> **Note:** If the headset was already plugged in before loading `snd_fifine`, the generic `snd_uaudio` driver may have attached to it first. Unplug and replug the headset (or load `snd_fifine` at boot) so `fifine_usb` attaches directly.

To load automatically at boot, add the following line to `/boot/loader.conf`:
```sh
snd_fifine_load="YES"
```

---

## Usage & Configuration

### Check Audio Devices & Set Default Output/Input
```sh
cat /dev/sndstat
```
Set the headset as the default sound unit (replace `X` with the `pcmX` unit number):
```sh
sudo sysctl hw.snd.default_unit=X
```

### Hardware Volume & Mixer Control (`mixer(8)`)
```sh
mixer -f /dev/mixerX vol.volume=80%       # Headphone playback volume (FU 49)
mixer -f /dev/mixerX vol.mute=toggle      # Toggle headphone mute (FU 49)
mixer -f /dev/mixerX mic.volume=75%       # Microphone capture gain (FU 50)
mixer -f /dev/mixerX monitor.volume=0%    # Microphone sidetone level (FU 51)
```

### Runtime Tuning & Diagnostics (`sysctl`)
```sh
sysctl dev.fifine_usb.0
sudo sysctl dev.fifine_usb.0.sidetone_mute=0   # Enable microphone sidetone
sudo sysctl dev.fifine_usb.0.sidetone_vol=40   # Set sidetone volume (0..100)
sudo sysctl dev.fifine_usb.0.hid_buttons=1     # Enable/disable inline HID buttons
sudo sysctl dev.fifine_usb.0.debug=1           # Enable verbose dmesg logging
```
