# H2A/H2B/H2C VFD protocol

The H2A/H2B/H2C drives use Modbus RTU over RS-485.  Configure the drive for
non-standard Modbus at address 1 and a baud rate matching the controller UART
settings.  Typical drive parameters:

- `F0.02 = 7`, `F0.04 = 2`, `F0.09 = 4` (RS-485 command source)
- `F9.00 = 4` (19200 baud)
- `F9.01 = 0` for 8N1; set the parity to match the controller UART
- `F9.02 = 1` (address)
- `F9.05 = 0` (non-standard Modbus mode)
- `F9.07 = 0` (write responses enabled)

Frames use `[address] [function] [register hi/lo] [data hi/lo] [CRC16 lo/hi]`.
CRC is Modbus CRC-16, low byte first.  Function `03` reads registers and `06`
writes one register; write replies echo the request.

Firmware commands (address 01, CRC omitted):

| Function | Request | Notes |
| --- | --- | --- |
| Forward run | `01 06 20 00 00 01` | `0x2000 = 1` |
| Reverse run | `01 06 20 00 00 02` | `0x2000 = 2` |
| Stop | `01 06 20 00 00 06` | `0x2000 = 6` |
| Set speed | `01 06 10 00 <hi> <lo>` | `0x1000 = percent of max speed * 100` (`10000` = 100%) |
| Read current RPM | `01 03 70 0C 00 01` | Response data word is current RPM |
| Read max RPM | `01 03 B0 05 00 01` | Response data word is max RPM |

Allow time for the drive to apply a command and poll live values when verifying
a speed or direction change.
