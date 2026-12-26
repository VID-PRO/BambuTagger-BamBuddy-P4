#pragma once

// Waveshare ESP32-P4-NANO-WIFI6-DB hardware map (from Waveshare docs/wiki).
// Keep this file in sync with docs/HARDWARE.md.

#define BAM_BOARD_NAME "Waveshare ESP32-P4-NANO-WIFI6-DB"

// ---- microSD card (SDMMC slot 0, 4-bit, SDIO 3.0) -------------------------
#define BAM_SD_MOUNT_POINT "/sdcard"
#define BAM_SD_DATA_DIR "/sdcard/bambuddy"
#define BAM_SD_DB_PATH BAM_SD_DATA_DIR "/bambuddy.db"
#define BAM_SD_STATIC_DIR BAM_SD_DATA_DIR "/static"
#define BAM_SD_CLK_GPIO 43
#define BAM_SD_CMD_GPIO 44
#define BAM_SD_D0_GPIO 39
#define BAM_SD_D1_GPIO 40
#define BAM_SD_D2_GPIO 41
#define BAM_SD_D3_GPIO 42
#define BAM_SD_POWER_GPIO 45  // active low: drive low to power the TF card slot

// ---- 100 Mbps Ethernet: internal EMAC (RMII) + IP101GRI PHY --------------
#define BAM_ETH_PHY_ADDR 1
#define BAM_ETH_PHY_RESET_GPIO 51
#define BAM_ETH_MDC_GPIO 31
#define BAM_ETH_MDIO_GPIO 52
#define BAM_ETH_RMII_REF_CLK_GPIO 50  // 50 MHz input from PHY
#define BAM_ETH_RMII_CRS_DV_GPIO 28
#define BAM_ETH_RMII_RXD0_GPIO 29
#define BAM_ETH_RMII_RXD1_GPIO 30
#define BAM_ETH_RMII_TXD0_GPIO 34
#define BAM_ETH_RMII_TXD1_GPIO 35
#define BAM_ETH_RMII_TX_EN_GPIO 49

// ---- ESP32-C5-MINI-1U wireless co-processor (ESP-Hosted SDIO) ------------
// Not started in Phase 0 (Ethernet is the primary network path).
#define BAM_C5_SDIO_CLK_GPIO 18
#define BAM_C5_SDIO_CMD_GPIO 19
#define BAM_C5_SDIO_D0_GPIO 14
#define BAM_C5_SDIO_D1_GPIO 15
#define BAM_C5_SDIO_D2_GPIO 16
#define BAM_C5_SDIO_D3_GPIO 17
#define BAM_C5_RESET_GPIO 54  // high = enable, low = reset

// ---- Application ----------------------------------------------------------
#define BAM_HTTP_PORT 8000  // matches upstream Bambuddy default port
#define BAM_FIRMWARE_VERSION "0.1.0-dev"
#define BAM_UPSTREAM_VERSION "1.4.1"
