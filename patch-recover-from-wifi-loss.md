# Porting the Wi-Fi-loss self-recovery to a HomeKey-ESP32 derivative

What this adds: a board that loses its uplink brings up its own access point and captive
portal after a grace period, and hands that portal back — by rebooting itself — when
nobody is using it, so the stored credentials get retried without anyone reaching the
hardware. Written for a board mounted in a sealed enclosure.

Provenance in this repository:

| commit | what |
|---|---|
| `b5711da` | the recovery feature itself (12 files, +481/-44) |
| `1bf83a5` | captive-portal discoverability fixes; without them the portal comes up but phones will not find it |

Both are needed. `b5711da` alone gets you a portal that exists and a DHCP lease that no
phone can use.

Target shape assumed below: upstream `v0.9`. Everything referenced by name existed there
(`lambda(int)` in `main/main.cpp`, `start_captive_portal()`, `pollHS`, `WebServerManager`,
`ConfigManager`'s msgpack field table, `components/dns_server`). If the derivative has
diverged, map by role rather than by name.

---

## 1. Behaviour contract

Defaults (`main/include/defaults.h`):

| macro | default | meaning |
|---|---|---|
| `AP_ON_WIFI_LOSS_ENABLED` | `true` | feature master switch |
| `AP_ON_WIFI_LOSS_GRACE_S` | `120` | continuous STA downtime before the portal appears; `0` disables |
| `AP_PORTAL_TIMEOUT_S` | `120` | portal **idle** time before rebooting to retry credentials; `0` holds the portal open forever |

Cycle:

1. STA has had no address for `GRACE` seconds → AP + captive portal + web UI come up,
   HomeKit goes offline, MQTT stops.
2. Portal stays up while there is HTTP activity. The idle window doubles while a client is
   associated with the AP, so someone typing a new passphrase is not cut off.
3. Idle for `PORTAL_TIMEOUT` (x2 if associated) → `esp_restart()` → the board retries the
   stored credentials from a clean boot.
4. Steps 1-3 repeat until the link returns. When it returns, the "the watchdog rebooted
   me" NVS marker is cleared once.

Why the timeouts are short: HomeKit is offline for the whole portal window. 120 s of
grace also happens to cover HomeSpan's own reconnect backoff (roughly five attempts at its
8 s/30 s), so a router reboot that clears quickly never puts a lock into portal mode.

---

## 2. Rules that must not be "improved" away

These each cost a debugging session; carry them over verbatim.

1. **Gate on downtime, never on a count of disconnect events.** HomeSpan retries on its own
   backoff and every attempt drops the station; a counter not reset by a successful
   connection eventually trips on unrelated blips. Measure from the last `ARDUINO_EVENT_WIFI_STA_GOT_IP`.
2. **Portal entry must run on `loop()`'s stack.** HomeSpan calls its AP-started callback
   from its poll task, from the 4 kB `hs_cmd` task that `/start_config_ap` spawns, or from
   `setup()`. The entry tears down the web server and starts an AP; on `hs_cmd`'s 4 kB stack
   it overflowed. Entry therefore only sets `s_portalRequested`; `loop()` does the work.
3. **Never park.** Upstream `v0.9` ended AP entry with `while(true) { vTaskDelay(...); }`.
   That blocks whichever context entered — HomeSpan's poll task holding its poll mutex, an
   HTTPD worker, or the system event loop — and none of them recover without a reset.
   Entry returns; the ticks in `loop()` decide when to leave.
4. **Announce the portal before tearing anything down.** HomeSpan stops the station on the
   way in; that deliberate drop must not read as an uplink failure or retrigger the entry.
5. **A reboot is the only exit.** HomeSpan exposes no way to rejoin its connection state
   machine once the portal has been entered, and a reset re-reads NVS cleanly.
6. **Never reboot while**: a save task is in flight, the lock output is actuating (the
   automatic revert is lost with the timer), or there are no stored credentials to retry
   (then the portal is held open instead of cycling forever).
