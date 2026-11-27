# cJSON, vendored

- Upstream: https://github.com/DaveGamble/cJSON, tag **v1.7.18** (`CJSON_VERSION` 1.7.18 in `cJSON.h`)
- Files: `cJSON.c`, `cJSON.h`, `LICENSE`, unmodified
  - sha256 `cJSON.c` 75c51de8fa40ac9d7a99319c6330719bd692eb81c0a869265f3d4c682533f9b9
  - sha256 `cJSON.h` 0578cc29132912edbc88f83207a8fc76e5db3db0605497e909a9384ef3cc474b
- Licence: MIT (`LICENSE`), compatible with the bridge's GPL.
- Used by `src/control.c` only (the control thread). The touch path in `src/fpd-hid-bridge.c`
  does not include it.
