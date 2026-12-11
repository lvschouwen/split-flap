#pragma once
// WallLinkCore.h — what the master does with its row boards' connections on
// the wall link (#559/#566): who is behind a connection, what each row is
// sent and when. Pure, natively tested by test_wall_link_core; the sockets
// are the link task's (WallLink.cpp), reached through WallLinkHooks. The
// timing rules are WallLinkPolicy.h.
//
// A connection is nobody until its first message, which must be a Hello from
// a row in this master's table. A row has one connection. A newer one replaces
// the older (a row that restarted dials while the master still holds the old
// socket) when it comes from the address the row was paired at, or from the
// same address as the older. From anywhere else it is refused while the older
// stands: a row's id is no secret and must not be enough to take a working
// row's place, and whoever holds the place from elsewhere cannot keep the
// paired address out. A connection that is not heard for the lost mark is
// closed unless the row is busy.
// Rows are named by their index in the table, so a changed table means
// reset(): every row dials again.
//
// Each row's text carries a gen of this master's session (#689,
// ../link/WallLinkGen.h): one counter for every row, kept through reset(), so
// a gen never repeats within a session whichever board holds a place. A row
// whose Hello reports this session's desired gen is not sent the text again.
//
// One task only. Nothing here blocks or allocates.

#include <stdint.h>
#include <string.h>

#include "WallLinkNames.h"
#include "WallLinkPolicy.h"

#define WALL_LINK_MAX_ROWS 8
// Every row, and two more for a connection that has not said who it is yet.
#define WALL_LINK_MAX_CONNS (WALL_LINK_MAX_ROWS + 2)

struct WallLinkHooks {
  virtual ~WallLinkHooks() = default;
  // The index of the row with this id in the rows table, -1 when unknown.
  virtual int rowForId(const char* id) = 0;
  virtual const char* masterId() = 0;
  // Writes one whole message to the connection, or nothing: false when the
  // socket cannot take it now (the row is not reading).
  virtual bool write(int conn, const uint8_t* data, size_t n) = 0;
  // Closes the socket of a connection the core has let go of.
  virtual void close(int conn) = 0;
  // Do these two connections come from the same address?
  virtual bool samePeer(int a, int b) = 0;
  // Does this connection come from the address the row was paired at?
  virtual bool fromPairedAddress(int conn, int row) = 0;
  // A row was welcomed. `restarted`: its boot id differs from the last one.
  virtual void rowHello(int row, const wl_Hello& hello, bool restarted) = 0;
  // Every later message of a welcomed row except Pong, and except an OpState
  // that is not about the row's open job.
  virtual void rowMessage(int row, const wl_ToMaster& message) = 0;
  // A job ended without the row's answer.
  virtual void jobEnded(int row, uint32_t opId, WallJobEnd why) = 0;
  // A line for the log; row is -1 for a connection that is nobody yet.
  virtual void note(int conn, int row, const char* what) = 0;
};

struct WallLinkConn {
  bool open = false;
  int8_t row = -1;  // -1 until its Hello was accepted
  uint32_t openedAtMs = 0;
  WlMasterReader reader;
};

struct WallLinkRow {
  int8_t conn = -1;
  WallRowContact contact;
  WallRowText text;
  WallRowJob job;
  // Has this connection been told the wall's quiet state and settings?
  bool quietSent = false;
  bool configSent = false;
  // The hostname of the row's place (#611), once the caller has said it; an
  // empty one is the row's own default name.
  bool hostKnown = false;
  bool hostSent = false;
  char host[WALL_HOST_NAME_MAX + 1] = {0};
  // Is this row's log wanted, and what was this connection last told? A
  // connection starts with its log off (the row's rule).
  bool logWanted = false;
  bool logTold = false;
};

struct WallLinkCore {
  WallLinkConn conns[WALL_LINK_MAX_CONNS];
  WallLinkRow rows[WALL_LINK_MAX_ROWS];

  // A socket was accepted: its connection number, -1 when there is no room
  // (the caller closes the socket). When every slot is taken, the connection
  // that has been nobody the longest makes way, so sockets that say nothing
  // cannot keep the rows out.
  int accept(uint32_t nowMs, WallLinkHooks& hooks) {
    int slot = -1;
    for (int i = 0; i < WALL_LINK_MAX_CONNS && slot < 0; i++) {
      if (!conns[i].open) slot = i;
    }
    if (slot < 0) {
      for (int i = 0; i < WALL_LINK_MAX_CONNS; i++) {
        if (conns[i].row >= 0) continue;
        if (slot < 0 || (uint32_t)(nowMs - conns[i].openedAtMs) >
                            (uint32_t)(nowMs - conns[slot].openedAtMs)) {
          slot = i;
        }
      }
      if (slot < 0) return -1;
      drop(slot, "made way for a newer connection", hooks, WlCloseReason::Replaced, nowMs);
    }
    conns[slot] = WallLinkConn{};
    conns[slot].open = true;
    conns[slot].openedAtMs = nowMs;
    return slot;
  }