7. **Skip the feature on Ethernet installs** — the uplink there is not Wi-Fi.
8. **Field-visible diagnostics must be `ESP_LOGW` or above.** This firmware sets the global
   log level from NVS at boot and the loggable sink filters below warning, so `ESP_LOGI` on
   the `Main` tag never reaches the serial log at the default level.

---

## 3. Patch order

Apply in this order; each step compiles on its own.

### 3.1 `main/include/defaults.h` — three macros

```c
// WiFi-loss recovery. The board is normally mounted in a sealed enclosure, so
// both falling into the captive-portal state and climbing back out of it have to
// happen without anyone reaching the hardware.
#define AP_ON_WIFI_LOSS_ENABLED true // Start the AP portal when the STA link stays down
// Downtime may run this long before the access point appears. It doubles as the
// budget for HomeSpan's own reconnection retries (about five attempts at its
// 8s/30s backoff), so a router reboot that clears quickly never puts the lock into
// portal mode, where HomeKit is offline.
#define AP_ON_WIFI_LOSS_GRACE_S 120
// How long the portal may sit with no HTTP activity before the board reboots and
// retries the stored credentials. This is an idle timer, not a deadline: it re-arms
// on every request, and it doubles while a client is associated with the access
// point - so 120 leaves four quiet minutes to type a changed passphrase into the
// form. It is also how long HomeKit stays down while the portal is up, so keeping
// it to a few minutes is deliberate.
#define AP_PORTAL_TIMEOUT_S 120
```

### 3.2 `main/include/config.hpp` — three `misc_config_t` fields

```c
bool apOnWifiLossEnabled = AP_ON_WIFI_LOSS_ENABLED;
uint16_t apOnWifiLossGraceSeconds = AP_ON_WIFI_LOSS_GRACE_S;
uint16_t apPortalTimeoutSeconds = AP_PORTAL_TIMEOUT_S;
```

### 3.3 `main/ConfigManager.cpp` — register them, and bump the field count

Add to the `misc` table (order within the table does not matter; the blob is keyed by name):

```c
F("misc", misc_config_t, apOnWifiLossEnabled, Bool),
F("misc", misc_config_t, apOnWifiLossGraceSeconds, U16),
F("misc", misc_config_t, apPortalTimeoutSeconds, U16),
```

Then in `main/include/ConfigManager.hpp` update the guard, and the comment above the
section (`misc (39)` → `misc (42)`):

```c
static constexpr size_t kFieldCount = 100;   // was 97
```

Compatibility: the blob is msgpack keyed by field name, so an existing board keeps its
settings and credentials through the upgrade; the three new fields simply take their
compiled defaults on first boot. Verify by reading a board's config before and after (see
§6) — do not assume it.

### 3.4 `main/LockManager.{hpp,cpp}` — actuation guard

```cpp
/**
 * @brief Reports whether a lock output transition is still in progress.
 *
 * True while the momentary-state timer is armed, i.e. while an unlock is
 * pending its automatic revert. Callers that intend to reboot must not do
 * so in this window: the revert would be lost with the timer.
 */
bool isActuating() const;
```

```cpp
bool LockManager::isActuating() const {
    return momentaryStateTimer && esp_timer_is_active(momentaryStateTimer);
}
```

### 3.5 `main/WebServerManager.{hpp,cpp}` — web activity, save guard, clean teardown

Three additions:

```cpp
[[nodiscard]] uint32_t requestIdleMs() const;   // ms since the last HTTP request served
[[nodiscard]] bool saveInProgress() const;      // any save task still running
```

