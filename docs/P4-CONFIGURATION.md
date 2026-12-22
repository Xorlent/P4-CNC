# P4-CNC configuration reference

P4-CNC reads a YAML-style configuration from `config.yaml` on LittleFS.

This reference lists the configuration that this ESP32-P4 Ethernet-only build
implements.  Unsupported sections, pin names, and device types are rejected.
A complete working example is in
[`examples/config-p4.yaml`](../examples/config-p4.yaml); see
[P4-FORK-FEATURES.md](P4-FORK-FEATURES.md) for removed upstream features.

## Top-level sections

| Section | Purpose |
| --- | --- |
| `board`, `name`, `meta` | Informational |
| `stepping` | `engine: PARLIO`; `idle_ms`, `pulse_us`, `dir_delay_us`, `disable_delay_us`, `segments` |
| `parlio` | `clk_pin`, `data0_pin`-`data15_pin` (at least one data pin), `drive_ma` (5/10/20/40, default 10) |
| `uart`, `uart_channel` | Numbered UART buses (`uart1`, ...) and UART-backed channels (`uart_channel1`, ...) |
| `i2c0`-`i2cN` | I2C buses for GPIO expanders |
| `extenders` / `pinextenderN` | I2C expander chains (`pinextender0`-`15`) using `pca9539` or `pca9535_9555` |
| `ethernet` | `rst_pin`, `mdc_pin`, `mdio_pin`, `clock_mode` (`ext_in`/`out`), `phy_addr` |
| `kinematics` | `Cartesian`, `CoreXY`, `WallPlotter`, `midtbot`, `parallel_delta` |
| `axes` | X/Y/Z/A/B/C/U/V/W axes as needed |
| `control` | Safety door, reset, feed hold, cycle start, single-block, macro 0-3, fault, and e-stop pins |
| `coolant` | Flood/mist outputs and delay |
| `probe` | Probe/toolsetter pins, `check_mode_start`, `hard_stop`, `probe_hard_limit` |
| `macros` | Startup lines, Macro0-3, and after-homing/reset/unlock scripts |
| `start` | `must_home`, `deactivate_parking`, `check_limits` |
| `parking` | Parking enable, axis, target, rates, and pullout |
| `user_outputs`, `user_inputs` | Digital/PWM outputs and digital inputs; see [user_io.md](../src/user_io.md) |
| `status_outputs` | Idle/Run/Hold/Alarm/Door output pins and `report_interval_ms` |
| `spindle` / spindle type sections | `PWM`, `Laser`, `OnOff`, `Relay`, `10V`, `HBridge`, `BESC`, `PlasmaSpindle`, `NoSpindle`, and VFD protocol sections |
| `atc_manual` | Manual tool changer |
| `arc_tolerance_mm`, `junction_deviation_mm` | Motion planning |
| `verbose_errors`, `report_inches` | Reporting |
| `enable_parking_override_control`, `use_line_numbers` | G-code behavior |
| `planner_blocks` | Planner depth |

## Pin namespaces

| Namespace | Use |
| --- | --- |
| `gpio.N` | Native ESP32-P4 GPIO |
| `parlio.N` | PARLIO data bits 0-15; step and direction signals |
| `pinextN.M` | Pin M on I2C expander chain N |
| `uart_channelN.pin` | Pin on a configured UART channel |
| `void` | No-op pin for debugging |
| `NO_PIN` | Undefined pin |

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

A `pinextender0` / `pca9539` chain at base address 0x74 exposes two 16-bit
expanders as `pinext0.0`-`pinext0.15` and `pinext0.16`-`pinext0.31`.

## Stepping

`stepping.engine` must be `PARLIO`.  The PARLIO bus uses `clk_pin` plus
`data0_pin`-`data15_pin`.  The six-axis example uses 12 data pins (six step,
six direction); using all 16 data bits supports eight step/direction pairs.

Maximum step rate:

```text
max steps/s = 1,000,000 / (2 * pulse_us + dir_delay_us)
```

## ULP safety

The ULP watchdog is always enabled and has no runtime configuration.  It uses
GPIO13 as `RUN_EN`; GPIO13 is reserved before configuration parsing, so using
it as a normal GPIO or PARLIO data pin is rejected.  A latched fault requires a
full restart (`[ESP444]RESTART` or `$Bye=RESTART`); `$RST` is
**Settings/Restore**, not reset.

## Settings

| Group | Settings |
| --- | --- |
| Network | `$Hostname` (default `p4-cnc`), `$MDNS/Enable` |
| Ethernet | `$Ethernet/IPMode`, `$Ethernet/IP`, `$Ethernet/Gateway`, `$Ethernet/Netmask` |
| Ethernet commands | `$Ethernet/Status`, `$Ethernet/Setup`, `$Ethernet/Init` |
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

`$RST=web` (or `$RST=@`) restores every `WEBSET` setting, including HTTP,
Telnet, mDNS, hostname, and Ethernet values.  Networking is Ethernet-only;
there is no Wi-Fi/Bluetooth selector.

## G-code storage and resume

LittleFS is reserved for `config.yaml`, WebUI/system files, and other
non-G-code files.  G-code must be stored on the USB MSC volume (`/sd`).  These
extensions are classified as G-code (case-insensitive):
`.g .gc .gco .gcode .nc .ngc .ncc .txt .cnc .tap`.

LocalFS rejects G-code uploads, rename/copy destinations, XMODEM transfers,
`$LocalFS/Run`, and restore/migrate sources containing G-code.  `/upload` and
`$SD/Run` operate on the USB volume.  If the USB drive is missing or cannot
mount, `/upload` rejects G-code until a drive is available while LocalFS config
and WebUI uploads continue to work.

Streaming jobs that lose USB mid-read pause in `Hold:0`.  After reinsertion,
Cycle Start (`~`) requires matching path, size, full SHA-256, and saved source
offset.  A mismatch keeps the job held; Reset aborts and releases streaming
resources.  Snapshot jobs and streaming jobs already at feeder EOF continue
normally.

## Unsupported configuration

These top-level sections are not implemented: `spi`, `i2so`, `oled`,
`sdcard`, `wifi`, `bluetooth`, `webdav`, `ota`, and `camera`.

Motor drivers `tmc2130`, `tmc2160`, `tmc2208`, `tmc2209`, `tmc5160`, and their
`tmc_*` variants are not compiled.  Supported motor types are
`standard_stepper`, `stepstick`, `unipolar`, `rc_servo`, `solenoid`,
`dynamixel2`, and `null_motor`.  `stepstick` is a generic step/direction driver,
not a Trinamic driver.

The DAC spindle is not compiled.  Supported spindle sections are `PWM`,
`Relay`, `OnOff`, `10V`, `HBridge`, `BESC`, `Laser`, `PlasmaSpindle`,
`NoSpindle`, and the VFD protocols `DanfossVLT2800`, `DeltaMS300`,
`FolinnBD600`, `H100`, `H2A`, `Huanyang`, `ModbusVFD`, `MollomG70`,
`NowForever`, `SiemensV20`, and `YL620`.
