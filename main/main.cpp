// BambuTagger-BamBuddy-P4 — Phase 1 boot:
//   - NVS
//   - microSD card on SDMMC (4-bit) mounted at /sdcard, data root /sdcard/bambuddy
//   - 100 Mbps Ethernet (internal EMAC RMII + IP101GRI PHY) with DHCP
//   - SQLite database on SD (/sdcard/bambuddy/bambuddy.db) via bam_storage
//   - auth core on SD (users/groups/revoked tokens, PBKDF2 + HS256 JWT) via bam_auth
//   - SNTP time sync once Ethernet has a DHCP lease (JWT expiry, rate limits)
//   - HTTP server (http_api): /api/health, /api/v1/settings, /api/v1/auth/*,
//     static SPA serving from /sdcard/bambuddy/static (with placeholder fallback)

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <sys/time.h>

#include "bam_archives.h"
#include "bam_library.h"
#include "bam_projects.h"
#include "bam_finance.h"
#include "bam_notifications.h"
#include "bam_wled_search.h"
#include "sweepers.h"
#include "bam_queue.h"
#include "bam_auth.h"
#include "bam_domain.h"
#include "bam_maintenance.h"
#include "bam_storage.h"
#include "board_config.h"
#include "http_api.h"

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_err.h"
#include "esp_eth.h"
#include "esp_eth_mac_esp.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdmmc_cmd.h"

static const char *TAG = "bambuddy-p4";

static bool s_sd_mounted = false;
static bool s_eth_started = false;
static bool s_sntp_started = false;
static esp_netif_t *s_eth_netif = nullptr;
static bam_runtime_info_t s_runtime = {};

static void format_ipv4(const esp_ip4_addr_t &ip, char *out, size_t out_len) {
  snprintf(out, out_len, "%u.%u.%u.%u", (unsigned) (ip.addr & 0xFF),
           (unsigned) ((ip.addr >> 8) & 0xFF), (unsigned) ((ip.addr >> 16) & 0xFF),
           (unsigned) ((ip.addr >> 24) & 0xFF));
}

// ---------------------------------------------------------------------------
// microSD storage
// ---------------------------------------------------------------------------
static void ensure_dir(const char *path) {
  if (mkdir(path, 0775) != 0 && errno != EEXIST) {
    ESP_LOGW(TAG, "Could not create %s (errno=%d)", path, errno);
  }
}

static void ensure_sd_layout(void) {
  static const char *const dirs[] = {
      BAM_SD_DATA_DIR "/archives",       BAM_SD_DATA_DIR "/library",
      BAM_SD_DATA_DIR "/uploads",        BAM_SD_DATA_DIR "/backups",
      BAM_SD_DATA_DIR "/logs",           BAM_SD_DATA_DIR "/plate_calibration",
      BAM_SD_DATA_DIR "/static",         BAM_SD_DATA_DIR "/virtual_printer",
  };
  ensure_dir(BAM_SD_DATA_DIR);
  for (const char *dir : dirs) ensure_dir(dir);
}

static esp_err_t sd_mount(void) {
  // The TF card slot power switch is active low (GPIO45).
  gpio_config_t pwr = {};
  pwr.pin_bit_mask = 1ULL << BAM_SD_POWER_GPIO;
  pwr.mode = GPIO_MODE_OUTPUT;
  pwr.pull_up_en = GPIO_PULLUP_DISABLE;
  pwr.pull_down_en = GPIO_PULLDOWN_DISABLE;
  pwr.intr_type = GPIO_INTR_DISABLE;
  ESP_ERROR_CHECK(gpio_config(&pwr));
  ESP_ERROR_CHECK(gpio_set_level(static_cast<gpio_num_t>(BAM_SD_POWER_GPIO), 0));
  vTaskDelay(pdMS_TO_TICKS(20));

  esp_vfs_fat_sdmmc_mount_config_t mount_config = {};
  mount_config.format_if_mount_failed = false;  // protect existing card data
  mount_config.max_files = 16;
  mount_config.allocation_unit_size = 16 * 1024;

  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

  sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
  slot.width = 4;
  slot.clk = static_cast<gpio_num_t>(BAM_SD_CLK_GPIO);
  slot.cmd = static_cast<gpio_num_t>(BAM_SD_CMD_GPIO);
  slot.d0 = static_cast<gpio_num_t>(BAM_SD_D0_GPIO);
  slot.d1 = static_cast<gpio_num_t>(BAM_SD_D1_GPIO);
  slot.d2 = static_cast<gpio_num_t>(BAM_SD_D2_GPIO);
  slot.d3 = static_cast<gpio_num_t>(BAM_SD_D3_GPIO);
  slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

  sdmmc_card_t *card = nullptr;
  esp_err_t err = esp_vfs_fat_sdmmc_mount(BAM_SD_MOUNT_POINT, &host, &slot, &mount_config, &card);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "microSD mount failed at %s: %s", BAM_SD_MOUNT_POINT, esp_err_to_name(err));
    return err;
  }

  sdmmc_card_print_info(stdout, card);
  s_sd_mounted = true;
  s_runtime.sd_mounted = true;
  ensure_sd_layout();
  ESP_LOGI(TAG, "microSD mounted at %s, data root %s", BAM_SD_MOUNT_POINT, BAM_SD_DATA_DIR);
  return ESP_OK;
}

