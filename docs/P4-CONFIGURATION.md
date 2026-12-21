# P4-CNC ESP32-P4 configuration and settings surface

This is the configuration surface for the P4-CNC Arduino-port,
ESP32-P4/PARLIO build.  It intentionally lists only what the firmware
actually implements.  Anything outside this list is either rejected by the
parser or is a legacy name that no longer has a hardware path.

## Supported top-level config sections

| Section | Notes |
| --- | --- |
| `board`, `name`, `meta` | Informational |
| `stepping` | `engine` must be `PARLIO`; `idle_ms`, `pulse_us`, `dir_delay_us`, `disable_delay_us`, `segments` |
| `parlio` | `clk_pin`, `data0_pin` through `data15_pin` (at least one data pin), and `drive_ma` (5/10/20/40, default 10) |
| `uart` | Numbered UART bus sections (`uart1`, ...) used by VFDs, Dynamixel, and channel pins |
| `uart_channel` | Numbered UART-backed channel sections (`uart_channel1`, ...) |
| `i2c0` ... `i2cN` | I2C buses used for TCA9539/PCAL9539 and PCA9535/9555 expanders |
| `extenders` / `pinextenderN` | I2C GPIO expander chains (`pinextender0` through `pinextender15`) using `pca9539` or `pca9535_9555` |
| `ethernet` | `rst_pin`, `mdc_pin`, `mdio_pin`, `clock_mode` (`ext_in` or `out`), `phy_addr` |
| `kinematics` | `Cartesian`, `CoreXY`, `WallPlotter`, `midtbot`, `parallel_delta` |
| `axes` | X/Y/Z/A/B/C/U/V/W as needed |
| `control` | Safety door, reset, feed hold, cycle start, single-block, macro 0-3, fault, and e-stop pins |
| `coolant` | Flood/mist outputs and delay |
| `probe` | Probe and toolsetter pins, `check_mode_start`, `hard_stop`, `probe_hard_limit` |
| `macros` | Startup lines, Macro0-3, after-homing, after-reset, and after-unlock |
| `start` | `must_home`, `deactivate_parking`, `check_limits` |
| `parking` | Parking enable, axis, target, rates, and pullout |
| `user_outputs`, `user_inputs` | Digital/analog user I/O |
| `status_outputs` | Idle/Run/Hold/Alarm/Door status output pins and `report_interval_ms`; WS2812 RGB is deferred |
| `spindle` / spindle type sections | `PWM`, `Laser`, `OnOff`, `Relay`, `10V`, `HBridge`, `BESC`, `PlasmaSpindle`, `NoSpindle`, and VFD protocol sections |
| `atc_manual` | Manual tool changer |
| `arc_tolerance_mm`, `junction_deviation_mm` | Motion planning |
| `verbose_errors`, `report_inches` | Reporting |
| `enable_parking_override_control`, `use_line_numbers` | G-code behavior |
| `planner_blocks` | Planner depth |

## Removed top-level sections

These sections were either compiled out or removed because the target has no
hardware path for them:

| Section | Why it is gone |
| --- | --- |
| `spi` | No SPI peripheral remains: no TMC, no SPI Ethernet PHY, no SDSPI |
| `i2so` | `MAX_N_I2SO` is 0; no I2S output expander |
| `oled` | No OLED implementation is registered; no display in v1 |
| `sdcard` | `/sd` is always the USB MSC volume; there is no SD-card selector |
| `wifi` | No Wi-Fi implementation |
| `bluetooth` | No Bluetooth implementation |
| `webdav` | WebDAV was removed |
| `ota` | OTA was removed |
| `camera` | No P4 camera driver; the WebUI camera panel is an external iframe |

## Pin namespaces

Only these pin names are parsed on this target:

| Namespace | Use |
| --- | --- |
| `gpio.N` | Native ESP32-P4 GPIO |
| `parlio.N` | PARLIO data bits 0-15; step and direction signals |
| `pinextN.M` | Pin M on I2C extender chain N |
| `uart_channelN.pin` | A pin on a configured UART channel |
| `void` | Allocatable no-op pin for debug use |
| `NO_PIN` | Undefined pin |

`i2so.N`, `sim.N`, and other upstream namespaces are not built.  The
`pinextN.M` mapping depends on the configured expander chain.

### I2C expander example

```yaml
i2c0:
  sda_pin: gpio.22
  scl_pin: gpio.23
  frequency: 400000

extenders:
  pinextender0:
    pca9539:
      busId: 0
```

A single `pinextender0` / `pca9539` chain at base address 0x74 exposes two
16-bit expanders as `pinext0.0`-`pinext0.15` and `pinext0.16`-`pinext0.31`.

## Stepping

`stepping.engine` accepts only `PARLIO`.  The upstream `RMT`, `TIMED`, `I2S`,
`PIO`, and simulator engines are not compiled.

The PARLIO bus uses `clk_pin` plus `data0_pin` through `data15_pin`.  The
six-axis example uses 12 data pins (six step, six direction); a configuration
using all 16 data bits can drive eight step/direction pairs.  `drive_ma` is
validated as 5, 10, 20, or 40 mA.

The step rate is limited by `pulse_us` and `dir_delay_us`:

```text
max steps/s = 1,000,000 / (2 * pulse_us + dir_delay_us)
```

## ULP safety

The ULP watchdog has no runtime configuration.  It is always built, boots in
`READY`, arms only while motion is generated, and uses GPIO13 as `RUN_EN`.
GPIO13 is reserved before configuration parsing; using it as a normal GPIO or
PARLIO data pin is rejected with a pin-conflict error.  A latched fault
requires a full ESP restart (`[ESP444]RESTART` or `$Bye=RESTART`); `$RST` is
**Settings/Restore**, not reset.

