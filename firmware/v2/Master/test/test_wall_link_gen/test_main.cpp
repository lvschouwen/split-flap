// Native tests for #689: the wall's desired state across reconnects
// (../link/WallLinkGen.h), the link health rule (../link/WallLinkHealth.h)
// and how WallLinkCore.h uses both, with the sockets replaced by a recorder.
#include <unity.h>

#include <string>
#include <vector>

#include "WallLinkCore.h"
#include "WallLinkGen.h"
#include "WallLinkHealth.h"

struct Recorder : WallLinkHooks {
  std::vector<std::string> known{"row-a", "row-b"};
  std::vector<wl_ToRow> written;

  int rowForId(const char* id) override {
    for (size_t i = 0; i < known.size(); i++) {
      if (known[i] == id) return (int)i;
    }
    return -1;
  }
  const char* masterId() override { return "the-master"; }
  bool write(int, const uint8_t* data, size_t n) override {
    WlRowReader reader;
    TEST_ASSERT_EQUAL(n, reader.feed(data, n));
    wl_ToRow m;
    TEST_ASSERT_TRUE(reader.decode(wl_ToRow_fields, &m));
    written.push_back(m);
    return true;
  }
  void close(int) override {}
  bool samePeer(int, int) override { return true; }
  bool fromPairedAddress(int, int) override { return true; }
  void rowHello(int, const wl_Hello&, bool) override {}
  void rowMessage(int, const wl_ToMaster&) override {}
  void note(int, int, const char*) override {}
  void jobEnded(int, uint32_t, WallJobEnd) override {}

  int count(pb_size_t tag) const {
    int n = 0;
    for (auto& w : written) n += w.which_body == tag;
    return n;
  }
  const wl_ToRow* lastOf(pb_size_t tag) const {
    for (auto it = written.rbegin(); it != written.rend(); ++it) {
      if (it->which_body == tag) return &*it;
    }
    return nullptr;
  }
};

static const uint32_t SESSION = 0x5e551011;

static WallLinkCore core;
static Recorder* rec;

void setUp() {
  core = WallLinkCore{};
  core.setSession(SESSION);
  delete rec;
  rec = new Recorder;
}
void tearDown() {}

static void feed(int conn, const wl_ToMaster& m, uint32_t now) {
  uint8_t buf[wl_ToMaster_size + WL_PREFIX_MAX];
  const size_t n = wlEncodeToMaster(buf, sizeof buf, m);
  TEST_ASSERT_TRUE(n > 0);
  core.bytes(conn, buf, n, now, *rec);
}

// A Hello reporting what the row holds; 0/0 = an old row, or nothing held.
static int joined(const char* id, uint32_t now, uint32_t appliedSession = 0,
                  uint32_t appliedGen = 0, uint32_t bootId = 7) {
  const int conn = core.accept(now, *rec);
  TEST_ASSERT_TRUE(conn >= 0);
  wl_ToMaster m;
  wlClear(m);
  m.which_body = wl_ToMaster_hello_tag;
  m.body.hello.protocol = WALL_LINK_PROTOCOL;
  strcpy(m.body.hello.id, id);
  strcpy(m.body.hello.rev, "abc1234");
  m.body.hello.boot_id = bootId;
  m.body.hello.width = 5;
  m.body.hello.applied_session = appliedSession;
  m.body.hello.applied_gen = appliedGen;
  feed(conn, m, now);
  return conn;
}

static void shown(int conn, uint32_t renderId, uint32_t gen, uint32_t now) {
  wl_ToMaster m;
  wlClear(m);
  m.which_body = wl_ToMaster_shown_tag;
  m.body.shown.render_id = renderId;
  m.body.shown.gen = gen;
  feed(conn, m, now);
}

// ---- the row's rule ------------------------------------------------------------

static void test_a_row_takes_a_new_session_or_a_higher_gen_only() {
  WlShowHeld held;
  TEST_ASSERT_TRUE(WlShowVerdict::Apply == wlRowJudgeShow(held, SESSION, 1));
  wlRowNoteTaken(held, SESSION, 5);
  TEST_ASSERT_TRUE(WlShowVerdict::Duplicate == wlRowJudgeShow(held, SESSION, 5));
  TEST_ASSERT_TRUE(WlShowVerdict::Duplicate == wlRowJudgeShow(held, SESSION, 4));  // stale
  TEST_ASSERT_TRUE(WlShowVerdict::Apply == wlRowJudgeShow(held, SESSION, 6));
  // A restarted master numbers from 1 again under its new session.
  TEST_ASSERT_TRUE(WlShowVerdict::Apply == wlRowJudgeShow(held, SESSION + 1, 1));
}

