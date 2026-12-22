# P4-CNC ESP32-P4 / PARLIO fork features

This document describes what P4-CNC adds or changes relative to upstream
FluidNC `main`.  It is written for the P4-CNC Arduino-port tree in this
repository, not for the PlatformIO ESP32-P4 branches that share some of the
same code.

## Target and build

| Area | This fork | Upstream `main` |
| --- | --- | --- |
| MCU | ESP32-P4 only | ESP32, S2, S3, C3, and other targets |
| Board | M5Stack Unit PoE-P4 / `esp32:esp32:m5stack_unit_poe_p4` | Many boards |
| Build system | Arduino CLI/IDE, `P4-CNC.ino` | PlatformIO and CMake |
| Partitioning | 3 MB app + 4.8125 MB LittleFS, no OTA | Target-specific, often OTA |
| Radio | None; Ethernet only | Wi-Fi and Bluetooth on radio targets |
| Flash | 16 MB, DIO, fixed board options | Board-dependent |

The target-specific board definition is in `boards.local.txt`; the partition
table is in `partitions.csv`.  All non-P4 MCU and board code has been removed.
The table above describes the current M5Stack Unit PoE-P4 target.

## PARLIO stepping engine

- `src/esp32/esp32p4/parlio_engine.cpp` implements a 16-bit parallel step
  engine on the ESP32-P4 PARLIO peripheral.
- Step and direction signals are packed into PARLIO data words.  The six-axis
  example uses data bits 0-5 for step and 6-11 for direction.  A 16-bit
  configuration can use 0-7 for step and 8-15 for direction.
- `src/Machine/ParlioBus.cpp` and `src/Pins/PARLIOPinDetail.cpp` provide the
  `parlio:` configuration section and `parlio.N` pin namespace.
- The engine uses a static 64-byte-aligned L2MEM ring and a GDMA TX EOF
  refill ISR.  The CPU writes through the non-cacheable L2MEM alias.
- The PARLIO TX is paused while the machine is idle.  It is started or
  resumed at the first motion run, so the ring cannot replay while idle.
- The step engine supports a 1 MHz stepping clock (`STEPPING_FREQUENCY`) and
  the configured pulse/direction delays.  The maximum step rate is
  `1,000,000 / (2 * pulse_us + dir_delay_us)`.
- The engine exposes `parlio_flash_begin()` / `parlio_flash_end()` so a
  flash operation can stop at a step boundary, drain the ring, and abort the
  active job before touching internal flash.
- The step path avoids per-change configuration lookups and seq-cst atomics,
  keeps the ring in non-cacheable L2MEM, and caches the data-pin mask.

## ULP safety watchdog

- `src/esp32/esp32p4/ulp_safety.cpp` loads a custom LP-core binary into
  reserved LP SRAM and monitors PARLIO refill heartbeats.
- The ULP boots to `READY`, is armed only while motion is being generated,
  and is disarmed after the engine drains and the TX pauses.
- `RUN_EN` is driven on GPIO13.  This GPIO is reserved in the firmware pin
  registry before configuration parsing; a conflicting `gpio.13` or
  `parlio.data7_pin: gpio.13` configuration is rejected.  A missing refill for
  more than 448 us latches `REFILL` and drops `RUN_EN`; an invalid fast clock
  latches `CLOCK`.
- `platform_poll_safety()` reports `ULP safety halt: refill timeout
  (fault 2)` or `clock fault`, calls `abortMotionFromTask()`, and raises
  `ALARM:3` (Abort Cycle).
- A latched fault requires a full ESP restart.  `$RST` is Settings/Restore;
  use `[ESP444]RESTART` or `$Bye=RESTART` to reset.

## Flash/motion safety

- `src/FlashSession.cpp` and `src/include/Driver/FlashSession.h` add an RAII
  flash session.  On the P4 it uses `parlio_flash_begin()`/`parlio_flash_end()`;
  on targets without PARLIO it is a no-op.
- `FileStream` acquires a flash session for flash-volume write setup, writes,
  flushes, and closes.  A refused operation sets the I/O error rather than
  writing during motion.  Flush and close failures are reported so an upload
  cannot be committed from buffered data that did not reach flash.
- `src/WebUI/FlashLease.h` provides the WebUI-side guard used for short
  metadata operations such as rename, delete, and upload finalization.
- `HTTP/BlockDuringMotion` blocks static/file HTTP content and synchronous
  commands during motion or `State::Hold`.  The compiled root WebUI and
  favicon are embedded in the application image (copied to PSRAM when
  available) and remain available.
- WebUI uploads use per-request state, a `.webui.part` staging file, a target
  reservation, and a cleanup-only deferred list.  A second upload to the same
  target returns 409; an interrupted upload never promotes a partial file.
- The post-upload `HashFS` rehash is skipped if motion starts, and final
  close/rename work runs under a flash lease.
