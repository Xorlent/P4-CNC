# H100 VFD protocol

The H100 uses Modbus RTU over RS-485 with address 1 by default.  Frames use
`[address] [function] [register hi/lo] [data hi/lo] [CRC16 lo/hi]`; CRC is
Modbus CRC-16, low byte first.  Function `03` reads holding registers, `04`
reads input registers, `05` writes a coil, and `06` writes a register.

Firmware commands (address 01, CRC omitted):

| Function | Request | Notes |
| --- | --- | --- |
| Forward run | `01 05 00 49 FF 00` | Coil `0x0049` |
| Reverse run | `01 05 00 4A FF 00` | Coil `0x004A` |
| Stop | `01 05 00 4B FF 00` | Coil `0x004B` |
| Set speed | `01 06 02 01 <hi> <lo>` | Value = `rpm / 60 * 10` (0.1 Hz units) |
| Read running frequency | `01 04 00 00 00 02` | Response `01 04 04 <running hi/lo> <set hi/lo> <crc>`; firmware uses the running value |
| Read minimum frequency | `01 03 00 0B 00 01` | `F011`; response `01 03 02 <value> <crc>` |
| Read maximum frequency | `01 03 00 05 00 01` | `F005`; response `01 03 02 <value> <crc>` |

Frequency values are in 0.1 Hz units; the firmware converts them to and from
RPM using `rpm = Hz * 60`.
