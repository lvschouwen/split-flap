#pragma once
// WallLinkGen.h — the wall's desired state across reconnects (#689), for both
// ends of the wall link. Pure; natively tested by Master's test_wall_link_gen.
//
// The master mints Welcome.session at its start and numbers each row's
// desired text with Show.gen, rising within the session and kept across
// connections (a resend keeps its gen). The row holds the (session, gen) of
// the text it took and reports it in its next Hello; the master sends the
// text again only when that differs. The row forgets the pair whenever its
// flaps stop showing that text (blank, the fallback clock, rescue mode,
// another master, a release), so a forgotten text always comes back.
//
// gen 0 or session 0 = a legacy peer: the row falls back to render_id per
// connection, the master resends at every connection as before.

#include <stdint.h>

// What the row took last: the Welcome.session and Show.gen of it. {0, 0} =
// nothing the master can count on.
struct WlShowHeld {
  uint32_t session = 0;
  uint32_t gen = 0;
};

enum class WlShowVerdict : uint8_t {
  Apply,      // a newer desired state: take it
  Duplicate,  // this or an older one is held: answer Shown, render nothing
  Legacy,     // the master numbers nothing: the render_id rule decides
};

// `session` is the current connection's Welcome.session.
inline WlShowVerdict wlRowJudgeShow(const WlShowHeld& held, uint32_t session, uint32_t gen) {
  if (session == 0 || gen == 0) return WlShowVerdict::Legacy;
  if (held.session != session) return WlShowVerdict::Apply;
  return gen > held.gen ? WlShowVerdict::Apply : WlShowVerdict::Duplicate;
}

// The row took a text. A legacy one leaves nothing to count on.
inline void wlRowNoteTaken(WlShowHeld& held, uint32_t session, uint32_t gen) {
  const bool numbered = session != 0 && gen != 0;
  held.session = numbered ? session : 0;
  held.gen = numbered ? gen : 0;
}

inline void wlRowForget(WlShowHeld& held) { held = WlShowHeld{}; }

// The row told this connection's master it holds `told` (its Hello, then each
// Shown it sent). Must it dial again? Yes once it no longer holds anything
// (it blanked, showed its clock, went to rescue mode): the master would go
// on believing it, and only a new Hello can say otherwise.
inline bool wlRowMustRedial(const WlShowHeld& told, const WlShowHeld& held) {
  return told.gen != 0 && held.gen == 0;
}

// Must the master send its desired text again to a row that just said Hello?
// Only a row that reports holding exactly this session's desired gen is spared.
inline bool wlMasterResendNeeded(uint32_t session, uint32_t desiredGen, uint32_t appliedSession,
                                 uint32_t appliedGen) {
  if (session == 0 || desiredGen == 0) return true;
  return appliedSession != session || appliedGen != desiredGen;
}

// Is the end of a unit job still owed to the master of this connection? A job
// asked for under another session belongs to a master that has restarted:
// its op_id means nothing to the new one (which numbers its jobs from 1 again)
// and could close one of its jobs by mistake. 0 = a legacy master: owed.
inline bool wlOpReportOwed(uint32_t jobSession, uint32_t connectionSession) {
  return jobSession == 0 || connectionSession == 0 || jobSession == connectionSession;
}
