#pragma once
// WifiCanary — the leader's answer to the 67.5 s held-and-released RX stall
// (#682, #687): an RX-gap detector on the STA netif (memory only: a counter
// and a ring of the last 8 gaps with the AP's TSF phase and RSSI) and an
// uplink keepalive, a steady ICMP echo to the gateway whose interval is a
// RAM-only runtime setting (0 = off). Logic is pure in WifiCanaryPolicy.h.
#include <Arduino.h>

// netTask, every pass (self-throttled to 50 ms): hooks the STA netif input,
// keeps the keepalive session in step with the link, gateway and interval,
// and reports finished gaps.
void wifiCanaryTick();

// The keepalive interval in ms, 0 = off. Set from the API task, applied by
// the next tick; not persisted (a reboot returns to the default). False when
// the value is no setting (see wifiKeepaliveValid).
bool wifiCanarySetKeepaliveMs(uint32_t ms);
uint32_t wifiCanaryKeepaliveMs();

// Board JSON "wifiCanary": counters, keepalive state and the gap ring.
String wifiCanaryJson();