  // The socket of this connection is gone (closed by the row, or failed).
  void closed(int conn, WlCloseReason why = WlCloseReason::Other, uint32_t nowMs = 0) {
    WallLinkConn& c = conns[conn];
    if (!c.open) return;
    if (c.row >= 0 && rows[c.row].conn == conn) {
      rows[c.row].conn = -1;
      wallRowDropped(rows[c.row].contact, why, nowMs);
    }
    c.open = false;
    c.row = -1;
  }

  // Bytes read from a connection's socket.
  void bytes(int conn, const uint8_t* data, size_t n, uint32_t nowMs, WallLinkHooks& hooks) {
    WallLinkConn& c = conns[conn];
    while (c.open) {
      const size_t took = c.reader.feed(data, n);
      data += took;
      n -= took;
      WlFeed state;
      while (c.open && (state = c.reader.peek()) == WlFeed::Message) {
        // A message this build cannot read (a newer row's) is skipped.
        const bool readable = c.reader.decode(wl_ToMaster_fields, &in);
        c.reader.pop();
        // A newer row may send what this build cannot read: skipped. But a
        // Hello only ever grows at its end, so an unreadable first message
        // is not from a row.
        if (readable) {
          message(conn, nowMs, hooks);
        } else if (c.row < 0) {
          return drop(conn, "a first message that is no Hello", hooks, WlCloseReason::Malformed, nowMs);
        }
      }
      if (!c.open) return;
      if (state == WlFeed::Bad) {
        return drop(conn, "not a link message", hooks, WlCloseReason::Malformed, nowMs);
      }
      if (n == 0) return;
    }
  }

  // Once per pass of the link task.
  void tick(uint32_t nowMs, WallLinkHooks& hooks) {
    for (int i = 0; i < WALL_LINK_MAX_CONNS; i++) {
      const WallLinkConn& c = conns[i];
      if (c.open && c.row < 0 && wallLinkElapsed(nowMs, c.openedAtMs, WALL_LINK_HELLO_TIMEOUT_MS)) {
        drop(i, "no Hello", hooks, WlCloseReason::NoGreeting, nowMs);
      }
    }
    for (int r = 0; r < WALL_LINK_MAX_ROWS; r++) {
      WallLinkRow& row = rows[r];
      WallJobEnd why;
      if (wallJobOverdue(row.job, nowMs, why)) {
        const uint32_t opId = row.job.op.op_id;
        row.job = WallRowJob{};
        hooks.jobEnded(r, opId, why);
      }
      if (row.conn < 0) continue;
      // Keepalive only proves the row's TCP stack: a row that is not busy
      // answers pings, so silence means its program is stuck or gone.
      if (!row.contact.busy && wallLinkElapsed(nowMs, row.contact.lastHeardMs, WALL_LINK_LOST_MS)) {
        drop(row.conn, "not heard from", hooks, WlCloseReason::NotHeard, nowMs);
        continue;
      }
      // How to behave comes before what to show.
      if (!tellSettings(r, nowMs, hooks)) continue;
      if (row.logWanted != row.logTold && !row.contact.busy) {
        wlClear(out);
        out.which_body = wl_ToRow_log_ctl_tag;
        out.body.log_ctl.on = row.logWanted;
        if (send(r, out, nowMs, hooks)) row.logTold = row.logWanted;
      }
      if (wallRowTextDue(row.text, row.contact)) {
        wlClear(out);
        out.which_body = wl_ToRow_show_tag;
        wl_Show& show = out.body.show;
        show.render_id = row.text.renderId;
        show.commit_at_ms = row.text.commitAtMs;
        show.speed = row.text.speed;
        show.gen = row.text.gen;
        memcpy(show.text, row.text.text, sizeof(show.text));
        if (send(r, out, nowMs, hooks)) wallRowTextSent(row.text);
      } else if (wallJobDue(row.job, row.contact)) {
        wlClear(out);
        out.which_body = wl_ToRow_op_tag;
        out.body.op = row.job.op;
        if (send(r, out, nowMs, hooks)) wallJobSent(row.job, nowMs);
      } else if (wallLinkPingDue(row.contact, nowMs)) {
        wlClear(out);
        out.which_body = wl_ToRow_ping_tag;
        send(r, out, nowMs, hooks);
      }
    }
  }

