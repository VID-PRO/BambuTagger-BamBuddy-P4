// BambuTagger-BamBuddy-P4 — Phase 0 boot skeleton.
//
// Brings up the Waveshare ESP32-P4-NANO-WIFI6-DB:
//   - NVS
//   - microSD card on SDMMC (4-bit) mounted at /sdcard, data root /sdcard/bambuddy
//   - 100 Mbps Ethernet (internal EMAC RMII + IP101GRI PHY) with DHCP
//   - Minimal HTTP server on port 8000 exposing /api/health and /
//
// The full Bambuddy-native service/API port is layered on top of this skeleton
// in later phases (see docs/ROADMAP.md).

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>

#include "cJSON.h"
#include "board_config.h"

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_err.h"
#include "esp_eth.h"
#include "esp_eth_mac_esp.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdmmc_cmd.h"

static const char *TAG = "bambuddy-p4";

static bool s_sd_mounted = false;
static bool s_eth_started = false;
static esp_netif_t *s_eth_netif = nullptr;
static bool s_eth_got_ip = false;
static esp_ip4_addr_t s_eth_ip = {};
static httpd_handle_t s_httpd = nullptr;

static void format_ipv4(const esp_ip4_addr_t &ip, char *out, size_t out_len) {
  snprintf(out, out_len, "%u.%u.%u.%u", (unsigned) (ip.addr & 0xFF),
           (unsigned) ((ip.addr >> 8) & 0xFF), (unsigned) ((ip.addr >> 16) & 0xFF),
           (unsigned) ((ip.addr >> 24) & 0xFF));
}

// ---------------------------------------------------------------------------
// microSD storage
// ---------------------------------------------------------------------------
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
  mount_config.format_if_mount_failed = false;
  mount_config.max_files = 12;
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
  if (mkdir(BAM_SD_DATA_DIR, 0775) != 0 && errno != EEXIST) {
    ESP_LOGW(TAG, "Could not create %s (errno=%d)", BAM_SD_DATA_DIR, errno);
  } else {
    ESP_LOGI(TAG, "microSD mounted at %s, data root %s", BAM_SD_MOUNT_POINT, BAM_SD_DATA_DIR);
  }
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
      s_eth_got_ip = false;
      ESP_LOGW(TAG, "Ethernet link down");
      break;
    case ETHERNET_EVENT_START:
      ESP_LOGI(TAG, "Ethernet started");
      break;
    default:
      break;
  }
}

static void got_ip_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void) arg;
  (void) base;
  (void) id;
  const auto *event = static_cast<const ip_event_got_ip_t *>(data);
  s_eth_ip = event->ip_info.ip;
  s_eth_got_ip = true;
  char ip[16];
  format_ipv4(s_eth_ip, ip, sizeof(ip));
  ESP_LOGI(TAG, "Ethernet IPv4: %s (HTTP port %d)", ip, BAM_HTTP_PORT);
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
  return ESP_OK;
}

// ---------------------------------------------------------------------------
// HTTP server (Phase 0 health/status only; upstream API routes come later)
// ---------------------------------------------------------------------------
static cJSON *health_json(void) {
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "status", "ok");
  cJSON_AddStringToObject(root, "service", "bambuddy-p4");
  cJSON_AddStringToObject(root, "board", BAM_BOARD_NAME);
  cJSON_AddStringToObject(root, "firmware_version", BAM_FIRMWARE_VERSION);
  cJSON_AddStringToObject(root, "upstream_target", BAM_UPSTREAM_VERSION);

  cJSON *storage = cJSON_CreateObject();
  cJSON_AddBoolToObject(storage, "sdcard_mounted", s_sd_mounted);
  cJSON_AddStringToObject(storage, "mount", BAM_SD_MOUNT_POINT);
  cJSON_AddStringToObject(storage, "data_dir", BAM_SD_DATA_DIR);
  cJSON_AddStringToObject(storage, "database", "/sdcard/bambuddy/bambuddy.db");
  cJSON_AddItemToObject(root, "storage", storage);

  cJSON *net = cJSON_CreateObject();
  cJSON_AddBoolToObject(net, "ethernet_started", s_eth_started);
  cJSON_AddBoolToObject(net, "ethernet_has_ip", s_eth_got_ip);
  char ip[16] = "";
  if (s_eth_got_ip) format_ipv4(s_eth_ip, ip, sizeof(ip));
  cJSON_AddStringToObject(net, "ethernet_ip", ip);
  cJSON_AddStringToObject(net, "wifi", "ESP32-C5 via ESP-Hosted (not started in Phase 0)");
  cJSON_AddItemToObject(root, "network", net);

  cJSON_AddNumberToObject(root, "uptime_ms", esp_log_timestamp());
  return root;
}

static esp_err_t health_get_handler(httpd_req_t *req) {
  cJSON *root = health_json();
  char *body = cJSON_PrintUnformatted(root);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t err = httpd_resp_sendstr(req, body != nullptr ? body : "{}");
  cJSON_free(body);
  cJSON_Delete(root);
  return err;
}

static esp_err_t root_get_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/plain; charset=utf-8");
  return httpd_resp_sendstr(
      req,
      "BambuTagger-BamBuddy-P4 (ESP32-P4-NANO-WIFI6-DB)\n"
      "Phase 0 native ESP-IDF skeleton.\n"
      "GET /api/health -> JSON status\n");
}

static esp_err_t http_start(void) {
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = BAM_HTTP_PORT;
  cfg.stack_size = 8192;
  cfg.lru_purge_enable = true;
  esp_err_t err = httpd_start(&s_httpd, &cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
    return err;
  }
  httpd_uri_t health = {};
  health.uri = "/api/health";
  health.method = HTTP_GET;
  health.handler = health_get_handler;
  httpd_register_uri_handler(s_httpd, &health);
  httpd_uri_t root = {};
  root.uri = "/";
  root.method = HTTP_GET;
  root.handler = root_get_handler;
  httpd_register_uri_handler(s_httpd, &root);
  ESP_LOGI(TAG, "HTTP server listening on port %d", BAM_HTTP_PORT);
  return ESP_OK;
}

extern "C" void app_main(void) {
  ESP_LOGI(TAG, "BambuTagger-BamBuddy-P4 %s on %s", BAM_FIRMWARE_VERSION, BAM_BOARD_NAME);
  esp_reset_reason_t reason = esp_reset_reason();
  ESP_LOGI(TAG, "Reset reason: %d, free internal heap: %u bytes, PSRAM: %u bytes", (int) reason,
           (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned) heap_caps_get_total_size(MALLOC_CAP_SPIRAM));

  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);

  // SD card is the primary persistent storage (database, archives, static UI).
  if (sd_mount() != ESP_OK) {
    ESP_LOGW(TAG, "Continuing without SD card; storage-dependent features are unavailable");
  }

  if (eth_start() != ESP_OK) {
    ESP_LOGW(TAG, "Ethernet did not start; HTTP server is reachable only if network comes up later");
  }

  if (http_start() != ESP_OK) {
    ESP_LOGE(TAG, "HTTP server failed to start");
  }
}