- `restart_was_panic()` reports `ESP_RST_PANIC`, so configuration loading can
  skip `config.yaml` and use the built-in default rather than entering a panic
  loop.

## Ethernet

- `src/Machine/EthPhy.cpp` adds the `ethernet:` configuration section for the
  Arduino `ETH` API.
- The stock `esp32p4` variant supplies the M5Stack PoE-P4 RMII PHY pins:
  TLK110/IP101, PHY address 1, MDC GPIO31, MDIO GPIO52, reset GPIO51, and
  external 50 MHz clock input.
- `src/WebUI/EthConfig.cpp` provides `$Ethernet/Status`,
  `$Ethernet/Setup`, and `$Ethernet/Init`, plus the `$Ethernet/IPMode`,
  `$Ethernet/IP`, `$Ethernet/Gateway`, and `$Ethernet/Netmask` settings.
- `src/WebUI/NetSettings.cpp` supplies the shared hostname setting and the
  network-enabled/connected/ready predicates used by HTTP, Telnet, mDNS, and
  notifications.
- There is no Wi-Fi implementation, no AP/STA mode, and no Bluetooth channel.

## Storage

- The local filesystem is LittleFS only.  SPIFFS code and aliases are gone.
- `src/esp32/esp32p4/usb_msc.cpp` implements USB mass-storage hosting through
  Arduino `USBHostMSC`/`USBMSCFS`.
- The logical `/sd` volume, `SDCard`, `SDVolume`, and `SDConnection` names are
  retained for protocol and WebUI compatibility, but they refer only to the
  USB MSC volume.  There is no SDMMC or SDSPI hardware support.
- `src/stdfs17/` provides the C++17 `std::filesystem` implementation used by
  P4-CNC on the Arduino toolchain.
- `$LocalFS/*` commands operate on LittleFS; `$SD/*` and `/upload` operate on
  the USB volume.
- G-code files must be stored on the USB volume (`/sd`); LocalFS rejects
  G-code operations.  See the next section for the storage policy and resume
  behavior.

## PSRAM job staging and streaming

- At boot, after module and PSRAM initialization, `PsramJobPool` measures
  available PSRAM, reserves 64 KiB chunks, and leaves a fixed 2 MiB runtime
  headroom.  Pool size is automatic; no configured value is needed.  The boot
  log reports the resulting capacity.
- File jobs that fit in the pool are copied completely into an immutable
  chunked PSRAM snapshot before `Job::nest()` starts.  Execution reads only
  from the snapshot, so the source file can be deleted by the job itself.
  Failure before staging completes returns error 84 (`FsFileTooLarge`) or a
  read error without starting motion and returns all chunks to the pool.
- File jobs larger than the pool prefill all available chunks and stream the
  remainder from the source through a dedicated low-priority feeder task into
  recycled 64 KiB chunks.  Motion and protocol tasks only touch the in-memory
  chunk ring and never wait for USB or filesystem I/O.
- Streamed jobs report error 61 on feeder read failure, error 85
  (`FsStreamUnderrun`) after one second of continuous starvation, and error
  86 (`FsSeekUnsupported`) for backward seeks.  A still-draining feeder
  reports error 87 (`FsStreamDraining`).  A nested file job during a streaming
  parent fails cleanly with `FsFileTooLarge` because the stream owns the pool
  chunks.

## USB-only G-code storage and resumable streaming

- LocalFS (LittleFS) is restricted to `config.yaml`, WebUI/system files, and
  other non-G-code user files.  G-code extensions are case-insensitive:
  `.g .gc .gco .gcode .nc .ngc .ncc .txt .cnc .tap`.
- The firmware rejects LocalFS G-code via `/files` and `/ui` uploads, WebUI
  rename, `$LocalFS/Run`, `$SD/Run` paths resolving to LocalFS, LocalFS
  rename/copy destinations, XMODEM transfer, and restore/migrate sources.
  The rejection error is 88 (`GcodeUsbOnly`).
- USB `/sd` remains the G-code upload/run path (`/upload`, `$SD/Run`).  If
  the USB drive is missing or unmountable, G-code `/upload` is rejected until
  a drive is available, while LocalFS config/WebUI uploads keep working.
- Streaming jobs that lose USB mid-read pause in standard `Hold:0` while
  preserving job, channel, ring, and planner state.  The firmware computes a
  full-file SHA-256 baseline before streaming prefill.
- After Hold completes, the firmware releases the dead source and USB mount
  and waits for the drive.  On reinsertion it verifies path, size, full
  SHA-256, and saved source offset before allowing operator Cycle Start (`~`)
  to resume.  A hash, size, path, or seek mismatch refuses resume and stays
  held; Reset aborts and cleans up.
- Snapshot jobs and streaming jobs already at feeder EOF continue to
  completion normally.  Standard Hold spindle and coolant behavior is
  unchanged.

## I2C and pin expanders

- `src/Machine/I2CBus.cpp` and `src/esp32/i2c.cpp` implement the `i2c0`/`i2cN`
  buses using the ESP-IDF I2C master driver.
