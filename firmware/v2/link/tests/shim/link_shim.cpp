// link_shim.cpp — the production wall-link logic behind a C ABI, for the
// fault-injection scenarios (test_link_faults.py, #690). No sockets, no clock:
// the caller passes `now` and moves bytes, so a scenario is deterministic.
//
// Master end: the real WallLinkCore (connections, Hello, text queue, timers),
// WallShowPolicy.h's clock target, and WallLinkStream.h's framing, with the
// sockets replaced by byte buffers.
// Row end: only the pure decision headers the row board's glue calls
// (FollowerLinkPolicy.h, ClusterMemberPhase.h, FollowerClock.h, WallLinkGen.h,
// FollowerPolicy.h's same-text rule); the glue that
// sequences them (FollowerLink.cpp, FollowerCluster.cpp) is mirrored in Python.
#include <stdint.h>
#include <string.h>

#include <string>
#include <vector>

#include "ClusterMemberPhase.h"
#include "FollowerClock.h"
#include "FollowerLinkPolicy.h"
#include "FollowerPolicy.h"
#include "WallLinkCore.h"
#include "WallLinkGen.h"
#include "WallShowPolicy.h"

namespace {

struct Out {
  std::vector<uint8_t> bytes;
  int64_t room = -1;  // -1: the socket takes everything; else what it can still take
  bool closedByMaster = false;
  int peer = 0;  // 0 is the address the rows were paired at
};

struct Shim : WallLinkHooks {
  WallLinkCore core;
  Out outs[WALL_LINK_MAX_CONNS];
  int helloCount[WALL_LINK_MAX_ROWS] = {0};
  int restartCount[WALL_LINK_MAX_ROWS] = {0};
  uint32_t helloAppliedGen[WALL_LINK_MAX_ROWS] = {0};
  int messageCount[WALL_LINK_MAX_ROWS][32] = {{0}};
  int drops = 0;
  std::vector<std::string> notes;

  int rowForId(const char* id) override {
    if (strncmp(id, "row-", 4) == 0 && id[4] >= 'a' && id[4] < 'a' + WALL_LINK_MAX_ROWS && !id[5]) {
      return id[4] - 'a';
    }
    return -1;
  }
  const char* masterId() override { return "master-x"; }
  bool write(int conn, const uint8_t* data, size_t n) override {
    Out& o = outs[conn];
    if (o.room >= 0 && (int64_t)n > o.room) return false;
    if (o.room >= 0) o.room -= (int64_t)n;
    o.bytes.insert(o.bytes.end(), data, data + n);
    return true;
  }
  void close(int conn) override {
    outs[conn].closedByMaster = true;
    drops++;
  }
  bool samePeer(int a, int b) override { return outs[a].peer == outs[b].peer; }
  bool fromPairedAddress(int conn, int) override { return outs[conn].peer == 0; }
  void rowHello(int row, const wl_Hello&, bool restarted) override {
    helloCount[row]++;
    if (restarted) restartCount[row]++;
  }
  void rowMessage(int row, const wl_ToMaster& m) override {
    if (m.which_body < 32) messageCount[row][m.which_body]++;
  }
  void jobEnded(int, uint32_t, WallJobEnd) override {}
  void note(int, int, const char* what) override { notes.push_back(what); }
};

Shim* shim = nullptr;
uint32_t sessions = 0;  // one per master start, as WallLink.cpp mints one
ClusterFollowerState cf[WALL_LINK_MAX_ROWS];
// A row's memory (#689): the text it took, and what this connection's master
// was told of it.
WlShowHeld held[WALL_LINK_MAX_ROWS];
WlShowHeld told[WALL_LINK_MAX_ROWS];

}  // namespace

