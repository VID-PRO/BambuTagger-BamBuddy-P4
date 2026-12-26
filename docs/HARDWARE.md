# Hardware — Waveshare ESP32-P4-NANO-WIFI6-DB

Source: Waveshare product/documentation pages for `ESP32-P4-NANO-WIFI6-DB` (SKU 35554; not the
older ESP32-P4-NANO with ESP32-C6, and not the C6-based `-KIT` variants).

## Specifications

| Item | Value |
| --- | --- |
| Board | Waveshare ESP32-P4-NANO-WIFI6-DB |
| SoC | ESP32-P4NRW32X |
| CPU | Dual-core RISC-V HP up to 360 MHz (FPU/DSP/ISA extensions) + single-core LP RISC-V up to 40 MHz |
| PSRAM | 32 MB stacked in package |
| Flash | 16 MB NOR flash (QIO) |
| Wireless co-processor | **ESP32-C5-MINI-1U**: 2.4 GHz / 5 GHz Wi-Fi 6 + Bluetooth 5 LE, external antenna, **Espressif ESP-Hosted over 4-bit SDIO** |
| Ethernet | 100 Mbps RJ45, internal EMAC RMII + IP101GRI PHY |
| Storage | microSD slot, SDMMC 4-bit (SDIO 3.0), power enable GPIO45 (active low) |
| Display/camera | 2-lane MIPI-DSI, 2-lane MIPI-CSI (OV5647), shared I2C bus GPIO7/8 |
| Audio | ES8311 codec, microphone, NS4150B speaker amp (GPIO53 enable) |
| USB | USB 2.0 HS OTG Type-A + Type-C (UART0 via CH343P: TX GPIO37 / RX GPIO38) |
| PoE | Module header for optional PoE supply |
| Expansion | 2×2×13 pin headers, 28 GPIOs |

## Pin map used by this firmware

### microSD card (SDMMC 4-bit)

| Signal | GPIO |
| --- | ---: |
| CLK | 43 |
| CMD | 44 |
| D0 | 39 |
| D1 | 40 |
| D2 | 41 |
| D3 | 42 |
| TF_VDD_EN (power, active low) | 45 |

### Ethernet — IP101GRI RMII + SMI

| Signal | GPIO |
| --- | ---: |
| CRS_DV | 28 |
| RXD0 | 29 |
| RXD1 | 30 |
| MDC | 31 |
| TXD0 | 34 |
| TXD1 | 35 |
| TX_EN | 49 |
| REF_CLK (50 MHz input from PHY) | 50 |
| PHY RESET | 51 |
| MDIO | 52 |
| PHY address | 1 |

ESP-IDF 5.5's `ETH_ESP32_EMAC_DEFAULT_CONFIG()` for ESP32-P4 matches these RMII pins; only PHY
address (`1`) and reset GPIO (`51`) are set explicitly in `main/main.cpp`.

### ESP32-C5-MINI-1U (ESP-Hosted SDIO, not yet enabled)

| Signal | GPIO |
| --- | ---: |
| SDIO CLK | 18 |
| SDIO CMD | 19 |
| SDIO D0 | 14 |
| SDIO D1 | 15 |
| SDIO D2 | 16 |
| SDIO D3 | 17 |
| RESET/CHIP_PU (high = enable) | 54 |

Wi-Fi 6 / BLE will be integrated through the ESP-Hosted managed component for the ESP32-C5 once
Ethernet + core server are up. ESP32-P4 has no built-in radio.

### Other onboard connections (avoid repurposing)

- I2C shared bus: SDA=GPIO7, SCL=GPIO8 (ES8311, GT911 touch, backlight controller, camera SCCB)
- Audio I2S: MCLK=13, SCLK=12, WS=10, DOUT=9, DIN=11; amp enable=53
- Console: UART0 TX=37, RX=38 via USB-C CH343P, 115200 baud
- BOOT button shares GPIO35 (RMII TXD1) — strapping pin; do not drive externally

## ESP-IDF setup

- Framework: **ESP-IDF ≥ 5.5** (verified locally with `v5.5.1-288-gcdeedc57b1` on Windows).
- Board examples / BSP reference: <https://github.com/waveshareteam/ESP32-P4-NANO-WIFI6-DB>
  (and the Waveshare wiki linked from the product page).
- Chip revisions: Waveshare examples document revision-specific defaults; if `idf.py flash`
  reports a chip-revision mismatch, build with the matching revision config instead of forcing.
- The project avoids the Waveshare `esp_board_manager` dependency in Phase 0; pins are explicit
  in `main/board_config.h` so the build works with a plain ESP-IDF installation.
- Onboard RGB/status LEDs: the NANO-WIFI6-DB exposes only a power LED by default; user GPIO
  headers remain available for future status LEDs / peripherals.

## Power notes

- Supply via USB-C or PoE module; the microSD card and Ethernet PHY draw extra current — use a
  stable 5 V supply when running as an always-on server.
- The 32 MB PSRAM is required for the larger HTTP/DB/archive buffers.