- `src/Extenders/` implements `extenders:` / `pinextenderN:` chains for
  PCA9539/PCAL9539 and PCA9535/9555 expanders, exposed as `pinextN.M` pins.
- A `pinextender0` / `pca9539` chain at base address 0x74 exposes two 16-bit
  expanders as `pinext0.0`-`pinext0.15` and `pinext0.16`-`pinext0.31`.
- The upstream extender framework was provisional; this tree fixes the I2C bus
  binding, the chain section enumeration, and the initial output flush.
  `StandardStepper` also starts disabled and is enabled on first motion, so
  active-high expander enables stay off at boot.  This is compile-validated;
  hardware validation is pending.

## WebUI

- `src/WebUI/EmbeddedWebUI.h` embeds the pre-gzipped `index.html.gz` and
  `favicon.ico` in the application image.
- `tools/embed_webui.js` regenerates the header from the WebUI build output.
- At WebUI init, both embedded assets are copied to PSRAM.  The root response
  is gzip with `X-WebUI-Cache: embedded-psram`; if allocation fails it is
  served directly from flash with `X-WebUI-Cache: embedded`.
- The root asset has an ETag derived from the gzip SHA-256 and
  `Cache-Control: no-cache`; unchanged firmware returns a small 304.
- LittleFS is not used for the root WebUI.  Uploading `index.html.gz` through
  `/files` does not replace the compiled UI.
- `/files` remains for `config.yaml`, macros, preferences, and other
  non-G-code user files.  `/upload` is the USB-volume file endpoint.
- `$HTTP/UIDir` and `/ui/<name>/` support additional WebUI trees; PUT uploads
  to `/ui` use temporary part files and reject G-code filenames with 403.
- WebUI static files other than the root can still use the lazy
  `WebUICache` (4 MB per file, 8 MB total); dynamic files are never cached.
- WebDAV, OTA/`/updatefw`, SPIFFS, and update controls are not present.
- The compiled root WebUI is stored in flash, not LittleFS, and cannot be
  replaced by uploading `index.html.gz`.

## HTTP command performance

- `WebClient` uses a 4 KB ring by default and a 16 KB PSRAM ring for
  `[ESP400]`.  If PSRAM is unavailable it falls back to 4 KB.
- Chunked responses use the full AsyncWebServer send buffer instead of a
  fixed 1 KB cap.
- The ESPAsyncWebServer 3.13.0 development tree (upstream `main` at commit
  `700a00f` or newer; not yet a tagged GitHub release) makes
  `AsyncBasicResponse` send whenever headers or body bytes were queued.
  Empty 200/304 responses therefore flush immediately instead of waiting for
  the next TCP event. Older releases such as v3.12.1 lack this zero-length-body
  flush fix.
- The fork also caches one LittleFS root listing in the WebUI JavaScript so
  optional `preferences*.json` and `macrocfg.json` probes do not generate
  repeated 404s.  This is a WebUI-source change, not a firmware API.

## Services and UI behavior

- HTTP on port 80, WebSocket, Telnet on port 23, mDNS, and the notification
  service are available over Ethernet.
- The custom WebUI removes the Printer/config panel, TFT preference/file
  panel, DHT elements, and OTA controls.  It keeps the USB/LittleFS file
  views and the `printercmd.js` command transport.
- Camera support in the UI is the generic ESP3D camera panel (an iframe to an
  external camera URL); there is no P4 camera driver in the firmware.
- `$HTTP/COMMAND` provides outgoing HTTP requests with JSON options and
  numeric response extraction using the vendored, hardened JSON streaming
  parser in `src/third_party/json-streaming-parser/`.  HTTPS requests
  currently use `NetworkClientSecure::setInsecure()` and do not validate
  server certificates.

## Removed from this build

The following upstream features are intentionally absent, not merely disabled
by configuration:

- Wi-Fi, Bluetooth, and radio status fields.  The firmware is Ethernet-only.
- WebDAV.  Use `/files` for non-G-code LittleFS files and `/upload` for the
  USB volume.
- OTA and `/updatefw`: `/updatefw` returns 404, `ESP800` no longer advertises
  `WebUpdate`, and the WebUI firmware-update button, dialog, and update
  JavaScript are removed.
- SPIFFS and SD-card hardware (SDMMC/SDSPI).  LittleFS is the only local
  filesystem, and `/sd` is always the USB MSC volume.
- TMC/Trinamic SPI and UART motor drivers.
- I2S output (I2SO) pin expanders and I2S stepping engines.
- The unregistered OLED module; there is no display in v1.
- RMT, timed, PIO, and simulator stepping engines.
- RGB LED/WS2812 support (deferred) and the DAC spindle.
- PlatformIO/CMake build files and non-P4 MCU/board code.

See `docs/P4-CONFIGURATION.md` for the configuration and setting surface that
remains applicable to this target.
