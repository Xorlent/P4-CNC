# ULP watchdog build

Build the LP-core binary with ESP-IDF 5.5.x, then regenerate the checked-in
header:

```powershell
idf.py set-target esp32p4
idf.py build
python gen_header.py
```

The ULP firmware source is `tools/ulp_safety/ulp_safety.c`.  The safety pin
is `ULP_SAFETY_PIN` in `src/esp32/esp32p4/ulp_safety_shared.h`; rebuild this
project and regenerate `src/esp32/esp32p4/ulp_safety_bin.h` after changing it.
