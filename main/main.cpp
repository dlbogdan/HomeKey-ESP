#include <cstdint>
#include <atomic>
#include <memory>
#include <vector>
#include "ConsoleLogSinker.h"
#include "HomeSpan.h"
#include "config.hpp"
#include <esp_event.h>
#include <esp_system.h>
#include "esp_timer.h"
#include "nvs.h"
#include "dns_server.h"
#include "HomeKitLock.hpp"
#include "LockManager.hpp"
#include "NfcManager.hpp"
#include "ConfigManager.hpp"
#include "ReaderDataManager.hpp"
#include "HardwareManager.hpp"
#include "MqttManager.hpp"
#include "WebServerManager.hpp"
#include <functional>
#include <sodium/crypto_sign.h>
#include <sodium/crypto_box.h>
#include "HAP.h"
#include "loggable.hpp"
#include "loggable_espidf.hpp"
#include "WebSocketLogSinker.h"
#include "lwip/inet.h"
#include "esp_netif.h"
#include "nvs_flash.h"

std::unique_ptr<LockManager> lockManager;
NvsCredentialStore readerDataManager;
ConfigManager configManager;
std::unique_ptr<HardwareManager> hardwareManager;
std::unique_ptr<MqttManager> mqttManager;
WebServerManager webServerManager(configManager, readerDataManager);
std::unique_ptr<HomeKitLock> homekitLock;
std::unique_ptr<NfcManager> nfcManager;

static dns_server_handle_t dns_server = NULL;

bool pollHS = false;

static void dhcp_set_captiveportal_url(void) {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");

    esp_netif_ip_info_t ip_info;
    esp_netif_get_ip_info(netif, &ip_info);

    char ip_addr[16];
    esp_ip4addr_ntoa(&ip_info.ip, ip_addr, sizeof(ip_addr));
    ESP_LOGI("Main", "Setting up captive portal on IP: %s", ip_addr);

    // Read the DNS offer while the access point's own server is still running, so
    // the log shows the state the portal is starting from.
    uint8_t offeredBefore = 0;
    esp_err_t getBefore = esp_netif_dhcps_option(netif, ESP_NETIF_OP_GET, ESP_NETIF_DOMAIN_NAME_SERVER, &offeredBefore, sizeof(offeredBefore));
    if (getBefore == ESP_OK) {
        ESP_LOGW("Main", "Access point was offering a DNS server: %d", offeredBefore);
    } else {
        ESP_LOGD("Main", "Could not read the access point DNS offer: %s", esp_err_to_name(getBefore));
    }

    // esp_netif keeps the pointer, not the string: the option dangles if the buffer
    // dies here, and the lease then advertises whatever the stack held.
    static char captiveportal_uri[32];
    snprintf(captiveportal_uri, sizeof(captiveportal_uri), "http://%s", ip_addr);

    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_stop(netif));
    ESP_ERROR_CHECK(esp_netif_dhcps_option(netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI, captiveportal_uri, strlen(captiveportal_uri)));

    // Option 114 only helps Android. iOS decides "this network is captive" from its
    // own probe (captive.apple.com), and that probe only reaches the portal if the
    // lease names us as the resolver - handed the WAN resolver instead, the probe
    // answers "Success" and iOS reports a healthy network with no portal, leaving
    // the user to type the access point address by hand. This option is a flag: the
    // server hands out its own address when it is set.
    uint8_t offerDns = 1;
    esp_err_t dnsSet = esp_netif_dhcps_option(netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offerDns, sizeof(offerDns));
    if (dnsSet != ESP_OK) {
        ESP_LOGE("Main", "Could not make the access point offer itself as DNS server: %s", esp_err_to_name(dnsSet));
    }

    // That option only enables the DNS field in the lease. The address it carries
    // comes from the interface's DNS info and defaults to nothing, so a client can
    // be handed an empty resolver list and never ask us anything - the exact state
    // in which iOS cannot notice a portal.
    esp_netif_dns_info_t apAsDns{};
    apAsDns.ip.type = ESP_IPADDR_TYPE_V4;
    apAsDns.ip.u_addr.ip4 = ip_info.ip;
    esp_err_t dnsAddr = esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &apAsDns);
    if (dnsAddr != ESP_OK) {
        ESP_LOGE("Main", "Could not set the access point's own address as the DNS it hands out: %s", esp_err_to_name(dnsAddr));
    }

    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_start(netif));

    esp_netif_dns_info_t readBackDns{};
    esp_err_t dnsRead = esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &readBackDns);
    if (dnsRead == ESP_OK) {
        char handedOut[16];
        esp_ip4addr_ntoa(&readBackDns.ip.u_addr.ip4, handedOut, sizeof(handedOut));
        ESP_LOGW("Main", "DNS address handed out by the access point: %s", handedOut);
    } else {
        ESP_LOGW("Main", "Could not read back the DNS address the access point hands out: %s", esp_err_to_name(dnsRead));
    }

    uint8_t offeredAfter = 0;
    esp_err_t getAfter = esp_netif_dhcps_option(netif, ESP_NETIF_OP_GET, ESP_NETIF_DOMAIN_NAME_SERVER, &offeredAfter, sizeof(offeredAfter));
    if (getAfter == ESP_OK) {
        ESP_LOGW("Main", "Access point now offers itself (%s) as the DNS server: %d", ip_addr, offeredAfter);
    } else {
        ESP_LOGD("Main", "Could not read back the access point DNS offer: %s", esp_err_to_name(getAfter));
    }
}

