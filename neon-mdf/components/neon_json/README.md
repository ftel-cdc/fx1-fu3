# Neon JSON (`neon_json`)

cJSON 1.7.19 (MIT) for the FX1 image, which links no C library. Include `neon_json.h` (it includes `cJSON.h`); the
cJSON API is unchanged.

```text
neon_json/
  neon_json.h                 include this; NEON_JSON_NESTING_LIMIT
  port/neon_json_port.h       force-included into cJSON.c: maps the C library calls to the port
  port/neon_json_port.c       heap (FreeRTOS, size-prefixed for realloc), number format/parse, tolower, strcpy
  tests/host/                 host check of the port against the C library (run_host_test.sh)
  third_party/cJSON/          git submodule DaveGamble/cJSON @ v1.7.19, unmodified
```

## Build

```cmake
include(${NEON_MDF_PATH}/cmake/neon_json.cmake)
neon_mdf_add_json()                      # CONFIG_NEON_MDF_JSON=y
target_link_libraries(app PRIVATE neon_mdf::json)
```

```sh
git -C neon_mdf submodule update --init neon-mdf/components/neon_json/third_party/cJSON
```

## Port

- `cJSON.c` is compiled with `port/neon_json_port.h` force-included: the C library headers come first (their include
  guards keep cJSON's own includes from undoing it), then `malloc`, `free`, `realloc`, `sprintf`, `sscanf`, `strtod`,
  `tolower`, `strcpy` are mapped to `neon_json_port_*`. No global C library symbol is defined by this component.
- Heap: FreeRTOS, every block prefixed with its size so that `realloc` works. Strings returned by `cJSON_Print*` are
  released with `cJSON_free()`.
- Numbers: cJSON prints integers with `%d` (exact) and other numbers with `%1.15g`/`%1.17g`; the port formats `%g`
  in decimal with up to 17 significant digits (last digit not correctly rounded) and parses with its own `strtod`
  (19 significant digits, decimal exponent). JSON on the camera carries integers (timestamps, ports, codes).
- `CJSON_NESTING_LIMIT=16`: cJSON recurses once per level; network input must not exhaust a task stack.

## Host test

`tests/host/run_host_test.sh` (gcc, C library heap via `NEON_JSON_PORT_HOST`): round trips (cloud protocol messages,
escapes, `\uXXXX`, numbers), case-insensitive lookup, nesting limit, a 300-member print (buffer growth through the
port's `realloc`), `strtod` and `%g` against the C library. 2026-12-18: 62/62 PASS.
