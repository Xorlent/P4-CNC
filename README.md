# P4-CNC

P4-CNC is an independent, Ethernet-focused Arduino-port fork of FluidNC for
the ESP32-P4, with the PARLIO stepping engine and USB MSC storage.  The
reference target is the M5Stack Unit PoE-P4.  Other MCU and board code has
been removed.  Project repository: https://github.com/Xorlent/P4-CNC

## Attribution and license

P4-CNC is a modified fork of [FluidNC](https://github.com/bdring/FluidNC),
which was created by the FluidNC contributors as the successor to
[Grbl_ESP32](https://github.com/bdring/Grbl_Esp32).  Grbl_ESP32 began as a port
of [Grbl](https://github.com/gnea/grbl) by Sungeun "Sonny" Jeon and Gnea
Research LLC.  The embedded WebUI is based on
[ESP3D-WEBUI](https://github.com/luc-github/ESP3D-WEBUI) and the
[FluidNC WebUI fork](https://github.com/MitchBradley/ESP3D-WEBUI).

P4-CNC is distributed under the GNU General Public License v3.0 or later unless
a file states otherwise; see [LICENSE](LICENSE) and [NOTICE](NOTICE).  All
original copyright and license notices are retained.  P4-CNC is not affiliated
with or endorsed by the FluidNC, Grbl_ESP32, Grbl, Arduino, Espressif, or
M5Stack projects.  Arduino is a trademark of Arduino S.r.l.

## Status

- Six-axis PARLIO stepping reference configuration
  (`PARLIO.0` through `PARLIO.11`).
- I2C bus and TCA9539/PCAL9539 expander support; hardware validation pending.
- TLK110/IP101 Ethernet on the stock M5Stack `esp32p4` PHY pins.
- HTTP WebUI on port 80, WebSocket, and Telnet on port 23.
- USB MSC storage mounted on `/sd`; G-code files must be stored on `/sd`.
- LittleFS is the only local filesystem; SPIFFS support is removed.
- PSRAM job staging and streaming: file jobs that fit are snapshotted in
  PSRAM; larger jobs stream through the PSRAM pool.
- Resumable USB-loss streaming: mid-stream USB loss pauses in Hold and
  verifies path, size, SHA-256, and saved offset before Cycle Start resumes.
- 32 MB PSRAM on the M5Stack target.
- ULP safety watchdog.
- No Wi-Fi support.
- No WebDAV support.
- No OTA support: no OTA module, no `/updatefw` route, and no update
  controls in the WebUI.
- No SD-card hardware support.
- The build target is the ESP32-P4 only.  The current board definition is the
  M5Stack Unit PoE-P4.

See [docs/P4-FORK-FEATURES.md](docs/P4-FORK-FEATURES.md) for the full list of
fork features and [docs/P4-CONFIGURATION.md](docs/P4-CONFIGURATION.md) for the
configuration and settings that remain applicable.

## Toolchain

- Arduino IDE with Espressif `esp32:esp32` core 3.3.13.
- Board definition from `boards.local.txt`, copied into the ESP32 Arduino core
  board directory as `boards.local.txt` (for example
  `<Arduino15>/packages/esp32/hardware/esp32/3.3.13/boards.local.txt`).
- Board FQBN: `esp32:esp32:m5stack_unit_poe_p4`.
- Fixed target flags: `esp32p4_es`, 360 MHz, DIO flash, 16 MB flash,
  32 MB PSRAM, hardware USB CDC and JTAG. The board file exposes only the
  erase-flash menu; chip, flash, partition, and USB options are fixed.
- Libraries:
  - `Async TCP` 3.6.1 (ESP32Async)
  - `ESP Async WebServer` 3.13.0 development tree. Upstream `main` marks
    `library.properties` as 3.13.0, but there is no 3.13.0 GitHub release tag
    yet (latest tagged release is v3.12.1). Pull upstream `main` at commit
    `700a00f` or newer, or apply that commit's `AsyncBasicResponse`
    zero-length-body flush fix; older releases leave empty 200/304 responses
    queued until the next TCP event.
  - `Json Streaming Parser`: vendored hardened copy under
    `src/third_party/json-streaming-parser/` (based on 1.0.5, MIT; required
    for `$HTTP/COMMAND`; no separate library install needed)
- No PlatformIO tools are used.

## Build

Open `P4-CNC.ino` in the Arduino IDE and select the board above.

Headless build (from the project root):

```text
arduino-cli compile --fqbn esp32:esp32:m5stack_unit_poe_p4 .
```

`build_opt.h` contains compiler defines only. The include paths for the
sketch `src` tree come from `boards.local.txt`, which uses `{build.path}` so
the same project works with the IDE's temporary build directories.

## Flash layout

`partitions.csv` defines the current M5Stack image, which uses an 8 MB
partition layout within the 16 MB flash:

```text
factory   app      0x10000   3 MB
littlefs  data     0x330000  4.8125 MB (0x4D0000)
```

No OTA app slot or OTA code is present; the partition table retains only a
small unused `otadata` entry. The application is flashed with `EraseFlash=all`
when a full erase is required. The filesystem image is written separately:

```text
esptool --port <port> --baud 921600 write_flash 0x330000 p4_littlefs.bin
```

Build the filesystem image with the core `mklittlefs`:

```text
mklittlefs -c data -b 4096 -p 256 -s 0x4D0000 p4_littlefs.bin
```

The data directory needs `config.yaml` and any non-G-code user files; WebUI
static content is compiled into the app and does not need to be present in
LittleFS. A complete reference example is in `examples/config-p4.yaml`.

## Storage

- The local filesystem is LittleFS only. SPIFFS code, mounts, fallback
  partitions, and SPIFFS path aliases have been removed.
- `/sd` is the USB MSC host volume. It is not an SD-card driver.
- The legacy internal names `SDCard`, `SDVolume`, `SDConnection`, and the
  `/sd` mount point are retained for protocol/UI compatibility. They refer
  only to the USB MSC volume.
- There is no SDMMC, SDSPI, or `SD.h` hardware support. The board's USB OTG
  port is the only removable-storage interface.
- G-code files must be stored on the USB MSC volume (`/sd`). LocalFS rejects
  G-code uploads, rename/copy destinations, XMODEM transfers, restore/migrate
  sources, and execution. `/files` remains for `config.yaml`, macros,
  preferences, WebUI/system files, and other non-G-code files.
- File jobs use automatic PSRAM staging/streaming, and streaming jobs that
  lose USB mid-read support verified resume; see
  [docs/P4-FORK-FEATURES.md](docs/P4-FORK-FEATURES.md#psram-job-staging-and-streaming)
  and
  [docs/P4-FORK-FEATURES.md](docs/P4-FORK-FEATURES.md#usb-only-g-code-storage-and-resumable-streaming).

## Compiled WebUI

- `index.html.gz` and `favicon.ico` are generated into
  `src/WebUI/EmbeddedWebUI.h` and compiled into the application image.
- `tools/embed_webui.js` regenerates the header from the WebUI build output:
  `node tools/embed_webui.js <index.html.gz> <favicon.ico>`.
- On WebUI init, both embedded assets are copied to PSRAM. The root page is
  served with `X-WebUI-Cache: embedded-psram`; if PSRAM allocation fails it is
  served directly from flash with `X-WebUI-Cache: embedded`.
- The embedded UI has an ETag and `Cache-Control: no-cache`. Reloads revalidate
  the asset and normally receive a small 304; after a firmware update the ETag
  changes and the browser fetches the new UI.
- LittleFS is not used for WebUI static content. Uploading an `index.html.gz`
  through `/files` does not replace the compiled UI; rebuild and reflash to
  update it.
- `/files` remains for `config.yaml`, macros, preferences, and other
  non-G-code user files; G-code uploads there are rejected. `/upload` targets
  the USB volume.
- Other static files, if present, can still use the lazy WebUICache with a
  4 MB per-file and 8 MB total limit. Dynamic files such as `config.yaml`,
  G-code, and JSON are never cached.
- WebUI static assets are precompressed with gzip only. Brotli is not used or
  served; browsers only negotiate `br` over HTTPS, and this UI is HTTP-only.

## Web command delivery

- Synchronous HTTP commands use a 4 KB `WebClient` ring buffer by default.
  `[ESP400]` gets a 16 KB ring allocated from PSRAM, so its complete 13.7 KB
  JSON response fits without producer backpressure. If PSRAM is unavailable,
  it falls back to 4 KB rather than using a large internal-heap block.
- The chunked response callback uses the full AsyncWebServer send buffer
  (about 2 MSS) instead of capping every chunk at 1024 bytes.
- AsyncWebServer already enables `TCP_NODELAY`.  The ESPAsyncWebServer 3.13.0
  tree carries upstream commit `700a00f` (`AsyncBasicResponse` sends whenever
  headers/body were queued, including zero-length bodies), so empty 200/304
  responses flush immediately instead of waiting for the next TCP event.
- `$G`/`?` HTTP acknowledgements are immediate; their command output arrives
  asynchronously over the WebSocket.

## Network

The stock `esp32p4` variant defines the M5Stack PHY pins:

```text
ETH_PHY_TYPE    ETH_PHY_TLK110
ETH_PHY_ADDR    1
ETH_PHY_MDC     31
ETH_PHY_MDIO    52
ETH_PHY_POWER   51
ETH_CLK_MODE    EMAC_CLK_EXT_IN
```

This build uses the RMII IP101 path directly (`ETH_PHY_IP101`, which the
core aliases to `ETH_PHY_TLK110`). There is no `phy_type` selector, no SPI
Ethernet controller, and no Wi-Fi settings.

For a point-to-point link with a host at `192.0.2.10`, set a static address
over the serial console:

```text
$Ethernet/Setup IP=192.0.2.20 MSK=255.255.255.0 GW=192.0.2.1
$Ethernet/IPMode=1
```

Then reset the controller. The WebUI is at `http://192.0.2.20/`.

## Configuration surface

Only the sections and settings listed in
[docs/P4-CONFIGURATION.md](docs/P4-CONFIGURATION.md) are applicable.  In
particular, `spi:`, `i2so:`, `oled:`, `sdcard:`, Wi-Fi, Bluetooth, WebDAV,
OTA, TMC/Trinamic motor types, the DAC spindle, and the non-PARLIO stepping
engines are not part of this build.  The `i2c0` and `extenders:` sections
provide I2C GPIO expander support; see `docs/P4-CONFIGURATION.md`.

## Notes

- WebDAV was removed. Use the `/files` endpoint for non-G-code LittleFS files
  and the `/upload` endpoint for the USB volume.
- OTA was removed completely. `/updatefw` returns 404, `ESP800` no longer
  advertises `WebUpdate`, and the firmware-update button, dialog, and update
  JavaScript were removed from the WebUI.
- The root WebUI is compiled into the application image; it is not stored in
  LittleFS and cannot be replaced by uploading `index.html.gz`.
- `restart_was_panic()` reports `ESP_RST_PANIC` so configuration loading can
  avoid a panic loop.
- The non-Arduino CMake build lists were removed from the tree; this project
  is built only with the Arduino CLI/IDE toolchain.
