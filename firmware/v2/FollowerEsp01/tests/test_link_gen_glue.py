"""Source gate (#689): the row's glue around the wall's desired state. The
rules are ../link/WallLinkGen.h and FollowerPolicy.h followerFrameUnchanged,
natively tested; this pins that the row uses them where it must: a text is
taken by (session, gen) and reported in Hello, it is forgotten whenever the
flaps stop showing it, the same text moves no flap, a job's end goes only to
the master session that asked, and the same pairing reaches no flash write."""
import re
from pathlib import Path

TREE = Path(__file__).resolve().parent.parent


def _code(name: str) -> str:
    return re.sub(r"//[^\n]*", "", (TREE / name).read_text())


def _body(code: str, signature: str) -> str:
    body = code[code.index(signature):]
    return body[:body.index("\n}\n")]


def test_a_show_is_judged_by_session_and_gen_and_answered_with_its_gen() -> None:
    link = _code("FollowerLink.cpp")
    show = _body(link, "void handleShow(const wl_Show& s) {")
    assert "clusterJudgeShow(linkSession, s.gen)" in show
    assert "clusterHandleShow(linkSession, s.gen," in show
    assert "clusterHandleRender(bootId + connectCount, s.render_id" in show  # legacy path
    assert "out.body.shown.gen = s.gen;" in show
    handle = _body(link, "void handle(const wl_ToRow& m, const FollowerClusterView& view) {")
    assert "linkSession = m.body.welcome.session;" in handle
    assert "handleShow(m.body.show);" in handle
    assert handle.index("clusterHandlePing();") < handle.index("handleShow(m.body.show);")


def test_hello_reports_what_the_row_holds() -> None:
    link = _code("FollowerLink.cpp")
    hello = _body(link, "void sendHello() {")
    assert "toldHeld = clusterShowHeld();" in hello
    assert "h.applied_session = toldHeld.session;" in hello
    assert "h.applied_gen = toldHeld.gen;" in hello
    show = _body(link, "void handleShow(const wl_Show& s) {")
    assert "if (send()) toldHeld = clusterShowHeld();" in show
    assert "toldHeld = WlShowHeld{};" in _body(link, "void drop(const __FlashStringHelper* why")


def test_a_row_that_forgot_what_it_told_dials_again_before_anything_else() -> None:
    tick = _body(_code("FollowerLink.cpp"), "void welcomedTick(const FollowerClusterView& view) {")
    redial = tick.index("if (wlRowMustRedial(toldHeld, clusterShowHeld())) {")
    assert redial < tick.index("if (!welcomed) {")
    assert "WlCloseReason::Resync" in tick[redial:tick.index("if (!welcomed) {")]
    taken = _body(_code("FollowerCluster.cpp"), "bool clusterHandleShow(")
    assert "if (!rescueActive()) wlRowNoteTaken(heldShow, session, gen);" in taken


def test_the_held_text_is_forgotten_whenever_the_flaps_stop_showing_it() -> None:
    cluster = _code("FollowerCluster.cpp")
    phase = _body(cluster, "static void clusterBookkeepingTick() {")
    assert "if (followerPhaseShowsBlank(policyState.phase)) wlRowForget(heldShow);" in phase
    loop = _body(cluster, "void clusterLoopTick() {")
    rescue = loop[loop.index("if (rescueActive()) {"):loop.index("return;", loop.index("if (rescueActive()) {"))]
    assert "wlRowForget(heldShow);" in rescue
    assert "wlRowForget(heldShow);" in _body(cluster, "void clusterHandleLeave() {")
    pair = _body(cluster, "void clusterPair(const String& masterId, const String& masterHost) {")
    other = pair[pair.index("if (leaderName != masterId) {"):pair.index("leaderName = masterId;")]
    assert "wlRowForget(heldShow);" in other
    legacy = _body(cluster, "ClusterRenderVerdict clusterHandleRender(")
    assert "wlRowForget(heldShow);" in legacy
    taken = _body(cluster, "bool clusterHandleShow(")
    assert taken.index("clusterFollowerContact(policyState, millis())") < taken.index("stageRender(")


