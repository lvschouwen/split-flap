#pragma once
// WifiCanaryPolicy — pure logic behind the Wi-Fi stall detector and the
// uplink keepalive (#682, #687; the 67.5 s held-and-released RX stall):
// RX-gap detection on last-frame timestamps, the AP-clock (TSF) phase of an
// event, a ring of the last events, the log throttle, and the keepalive
// interval a runtime switch may set. Glue and output live in WifiCanary.cpp.
#include <stdint.h>

// A gap is RX silence longer than this. The canary's own 200 ms gateway ping
// keepalive keeps a healthy link well under it.
constexpr int64_t WIFI_CANARY_GAP_US = 400000;
// The fold for the TSF phase: 66 000 TU (1 TU = 1024 us), the 802.11 unit
// closest to the measured 67.565 s period.
constexpr int64_t WIFI_CANARY_FOLD_US = 66000LL * 1024LL;
// At most one event line per this many us; the rest are counted.
constexpr int64_t WIFI_CANARY_LOG_MIN_US = 1000000;

struct RxGap {
  int64_t startUs;  // last frame before the silence
  int64_t lenUs;    // until the first frame after it
};

// Fed with (now, last RX time) on every check. Reports a gap once, when
// traffic resumes, so the length is the real one.
struct RxGapTracker {
  bool inGap = false;
  int64_t gapStartUs = 0;

  bool step(int64_t nowUs, int64_t lastRxUs, RxGap& out) {
    if (lastRxUs <= 0) return false;  // nothing received yet
    if (inGap) {
      if (lastRxUs == gapStartUs) return false;  // still silent
      inGap = false;
      out = RxGap{gapStartUs, lastRxUs - gapStartUs};
      // A frame that arrived early in this check and a fresh silence since
      // then: the next step opens the new gap.
      return true;
    }
    if (nowUs - lastRxUs > WIFI_CANARY_GAP_US) {
      inGap = true;
      gapStartUs = lastRxUs;
    }
    return false;
  }
};

// The AP's TSF at `eventUs`, given a TSF read at `nowUs` (0 = unknown).
inline int64_t wifiCanaryTsfAt(int64_t tsfNowUs, int64_t nowUs, int64_t eventUs) {
  if (tsfNowUs <= 0) return 0;
  return tsfNowUs - (nowUs - eventUs);
}

// Phase of a TSF on the fold, in ms (0 .. fold).
inline uint32_t wifiCanaryPhaseMs(int64_t tsfUs) {
  if (tsfUs <= 0) return 0;
  return (uint32_t)((tsfUs % WIFI_CANARY_FOLD_US) / 1000);
}

struct LogThrottle {
  int64_t lastUs = -WIFI_CANARY_LOG_MIN_US;
  uint32_t suppressed = 0;

  // True: log now (and report `suppressed` with the line, then it resets).
  bool allow(int64_t nowUs) {
    if (nowUs - lastUs < WIFI_CANARY_LOG_MIN_US) {
      suppressed++;
      return false;
    }
    lastUs = nowUs;
    return true;
  }
};

// Uplink keepalive: a steady outgoing stream from the leader (an ICMP echo to
// the gateway) removed the stall for 47 min at 200 ms (#687). The interval is
// RAM-only and set at runtime; 0 is off. Anything else is clamped by refusal:
// a value outside the range is no setting.
constexpr uint32_t WIFI_KEEPALIVE_DEFAULT_MS = 200;
constexpr uint32_t WIFI_KEEPALIVE_MIN_MS = 50;
constexpr uint32_t WIFI_KEEPALIVE_MAX_MS = 10000;

inline bool wifiKeepaliveValid(int64_t ms) {
  return ms == 0 || (ms >= (int64_t)WIFI_KEEPALIVE_MIN_MS && ms <= (int64_t)WIFI_KEEPALIVE_MAX_MS);
}

// One finished RX gap, as the board JSON shows it.
struct GapEvent {
  uint32_t upMs;     // when the silence began, ms since boot
  uint32_t lenMs;    // how long it lasted
  uint32_t phaseMs;  // AP TSF phase on the fold (0 = TSF unknown)
  int8_t rssi;       // dBm at the time it was reported (0 = unknown)
};

constexpr uint8_t WIFI_CANARY_RING = 8;

// The last WIFI_CANARY_RING events, newest overwriting oldest, plus a
// saturating total. Memory only.
struct GapRing {
  GapEvent ev[WIFI_CANARY_RING] = {};
  uint32_t total = 0;

  void push(const GapEvent& e) {
    ev[total % WIFI_CANARY_RING] = e;
    if (total != UINT32_MAX) total++;
  }
  uint8_t count() const { return total < WIFI_CANARY_RING ? (uint8_t)total : WIFI_CANARY_RING; }
  // 0 = newest.
  const GapEvent& recent(uint8_t i) const {
    return ev[(total - 1 - i) % WIFI_CANARY_RING];
  }
};

// The RX stamp the input hook keeps: the low 32 bits of the microsecond clock
// (a 64-bit atomic is not lock-free on the S3, and the hook runs per frame).
// 0 = no frame yet, so a real stamp of 0 is stored as 1. The 64-bit time of
// the frame comes back from the stamp's age, valid while that is under
// 2^31 us (35 min); a gap is tracked from 400 ms.
inline uint32_t wifiCanaryStamp(int64_t nowUs) {
  const uint32_t s = (uint32_t)nowUs;
  return s == 0 ? 1u : s;
}
inline int64_t wifiCanaryStampTime(uint32_t stamp, int64_t nowUs) {
  if (stamp == 0) return 0;
  return nowUs - (int64_t)(uint32_t)((uint32_t)nowUs - stamp);
}

// The detector means something only while the keepalive keeps the link busy:
// an idle link is silent for longer than the gap threshold by itself. With
// the keepalive off the tracker is held at its start, so no gap is opened or
// reported, and the first frame after the session starts begins afresh.
struct GatedGapTracker {
  RxGapTracker inner;
  bool step(bool keepaliveRunning, int64_t nowUs, int64_t lastRxUs, RxGap& out) {
    if (!keepaliveRunning) {
      inner = RxGapTracker{};
      return false;
    }
    return inner.step(nowUs, lastRxUs, out);
  }
};