static void start_captive_portal(void)
{
    dhcp_set_captiveportal_url();

    // The responder is never stopped (stop_dns_server() is not called anywhere),
    // so a second portal in the same boot would spawn a task that can never bind
    // port 53 and would silently do nothing.
    if (dns_server == NULL) {
        dns_server_config_t dns_config = DNS_SERVER_CONFIG_SINGLE("*", "WIFI_AP_DEF");
        dns_server = start_dns_server(&dns_config);
        if (dns_server == NULL) {
            ESP_LOGE("Main", "Captive-portal DNS responder failed to start - clients will not be redirected to the portal");
        } else {
            ESP_LOGI("Main", "DNS server started for captive portal");
        }
    } else {
        ESP_LOGI("Main", "Captive-portal DNS responder already running");
    }
}

// ============================================================================
// WiFi-loss recovery
//
// The board is normally mounted in a sealed enclosure on battery/solar/grid
// power, so it neither loses power nor can be reached to be reset. Losing the
// network must therefore not need a visit: the device starts its own captive
// portal when the uplink stays down, and hands that portal back when nobody is
// using it, so the stored credentials get retried on their own.
// ============================================================================

static std::atomic<bool> s_staUp{false};
static std::atomic<uint32_t> s_staDownSince{0}; // outage start stamp; 0 while the link is up
static std::atomic<bool> s_portalUp{false};
// HomeSpan hands us its AP-started callback from whichever context suits it: its
// own poll task, the 4 kB task the /start_config_ap route spawns, or setup() while
// begin() is still running. That work tears down the web server and brings up an
// AP, so it runs on the caller's stack - and hs_cmd's 4 kB overflowed. Ask loop()
// to do it instead, on a stack we control.
static std::atomic<bool> s_portalRequested{false};
static uint32_t s_portalUpSince{0};
static bool s_missingCredsLogged{false};

static inline uint32_t now_ms() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

/**
 * @brief Reports whether HomeSpan has credentials on record to dial.
 *
 * HomeSpan keeps them in the "WIFIDATA" blob of the "WIFI" NVS namespace
 * (see components/HomeSpan/upstream/src/HomeSpan.cpp); the SSID is the first
 * member of that blob. With no SSID a reboot has nothing to retry, so the
 * portal must be kept open instead of cycled forever.
 */
static bool stored_credentials_present() {
  nvs_handle_t handle;
  if (nvs_open("WIFI", NVS_READONLY, &handle) != ESP_OK)
    return false;
  size_t len = 0;
  bool present = false;
  if (nvs_get_blob(handle, "WIFIDATA", nullptr, &len) == ESP_OK && len > 0) {
    std::vector<uint8_t> blob(len);
    if (nvs_get_blob(handle, "WIFIDATA", blob.data(), &len) == ESP_OK)
      present = blob[0] != 0;
  }
  nvs_close(handle);
  return present;
}

/**
 * @brief Whether the portal watchdog has rebooted this board since the link last came up.
 *
 * A one-shot marker, not a counter: set on the first watchdog reboot of an outage
 * and cleared once the uplink returns, so a board left offline for a week touches
 * NVS once rather than every cycle. It exists because esp_restart() is impossible
 * to tell apart at boot from the software restart a web-UI reboot or an OTA asked
 * for, and this is the only record of it that outlives the power being cut.
 */