## Settings

Settings that remain meaningful on this target:

| Group | Settings |
| --- | --- |
| Network | `$Hostname` (default `p4-cnc`), `$MDNS/Enable` |
| Ethernet | `$Ethernet/IPMode`, `$Ethernet/IP`, `$Ethernet/Gateway`, `$Ethernet/Netmask` |
| Commands | `$Ethernet/Status`, `$Ethernet/Setup`, `$Ethernet/Init` |
| HTTP | `$HTTP/Port`, `$HTTP/Enable`, `$HTTP/BlockDuringMotion` |
| WebUI | `$HTTP/UIDir`, `$HTTP/DefaultUI` |
| Telnet | `$Telnet/Enable`, `$Telnet/Port` |
| Notifications | `$Notification/Type`, `$Notification/T1`, `$Notification/T2`, `$Notification/TS` |
| Logging | `$Message/Level` |
| Config | `$Config/Filename` |
| Reporting | `$Report/Status`, `$GCode/Echo`, `$Firmware/Build`, `$Start/Message` |
| G-code compatibility | `$Grbl/*` proxy settings |
| LittleFS | `$LocalFS/*` commands (non-G-code files only) |
| USB volume | `$SD/*` commands (legacy names; the volume is USB MSC) |

`$network/type` and all Wi-Fi/Bluetooth settings are removed.  The firmware
has no radio and always uses the configured Ethernet PHY.

`$RST` remains **Settings/Restore** (it is not a reboot).  `$RST=web` (or
`$RST=@`) restores every `WEBSET` setting, including HTTP, Telnet, mDNS,
hostname, and Ethernet values.  The old `$RST=wifi` token is removed.  A ULP
fault still needs `[ESP444]RESTART` or `$Bye=RESTART`.

## G-code storage policy

LittleFS is reserved for `config.yaml`, WebUI/system files, and other
non-G-code user files.  G-code files must be stored on the USB MSC volume
(`/sd`).  These extensions are classified as G-code (case-insensitive):
`.g .gc .gco .gcode .nc .ngc .ncc .txt .cnc .tap`.

LocalFS rejects G-code uploads, rename/copy destinations, XMODEM transfers,
`$LocalFS/Run` requests, and restore/migrate sources containing G-code.
`/upload` and `$SD/Run` operate on the USB volume; if the USB drive is missing
or cannot mount, `/upload` rejects G-code until a drive is available while
LocalFS config/WebUI uploads continue to work.

Streaming jobs that lose the USB volume mid-read pause in `Hold:0`.  The
firmware keeps a full-file SHA-256 baseline and, after the drive returns,
verifies path, size, full SHA-256, and saved source offset before allowing
Cycle Start (`~`) to resume.  A mismatch refuses resume and stays held; Reset
aborts the job and releases the streaming resources.  Snapshot jobs and
streaming jobs already at feeder EOF continue normally.

## Removed motor and spindle types

- Motor drivers: `tmc2130`, `tmc2160`, `tmc2208`, `tmc2209`, `tmc5160`, and
  their `tmc_*` variants are not compiled.  Remaining motor types:
  `standard_stepper`, `stepstick` (generic MS1/MS2/MS3 step/dir driver),
  `unipolar`, `rc_servo`, `solenoid`, `dynamixel2`, and `null_motor`.
- Spindle types: `DAC` is not compiled.  Remaining spindle type sections:
  `PWM`, `Relay`, `OnOff`, `10V`, `HBridge`, `BESC`, `Laser`,
  `PlasmaSpindle`, `NoSpindle`, and the VFD protocol sections
  (`DanfossVLT2800`, `DeltaMS300`, `FolinnBD600`, `H100`, `H2A`, `Huanyang`,
  `ModbusVFD`, `MollomG70`, `NowForever`, `SiemensV20`, `YL620`).
- The `stepstick` name is still valid; it is not a Trinamic driver.  It is a
  StandardStepper with microstep-select and reset pins.

## Removed HTTP/filesystem features

- `/updatefw` and OTA upload are gone.
- WebDAV is gone.
- `/files` targets LittleFS for config/WebUI/system and other non-G-code
  files; G-code uploads there are rejected.
- `/upload` targets the USB MSC volume; G-code must be stored there.
- SPIFFS paths and fallback mounts are gone.
- The root WebUI is compiled into the application image and is not
  replaceable by uploading `index.html.gz` to LittleFS.

## Minimal example

```yaml
name: P4 PARLIO
board: M5Stack Unit PoE-P4

stepping:
  engine: PARLIO
  idle_ms: 255
  pulse_us: 4
  dir_delay_us: 0
  disable_delay_us: 0
  segments: 12

parlio:
  clk_pin: gpio.53
  data0_pin: gpio.8
  data1_pin: gpio.9
  data2_pin: gpio.10
  data3_pin: gpio.11
  data4_pin: gpio.12
  data5_pin: gpio.22
  data6_pin: gpio.19
  data7_pin: gpio.20
  data8_pin: gpio.21
  data9_pin: gpio.40
  data10_pin: gpio.41
  data11_pin: gpio.42

ethernet:
  mdc_pin: gpio.31
  mdio_pin: gpio.52
  rst_pin: gpio.51
  phy_addr: 1
  clock_mode: ext_in

kinematics:
  Cartesian:

axes:
  x:
    steps_per_mm: 160
    max_rate_mm_per_min: 46875
    acceleration_mm_per_sec2: 5000
    max_travel_mm: 1000
    motor0:
      standard_stepper:
        step_pin: parlio.0
        direction_pin: parlio.6
```

The remaining axes follow the same pattern.  `uart`, spindle, and user I/O
sections are optional.