static void test_a_stale_or_duplicate_show_across_a_reconnect_is_not_applied() {
  // The row took gen 5; the link drops and comes back under the same
  // session. A Show the master wrote before the drop and the same desired
  // state sent again are both not taken again.
  WlShowHeld held;
  wlRowNoteTaken(held, SESSION, 5);
  const WlShowHeld afterReconnect = held;  // RAM state outlives the connection
  TEST_ASSERT_TRUE(WlShowVerdict::Duplicate == wlRowJudgeShow(afterReconnect, SESSION, 3));
  TEST_ASSERT_TRUE(WlShowVerdict::Duplicate == wlRowJudgeShow(afterReconnect, SESSION, 5));
}

static void test_a_legacy_master_is_judged_by_render_id_and_leaves_nothing_held() {
  WlShowHeld held;
  wlRowNoteTaken(held, SESSION, 5);
  TEST_ASSERT_TRUE(WlShowVerdict::Legacy == wlRowJudgeShow(held, 0, 0));  // no session
  TEST_ASSERT_TRUE(WlShowVerdict::Legacy == wlRowJudgeShow(held, SESSION, 0));
  wlRowNoteTaken(held, 0, 0);
  TEST_ASSERT_EQUAL_UINT32(0, held.session);
  TEST_ASSERT_EQUAL_UINT32(0, held.gen);
}

static void test_a_forgotten_text_is_taken_again() {
  WlShowHeld held;
  wlRowNoteTaken(held, SESSION, 5);
  wlRowForget(held);  // the row blanked or showed its own clock
  TEST_ASSERT_TRUE(WlShowVerdict::Apply == wlRowJudgeShow(held, SESSION, 5));
}

// The row told its master (Hello or Shown) it holds gen 5, then went blank
// (LeaderLost between its Hello and the Welcome) or into rescue mode: the
// master would skip the resend, so the row dials again to say so.
static void test_a_row_that_forgot_what_it_told_its_master_dials_again() {
  WlShowHeld told;
  wlRowNoteTaken(told, SESSION, 5);
  WlShowHeld held = told;
  TEST_ASSERT_FALSE(wlRowMustRedial(told, held));
  wlRowForget(held);
  TEST_ASSERT_TRUE(wlRowMustRedial(told, held));
  // Nothing was claimed (an old master, a row that held nothing): no redial.
  TEST_ASSERT_FALSE(wlRowMustRedial(WlShowHeld{}, WlShowHeld{}));
  // A newer text taken since is no reason to dial.
  WlShowHeld newer;
  wlRowNoteTaken(newer, SESSION, 6);
  TEST_ASSERT_FALSE(wlRowMustRedial(told, newer));
}

static void test_the_master_resends_only_when_the_row_holds_something_else() {
  TEST_ASSERT_FALSE(wlMasterResendNeeded(SESSION, 5, SESSION, 5));
  TEST_ASSERT_TRUE(wlMasterResendNeeded(SESSION, 5, SESSION, 4));
  TEST_ASSERT_TRUE(wlMasterResendNeeded(SESSION, 5, SESSION + 1, 5));  // another master's
  TEST_ASSERT_TRUE(wlMasterResendNeeded(SESSION, 5, 0, 0));            // an old row
  TEST_ASSERT_TRUE(wlMasterResendNeeded(0, 5, 0, 0));
}

static void test_a_jobs_end_goes_only_to_the_session_that_asked() {
  TEST_ASSERT_TRUE(wlOpReportOwed(SESSION, SESSION));
  TEST_ASSERT_FALSE(wlOpReportOwed(SESSION, SESSION + 1));  // the master restarted
  TEST_ASSERT_TRUE(wlOpReportOwed(0, SESSION));             // asked by an old master
  TEST_ASSERT_TRUE(wlOpReportOwed(SESSION, 0));             // now an old master
}

// ---- health ----------------------------------------------------------------------