  // The latest text for a row; it goes out when the row can take it.
  void setText(int row, const char* text, uint16_t speed, uint64_t commitAtMs) {
    if (wallRowTextSet(rows[row].text, text, speed, commitAtMs, gens + 1)) gens++;
  }

  // This master's session (Welcome.session), minted once at its start; never
  // 0 once set (0 = legacy: no gens are trusted).
  void setSession(uint32_t s) { session = s; }
  uint32_t sessionId() const { return session; }

  // A unit job for a row, named by op.op_id. It is written when the row can
  // take it and held open until the row reports its end, or time does
  // (WallLinkPolicy.h). False when the row already has one.
  bool startJob(int row, const wl_Op& op, uint32_t nowMs) {
    return wallJobStart(rows[row].job, op, nowMs);
  }

  // Quiet for the whole wall, and the settings every row gets (what to show
  // when the master is lost, the time zone). Each reaches a row when it
  // connects and when it changes, held while the row is busy.
  void setQuiet(bool on) {
    if (on == quiet) return;
    quiet = on;
    for (WallLinkRow& row : rows) row.quietSent = false;
  }
  void setConfig(const wl_Config& next) {
    if (haveConfig && memcmp(&next, &config, sizeof(config)) == 0) return;
    // Byte-compared above: start from zeroes so padding and the bytes behind
    // the tz terminator never differ by accident.
    memset(&config, 0, sizeof(config));
    config.fallback = next.fallback;
    config.update_units_at_start = next.update_units_at_start;
    config.wifi_awake = next.wifi_awake;
    strncpy(config.tz, next.tz, sizeof(config.tz) - 1);
    haveConfig = true;
    for (WallLinkRow& row : rows) row.configSent = false;
  }

  // The hostname a row carries from its place (#611): told with its settings
  // at every connection and again when it changes.
  void setHost(int row, const char* host) {
    WallLinkRow& r = rows[row];
    if (r.hostKnown && strcmp(r.host, host) == 0) return;
    strncpy(r.host, host, sizeof(r.host) - 1);
    r.host[sizeof(r.host) - 1] = 0;
    r.hostKnown = true;
    r.hostSent = false;
  }

  // A row's log lines are asked for while someone reads them (RowLogPolicy.h).
  void setLogWanted(int row, bool wanted) { rows[row].logWanted = wanted; }

  // Writes one message to a welcomed row now. False when the row is not
  // connected or its socket takes nothing: the caller keeps what it wanted
  // to say and tries again, it is not queued here.
  bool send(int row, const wl_ToRow& message, uint32_t nowMs, WallLinkHooks& hooks) {
    WallLinkRow& r = rows[row];
    if (r.conn < 0) return false;
    const size_t n = wlEncodeToRow(frame, sizeof(frame), message);
    if (n == 0 || !hooks.write(r.conn, frame, n)) return false;
    wallRowSent(r.contact, nowMs);
    return true;
  }

  // The rows table changed: every connection goes and nothing is remembered.
  void reset(WallLinkHooks& hooks, uint32_t nowMs = 0) {
    for (int i = 0; i < WALL_LINK_MAX_CONNS; i++) {
      if (conns[i].open) drop(i, "rows table changed", hooks, WlCloseReason::TableChanged, nowMs);
    }
    for (int r = 0; r < WALL_LINK_MAX_ROWS; r++) rows[r] = WallLinkRow{};
  }

 private:
  bool quiet = false;
  uint32_t session = 0;
  uint32_t gens = 0;  // the last gen given to any row's text in this session
  bool haveConfig = false;
  wl_Config config = wl_Config_init_zero;
  wl_ToMaster in;
  wl_ToRow out;
  uint8_t frame[wl_ToRow_size + WL_PREFIX_MAX];

  // True when the row has been told everything; false when something is
  // still owed (it is busy, or its socket takes nothing now).
  bool tellSettings(int r, uint32_t nowMs, WallLinkHooks& hooks) {
    WallLinkRow& row = rows[r];
    if (row.quietSent && (row.configSent || !haveConfig) && (row.hostSent || !row.hostKnown)) {
      return true;
    }
    if (row.contact.busy) return false;
    if (haveConfig && !row.configSent) {
      wlClear(out);
      out.which_body = wl_ToRow_config_tag;
      out.body.config = config;
      if (!send(r, out, nowMs, hooks)) return false;
      row.configSent = true;
    }
    if (row.hostKnown && !row.hostSent) {
      wlClear(out);
      out.which_body = wl_ToRow_name_tag;
      memcpy(out.body.name.host, row.host, sizeof(out.body.name.host));
      if (!send(r, out, nowMs, hooks)) return false;
      row.hostSent = true;
    }
    if (!row.quietSent) {
      wlClear(out);
      out.which_body = wl_ToRow_quiet_tag;
      out.body.quiet.on = quiet;
      if (!send(r, out, nowMs, hooks)) return false;
      row.quietSent = true;
    }
    return true;
  }

