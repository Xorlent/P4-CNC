# User I/O

User I/O provides spare digital and PWM outputs plus digital inputs, configured
in `config.yaml` and controlled from G-code.

## Configuration

`user_outputs` provides 8 digital outputs and 4 PWM outputs:

```yaml
user_outputs:
  digital0_pin: gpio.4
  digital1_pin: NO_PIN
  analog0_pin: gpio.5
  analog0_hz: 5000
```

- `digital0_pin` through `digital7_pin`: digital outputs.
- `analog0_pin` through `analog3_pin`: PWM outputs.
- `analog0_hz` through `analog3_hz`: PWM frequency, 1 Hz to 20 MHz
  (default 5000 Hz).

`user_inputs` provides 8 digital input slots and 4 analog input slots:

```yaml
user_inputs:
  digital0_pin: gpio.6
  analog0_pin: gpio.7
```

Analog input slots currently use the digital input implementation and read as
0 or 1.

Digital output numbers (0-7) and analog output numbers (0-3) are independent.

## G-code commands

| Command | Action |
| --- | --- |
| `M62 P<n>` | Digital output n on, synchronized with motion |
| `M63 P<n>` | Digital output n off, synchronized with motion |
| `M64 P<n>` | Digital output n on, immediate |
| `M65 P<n>` | Digital output n off, immediate |
| `M67 E<n> Q<percent>` | Analog output n duty, synchronized with motion |
| `M68 E<n> Q<percent>` | Analog output n duty, immediate |
| `M66 P<n> L0` | Read digital input n immediately into `#5399` |
| `M66 E<n> L0` | Read analog input n immediately into `#5399` |

- Synchronized commands wait for buffered motion to complete before changing
  the output.  Immediate commands do not wait; use synchronized commands for
  streaming jobs.
- `Q` is a percentage of the PWM period (0-100).  Values outside that range
  are clamped.  For a 50 Hz RC servo (20 ms period), 5% duty is 1 ms and 10%
  duty is 2 ms.
- Only `L0` (immediate read) is implemented for `M66`.  `Q` is ignored for
  `L0`.

## Behavior

- Outputs are set off/0% at startup and turned off on reset.
- Alarm, error, and end-of-file states do not change output states.
