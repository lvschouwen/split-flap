// WifiCanary — glue for the RX-gap detector and the uplink keepalive (#682,
// #687); contract in WifiCanary.h, logic in WifiCanaryPolicy.h.
//
// RX hook: the STA netif's `input` is wrapped once the STA has an IP. The
// wrapper runs on the Wi-Fi RX path, so it only stores a timestamp and a
// count in atomics before calling the original. The tick re-wraps if lwIP
// ever puts its own input back.
// Keepalive: one esp_ping session to the gateway on its own task (3 KB
// stack, no callbacks). A session is stopped while the link is down and
// started again, against the current gateway and interval, once it is back.
#include "WifiCanary.h"

#include <WiFi.h>
#include <atomic>
#include <esp_netif.h>
#include <esp_netif_net_stack.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <lwip/netif.h>
#include <ping/ping_sock.h>

#include "HelpersSerialHandling.h"
#include "WifiCanaryPolicy.h"

namespace {

constexpr int64_t TICK_US = 50000;
constexpr uint32_t PING_WAIT_MS = 500;

std::atomic<uint32_t> lastRxStamp{0};  // low 32 bits of us: lock-free on the S3
std::atomic<uint32_t> rxFrames{0};
std::atomic<netif_input_fn> originalInput{nullptr};
struct netif* hookedNetif = nullptr;

std::atomic<uint32_t> wantedKeepaliveMs{WIFI_KEEPALIVE_DEFAULT_MS};
esp_ping_handle_t pingHandle = nullptr;
uint32_t pingTarget = 0;
uint32_t pingIntervalMs = 0;

std::atomic<uint32_t> pingOk{0};
std::atomic<uint32_t> pingLost{0};

GatedGapTracker gapTracker;
LogThrottle throttle;
// The ring and the total are written by netTask and copied by the web task:
// both under this lock, a few dozen bytes.
portMUX_TYPE ringMux = portMUX_INITIALIZER_UNLOCKED;
GapRing ring;
int64_t lastTickUs = 0;

err_t canaryInput(struct pbuf* p, struct netif* inp) {
  lastRxStamp.store(wifiCanaryStamp(esp_timer_get_time()), std::memory_order_relaxed);
  rxFrames.fetch_add(1, std::memory_order_relaxed);
  return originalInput.load(std::memory_order_acquire)(p, inp);
}

void hookTick() {
  esp_netif_t* sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (sta == nullptr) return;
  auto* n = static_cast<struct netif*>(esp_netif_get_netif_impl(sta));
  if (n == nullptr || n->input == nullptr || n->input == canaryInput) return;
  // Published before the swap (release): the wrapper calls it.
  originalInput.store(n->input, std::memory_order_release);
  n->input = canaryInput;
  hookedNetif = n;
  SerialPrintln(F("wifi: rx hook on the station netif"));
}

void onPingReply(esp_ping_handle_t, void*) { pingOk.fetch_add(1, std::memory_order_relaxed); }
void onPingTimeout(esp_ping_handle_t, void*) { pingLost.fetch_add(1, std::memory_order_relaxed); }

void pingStop() {
  if (pingHandle == nullptr) return;
  esp_ping_stop(pingHandle);
  esp_ping_delete_session(pingHandle);
  pingHandle = nullptr;
  pingTarget = 0;
  pingIntervalMs = 0;
}

void pingStart(uint32_t gw, uint32_t intervalMs) {
  esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
  cfg.count = ESP_PING_COUNT_INFINITE;
  cfg.interval_ms = intervalMs;
  // Never longer than the interval: a gateway that ignores ICMP must not slow the cadence.
  cfg.timeout_ms = intervalMs < PING_WAIT_MS ? intervalMs : PING_WAIT_MS;
  cfg.data_size = 16;
  cfg.task_stack_size = 3072;
  cfg.task_prio = 1;
  cfg.target_addr.type = IPADDR_TYPE_V4;
  cfg.target_addr.u_addr.ip4.addr = gw;
  esp_ping_callbacks_t cbs = {};
  cbs.on_ping_success = onPingReply;
  cbs.on_ping_timeout = onPingTimeout;
  if (esp_ping_new_session(&cfg, &cbs, &pingHandle) != ESP_OK) {
    pingHandle = nullptr;
    return;
  }
  pingTarget = gw;
  pingIntervalMs = intervalMs;
  esp_ping_start(pingHandle);
  SerialPrintf("wifi: uplink keepalive every %u ms\n", (unsigned)intervalMs);
}

// Brings the session to what the link, gateway and interval ask for now.
void keepaliveTick(bool linkUp) {
  const uint32_t want = wantedKeepaliveMs.load(std::memory_order_relaxed);
  const uint32_t gw = linkUp ? (uint32_t)WiFi.gatewayIP() : 0;
  if (want == 0 || gw == 0) {
    if (pingHandle != nullptr) {
      pingStop();
      if (want == 0) SerialPrintln(F("wifi: uplink keepalive off"));
    }
    return;
  }
  if (pingHandle != nullptr && pingTarget == gw && pingIntervalMs == want) return;
  pingStop();
  pingStart(gw, want);
}

void reportGap(const RxGap& gap, int64_t tsfNow, int64_t nowUs) {
  wifi_ap_record_t ap = {};
  const bool apOk = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
  const int64_t tsf = wifiCanaryTsfAt(tsfNow, nowUs, gap.startUs);
  GapEvent e{(uint32_t)(gap.startUs / 1000), (uint32_t)(gap.lenUs / 1000),
             wifiCanaryPhaseMs(tsf), (int8_t)(apOk ? ap.rssi : 0)};
  portENTER_CRITICAL(&ringMux);
  ring.push(e);
  portEXIT_CRITICAL(&ringMux);
  if (!throttle.allow(nowUs)) return;
  SerialPrintf("wifi: rx gap %lu ms at up %lu ms phase %lu ms rssi %d (+%lu not logged)\n",
               (unsigned long)e.lenMs, (unsigned long)e.upMs, (unsigned long)e.phaseMs, e.rssi,
               (unsigned long)throttle.suppressed);
  throttle.suppressed = 0;
}

}  // namespace