extern "C" {

void sh_reset() {
  delete shim;
  shim = new Shim;
  shim->core.setSession(++sessions);
}

// ---- master end -------------------------------------------------------------

int sh_accept(uint32_t now, int peer) {
  const int c = shim->core.accept(now, *shim);
  if (c >= 0) shim->outs[c] = Out{};
  if (c >= 0) shim->outs[c].peer = peer;
  return c;
}
void sh_closed(int conn) { shim->core.closed(conn); }
void sh_bytes(int conn, const uint8_t* data, size_t n, uint32_t now) {
  shim->core.bytes(conn, data, n, now, *shim);
}
void sh_tick(uint32_t now) { shim->core.tick(now, *shim); }
size_t sh_take(int conn, uint8_t* buf, size_t cap) {
  std::vector<uint8_t>& b = shim->outs[conn].bytes;
  const size_t n = b.size() < cap ? b.size() : cap;
  memcpy(buf, b.data(), n);
  b.erase(b.begin(), b.begin() + n);
  return n;
}
int sh_master_closed(int conn) { return shim->outs[conn].closedByMaster; }
void sh_set_room(int conn, int64_t room) { shim->outs[conn].room = room; }
void sh_set_text(int row, const char* text, uint32_t speed, uint64_t commitAtMs) {
  shim->core.setText(row, text, (uint16_t)speed, commitAtMs);
}
void sh_set_config(int fallback, const char* tz) {
  wl_Config c = wl_Config_init_zero;
  c.fallback = (wl_Fallback)fallback;
  strncpy(c.tz, tz, sizeof(c.tz) - 1);
  shim->core.setConfig(c);
}
void sh_set_quiet(int on) { shim->core.setQuiet(on != 0); }
int sh_start_job(int row, uint32_t opId, int opcode, uint32_t address, uint32_t now) {
  wl_Op op = wl_Op_init_zero;
  op.op_id = opId;
  op.opcode = (wl_OpCode)opcode;
  op.address = address;
  return shim->core.startJob(row, op, now);
}
// What the master believes about a row. out[]: conn, connected, helloSeen, busy,
// everHeard, lastHeardMs, reach (WallRowReach), renderId, shownId, pending,
// applied, helloCount, restartCount.
void sh_row(int row, uint32_t now, int64_t* out) {
  const WallLinkRow& r = shim->core.rows[row];
  out[0] = r.conn;
  out[1] = r.contact.connected;
  out[2] = r.contact.helloSeen;
  out[3] = r.contact.busy;
  out[4] = r.contact.everHeard;
  out[5] = r.contact.lastHeardMs;
  out[6] = (int)wallRowReach(r.contact, now);
  out[7] = r.text.renderId;
  out[8] = r.text.shownId;
  out[9] = r.text.pending;
  out[10] = wallRowTextApplied(r.text);
  out[11] = shim->helloCount[row];
  out[12] = shim->restartCount[row];
}
int sh_message_count(int row, int tag) { return shim->messageCount[row][tag]; }
int sh_drops() { return shim->drops; }
int sh_note_count() { return (int)shim->notes.size(); }
int sh_note(int i, char* buf, int cap) {
  strncpy(buf, shim->notes[i].c_str(), cap - 1);
  buf[cap - 1] = 0;
  return (int)strlen(buf);
}
// WallShowPolicy.h: what a clock wall is given at this moment.
void sh_clock_target(uint64_t nowEpochMs, uint64_t* minuteEpochS, uint64_t* commitAtMs) {
  const WallClockTarget t = wallClockTarget(nowEpochMs);
  *minuteEpochS = (uint64_t)t.minuteEpochS;
  *commitAtMs = t.commitAtMs;
}

// ---- row end: the pure rules the row's glue calls --------------------------------

uint32_t sh_const(const char* name) {
#define K(n) if (!strcmp(name, #n)) return (uint32_t)(n)
  K(FOLLOWER_LINK_BACKOFF_MIN_MS);
  K(FOLLOWER_LINK_BACKOFF_MAX_MS);
  K(FOLLOWER_LINK_CONNECT_TIMEOUT_MS);
  K(FOLLOWER_LINK_STATUS_INTERVAL_MS);
  K(FOLLOWER_LINK_WELCOME_TIMEOUT_MS);
  K(FOLLOWER_LINK_SILENT_MS);
  K(WALL_LINK_PING_IDLE_MS);
  K(WALL_LINK_LOST_MS);
  K(WALL_LINK_HELLO_TIMEOUT_MS);
  K(WALL_LINK_KEEPALIVE_IDLE_S);
  K(WALL_LINK_KEEPALIVE_INTERVAL_S);
  K(WALL_LINK_KEEPALIVE_COUNT);
  K(CLUSTER_CONTACT_FRESH_MS);
  K(CLUSTER_GRACE_MS);
#undef K
  return 0xFFFFFFFFu;
}
uint32_t sh_backoff(uint32_t prev) { return followerLinkNextBackoffMs(prev); }
int sh_master_silent(uint32_t now, uint32_t heard) { return followerLinkMasterSilent(now, heard); }
int sh_master_accepted(const char* paired, const char* name) {
  return followerLinkMasterAccepted(paired, name);
}
void sh_cf_boot(int i, uint32_t now, int stored) { clusterFollowerBoot(cf[i], now, stored != 0); }
void sh_cf_join(int i, uint32_t now, uint32_t epoch) { clusterFollowerJoin(cf[i], now, epoch); }
int sh_cf_contact(int i, uint32_t now) { return clusterFollowerContact(cf[i], now); }
int sh_cf_accept(int i, uint32_t now, uint32_t epoch, uint32_t seq) {
  return (int)clusterFollowerAcceptRender(cf[i], now, epoch, seq);
}
int sh_cf_tick(int i, uint32_t now) { return clusterFollowerTick(cf[i], now); }
int sh_cf_phase(int i) { return (int)cf[i].phase; }
int sh_phase_blank(int phase) { return followerPhaseShowsBlank((ClusterFollowerPhase)phase); }
uint32_t sh_render_delay(uint64_t commitAtMs, uint64_t nowEpochMs, int synced) {
  return clusterRenderDelayMs(commitAtMs, nowEpochMs, synced != 0);
}
int sh_clock_eligible(int phase, int held, int tz, int synced, int fallbackClock) {
  return followerClockEligible((ClusterFollowerPhase)phase, held != 0, tz != 0, synced != 0,
                               fallbackClock != 0);
}
void sh_clock_text(int hour, int minute, int width, char* out) {
  followerClockText(hour, minute, width, out);
}

// WallLinkGen.h, over the row's held and told pair.
int sh_row_judge_show(int i, uint32_t session, uint32_t gen) {
  return (int)wlRowJudgeShow(held[i], session, gen);
}
void sh_row_note_taken(int i, uint32_t session, uint32_t gen) { wlRowNoteTaken(held[i], session, gen); }
void sh_row_forget(int i) { wlRowForget(held[i]); }
// The row says what it holds (Hello, Shown): out[] = session, gen.
void sh_row_tell(int i, uint32_t* out) {
  told[i] = held[i];
  out[0] = told[i].session;
  out[1] = told[i].gen;
}
void sh_row_untell(int i) { told[i] = WlShowHeld{}; }
int sh_row_must_redial(int i) { return wlRowMustRedial(told[i], held[i]); }
// FollowerPolicy.h: would this text move no flap?
int sh_frame_unchanged(int lastClean, const char* last, const char* next, int width) {
  return followerFrameUnchanged(lastClean != 0, last, next, width);
}

}  // extern "C"