static bool portal_watchdog_flagged() {
  nvs_handle_t handle;
  uint8_t flagged = 0;
  if (nvs_open("SAVED_DATA", NVS_READONLY, &handle) == ESP_OK) {
    nvs_get_u8(handle, "APREBOOT", &flagged);
    nvs_close(handle);
  }
  return flagged != 0;
}

static void portal_watchdog_flag_set() {
  if (portal_watchdog_flagged())
    return;
  nvs_handle_t handle;
  if (nvs_open("SAVED_DATA", NVS_READWRITE, &handle) == ESP_OK) {
    nvs_set_u8(handle, "APREBOOT", 1);
    nvs_commit(handle);
    nvs_close(handle);
  }
}

static void portal_watchdog_flag_clear() {
  nvs_handle_t handle;
  if (nvs_open("SAVED_DATA", NVS_READWRITE, &handle) == ESP_OK) {
    nvs_erase_key(handle, "APREBOOT");
    nvs_commit(handle);
    nvs_close(handle);
  }
}

/**
 * @brief Bring up the access point, captive portal and web UI for onboarding.
 *
 * Replaces the previous "park here forever" behaviour: this returns, and the
 * watchdog ticks in loop() decide when to leave. Parking here would block
 * whichever context entered the portal - HomeSpan's poll task (which would hold
 * its poll mutex forever), the HTTPD worker, or the system event loop - and none
 * of those recover without a reset.
 */
static void start_access_point_portal() {
  if (s_portalUp)  // already in the portal; a second entry would tear it down mid-use
    return;
  // Announce the portal before tearing anything down: HomeSpan stops the station
  // itself on the way in, and that drop must not read as an uplink failure.
  s_portalUp = true;
  s_portalUpSince = now_ms();
  pollHS = false;
  mqttManager->end();
  webServerManager.end();
  WiFi.mode(WIFI_AP_STA);
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_BT);
  const std::string macStr = fmt::format("HK_{:02X}{:02X}{:02X}{:02X}", mac[2], mac[3], mac[4], mac[5]);
  auto misc = configManager.getConfig<espConfig::misc_config_t>();
  WiFi.softAP(macStr.c_str(), misc.accessPointPassword.c_str(), 11, false, 2, false, WIFI_AUTH_WPA2_WPA3_PSK, WIFI_CIPHER_TYPE_AES_CMAC128);
  start_captive_portal();
  webServerManager.begin();
  s_portalUpSince = now_ms();  // idle window counts from when the portal is reachable
  if (misc.apPortalTimeoutSeconds == 0 || !stored_credentials_present())
    ESP_LOGW("Main", "Captive portal started as %s; it stays open until the device is reset.",
             macStr.c_str());
  else
    ESP_LOGW("Main", "Captive portal started as %s; rebooting back to credential retries after %u s idle.",
             macStr.c_str(), static_cast<unsigned>(misc.apPortalTimeoutSeconds));
}

/**
 * @brief Leave the portal again by rebooting, so stored credentials get retried.
 *
 * Rebooting rather than resuming in place: HomeSpan exposes no way to rejoin its
 * connection state machine once the portal has been entered, and a reset also
 * re-reads NVS cleanly. Guarded against pulling the rug on someone mid-onboarding
 * (portal traffic, an in-flight save task) and on an actuating lock output, whose
 * automatic revert would be lost with the timer.
 */
