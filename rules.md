# Clean-Slate-hw-s31 — Project Rules & Context

> Keep [plan.md](plan.md) updated at the end of each work session.
> **Git Worktree Notice**: This directory is a **git worktree** of `C:\git\Clean-Slate-hw` checked out on branch **`port/esp32s31-idf61`**. Always run `git` commands with awareness that `.git` is shared with `C:\git\Clean-Slate-hw` (`main`).

## Project Overview & Hardware Stack
- **Goal**: Port `clean_slate_hw` to the next-generation **CleanSlate_S3 PCB** targeting **ESP32-S31** (`ESP32-S31-WROOM-1-N16R16V`, 320 MHz CPU, 200 MHz PSRAM, `CONFIG_ESP_LDO_RESERVE_PSRAM=y`) and **ESP32-S3** on **ESP-IDF 6.1**.
- **Key Differences vs `main` (`C:\git\Clean-Slate-hw`)**:
  - Per-target sdkconfig overlays: `sdkconfig.defaults.esp32s3` and `sdkconfig.defaults.esp32s31`.
  - Updated `board_pins.h`, `hub75_driver.c`, `dfplayer.c`, `peripherals.c`, and added `main/minimp3.h` (software MP3 decoding).
  - Currently branched from `v0.1.43` (`9635ce3`) — does **not** yet have `ha_mqtt.c/.h`, `remote_ui.html`, `push_firmware.ps1`, or `v0.3.x` OTA changes from `main`.

## Repository Map
- `sdkconfig.defaults` / `sdkconfig.defaults.esp32s3` / `sdkconfig.defaults.esp32s31` — Base and per-target ESP-IDF 6.1 configs
- `main/board_pins.h` — Updated S3/S31 PCB pin definitions
- `main/hub75_driver.c` & `main/dfplayer.c` — Ported display & audio drivers
- `main/minimp3.h` — Added MP3 decoder header
- `docs/API_CONTRACT.md` — Clean Slate FastAPI v1 contract

## Build & Flash Commands (ESP-IDF 6.1)
```powershell
# Load ESP-IDF v6.1 environment, then build for esp32s31 or esp32s3:
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32s31" set-target esp32s31
idf.py build
idf.py -p COMx flash monitor
```

## Hard Guardrails & Handoff Protocol
- **Worktree Discipline**: Never force-reset or delete branches without checking `C:\git\Clean-Slate-hw` (`main`). Keep S31/S3 port changes on `port/esp32s31-idf61`.
- **Target Config**: Do not mix `sdkconfig` between `esp32s3` and `esp32s31` without re-running `set-target` and supplying the matching `sdkconfig.defaults.<target>`.
- **Handoff**: Update [plan.md](plan.md) with ESP-IDF 6.1 build/flash results, HUB75/DFPlayer/minimp3 bring-up status, and rebase/merge progress with `main`.
