# ESP-IDF driver patches

Source patch for the ESP-IDF `esp_lcd` RGB driver that fixes the
persistent screen ghost (espressif/esp-idf#19070).

## The bug

The board's RGB panel is driven by ESP-IDF's `esp_lcd` component, which
arduino-esp32 (and PlatformIO) ship **precompiled** as `libesp_lcd.a`.
That prebuilt driver (ESP-IDF v5.5.5) has a bounce-buffer desync bug: in
bounce-buffer mode with `CONFIG_LCD_RGB_RESTART_IN_VSYNC=y`, a DMA restart
relaunches from bounce buffer 0 but the software index (`bb_eof_count % 2`)
is never re-synchronized — one lost EOF corrupts the picture permanently.

The upstream fix resets `bb_eof_count` inside the common critical section
of `lcd_rgb_panel_try_restart_transmission()` so the software index
re-syncs to buffer 0 on every VSYNC restart.

## The patch

`esp_lcd_19070.patch` applies to ESP-IDF **v5.5.5** (the exact version
bundled by arduino-esp32 3.3.12):

    patch -p1 < patches/esp_lcd_19070.patch        # from the IDF root

## Canonical rebuild + install (committed recipe; local + CI)

The recipe is committed so local builds and CI release builds execute the
exact same path:

- `esp_lcd_19070_minproj/` — minimal `esp32s3` IDF project that pulls in
  `esp_lcd` (`REQUIRES esp_lcd` in `main/`); its `sdkconfig.defaults`
  mirrors the Arduino SDK: `CONFIG_LCD_RGB_RESTART_IN_VSYNC=y`,
  `CONFIG_LCD_RGB_ISR_IRAM_SAFE=n`, `CONFIG_LCD_ENABLE_DEBUG_LOG=n`,
  plus the shipped lib's codegen posture (`-Os`, assertions on).
- `build_patched_esp_lcd.sh` — plain bash + docker CLI. Pulls
  `espressif/idf:v5.5.5`, builds the minproj against the **stock** IDF
  tree (`libesp_lcd.a.stock`), dry-runs + applies `esp_lcd_19070.patch`
  to `/opt/esp/idf` (fails on any reject), rebuilds from the patched
  tree (`libesp_lcd.a.patched`, the artifact to install), asserts the
  two artifacts differ, and writes a sha256 manifest — all under
  `patches/build/` by default (`-o` overrides). Swap into
  `~/.platformio` only with the explicit `--swap` flag.
- `.github/workflows/release.yml` runs the same script on every tag
  build and does its own explicit swap BEFORE the firmware compiles, so
  an OTA release ships the fixed driver.

Local build + swap (the owner runs this once per platform update):

    patches/build_patched_esp_lcd.sh --swap   # backup + replace in the package

### Manual recipe (what `--swap` does; kept for reference)

1. **Build in Docker** — image `espressif/idf:v5.5.5`, patch
   `/opt/esp/idf` (`patch -p1 < patches/esp_lcd_19070.patch` from the
   IDF root), then build `patches/esp_lcd_19070_minproj` for `esp32s3`;
   artifact `<build>/esp-idf/esp_lcd/libesp_lcd.a`.
2. **Swap the result:**

       LIB=~/.platformio/packages/framework-arduinoespressif32-esp32s3-libs/lib
       cp -p "$LIB/libesp_lcd.a" "$LIB/libesp_lcd.a.buggy_$(date +%Y%m%d_%H%M%S)"   # backup
       cp -p <build>/esp-idf/esp_lcd/libesp_lcd.a "$LIB/libesp_lcd.a"

3. **Rebuild + flash** the firmware (`just fw-flash`).

The swap target is the top-level `lib/` in the `-esp32s3-libs` package:
`libesp_lcd.a` is shared across all memory variants (only the
flash/PSRAM-sensitive libs differ per `qio_opi`/`opi_opi`/…).

## Sunset

The fix is upstream on ESP-IDF `release/v5.5` and `master`, but not yet in
a tagged release (v5.5.6 is still buggy). Once a tagged ESP-IDF release
and an arduino-esp32 core (3.3.13+) ship it, delete this patch, the
minproj, the builder script, and the release workflow's rebuild+swap step.