  void drop(int conn, const char* why, WallLinkHooks& hooks,
            WlCloseReason reason = WlCloseReason::Other, uint32_t nowMs = 0) {
    hooks.note(conn, conns[conn].row, why);
    closed(conn, reason, nowMs);
    hooks.close(conn);
  }

  void message(int conn, uint32_t nowMs, WallLinkHooks& hooks) {
    WallLinkConn& c = conns[conn];
    const bool isHello = in.which_body == wl_ToMaster_hello_tag;
    if (c.row < 0) {
      if (!isHello) return drop(conn, "no Hello first", hooks);
      return hello(conn, nowMs, hooks);
    }
    if (isHello) return drop(conn, "a second Hello", hooks, WlCloseReason::Malformed, nowMs);
    WallLinkRow& row = rows[c.row];
    wallRowHeard(row.contact, nowMs);
    if (in.which_body == wl_ToMaster_pong_tag) return;
    if (in.which_body == wl_ToMaster_status_tag) row.contact.busy = in.body.status.busy;
    // A download holds the row as a unit job does, but its Status does not
    // say so: the row announces it with this message instead.
    if (in.which_body == wl_ToMaster_update_state_tag) {
      row.contact.busy = in.body.update_state.phase == wl_UpdatePhase_UPDATE_DOWNLOADING;
    }
    if (in.which_body == wl_ToMaster_shown_tag) {
      wallRowTextShown(row.text, in.body.shown.render_id, in.body.shown.gen);
    }
    if (in.which_body == wl_ToMaster_op_state_tag && !wallJobAnswer(row.job, in.body.op_state)) {
      return;
    }
    hooks.rowMessage(c.row, in);
  }

  void hello(int conn, uint32_t nowMs, WallLinkHooks& hooks) {
    const wl_Hello& h = in.body.hello;
    const int r = hooks.rowForId(h.id);
    const bool known = r >= 0 && r < WALL_LINK_MAX_ROWS;
    switch (wallLinkJudgeHello(h.protocol, h.id, known)) {
      case WallHello::Accept: break;
      case WallHello::WrongProtocol: return drop(conn, "another link protocol", hooks);
      case WallHello::NoId: return drop(conn, "a Hello without an id", hooks);
      case WallHello::NotPaired: return drop(conn, "a row this master does not know", hooks);
    }
    WallLinkRow& row = rows[r];
    if (row.conn >= 0) {
      if (!hooks.fromPairedAddress(conn, r) && !hooks.samePeer(row.conn, conn)) {
        return drop(conn, "its row is connected from another address", hooks);
      }
      drop(row.conn, "replaced by a newer connection", hooks, WlCloseReason::Replaced, nowMs);
    }
    row.conn = (int8_t)conn;
    conns[conn].row = (int8_t)r;
    wallRowConnected(row.contact, nowMs);
    row.contact.helloSeen = true;

    wlClear(out);
    out.which_body = wl_ToRow_welcome_tag;
    out.body.welcome.protocol = WALL_LINK_PROTOCOL;
    strncpy(out.body.welcome.master_id, hooks.masterId(), sizeof(out.body.welcome.master_id) - 1);
    out.body.welcome.session = session;
    if (!send(r, out, nowMs, hooks)) {
      return drop(conn, "Welcome not written", hooks, WlCloseReason::WriteFailed, nowMs);
    }

    wallRowHeard(row.contact, nowMs);
    const bool restarted = wallRowNoteBoot(row.contact, h.boot_id);
    // No job outlives the row's restart: the caller fails them all.
    if (restarted) row.job = WallRowJob{};
    wallRowTextReconnected(row.text, session, h.applied_session, h.applied_gen);
    // The row's Hello is copied out before `in` could be reused; telling the
    // settings only writes `out`.
    row.quietSent = false;
    row.configSent = false;
    row.hostSent = false;
    row.logTold = false;
    hooks.rowHello(r, h, restarted);
    tellSettings(r, nowMs, hooks);
  }
};