```cpp
WebServerManager *WebServerManager::getInstance(httpd_req_t *req) {
  auto *instance = static_cast<WebServerManager *>(req->user_ctx);
  // Every request handler reaches its instance through here, so this is the one
  // place that can record "a human is using the web UI" without each handler
  // having to remember to do it.
  if (instance) {
    instance->m_lastRequestMs.store(static_cast<uint32_t>(esp_timer_get_time() / 1000),
                                    std::memory_order_relaxed);
  }
  return instance;
}

uint32_t WebServerManager::requestIdleMs() const {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000) -
         m_lastRequestMs.load(std::memory_order_relaxed);
}

bool WebServerManager::saveInProgress() const {
  return m_saveInFlight.load(std::memory_order_relaxed) > 0;
}
```

Both are `std::atomic` members, `m_lastRequestMs{0}` and `m_saveInFlight{0}`. A stamp of `0`
means "no request since boot", which reads as maximal idle — harmless, because
`portal_watchdog_tick()` checks portal uptime before it ever consults `requestIdleMs()`.
`m_saveInFlight` is incremented where a save task is created and decremented when that task
finishes (normal save, captive-portal save, Ethernet save), so it is a counter, not a flag:
overlapping saves must not clear each other's guard.

`WebServerManager::end()` must actually work, because portal entry calls it. Upstream's had
three bugs that make a second `begin()` unsafe, and portal entry is exactly the case that
stops and starts the server in one boot:

- `ws_send_task` notified itself instead of the waiting caller, so `end()` always timed out
  and force-deleted a task that had already deleted itself (panic in `uxListRemove`);
- the drain loop could consume and discard the shutdown sentinel;
- the status timer kept enqueueing into the queue `end()` had just deleted.

Fixed shape: stop the status timer before deleting the queue, push the sentinel with a
bounded `xQueueSend`, then wait up to ~3 s for `m_wsExited`, and have `ws_send_task` delete
itself and set `m_wsExited` when it sees the sentinel (`fd == -1`) or `m_wsStopping`.

### 3.6 `main/main.cpp` — the feature

State, near the top:

```cpp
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
```

Are there credentials to retry? HomeSpan keeps them in the `WIFIDATA` blob of the `WIFI`
NVS namespace, SSID first:

```cpp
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
```

One-shot marker so a watchdog reboot is identifiable after the fact (`esp_restart()` is
otherwise indistinguishable from a web-UI or OTA reboot). `SAVED_DATA` / `APREBOOT`, set
before the reboot, erased once the link returns; only ever written once per outage:

```cpp
static bool portal_watchdog_flagged();
static void portal_watchdog_flag_set();
static void portal_watchdog_flag_clear();
```

Entry point — **this replaces the body of upstream's `lambda(status == 0)` and drops its
`while(true)` park**:

```cpp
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
  WiFi.softAP(macStr.c_str(), misc.accessPointPassword.c_str(), 11, false, 2, false,
              WIFI_AUTH_WPA2_WPA3_PSK, WIFI_CIPHER_TYPE_AES_CMAC128);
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
```

and the callback that used to do all of that inline becomes a request:

```cpp
std::function<void(int)> lambda = [](int status) {
  if (status == 1) {
    /* unchanged: mqttManager->begin(...); webServerManager.begin(); */
  } else if (status == 0) {
    s_portalRequested.store(true);
  }
};
```

Leaving the portal:

```cpp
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
```

Entering it:

```cpp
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

static void link_up_housekeeping() {
  static bool checked = false;
  if (s_staUp.load() && !checked) {
    checked = true;
    // Only worth an NVS write when the marker is actually on record.
    if (portal_watchdog_flagged())
      portal_watchdog_flag_clear();
  }
}
```

Inputs, registered in `setup()` before HomeSpan starts:

```cpp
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
```

The loop, which is where the state machine actually lives:

```cpp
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
```

And at boot, so the log names the reason for a self-inflicted restart:

```cpp
    if (portal_watchdog_flagged()) {
      ESP_LOGW("Boot", "The portal watchdog has rebooted this board since the link last came up.");
    }
```

