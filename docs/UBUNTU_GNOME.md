# Ubuntu / GNOME Wayland (Mutter) Port

This fork extends the Linux host (`linux/`) to run natively on **Ubuntu / Debian with GNOME Wayland (Mutter)** while keeping existing Hyprland support intact.

## What Was Added
- **Mutter D-Bus + PipeWire backend** (`linux/src/mutter/tr_mutter.c`, `tr_mutter.h`):
  - Physical monitor enumeration via `org.gnome.Mutter.DisplayConfig` (`GetCurrentState`), filtering out transient `Meta-*` virtual monitors.
  - Physical capture (`RecordMonitor`) and headless virtual display capture (`RecordVirtual`) with live PipeWire resolution negotiation and zero-copy **DMA-BUF -> VA-VPP** GPU upload (automatic SHM fallback if DMA-BUF is unavailable).
  - Mouse, scroll, and keyboard injection via `org.gnome.Mutter.RemoteDesktop.Session` (`NotifyPointerMotionAbsolute`, `NotifyPointerButton`, `NotifyPointerAxis`, `NotifyKeyboardKeycode`).
  - Automatic discovery of `XDG_RUNTIME_DIR`, `DBUS_SESSION_BUS_ADDRESS`, and `WAYLAND_DISPLAY` when launched from SSH or a systemd user unit.
- **Headless persistence fix** (`linux/src/host/tr_host.c`, `tr_host_sessions.c`): prevents the idle virtual display reaper from removing a `--headless` virtual display after a viewer resizes it.
- **Intel Gen9 VA-API HEVC fix** (`linux/src/encoder/tr_encoder_vaapi.c`, `tr_vaapi_buffers.c`, `tr_vaapi_bitstream.c`): automatically uses 32×32 CTUs (`log2_diff_max_min_luma_coding_block_size = 2`) for Intel `VAEntrypointEncSlice` (Skylake/Kaby Lake Gen9) so hardware H.265 works cleanly alongside H.264 + VA-VPP DMA-BUF (optional `TAILREMOTE_NO_HEVC=1` opt-out remains available).

## Build on Ubuntu (24.04 / 26.04)

```bash
sudo apt update
sudo apt install -y \
  build-essential cmake pkg-config \
  libwayland-dev libwayland-bin wayland-protocols \
  libpipewire-0.3-dev libssl-dev libva-dev libdrm-dev libdbus-1-dev \
  wl-clipboard

# Intel GPUs (recommended for VA-VPP zero-copy DMA-BUF + H.264):
sudo apt install -y intel-media-va-driver-non-free

cmake -S linux -B build -DCMAKE_BUILD_TYPE=Release -DTAILREMOTE_VERSION=2.1.0-gnome
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

## Run & Systemd User Service

```bash
# Allow TailRemote to configure `tailscale serve --https=7443` without root:
sudo tailscale set --operator="$USER"

# If ufw is active, allow Tailscale UDP media:
sudo ufw allow in on tailscale0

# Start directly (use --headless on machines without a connected monitor):
./build/tailremote up --headless --web-dir ./web
```

> **Headless Ubuntu note:** If `gnome-shell` is logged in on `tty2` (e.g. via GDM autologin) while the seat is sitting on `tty1` (`gdm-greeter`), Mutter pauses frame rendering until the graphical VT is active (`sudo loginctl activate <session-id>` or `sudo chvt 2`).

> **Intel Gen9 (Kaby Lake) note:** Hardware H.265 (HEVC) + DMA-BUF VA-VPP works out of the box with `intel-media-va-driver-non-free` (using 32×32 CTUs); set `TAILREMOTE_NO_HEVC=1` only if you want to force H.264.

## License
Licensed under **AGPL-3.0**, matching upstream `LewisOrton/tailremote`.