// ---------------------------------------------------------------------------
// Ethernet (internal EMAC RMII + IP101GRI)
// ---------------------------------------------------------------------------
static void eth_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void) arg;
  (void) base;
  switch (id) {
    case ETHERNET_EVENT_CONNECTED: {
      esp_eth_handle_t handle = *static_cast<esp_eth_handle_t *>(data);
      uint8_t mac[6] = {};
      esp_eth_ioctl(handle, ETH_CMD_G_MAC_ADDR, mac);
      ESP_LOGI(TAG, "Ethernet link up (%02x:%02x:%02x:%02x:%02x:%02x)", mac[0], mac[1], mac[2], mac[3],
               mac[4], mac[5]);
      break;
    }
    case ETHERNET_EVENT_DISCONNECTED:
      s_runtime.eth_has_ip = false;
      s_runtime.eth_ip[0] = '\0';
      ESP_LOGW(TAG, "Ethernet link down");
      break;
    case ETHERNET_EVENT_START:
      ESP_LOGI(TAG, "Ethernet started");
      break;
    default:
      break;
  }
}

// SNTP: once Ethernet has an IPv4 lease, sync wall-clock time (JWT exp/iat,
// rate-limit windows) and persist the new clock floor to the SD database.
static void time_sync_notification_cb(struct timeval *tv) {
  (void) tv;
  bam_auth_persist_clock();
  ESP_LOGI(TAG, "SNTP time synchronized; clock floor persisted");
}

static void sntp_start(void) {
  if (s_sntp_started) return;
  esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
  config.sync_cb = time_sync_notification_cb;
  const esp_err_t err = esp_netif_sntp_init(&config);
  if (err == ESP_OK) {
    s_sntp_started = true;
    ESP_LOGI(TAG, "SNTP client started (pool.ntp.org)");
  } else {
    ESP_LOGW(TAG, "SNTP start failed: %s", esp_err_to_name(err));
  }
}

static void got_ip_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void) arg;
  (void) base;
  (void) id;
  const auto *event = static_cast<const ip_event_got_ip_t *>(data);
  format_ipv4(event->ip_info.ip, s_runtime.eth_ip, sizeof(s_runtime.eth_ip));
  s_runtime.eth_has_ip = true;
  ESP_LOGI(TAG, "Ethernet IPv4: %s (HTTP port %d)", s_runtime.eth_ip, BAM_HTTP_PORT);
  sntp_start();
}

