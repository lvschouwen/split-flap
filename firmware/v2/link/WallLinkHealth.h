#pragma once
// WallLinkHealth.h — how one end of the wall link judges its connection
// (#689): why it last closed, and whether it is down, recovering, up or
// degraded. Pure, the same rule on the master (per row) and on the row board;
// natively tested by Master's test_wall_link_gen. Names for a reader are
// wlCloseReasonName / wlLinkStateName.

#include <stdint.h>

// A link that closed this often within the window is degraded even while up.
#define WL_HEALTH_DEGRADED_CLOSES 3
#define WL_HEALTH_WINDOW_MS 600000UL

// Why a connection ended. Not on the wire: a number may be renamed, but a
// reader should go by the name.
enum class WlCloseReason : uint8_t {
  None,          // never closed
  ClosedByPeer,  // the other end closed it
  Lost,          // the connection broke (reset, keepalive, errno)
  NotHeard,      // the other end said nothing for the lost mark
  WriteFailed,   // a message could not be written
  Malformed,     // bytes that are not the link's messages, or out of order
  NoGreeting,    // no Hello / Welcome in time
  Replaced,      // the row dialled again; the newer connection took its place
  Refused,       // not the peer this end works with
  Released,      // the master let the row go
  PeerChanged,   // the row was paired with another master
  NoMaster,      // the row has no master to reach (unpaired, WiFi down)
  Unreachable,   // the master could not be dialled
  TableChanged,  // the master's rows table changed: every row dials again
  Resync,        // the row stopped showing what it had told the master it holds
  Other,
};

inline const char* wlCloseReasonName(WlCloseReason r) {
  switch (r) {
    case WlCloseReason::None: return "none";
    case WlCloseReason::ClosedByPeer: return "closed-by-peer";
    case WlCloseReason::Lost: return "lost";
    case WlCloseReason::NotHeard: return "not-heard";
    case WlCloseReason::WriteFailed: return "write-failed";
    case WlCloseReason::Malformed: return "malformed";
    case WlCloseReason::NoGreeting: return "no-greeting";
    case WlCloseReason::Replaced: return "replaced";
    case WlCloseReason::Refused: return "refused";
    case WlCloseReason::Released: return "released";
    case WlCloseReason::PeerChanged: return "peer-changed";
    case WlCloseReason::NoMaster: return "no-master";
    case WlCloseReason::Unreachable: return "unreachable";
    case WlCloseReason::TableChanged: return "table-changed";
    case WlCloseReason::Resync: return "resync";
    case WlCloseReason::Other: return "other";
  }
  return "?";
}

struct WlLinkHealth {
  WlCloseReason lastClose = WlCloseReason::None;
  uint32_t lastCloseMs = 0;
  uint32_t closes = 0;          // of working connections, since start
  uint32_t windowStartMs = 0;
  uint16_t windowCloses = 0;    // of working connections within the window
};

// A connection ended. `wasUp`: it had got past its greeting (Hello taken,
// Welcome received); only those count towards degraded (a master that cannot
// be dialled is down, not flapping).
inline void wlHealthNoteClose(WlLinkHealth& h, WlCloseReason why, bool wasUp, uint32_t nowMs) {
  h.lastClose = why;
  h.lastCloseMs = nowMs;
  if (!wasUp) return;
  h.closes++;
  if (h.windowCloses == 0 || (uint32_t)(nowMs - h.windowStartMs) >= WL_HEALTH_WINDOW_MS) {
    h.windowStartMs = nowMs;
    h.windowCloses = 0;
  }
  if (h.windowCloses < 0xFFFF) h.windowCloses++;
}

enum class WlLinkState : uint8_t {
  Down,        // no working connection
  Recovering,  // connected, the desired state not yet confirmed
  Up,
  Degraded,    // up, but it has closed WL_HEALTH_DEGRADED_CLOSES times in the window
};

inline const char* wlLinkStateName(WlLinkState s) {
  switch (s) {
    case WlLinkState::Down: return "down";
    case WlLinkState::Recovering: return "recovering";
    case WlLinkState::Up: return "up";
    case WlLinkState::Degraded: return "degraded";
  }
  return "?";
}

// `up`: a connection is open (the master: the row's Hello was taken; the row:
// it dialled). `inSync`: the desired state is confirmed at the other end (the
// master: the row reported its text shown; the row: the master's Welcome).
inline WlLinkState wlLinkState(const WlLinkHealth& h, bool up, bool inSync, uint32_t nowMs) {
  if (!up) return WlLinkState::Down;
  if (!inSync) return WlLinkState::Recovering;
  const bool windowOpen = (uint32_t)(nowMs - h.windowStartMs) < WL_HEALTH_WINDOW_MS;
  if (windowOpen && h.windowCloses >= WL_HEALTH_DEGRADED_CLOSES) return WlLinkState::Degraded;
  return WlLinkState::Up;
}
