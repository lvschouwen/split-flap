#pragma once
// FollowerLink.h — the row board's end of the wall link (#559/#564): one TCP
// connection to the master this row is paired with, opened and kept by the
// row. Messages are firmware/v2/link/wall_link.proto. Everything the master
// asks of this row arrives here: texts, settings, unit jobs, firmware, the
// log. loop() context only.

#include <stdint.h>

#include "WallLinkHealth.h"

struct FollowerLinkView {
  bool connected = false;   // Welcome received on the current connection
  uint32_t connects = 0;    // connections that reached Welcome, since boot
  uint32_t drops = 0;       // connections lost or refused, since boot
  WlLinkHealth health;      // why the last one ended, how often lately (#689)
  WlLinkState state = WlLinkState::Down;  // recovering = dialled, no Welcome yet
};

void linkLoopTick();
FollowerLinkView linkViewGet();
// The master acknowledged all the row wrote, within WIFI_TX_CONFIRM_FRESH_MS
// (FollowerLinkPolicy.h): the TX ladder's "traffic confirmed".
bool linkUplinkConfirmed();