static esp_err_t eth_start(void) {
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());

  esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
  s_eth_netif = esp_netif_new(&netif_cfg);
  if (s_eth_netif == nullptr) {
    ESP_LOGE(TAG, "esp_netif_new failed");
    return ESP_FAIL;
  }
  esp_netif_set_hostname(s_eth_netif, "bambuddy-p4");

  // IDF 5.5 ESP32-P4 EMAC defaults already match the board RMII pinout.
  eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
  eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
  esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);

  eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
  phy_cfg.phy_addr = BAM_ETH_PHY_ADDR;
  phy_cfg.reset_gpio_num = BAM_ETH_PHY_RESET_GPIO;
  esp_eth_phy_t *phy = esp_eth_phy_new_ip101(&phy_cfg);
  if (mac == nullptr || phy == nullptr) {
    ESP_LOGE(TAG, "Ethernet MAC/PHY create failed");
    return ESP_FAIL;
  }

  esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
  esp_eth_handle_t eth_handle = nullptr;
  esp_err_t err = esp_eth_driver_install(&eth_cfg, &eth_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_eth_driver_install failed: %s", esp_err_to_name(err));
    return err;
  }

  esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(eth_handle);
  if (glue == nullptr) return ESP_FAIL;
  ESP_ERROR_CHECK(esp_netif_attach(s_eth_netif, glue));
  ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, &eth_event_handler, nullptr));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &got_ip_event_handler, nullptr));
  err = esp_eth_start(eth_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_eth_start failed: %s", esp_err_to_name(err));
    return err;
  }
  s_eth_started = true;
  s_runtime.eth_started = true;
  return ESP_OK;
}

extern "C" void app_main(void) {
  s_runtime = {};
  s_runtime.board = BAM_BOARD_NAME;
  s_runtime.firmware_version = BAM_FIRMWARE_VERSION;
  s_runtime.upstream_version = BAM_UPSTREAM_VERSION;
  s_runtime.sd_mount = BAM_SD_MOUNT_POINT;
  s_runtime.sd_data_dir = BAM_SD_DATA_DIR;
  s_runtime.sd_db_path = BAM_SD_DB_PATH;

  ESP_LOGI(TAG, "BambuTagger-BamBuddy-P4 %s on %s", BAM_FIRMWARE_VERSION, BAM_BOARD_NAME);
  ESP_LOGI(TAG, "Reset reason: %d, free internal heap: %u bytes, PSRAM: %u bytes", (int) esp_reset_reason(),
           (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned) heap_caps_get_total_size(MALLOC_CAP_SPIRAM));

  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);

  // SD card is the primary persistent storage (database, archives, static UI).
  if (sd_mount() == ESP_OK) {
    err = bam_storage_init(BAM_SD_DB_PATH);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "SQLite storage unavailable: %s", esp_err_to_name(err));
    } else if (bam_auth_init(BAM_SD_DATA_DIR) != ESP_OK) {
      ESP_LOGW(TAG, "Auth core unavailable (login/setup disabled)");
    } else if (bam_domain_init() != ESP_OK) {
      ESP_LOGW(TAG, "Domain tables unavailable (printers/inventory disabled)");
    } else if (bam_maintenance_init() != ESP_OK) {
      ESP_LOGW(TAG, "Maintenance tables unavailable (maintenance tracking disabled)");
    } else if (bam_archives_init(BAM_SD_DATA_DIR) != ESP_OK) {
      ESP_LOGW(TAG, "Archive tables unavailable (print archives disabled)");
    } else if (bam_queue_init(BAM_SD_DATA_DIR) != ESP_OK) {
      ESP_LOGW(TAG, "Queue table unavailable (print queue disabled)");
    } else if (bam_library_init(BAM_SD_DATA_DIR) != ESP_OK) {
      ESP_LOGW(TAG, "Library tables unavailable (file library disabled)");
    } else if (bam_projects_init(BAM_SD_DATA_DIR) != ESP_OK) {
      ESP_LOGW(TAG, "Project tables unavailable (projects disabled)");
    } else if (bam_finance_init(BAM_SD_DATA_DIR) != ESP_OK) {
      ESP_LOGW(TAG, "Finance tables unavailable (cost centers/wallets disabled)");
    } else if (bam_notifications_init(BAM_SD_DATA_DIR) != ESP_OK) {
      ESP_LOGW(TAG, "Notification tables unavailable (notification providers disabled)");
    }
  } else {
    ESP_LOGW(TAG, "Continuing without SD card; storage-dependent features are unavailable");
  }
  if (s_sd_mounted && bam_storage_db() != nullptr) bam_wled_spool_init();

  if (eth_start() != ESP_OK) {
    ESP_LOGW(TAG, "Ethernet did not start");
  }

  if (bam_http_start(&s_runtime) != ESP_OK) {
    ESP_LOGE(TAG, "HTTP server failed to start");
  }
  if (s_runtime.sd_mounted) bam_sweepers_start();
}