static void test_three_closes_in_ten_minutes_make_a_working_link_degraded() {
  WlLinkHealth h;
  TEST_ASSERT_TRUE(WlLinkState::Up == wlLinkState(h, true, true, 1000));
  wlHealthNoteClose(h, WlCloseReason::Lost, true, 1000);
  wlHealthNoteClose(h, WlCloseReason::NotHeard, true, 2000);
  TEST_ASSERT_TRUE(WlLinkState::Up == wlLinkState(h, true, true, 3000));
  wlHealthNoteClose(h, WlCloseReason::Lost, true, 3000);
  TEST_ASSERT_TRUE(WlLinkState::Degraded == wlLinkState(h, true, true, 4000));
  TEST_ASSERT_TRUE(WlLinkState::Up == wlLinkState(h, true, true, 1000 + WL_HEALTH_WINDOW_MS));
  TEST_ASSERT_TRUE(WlCloseReason::Lost == h.lastClose);
  TEST_ASSERT_EQUAL_UINT32(3000, h.lastCloseMs);
  TEST_ASSERT_EQUAL_UINT32(3, h.closes);
}

static void test_a_new_window_starts_after_the_old_one_ran_out() {
  WlLinkHealth h;
  wlHealthNoteClose(h, WlCloseReason::Lost, true, 1000);
  wlHealthNoteClose(h, WlCloseReason::Lost, true, 2000);
  wlHealthNoteClose(h, WlCloseReason::Lost, true, 1000 + WL_HEALTH_WINDOW_MS);
  TEST_ASSERT_EQUAL_UINT16(1, h.windowCloses);
  TEST_ASSERT_TRUE(WlLinkState::Up == wlLinkState(h, true, true, 2000 + WL_HEALTH_WINDOW_MS));
}

static void test_closes_before_the_greeting_are_named_but_not_counted() {
  WlLinkHealth h;
  for (int i = 0; i < 5; i++) wlHealthNoteClose(h, WlCloseReason::Unreachable, false, 1000 + i);
  TEST_ASSERT_TRUE(WlCloseReason::Unreachable == h.lastClose);
  TEST_ASSERT_EQUAL_UINT32(0, h.closes);
  TEST_ASSERT_TRUE(WlLinkState::Down == wlLinkState(h, false, false, 2000));
  TEST_ASSERT_TRUE(WlLinkState::Recovering == wlLinkState(h, true, false, 2000));
  TEST_ASSERT_TRUE(WlLinkState::Up == wlLinkState(h, true, true, 2000));
}

static void test_every_reason_and_state_has_a_name() {
  for (int r = 0; r <= (int)WlCloseReason::Other; r++) {
    TEST_ASSERT_TRUE(strcmp("?", wlCloseReasonName((WlCloseReason)r)) != 0);
  }
  for (int s = 0; s <= (int)WlLinkState::Degraded; s++) {
    TEST_ASSERT_TRUE(strcmp("?", wlLinkStateName((WlLinkState)s)) != 0);
  }
}

// ---- the master's link core --------------------------------------------------------

static void test_welcome_carries_the_session_and_show_its_gen() {
  core.setText(0, "HELLO", 80, 0);
  joined("row-a", 1000);
  core.tick(1020, *rec);
  const wl_ToRow* welcome = rec->lastOf(wl_ToRow_welcome_tag);
  TEST_ASSERT_NOT_NULL(welcome);
  TEST_ASSERT_EQUAL_UINT32(SESSION, welcome->body.welcome.session);
  const wl_ToRow* show = rec->lastOf(wl_ToRow_show_tag);
  TEST_ASSERT_NOT_NULL(show);
  TEST_ASSERT_EQUAL_UINT32(1, show->body.show.gen);
  TEST_ASSERT_EQUAL_STRING("HELLO", show->body.show.text);
}

static void test_gen_rises_with_a_new_text_and_stays_with_the_same() {
  core.setText(0, "ONE", 80, 0);
  const uint32_t first = core.rows[0].text.gen;
  core.setText(0, "ONE", 80, 5000);  // the same text again
  TEST_ASSERT_EQUAL_UINT32(first, core.rows[0].text.gen);
  core.setText(1, "OTHER", 80, 0);  // another row takes the next number
  core.setText(0, "TWO", 80, 0);
  TEST_ASSERT_TRUE(core.rows[0].text.gen > core.rows[1].text.gen);
  TEST_ASSERT_TRUE(core.rows[1].text.gen > first);
}

static void test_a_reconnect_with_the_desired_state_held_sends_no_show() {
  core.setText(0, "HELLO", 80, 0);
  const int conn = joined("row-a", 1000);
  core.tick(1020, *rec);
  const uint32_t gen = rec->lastOf(wl_ToRow_show_tag)->body.show.gen;
  shown(conn, core.rows[0].text.renderId, gen, 1100);
  core.closed(conn, WlCloseReason::Lost, 2000);
  rec->written.clear();

  joined("row-a", 3000, SESSION, gen);
  for (uint32_t t = 3020; t < 3200; t += 20) core.tick(t, *rec);
  TEST_ASSERT_EQUAL(0, rec->count(wl_ToRow_show_tag));
  TEST_ASSERT_TRUE(wallRowTextApplied(core.rows[0].text));
  TEST_ASSERT_TRUE(WlLinkState::Up == wallRowLinkState(core.rows[0].contact, core.rows[0].text, 3200));
}