static void portal_watchdog_tick() {
  if (!s_portalUp)
    return;
  const auto misc = configManager.getConfig<espConfig::misc_config_t>();
  const uint32_t timeoutMs = static_cast<uint32_t>(misc.apPortalTimeoutSeconds) * 1000u;
  if (timeoutMs == 0) // 0 disables the portal timeout
    return;
  if (webServerManager.saveInProgress())
    return;
  if (now_ms() - s_portalUpSince < timeoutMs)
    return;

  // A phone that only auto-joined for its captive-portal probe produces no
  // traffic of its own, whereas someone actually working in the portal does.
  // The doubled window covers someone sitting at the form typing a passphrase.
  const bool associated = WiFi.softAPgetStationNum() > 0;
  const uint32_t idleMs = webServerManager.requestIdleMs();
  if (idleMs < (associated ? timeoutMs * 2 : timeoutMs))
    return;

  if (lockManager && lockManager->isActuating()) {
    ESP_LOGW("Main", "Portal reboot deferred: lock output still active.");
    return;
  }

  if (!stored_credentials_present()) {
    if (!s_missingCredsLogged) {
      ESP_LOGE("Main", "No stored WiFi credentials to retry - keeping the portal open instead of cycling.");
      s_missingCredsLogged = true;
    }
    return;
  }

  ESP_LOGW("Main", "Portal up for %lu s with no web activity (idle %lu s) - rebooting to retry stored credentials.",
           static_cast<unsigned long>((now_ms() - s_portalUpSince) / 1000u),
           static_cast<unsigned long>(idleMs / 1000u));
  portal_watchdog_flag_set();
  esp_restart();
}

/**
 * @brief Fall back to the captive portal when the uplink has been down too long.
 *
 * Gated on downtime rather than a count of disconnect events: a counter that is
 * not reset on a successful connection eventually trips on unrelated blips.
 * Ethernet installs are skipped, the uplink there not being WiFi.
 */
static void wifi_loss_watchdog_tick() {
  const auto misc = configManager.getConfig<espConfig::misc_config_t>();
  if (!misc.apOnWifiLossEnabled || misc.ethernetEnabled)
    return;
  const uint32_t graceMs = static_cast<uint32_t>(misc.apOnWifiLossGraceSeconds) * 1000u;
  if (graceMs == 0) // 0 disables the access-point fallback
    return;
  const uint32_t downSince = s_staDownSince.load();
  if (downSince == 0)
    return;
  if (now_ms() - downSince < graceMs)
    return;
  ESP_LOGW("Main", "Uplink down for %lu s - starting the captive portal.",
           static_cast<unsigned long>(graceMs / 1000u));
  start_access_point_portal();
}

/**
 * @brief Clear the watchdog cycle counter once the uplink is back.
 */
static void link_up_housekeeping() {
  static bool checked = false;
  if (s_staUp.load() && !checked) {
    checked = true;
    // Only worth an NVS write when the marker is actually on record.
    if (portal_watchdog_flagged())
      portal_watchdog_flag_clear();
  }
}

std::function<void(int)> lambda = [](int status) {
  if (status == 1) {
    char identifier[18];
    sprintf(identifier, "%.2s%.2s%.2s%.2s%.2s%.2s", HAPClient::accessory.ID, HAPClient::accessory.ID + 3, HAPClient::accessory.ID + 6, HAPClient::accessory.ID + 9, HAPClient::accessory.ID + 12, HAPClient::accessory.ID + 15);
    mqttManager->begin(std::string(identifier));
    webServerManager.begin(); 
  } else if (status == 0){
    s_portalRequested.store(true);
  }
};
using namespace loggable;

bool initLogging(){
  uint8_t logLevel;
  if(!configManager.getNVSLogLevel(logLevel)) return false;
  uint16_t backlogMaxSize = 0;
  if(!configManager.getBacklogMaxSize(backlogMaxSize)) return false;
  webServerManager.setWSBackLogSize(backlogMaxSize);
  esp_log_level_set("*", static_cast<esp_log_level_t>(logLevel));
  loggable::Sinker::instance().set_level(static_cast<loggable::LogLevel>(logLevel));
  loggable::espidf::LogHook::install(false, true);
  SinkConfig console_cfg{};
  console_cfg.delivery = SinkConfig::Delivery::Sync;
  console_cfg.name = "console";
  Sinker::instance().add_sinker(std::make_shared<loggable::ConsoleLogSinker>(), console_cfg);
  SinkConfig ws_cfg{};
  ws_cfg.delivery = SinkConfig::Delivery::Async;
  ws_cfg.queue_capacity = 32;
  ws_cfg.max_batch = 8;
  ws_cfg.name = "log_ws";
  ws_cfg.task.task_stack_size = 3072;
  Sinker::instance().add_sinker(std::make_shared<loggable::WebSocketLogSinker>(webServerManager), ws_cfg);
  return true;
}

