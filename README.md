# P4-CNC

P4-CNC is an independent, Ethernet-only CNC controller firmware for the
ESP32-P4, built with the Arduino toolchain and focused on safe, reliable
operation. Ultimately the goal is to create a custom ESP32-P4 based control
board for this project.

## Background

P4-CNC is a modified fork of [FluidNC](https://github.com/bdring/FluidNC),
which was created by the FluidNC contributors as the successor to
[Grbl_ESP32](https://github.com/bdring/Grbl_Esp32).  It targets the ESP32-P4
and the M5Stack Unit PoE-P4, using the PARLIO parallel stepping engine,
PSRAM job staging, USB mass-storage G-code files, and a standalone ULP safety
watchdog.

See [docs/P4-FORK-FEATURES.md](docs/P4-FORK-FEATURES.md) for feature details
and [docs/P4-CONFIGURATION.md](docs/P4-CONFIGURATION.md) for the configuration
and settings reference.

## Requirements

1. M5Stack Unit PoE-P4 (ESP32-P4, 16 MB flash, 32 MB PSRAM) or a compatible
   ESP32-P4 board with the pin mapping adjusted in `config.yaml`.
2. USB-C cable for programming.
3. Ethernet network connection and a USB drive for G-code.
4. Arduino IDE with the Espressif `esp32` board package 3.3.13.

## Safety and Security

- This is experimental and not safety-rated firmware.  Users must provide an
  independent hardware E-stop and safety interlocks, and should test with
  motors and spindles disconnected or current-limited.  The ULP watchdog is a
  valuable last line of defense, not a substitute for hardware safety.
- HTTP, Telnet, and WebSocket have no authentication.  Use the controller only
  on an isolated trusted LAN and never expose it to the internet.

## Capabilities

- **Improved safety** - File and flash writes are coordinated with motion; the
  PARLIO engine drains safely for flash access and aborts cleanly on faults.
- **8-axis zero-skew stepping** - Hardware-based 16 bit parallel IO stepping
- **True standalone watchdog core** - A custom LP-core (ULP) program runs
  independently of the main CPUs, monitors for step heartbeats, and
  drives `RUN_EN` on a missed refill or clock fault.
- **PSRAM job staging** - Jobs that fit in PSRAM are snapshotted before motion
  starts.  Larger jobs stream through PSRAM so motion never waits for USB I/O.
- **USB mass storage** - Trades SDCards for portable USB drives
- **Resumable USB-loss streaming** - If USB is lost mid-stream, the job pauses
  in Hold and resumes on re-insertion with operator action.
- **Ethernet connectivity** - Maximum reliability in the toughest environments
  where noisy drives and plasma can impact Wi-Fi signal.
- **I2C GPIO expansion** - I2C buses with TCA9539/PCAL9539 and
  PCA9535/PCA9555 pin-expander chains.

## Programming

1. Install [Arduino IDE](https://www.arduino.cc/en/software).
2. Open **Boards Manager**, install `esp32` by Espressif Systems version
   **3.3.13**, and restart the IDE.
3. Copy `boards.local.txt` from this repository into the ESP32 core directory
   as `boards.local.txt`, typically:
   - Windows: `%LOCALAPPDATA%\Arduino15\packages\esp32\hardware\esp32\3.3.13\`
   - macOS/Linux: `~/.arduino15/packages/esp32/hardware/esp32/3.3.13/`

   Restart the IDE after copying it.  The board then appears as **M5Stack Unit
   PoE-P4** under the `esp32` board menu.
4. Open **Library Manager** and install:
   - **Async TCP** 3.6.1 by ESP32Async.
   - **ESP Async WebServer** from the upstream `main` branch at commit
     `700a00f` or newer (marked 3.13.0 in development; there is no 3.13.0
     release tag yet).  The latest tagged release, v3.12.1, lacks the required
     zero-length-body response flush fix.  If Library Manager does not offer
     the `main` branch, download its ZIP from GitHub and use **Sketch > Include
     Library > Add .ZIP Library**.
5. Open `P4-CNC.ino` in Arduino IDE.
6. Select **Tools > Board > esp32 > M5Stack Unit PoE-P4**, select the board
   port under **Tools > Port**, and click **Sketch > Upload**.  If a full
   erase is needed, set **Tools > Erase Flash > Enabled** before uploading.
7. Copy `examples/config-p4.yaml` to `config.yaml`, adjust the pins and machine
   settings, and load it into LittleFS.  On a fresh controller, use serial
   XMODEM (`$XR=config.yaml`); otherwise upload it from the WebUI `/files`
   page.  Restart the controller after changing the configuration.
8. Connect Ethernet and open the WebUI at the controller's IP address.  DHCP
   is the default; the serial console can show the assigned address or set a
   static address with `$Ethernet/Setup IP=... MSK=... GW=...`, followed by
   `$Ethernet/IPMode=1` and a controller reset.

## Guidance and Limitations

- G-code files must be stored on the USB drive; use `/files` for
  `config.yaml` and other non-G-code files and `/upload` for G-code.
- If USB is removed during a streaming job, resume with Cycle Start (`~`) only
  after the drive is reinserted and file verification succeeds.
- This firmware is ESP32-P4 specific and Ethernet-only.  Use the configuration
  sections documented in [docs/P4-CONFIGURATION.md](docs/P4-CONFIGURATION.md).

## Technical Information

- MCU: ESP32-P4, 360 MHz dual-core RISC-V with LP core
- Memory: >=8 MB flash, 32 MB PSRAM
- Stepping: PARLIO 16-bit parallel step/direction output, up to 8 axes
- Storage: LittleFS configuration files and USB MSC host storage
- Network: 10/100 Ethernet PHY (TLK110/IP101)

## License and Attribution

P4-CNC is distributed under the GNU General Public License v3.0 or later unless
a file states otherwise; see [LICENSE](LICENSE) and [NOTICE](NOTICE).  The
embedded WebUI is based on
[ESP3D-WEBUI](https://github.com/luc-github/ESP3D-WEBUI) and the
[FluidNC WebUI fork](https://github.com/MitchBradley/ESP3D-WEBUI).  All
original copyright and license notices are retained.  P4-CNC is not affiliated
with or endorsed by the FluidNC, Grbl_ESP32, Grbl, Arduino, Espressif, or
M5Stack projects.  Arduino is a trademark of Arduino S.r.l.

## Status

- The included six-axis M5Stack Unit PoE-P4 configuration is the only
  hardware-tested reference; 8-axis operation and other boards are untested.
- I2C GPIO expander support (TCA9539/PCAL9539/PCA9535/PCA9555) is
  compile-validated; hardware validation is pending.
- VFD, Dynamixel, and probe hardware paths have not yet been tested with
  physical devices.