### 3.7 UI — `data/src/lib/types/api.ts`, `data/src/lib/components/AppMisc.svelte`

Three numeric/boolean fields on the misc type, and a "WiFi Loss Recovery" block on the Misc
settings page with a toggle and two number inputs (seconds). The page posts a *diff* of
baseline vs current, so nothing else is needed on the server side — `updateFromJson` writes
only the keys that changed.

### 3.8 Docs

`docs/content/setup.md`: mention that the device hosts an access point on its own when the
uplink stays down, and that the pop-up depends on the phone's connectivity probe (see §5).

---

## 4. `dns_server` and lease fixes (`1bf83a5`) — not optional

The recovery cycle is worthless if a phone cannot reach the portal once it is up. On `v0.9`
four defects each sufficed to hide it; all four are on the code the feature depends on.

**The lease must name the access point as the resolver.** Two parts, and both are needed:
the option flag *and* the address. Setting the flag alone hands out an empty resolver list.

```cpp
    // esp_netif keeps the pointer, not the string: the option dangles if the buffer
    // dies here, and the lease then advertises whatever the stack held.
    static char captiveportal_uri[32];

    uint8_t offerDns = 1;
    esp_netif_dhcps_option(netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
                           &offerDns, sizeof(offerDns));

    // That option only enables the DNS field in the lease. The address it carries
    // comes from the interface's DNS info and defaults to nothing.
    esp_netif_dns_info_t apAsDns{};
    apAsDns.ip.type = ESP_IPADDR_TYPE_V4;
    apAsDns.ip.u_addr.ip4 = ip_info.ip;
    esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &apAsDns);
```

Read the result back and log it (`Access point was offering a DNS server: 0`, `DNS address
handed out by the access point: 192.168.4.1`, `Access point now offers itself ... : 1`) —
those three lines are what make this debuggable from a serial log instead of from a phone.

Option 114 remains an Android affordance: iOS wants it but only honours an `https` RFC 8908
endpoint with a publicly valid certificate, which an IP-only access point can never have.

**The responder must emit well-formed replies** (`components/dns_server/dns_server.c`):

- one answer per question was claimed up front, so every `AAAA` query claimed an A record
  that was not there; answer/authority/additional counts must report what was written;
- answers were written immediately after the request, i.e. after an EDNS0 `OPT` record left
  over from the query, so a client parsed the OPT record as the answer;
- write answers after the question section, bounds-check everything, reject a request
  shorter than a header;
- `bind()` failure used to fall through to `recvfrom()` on an unbound socket, which broke
  the task's outer loop and left the device with **no redirect for the rest of the boot**
  while the log still claimed the server had started — retry instead, and do not start the
  responder twice per boot (`start_captive_portal()` is now idempotent via a `dns_server == NULL` guard);
- task stack `4096` → `6144`: with an iPhone at the portal the task measured close to 4.3 kB
  deep, so 4 kB had no margin at all, and growing the receive buffer for EDNS0 queries
  overflowed it after the first reply.

**Redirect with an absolute `Location:`** — `http://<ap-ip>/captive-portal`, not
`/captive-portal`. Browsers tolerate the relative form; the OS helpers that decide whether
to surface a portal are pickier.

---

## 5. Verification recipe

Read §2 before trusting a passing run: most failure modes here look like success.

```sh
# build with the toolchain the repo pins, then flash
scripts/build.sh
scripts/build.sh flash -p /dev/ttyUSB0

# while it is up, on the serial console at the default log level (warning), expect:
#   WiFi link dropped (reason 8).
#   Uplink down for 120 s - starting the captive portal.
#   Access point was offering a DNS server: 0
#   DNS address handed out by the access point: 192.168.4.1
#   Access point now offers itself (192.168.4.1) as the DNS server: 1
#   Captive portal started as HK_XXXXXX; rebooting back to credential retries after 120 s idle.
#   Portal up for 120 s with no web activity (idle 120 s) - rebooting to retry stored credentials.
#   [after the reboot] Boot: The portal watchdog has rebooted this board since the link last came up.
```