static void test_a_reconnect_after_a_missed_text_sends_it_with_its_gen() {
  core.setText(0, "OLD", 80, 0);
  const int conn = joined("row-a", 1000);
  core.tick(1020, *rec);
  const uint32_t oldGen = core.rows[0].text.gen;
  shown(conn, core.rows[0].text.renderId, oldGen, 1100);
  core.closed(conn, WlCloseReason::Lost, 2000);
  core.setText(0, "NEW", 80, 0);  // while the row was away
  rec->written.clear();

  const int again = joined("row-a", 3000, SESSION, oldGen);
  TEST_ASSERT_TRUE(WlLinkState::Recovering ==
                   wallRowLinkState(core.rows[0].contact, core.rows[0].text, 3000));
  core.tick(3020, *rec);
  TEST_ASSERT_EQUAL(1, rec->count(wl_ToRow_show_tag));
  const wl_Show& show = rec->lastOf(wl_ToRow_show_tag)->body.show;
  TEST_ASSERT_EQUAL_STRING("NEW", show.text);
  TEST_ASSERT_EQUAL_UINT32(core.rows[0].text.gen, show.gen);
  TEST_ASSERT_EQUAL_UINT64(0, show.commit_at_ms);  // flips on arrival
  shown(again, show.render_id, show.gen, 3100);
  TEST_ASSERT_TRUE(wallRowTextApplied(core.rows[0].text));
}

static void test_a_resend_keeps_the_gen_of_the_desired_state() {
  core.setText(0, "HELLO", 80, 0);
  const int conn = joined("row-a", 1000);
  core.tick(1020, *rec);
  const uint32_t gen = core.rows[0].text.gen;
  core.closed(conn, WlCloseReason::Lost, 2000);
  rec->written.clear();
  joined("row-a", 3000);  // the row restarted: it holds nothing
  core.tick(3020, *rec);
  TEST_ASSERT_EQUAL(1, rec->count(wl_ToRow_show_tag));
  TEST_ASSERT_EQUAL_UINT32(gen, rec->lastOf(wl_ToRow_show_tag)->body.show.gen);
}

static void test_an_old_row_is_sent_the_text_at_every_connection_and_counts_by_render_id() {
  core.setText(0, "HELLO", 80, 0);
  for (int i = 0; i < 3; i++) {
    rec->written.clear();
    const uint32_t at = 1000 + (uint32_t)i * 10000;
    const int conn = joined("row-a", at);  // no applied state in its Hello
    core.tick(at + 20, *rec);
    TEST_ASSERT_EQUAL(1, rec->count(wl_ToRow_show_tag));
    const uint32_t renderId = rec->lastOf(wl_ToRow_show_tag)->body.show.render_id;
    TEST_ASSERT_FALSE(wallRowTextApplied(core.rows[0].text));
    shown(conn, renderId, 0, at + 100);  // an old row's Shown has no gen
    TEST_ASSERT_TRUE(wallRowTextApplied(core.rows[0].text));
    core.closed(conn, WlCloseReason::ClosedByPeer, at + 200);
  }
}

static void test_a_shown_for_an_older_gen_does_not_count() {
  core.setText(0, "ONE", 80, 0);
  const int conn = joined("row-a", 1000);
  core.tick(1020, *rec);
  const uint32_t oldGen = core.rows[0].text.gen;
  core.setText(0, "TWO", 80, 0);
  core.tick(1040, *rec);
  shown(conn, core.rows[0].text.renderId, oldGen, 1100);
  TEST_ASSERT_FALSE(wallRowTextApplied(core.rows[0].text));
  shown(conn, core.rows[0].text.renderId, core.rows[0].text.gen, 1120);
  TEST_ASSERT_TRUE(wallRowTextApplied(core.rows[0].text));
}

static void test_gens_keep_rising_through_a_table_change() {
  core.setText(0, "HELLO", 80, 0);
  core.setText(1, "WORLD", 80, 0);
  const uint32_t before = core.rows[1].text.gen;
  core.reset(*rec);  // row indexes may now be other boards
  core.setText(0, "WORLD", 80, 0);
  TEST_ASSERT_TRUE(core.rows[0].text.gen > before);
  // The board that held gen `before` at place 1 is now place 0: it is sent
  // the text, not skipped as already holding it.
  joined("row-a", 1000, SESSION, before);
  core.tick(1020, *rec);
  TEST_ASSERT_EQUAL(1, rec->count(wl_ToRow_show_tag));
}

