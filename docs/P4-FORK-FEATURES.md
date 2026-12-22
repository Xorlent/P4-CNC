# P4-CNC features

P4-CNC is an ESP32-P4-only, Ethernet-only Arduino fork of FluidNC for the
M5Stack Unit PoE-P4.  See [README.md](../README.md) for build instructions and
[P4-CONFIGURATION.md](P4-CONFIGURATION.md) for the configuration reference.

## Target and build

- ESP32-P4 only, targeting the M5Stack Unit PoE-P4.
- Built with Arduino IDE/CLI from `P4-CNC.ino`; board definition in
  `boards.local.txt`.

## PARLIO stepping

- 16-bit parallel step/direction output.  The six-axis example uses data bits
  0-5 for step and 6-11 for direction; all 16 bits can drive eight step/direction
  pairs.
- Step rate is limited by `pulse_us` and `dir_delay_us`:
  `max steps/s = 1,000,000 / (2 * pulse_us + dir_delay_us)`.
- PARLIO output pauses while idle, so queued steps cannot replay after idle.
- Internal flash writes stop the engine at a step boundary, drain output, and
  abort the active job before touching flash.

## Standalone ULP safety watchdog

- A custom program on the ESP32-P4 LP (ULP) core runs independently of the
  main CPUs and monitors PARLIO refill heartbeats.
- `RUN_EN` (GPIO13) is reserved before configuration parsing; conflicting
  `gpio.13` or `parlio.data7_pin: gpio.13` settings are rejected.
- The watchdog is armed only while motion is being generated.  A missed refill
  or fast-clock fault drops `RUN_EN`, aborts motion, and raises `ALARM:3`.
- A latched watchdog fault requires a restart (`[ESP444]RESTART` or
  `$Bye=RESTART`).  `$RST` is Settings/Restore, not reset.

## Safe file and flash operations

- File writes coordinate with motion and report setup, write, flush, and close
  failures so an upload cannot commit data that never reached flash.
- WebUI uploads stage to part files and promote only after a complete upload.
  A second upload to the same target returns 409; interrupted uploads never
  leave a partial destination file.
- Static/file HTTP content and synchronous commands are blocked during motion
  or Hold (`$HTTP/BlockDuringMotion`); the embedded root WebUI remains served.
- After a panic reboot, `config.yaml` is skipped and the built-in default
  configuration is loaded in `ConfigAlarm` to avoid a panic loop.

## Ethernet

- RMII Ethernet using the TLK110/IP101 PHY on the M5Stack Unit PoE-P4
  (PHY address 1, MDC GPIO31, MDIO GPIO52, reset GPIO51, external 50 MHz clock).
- The `ethernet:` config section sets the PHY pins and clock mode.  DHCP is
  the default; use `$Ethernet/Setup` and `$Ethernet/IPMode` from the serial
  console for static addressing.
- `$Ethernet/Status`, `$Ethernet/Setup`, `$Ethernet/Init`, hostname/mDNS
  settings, HTTP, Telnet, and notifications operate over Ethernet only.

## Storage and job handling

### LittleFS and USB mass storage

- LittleFS holds `config.yaml`, system files, and other non-G-code files.
  USB mass storage is mounted at `/sd`.
- G-code files must be stored on `/sd`.  Recognized extensions are
  `.g .gc .gco .gcode .nc .ngc .ncc .txt .cnc .tap` (case-insensitive).
- LocalFS rejects G-code uploads, rename/copy destinations, XMODEM transfers,
  LocalFS run requests, and restore/migrate sources with error 88
  (`GcodeUsbOnly`).  `/upload` and `$SD/Run` use the USB volume.
- If the USB drive is missing or cannot mount, G-code `/upload` is rejected
  while non-G-code LocalFS uploads continue to work.

### PSRAM job staging and streaming

- At boot, PSRAM is measured automatically and reserved for a job pool with a
  2 MiB runtime headroom; no size setting is required.
- Jobs that fit are copied into an immutable PSRAM snapshot before motion
  starts.  Larger jobs stream through the PSRAM pool using a dedicated feeder
  task, so motion and protocol tasks never wait for USB or filesystem I/O.
- Stream errors: 61 for feeder read failure, 84 for a file too large to stage,
  85 for a one-second underrun, 86 for an unsupported backward seek, and 87
  while a previous streaming job is still draining.

### Resumable USB-loss streaming

- If USB is lost mid-read during a streaming job, the job pauses in `Hold:0`
  and preserves job, channel, ring, and planner state.
- The firmware records a full-file SHA-256 baseline.  After Hold completes, it
  releases the dead source/mount and waits for reinsertion.
- On reinsertion, resume with Cycle Start (`~`) requires matching path, size,
  full SHA-256, and saved source offset.  A mismatch keeps the job held; Reset
  aborts and cleans up.
- Snapshot jobs and streaming jobs already at feeder EOF continue to
  completion.  Standard Hold spindle and coolant behavior is unchanged.

## I2C and pin expanders

- `i2c0` through `i2cN` configure I2C buses using the ESP-IDF master driver.
- `extenders:` / `pinextenderN:` support PCA9539/PCAL9539 and PCA9535/PCA9555
  chains, exposed as `pinextN.M` pins.  A `pinextender0` / `pca9539` chain at
  base address 0x74 exposes `pinext0.0`-`pinext0.31`.
- See [P4-CONFIGURATION.md](P4-CONFIGURATION.md) for a wiring/configuration
  example.

## WebUI, services, and HTTP

- `index.html.gz` and `favicon.ico` are embedded in the firmware image and
  copied to PSRAM when available (falling back to flash).  The root page is
  served with ETag validation and `Cache-Control: no-cache`; uploading
  `index.html.gz` through `/files` does not replace the compiled WebUI.
- `/files` targets LittleFS for non-G-code files; `/upload` targets the USB
  volume.  `$HTTP/UIDir` and `/ui/<name>/` support additional WebUI trees.
- HTTP on port 80, WebSocket, Telnet on port 23, mDNS, and notifications are
  available over Ethernet.
- `$HTTP/COMMAND` provides outgoing HTTP requests with JSON options and
  numeric response extraction.  HTTPS requests use
  `NetworkClientSecure::setInsecure()` and do not validate server certificates.

## Removed from this build

The following upstream features are intentionally absent, not merely disabled
by configuration:

- Wi-Fi, Bluetooth, and radio status fields; networking is Ethernet-only.
- WebDAV.  Use `/files` for non-G-code LittleFS files and `/upload` for USB.
- OTA and `/updatefw`: `/updatefw` returns 404, `ESP800` does not advertise
  `WebUpdate`, and WebUI firmware-update controls are removed.
- SPIFFS and SD-card hardware (SDMMC/SDSPI).  LittleFS is the only local
  filesystem, and `/sd` is always the USB MSC volume.
- TMC/Trinamic SPI and UART motor drivers.
- I2S output (I2SO) pin expanders and I2S stepping engines.
- The OLED module; there is no display support in v1.
- RMT, timed, PIO, and simulator stepping engines.
- RGB LED/WS2812 support and the DAC spindle.
- PlatformIO/CMake build files and non-P4 MCU/board code.