/**
 * @brief Initialize runtime, configure logging/serial, and instantiate core subsystem managers.
 *
 * Initializes the global runtime infrastructure (Sinker), sets logging levels and Serial,
 * constructs and assigns global manager instances (ReaderDataManager, ConfigManager, WebServerManager,
 * HardwareManager, LockManager, MqttManager, HomeKitLock, NfcManager), reads NFC-related configuration,
 * and starts managers that require explicit startup.
 *
 * @note This function allocates and assigns globals used across the application and invokes their
 *       initialization routines (calls to `begin()` where applicable). It also logs the resolved NFC
 *       GPIO pin configuration based on persisted settings.
 */
void setup() {
  #ifdef CONFIG_IDF_TARGET_ESP32
  gpio_set_pull_mode(GPIO_NUM_3, GPIO_PULLUP_ONLY); // U0RXD idle-HIGH in case UART-bridge not present
  #endif
  #ifdef CONFIG_INIT_ARDU_SERIAL_LOGGING
  Serial.begin(115200);
  #endif
  if(esp_err_t err = nvs_flash_init(); err != ESP_OK){
    ESP_LOGE("Main", "Failed to initialize NVS. Aborting. err=%d", err);
    return;
  }
  if(!initLogging()){
    ESP_LOGE("Main", "Could not initialize logging. Aborting.");
    return;
  }
  esp_err_t err = esp_event_loop_create_default();
  if (err != ESP_OK) {
    ESP_LOGE("Main", "Failed to create default event loop: %d", err);
  }
  // Why did we just boot? Without this a crash-reboot is indistinguishable in
  // the logs from a hang: the log simply stops and later resumes. The reset
  // reason separates a software panic from a watchdog timeout from a brownout,
  // which need entirely different fixes.
  {
    const esp_reset_reason_t why = esp_reset_reason();
    const char *name = "unknown";
    switch (why) {
      case ESP_RST_POWERON:  name = "power-on"; break;
      case ESP_RST_EXT:      name = "external pin"; break;
      case ESP_RST_SW:       name = "software restart"; break;
      case ESP_RST_PANIC:    name = "PANIC (exception / assert)"; break;
      case ESP_RST_INT_WDT:  name = "INTERRUPT WATCHDOG"; break;
      case ESP_RST_TASK_WDT: name = "TASK WATCHDOG"; break;
      case ESP_RST_WDT:      name = "other watchdog"; break;
      case ESP_RST_DEEPSLEEP:name = "deep sleep wake"; break;
      case ESP_RST_BROWNOUT: name = "BROWNOUT (supply dipped)"; break;
      case ESP_RST_SDIO:     name = "SDIO"; break;
      default: break;
    }
    const bool unexpected = (why == ESP_RST_PANIC || why == ESP_RST_INT_WDT ||
                             why == ESP_RST_TASK_WDT || why == ESP_RST_WDT ||
                             why == ESP_RST_BROWNOUT);
    if (unexpected) {
      ESP_LOGE("Boot", "*** UNEXPECTED RESET: %s (reason %d) ***", name, (int)why);
    } else {
      ESP_LOGI("Boot", "Reset reason: %s (%d)", name, (int)why);
    }
    // Without this a portal-watchdog reboot is indistinguishable from any other
    // software restart. The marker names it as the board giving up on the uplink
    // and restarting itself, rather than someone else having rebooted it.
    if (portal_watchdog_flagged()) {
      ESP_LOGW("Boot", "The portal watchdog has rebooted this board since the link last came up.");
    }
  }

  configManager.begin();
  hardwareManager = std::make_unique<HardwareManager>(configManager.getConfig<espConfig::actions_config_t>());
  lockManager = std::make_unique<LockManager>(configManager.getConfig<espConfig::misc_config_t>(), configManager.getConfig<espConfig::actions_config_t>());
  mqttManager = std::make_unique<MqttManager>(configManager);
  homekitLock = std::make_unique<HomeKitLock>(lambda, *lockManager, configManager, readerDataManager);
  espConfig::misc_config_t miscConfig = configManager.getConfig<espConfig::misc_config_t>();
  static const char* TAG = "Main";
  if(miscConfig.nfcPinsPreset != PIN_UNSET){
    ESP_LOGI(TAG, "NFC GPIO pins preset: %s", nfcGpioPinsPresets[miscConfig.nfcPinsPreset].name.c_str());
    ESP_LOGI(TAG, "NFC preset pins: %d, %d, %d, %d", nfcGpioPinsPresets[miscConfig.nfcPinsPreset].gpioPins[0], nfcGpioPinsPresets[miscConfig.nfcPinsPreset].gpioPins[1], nfcGpioPinsPresets[miscConfig.nfcPinsPreset].gpioPins[2], nfcGpioPinsPresets[miscConfig.nfcPinsPreset].gpioPins[3]);
  } else {
    ESP_LOGI(TAG, "NFC GPIO pins preset: Custom");
    ESP_LOGI(TAG, "NFC Custom GPIO pins: %d, %d, %d, %d", miscConfig.nfcGpioPins[0], miscConfig.nfcGpioPins[1], miscConfig.nfcGpioPins[2], miscConfig.nfcGpioPins[3]);
  }
  // Resolve the pins once. NfcManager is handed the preset array when one is
  // selected, so logging miscConfig.nfcGpioPins here would report SDA/SCL that
  // the reader is not actually using.
  const std::array<uint8_t, 4> &activeNfcPins =
      miscConfig.nfcPinsPreset == PIN_UNSET ? miscConfig.nfcGpioPins
                                            : nfcGpioPinsPresets[miscConfig.nfcPinsPreset].gpioPins;
  const char *readerName = miscConfig.nfcReaderType == 0   ? "PN532 (SPI)"
                           : miscConfig.nfcReaderType == 1 ? "PN7160"
                           : miscConfig.nfcReaderType == 2 ? "ST25R3916 (I2C)"
                                                           : "UNKNOWN";
  ESP_LOGI(TAG, "NFC reader type: %s (%u)", readerName, miscConfig.nfcReaderType);
  if (miscConfig.nfcReaderType == 1) {
    ESP_LOGI(TAG, "NFC IRQ pin: %d, VEN pin: %d", miscConfig.nfcIrqPin, miscConfig.nfcVenPin);
  } else if (miscConfig.nfcReaderType == 2) {
    ESP_LOGI(TAG, "NFC I2C pins: SDA=%d, SCL=%d", activeNfcPins[0], activeNfcPins[1]);
  }
  readerDataManager.begin();

  nfcManager = std::make_unique<NfcManager>(readerDataManager,
                              activeNfcPins,
                              miscConfig.nfcReaderType,
                              miscConfig.nfcIrqPin,
                              miscConfig.nfcVenPin,
                              miscConfig.hkAuthPrecomputeEnabled,
                              miscConfig.nfcFastPollingEnabled);
  nfcManager->begin();

  webServerManager.setNfcManager(nfcManager.get());
  webServerManager.setMqttManager(mqttManager.get());
  hardwareManager->begin();
  homekitLock->begin();
  lockManager->begin();
  pollHS = true;

  // Watchdog inputs. Only the transitions of the uplink are tracked: downtime is
  // measured from the last address we were handed, never by counting disconnect
  // events, because HomeSpan retries with its own backoff and each attempt drops
  // the station. Reason codes are logged because they separate "router gone"
  // from "the stored passphrase no longer matches".
  WiFi.onEvent([](arduino_event_id_t event, arduino_event_info_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
      s_staUp = true;
      s_staDownSince = 0;
    } else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
      if (s_staUp.exchange(false)) {
        s_staDownSince = now_ms();
        // HomeSpan tears the station down itself when it hands us the portal, so
        // a drop after that point is our own doing and not worth reporting.
        if (!s_portalUp)
          ESP_LOGW("Main", "WiFi link dropped (reason %d).",
                   static_cast<int>(info.wifi_sta_disconnected.reason));
      }
    }
  });
  // A board that never got an address this boot is already down as of now.
  if (!miscConfig.ethernetEnabled && !WiFi.isConnected())
    s_staDownSince = now_ms();
}
/**
 * @brief Run the main application loop: service HomeSpan events and yield to the RTOS.
*
 * Polls HomeSpan to process HomeKit and internal events, then delays 50 ms to allow other
 * FreeRTOS tasks to run.
 */

void loop() {
  if (s_portalRequested.exchange(false))
    start_access_point_portal();
  if(pollHS) {
    homeSpan.poll();
    link_up_housekeeping();
    wifi_loss_watchdog_tick();
  } else {
    portal_watchdog_tick();
  }
  vTaskDelay(pdMS_TO_TICKS(50));
}