Trigger the path deterministically instead of waiting for a broken network:
`curl http://<board>/start_config_ap`, then leave it alone for `PORTAL_TIMEOUT` seconds and
watch for the reboot line. Put it back with `apPortalTimeoutSeconds=0` only while you
intend to sit on the portal.

Phone side, in this order:

1. Join the AP. In Wi-Fi settings, `ⓘ → Configure DNS`: the automatic list must contain the
   access point address. Empty list ⇒ the lease fix did not land.
2. The pop-up: it appears on a **fresh association**. iOS caches its verdict per SSID, so
   *Forget This Network* (or toggling cellular data off) is part of the test, not a
   workaround for a bug. A phone that resolved the probe over cellular will report a healthy
   network and never show the portal.
3. With cellular off, `http://captive.apple.com/hotspot-detect.html` in Safari must land on
   the portal page.

Config compatibility, before and after the upgrade:

```sh
curl "http://<board>/config?type=misc"      # the three new keys appear; existing settings survive
curl -H 'Expect:' -X POST --data-binary @<build>/HomeKey-ESP32.bin http://<board>/ota/firmware
```

The `-H 'Expect:'` is required for any `curl` OTA: `esp_http_server` never answers
`Expect: 100-continue` and the upload dies with `Received HTTP/0.9 when not allowed`.

---

## 6. Pitfalls observed while porting

| pitfall | consequence / rule |
|---|---|
| Portal entry on `hs_cmd`'s 4 kB task | `A stack overflow in task hs_cmd` mid-teardown; entry belongs on `loop()` |
| Leaving upstream's `while(true)` park | whichever context entered is blocked forever; nothing recovers without a reset |
| Rebooting the portal while a save task runs | config written but not applied; defer via `saveInProgress()` |
| Rebooting while the lock output is actuating | the pending automatic revert is lost with the timer |
| Short portal timeout on a board with a captive user | the user is cut off mid-form; the window re-arms on requests and doubles while associated |
| `ESP_LOGI` for feature diagnostics | invisible at the default log level; use `ESP_LOGW` |
| Trusting "the sheet appeared" | iOS caches per-SSID verdicts; retest after Forget This Network, and confirm the DNS entry in the lease |
| Whitelisting `captive.apple.com` on the network | if the probe reaches the real server, the device reports a healthy network and no portal, ever |
| OTA of the LittleFS/filesystem image on a sealed board | that path erases the whole UI partition before writing, with no rollback; firmware-only uploads are safe, filesystem uploads are not |
| `esp_app_desc` version from `git describe` | resolved at configure time; an incremental build can report the version of whenever `build/` was configured — reconfigure before trusting a version string from a device |

---

## 7. Acceptance checklist

- [ ] Killing the SSID for longer than `GRACE` brings up `HK_XXXXXX` + portal; log says why.
- [ ] Killing it for shorter than `GRACE` does **not** (HomeSpan recovered on its own).
- [ ] Ethernet-configured board never enters the portal path.
- [ ] Idle portal reboots at `PORTAL_TIMEOUT`; log line quotes the configured number.
- [ ] HTTP request during the window defers the reboot; associated client doubles it.
- [ ] No stored credentials ⇒ portal is held open, logged once, no reboot loop.
- [ ] Reboot deferred while the lock output actuating, with a log line.
- [ ] Marker appears at boot after a watchdog reboot, and is gone once the link returns.
- [ ] Second portal entry in one boot does not tear down a live portal; responder is not started twice.
- [ ] iPhone: lease lists the AP as DNS; portal reachable from `captive.apple.com` with cellular off.
- [ ] Old config blob (pre-feature field count) survives the upgrade untouched.
- [ ] `loop()` never blocks; HomeSpan poll keeps running outside portal mode.