static void test_a_written_job_is_not_written_again_after_a_reconnect() {
  const int conn = joined("row-a", 1000);
  wl_Op op = wl_Op_init_zero;
  op.op_id = 41;
  op.opcode = wl_OpCode_OPC_HOME;
  op.address = 3;
  TEST_ASSERT_TRUE(core.startJob(0, op, 1000));
  core.tick(1020, *rec);
  TEST_ASSERT_EQUAL(1, rec->count(wl_ToRow_op_tag));
  core.closed(conn, WlCloseReason::Lost, 2000);
  for (int i = 0; i < 3; i++) {
    const uint32_t at = 3000 + (uint32_t)i * 5000;
    const int again = joined("row-a", at);  // the same boot id
    core.tick(at + 20, *rec);
    core.closed(again, WlCloseReason::Lost, at + 1000);
  }
  TEST_ASSERT_EQUAL(1, rec->count(wl_ToRow_op_tag));
}

static void test_the_master_names_why_a_row_was_lost_and_counts_flapping() {
  const int conn = joined("row-a", 1000);
  core.tick(1000 + WALL_LINK_LOST_MS, *rec);  // silent: closed
  TEST_ASSERT_EQUAL(-1, core.rows[0].conn);
  TEST_ASSERT_TRUE(WlCloseReason::NotHeard == core.rows[0].contact.health.lastClose);
  (void)conn;
  for (int i = 0; i < 2; i++) {
    const int again = joined("row-a", 40000 + (uint32_t)i * 1000);
    core.closed(again, WlCloseReason::ClosedByPeer, 40500 + (uint32_t)i * 1000);
  }
  TEST_ASSERT_TRUE(WlCloseReason::ClosedByPeer == core.rows[0].contact.health.lastClose);
  joined("row-a", 45000);
  TEST_ASSERT_TRUE(WlLinkState::Degraded ==
                   wallRowLinkState(core.rows[0].contact, core.rows[0].text, 45000));
  // A connection that never said Hello is nobody's: no row's health moves.
  const uint32_t closes = core.rows[0].contact.health.closes;
  const int stranger = core.accept(46000, *rec);
  core.closed(stranger, WlCloseReason::Lost, 46100);
  TEST_ASSERT_EQUAL_UINT32(closes, core.rows[0].contact.health.closes);
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_a_row_takes_a_new_session_or_a_higher_gen_only);
  RUN_TEST(test_a_stale_or_duplicate_show_across_a_reconnect_is_not_applied);
  RUN_TEST(test_a_legacy_master_is_judged_by_render_id_and_leaves_nothing_held);
  RUN_TEST(test_a_forgotten_text_is_taken_again);
  RUN_TEST(test_a_row_that_forgot_what_it_told_its_master_dials_again);
  RUN_TEST(test_the_master_resends_only_when_the_row_holds_something_else);
  RUN_TEST(test_a_jobs_end_goes_only_to_the_session_that_asked);
  RUN_TEST(test_three_closes_in_ten_minutes_make_a_working_link_degraded);
  RUN_TEST(test_a_new_window_starts_after_the_old_one_ran_out);
  RUN_TEST(test_closes_before_the_greeting_are_named_but_not_counted);
  RUN_TEST(test_every_reason_and_state_has_a_name);
  RUN_TEST(test_welcome_carries_the_session_and_show_its_gen);
  RUN_TEST(test_gen_rises_with_a_new_text_and_stays_with_the_same);
  RUN_TEST(test_a_reconnect_with_the_desired_state_held_sends_no_show);
  RUN_TEST(test_a_reconnect_after_a_missed_text_sends_it_with_its_gen);
  RUN_TEST(test_a_resend_keeps_the_gen_of_the_desired_state);
  RUN_TEST(test_an_old_row_is_sent_the_text_at_every_connection_and_counts_by_render_id);
  RUN_TEST(test_a_shown_for_an_older_gen_does_not_count);
  RUN_TEST(test_gens_keep_rising_through_a_table_change);
  RUN_TEST(test_a_written_job_is_not_written_again_after_a_reconnect);
  RUN_TEST(test_the_master_names_why_a_row_was_lost_and_counts_flapping);
  return UNITY_END();
}
