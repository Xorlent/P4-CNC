# stdfs17 filesystem sources

This directory contains the C++17 `std::filesystem` implementation adapted from
GCC libstdc++ for P4-CNC.

- `src/c++17/` contains the implementation translation units.
- `filesystem/` contains shared helpers (`ops-common.h`, `dir-common.h`).
- The matching `<bits/fs_*.h>` headers are in `src/bits/`.

See `NOTICE` and `LICENSE` for attribution and license details.
