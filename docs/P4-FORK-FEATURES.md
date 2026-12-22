# P4-CNC features

P4-CNC is an Ethernet-focused CNC controller firmware for the ESP32-P4.  This
document summarizes the capabilities implemented in this fork.  See
[README.md](../README.md) for building and [P4-CONFIGURATION.md](P4-CONFIGURATION.md)
for configuration.

## Motion and safety

- **PARLIO stepping** - 16-bit parallel step/direction output with zero skew
  between axes, supporting up to 8 axes.  Output pauses while idle and drains
  safely before internal flash writes.
- **Standalone ULP watchdog** - a custom program on the ESP32-P4 LP core runs
  independently of the main CPUs and monitors PARLIO step heartbeats.
  `RUN_EN` (GPIO13) goes low on a missed heartbeat or clock fault, aborting
  motion and raising `ALARM:3`.  GPIO13 is reserved and cannot be used in
  configuration.  A latched fault requires restart (`[ESP444]RESTART` or
  `$Bye=RESTART`); `$RST` is Settings/Restore, not reset.  The ULP firmware
  source is `tools/ulp_safety/ulp_safety.c`; `tools/ulp_safety/` regenerates
  the embedded binary header.
- **Motion-safe file handling** - file and flash writes are coordinated with
  motion, upload failures never promote partial files, and HTTP/file content
  plus synchronous commands are blocked during motion or Hold
  (`$HTTP/BlockDuringMotion`).  A second upload to the same target returns 409.
- **Panic protection** - after a panic reboot, `config.yaml` is skipped and the
  built-in default configuration is loaded in `ConfigAlarm`.

## Connectivity and WebUI

- **Ethernet-only** - RMII TLK110/IP101 Ethernet on the M5Stack Unit PoE-P4;
  DHCP by default, with static settings via `$Ethernet/Setup` and
  `$Ethernet/IPMode`.  There is no Wi-Fi or Bluetooth.
- **Services** - embedded WebUI on port 80, WebSocket, Telnet on port 23,
  mDNS, and notifications.  HTTP, Telnet, and WebSocket have no
  authentication; use the controller only on an isolated trusted LAN.
- **Embedded WebUI** - `index.html.gz` and `favicon.ico` are compiled into the
  firmware and copied to PSRAM when available, with flash fallback.  Uploading
  `index.html.gz` to LittleFS does not replace the built-in UI.  Additional UI
  trees can be served through `$HTTP/UIDir` and `/ui/<name>/`.
- **HTTP command** - `$HTTP/COMMAND` sends outgoing HTTP requests with JSON
  options and numeric response extraction.  HTTPS requests use
  `NetworkClientSecure::setInsecure()` and do not validate server certificates.

## Storage and jobs

- **LittleFS and USB** - LittleFS holds `config.yaml`, system files, and other
  non-G-code files.  G-code is stored and run from a USB MSC drive mounted at
  `/sd`; LocalFS rejects G-code operations.  G-code uploads are rejected while
  no USB drive is present.
- **PSRAM staging** - free PSRAM is measured automatically at boot.  Jobs that
  fit are snapshotted before motion starts; larger jobs stream from storage
  through PSRAM with a dedicated feeder task, so motion never waits on USB or
  filesystem I/O.
- **USB-loss recovery** - if USB is lost mid-stream, the job pauses in
  `Hold:0`.  After reinsertion, Cycle Start (`~`) requires matching path, size,
  full SHA-256, and saved source offset.  A mismatch stays held; Reset aborts
  and cleans up.  Snapshot jobs and jobs already at feeder EOF complete
  normally.

## I2C and pin expansion

- I2C buses (`i2c0`-`i2cN`) support PCA9539/PCAL9539 and PCA9535/PCA9555
  expander chains (`pinextender0`-`15`), exposed as `pinextN.M` pins.
  See the example in
  [P4-CONFIGURATION.md](P4-CONFIGURATION.md#i2c-expander-example).

## Removed from this build

- Wi-Fi, Bluetooth, and radio status fields; networking is Ethernet-only.
- WebDAV; use `/files` for LittleFS files and `/upload` for USB.
- OTA and `/updatefw`: `/updatefw` returns 404, `ESP800` does not advertise
  `WebUpdate`, and WebUI update controls are removed.
- SPIFFS and SD-card hardware (SDMMC/SDSPI); LittleFS is the only local
  filesystem and `/sd` is always the USB MSC volume.
- TMC/Trinamic drivers, I2SO/I2S stepping, OLED display, RMT/timed/PIO/simulator
  stepping engines, WS2812 RGB, and the DAC spindle.
- PlatformIO/CMake build files and non-P4 MCU/board code.