bool wifiCanarySetKeepaliveMs(uint32_t ms) {
  if (!wifiKeepaliveValid((int64_t)ms)) return false;
  wantedKeepaliveMs.store(ms, std::memory_order_relaxed);
  return true;
}

uint32_t wifiCanaryKeepaliveMs() { return wantedKeepaliveMs.load(std::memory_order_relaxed); }

void wifiCanaryTick() {
  const int64_t now = esp_timer_get_time();
  if (now - lastTickUs < TICK_US) return;
  lastTickUs = now;
  const bool up = WiFi.isConnected();
  keepaliveTick(up);
  if (!up) {
    // An outage is no RX gap: start over from the first frame after it.
    gapTracker = GatedGapTracker{};
    lastRxStamp.store(0, std::memory_order_relaxed);
    return;
  }
  hookTick();
  // Only meaningful while the keepalive keeps the link busy (see the policy).
  const bool detecting = pingHandle != nullptr;
  if (!detecting) lastRxStamp.store(0, std::memory_order_relaxed);
  RxGap gap{};
  if (hookedNetif != nullptr &&
      gapTracker.step(detecting, now,
                      wifiCanaryStampTime(lastRxStamp.load(std::memory_order_relaxed), now),
                      gap)) {
    reportGap(gap, esp_wifi_get_tsf_time(WIFI_IF_STA), now);
  }
}

String wifiCanaryJson() {
  GapRing snap;
  portENTER_CRITICAL(&ringMux);
  snap = ring;
  portEXIT_CRITICAL(&ringMux);
  // pingHandle is netTask's; a bool read of it is a stale-at-worst flag.
  const bool on = pingHandle != nullptr;
  String out;
  out.reserve(700);
  char buf[200];
  snprintf(buf, sizeof(buf),
           "{\"hooked\":%s,\"keepaliveMs\":%lu,\"keepaliveOn\":%s,\"valid\":%s,"
           "\"pingOk\":%lu,\"pingLost\":%lu,\"rxFrames\":%lu,\"gaps\":%lu,\"recent\":[",
           hookedNetif ? "true" : "false", (unsigned long)wifiCanaryKeepaliveMs(),
           on ? "true" : "false", on ? "true" : "false",
           (unsigned long)pingOk.load(std::memory_order_relaxed),
           (unsigned long)pingLost.load(std::memory_order_relaxed),
           (unsigned long)rxFrames.load(std::memory_order_relaxed), (unsigned long)snap.total);
  out += buf;
  for (uint8_t i = 0; i < snap.count(); i++) {
    const GapEvent& e = snap.recent(i);
    snprintf(buf, sizeof(buf), "%s{\"upMs\":%lu,\"lenMs\":%lu,\"phaseMs\":%lu,\"rssi\":%d}",
             i ? "," : "", (unsigned long)e.upMs, (unsigned long)e.lenMs,
             (unsigned long)e.phaseMs, e.rssi);
    out += buf;
  }
  out += "]}";
  return out;
}