def test_the_same_text_moves_no_flap() -> None:
    loop = _body(_code("FollowerCluster.cpp"), "void clusterLoopTick() {")
    drain = loop[loop.index("String text = renderText;"):]
    assert drain.index("if (busShowsFrame(text)) {") < drain.index("busShowSegment(text, speed);")
    render = _code("FollowerBusRender.cpp")
    shows = _body(render, "bool busShowsFrame(const String& segment) {")
    assert "!lastFrameValid || reshowPending" in shows
    assert "followerFrameUnchanged(lastFrameClean," in shows
    # The units themselves are asked before nothing is written.
    assert shows.index("followerFrameUnchanged(") < shows.index("unitReadDisplayedLetter(unitBus,")
    assert "if (shown != (int)flapLetterOrBlank(c)) return false;" in shows
    segment = _body(render, "void busShowSegment(const String& segment, int webSpeed) {")
    assert segment.index("lastFrameClean = true;") < segment.index("writeToUnit(i, letter, speed);")
    assert "lastFrameClean = false;" in _body(render, "static int writeToUnit(")
    jobs = _body(_code("FollowerUnitJobs.cpp"), "static void executeStagedOp() {")
    assert jobs[jobs.index("{") + 1:].lstrip().startswith("busFrameUnsure();")


def test_a_jobs_end_goes_only_to_the_session_that_asked() -> None:
    link = _code("FollowerLink.cpp")
    assert "linkOp.session = linkSession;" in _body(link, "void handleOp(const wl_Op& o) {")
    tick = _body(link, "void opTick() {")
    assert tick.index("OpResultState::Pending) return;") \
        < tick.index("wlOpReportOwed(linkOp.session, linkSession)") < tick.index("bool sent = false;")


def test_the_same_pairing_reaches_no_flash_write() -> None:
    persist = _body(_code("FollowerCluster.cpp"), "static void persistMembership() {")
    assert persist.index("if (!followerMembershipChanged(stored, blob)) return;") \
        < persist.index("EEPROM.write(i, blob[i]);") < persist.index("EEPROM.commit();")
    web = _code("FollowerWeb.cpp")
    pair = web[web.index('server.on("/pair", HTTP_POST'):]
    same = pair[pair.index("case PairVerdict::Same:"):]
    same = same[:same.index("}")]
    assert "clusterPair(" not in same


def test_every_close_names_its_reason() -> None:
    link = _code("FollowerLink.cpp")
    drop = _body(link, "void drop(const __FlashStringHelper* why, FollowerLinkClose kind, WlCloseReason reason) {")
    assert "wlHealthNoteClose(health, reason, welcomed, millis());" in drop
    assert drop.index("wlHealthNoteClose(") < drop.index("welcomed = false;")
    calls = re.findall(r"\bdrop\(F\([^;]*;", link)
    assert calls and all("WlCloseReason::" in c for c in calls), calls


def test_a_welcome_with_a_held_text_checks_the_units_once() -> None:
    """A Nano that reset on its own (no bus death, no rescue) is not re-shown
    by the bus paths, and the master sends nothing to a row holding its text."""
    cluster = _code("FollowerCluster.cpp")
    joined = _body(cluster, "void clusterMasterConnected(uint32_t epoch) {")
    assert "if (followerWelcomeCheckDue(heldShow.gen)) frameCheckDue = true;" in joined
    check = _body(cluster, "static void frameCheckTick() {")
    assert "followerFrameCheckStep(unitsFree, unitsFree && busUnitsShowLastFrame())" in check
    assert check.index("FollowerFrameCheck::Wait) return;") < check.index("frameCheckDue = false;\n  if (step")
    assert "busReshowLastFrame();" in check[check.index("FollowerFrameCheck::Reshow"):]
    loop = _body(cluster, "void clusterLoopTick() {")
    assert loop.index("frameCheckTick();") < loop.index("String text = renderText;")
    render = _code("FollowerBusRender.cpp")
    assert "return lastFrameValid && busShowsFrame(lastFrame);" in _body(render, "bool busUnitsShowLastFrame() {")
