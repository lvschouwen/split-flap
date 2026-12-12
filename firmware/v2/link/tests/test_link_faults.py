"""Fault injection on the wall link (#690): production master code against a
modelled row, over a deterministic transport. See linksim.py for what is real
and what is simulated. Every transport fault here is SIMULATED.

xfail(strict) marks a scenario that fails on today's code for the named issue:
the lane that fixes it must flip it (a strict xfail that passes fails the run).
"""
import pytest

pytest.importorskip("grpc_tools", reason="needs grpcio-tools to generate the Python protobuf module")

import linksim as ls  # noqa: E402
import wall_link_io as io  # noqa: E402
from linksim import World  # noqa: E402

MIN = 60_000


@pytest.fixture(scope="session")
def built(tmp_path_factory):
    try:
        return ls.build(tmp_path_factory.mktemp("linksim"))
    except ls.NanopbMissing as error:
        pytest.skip(str(error))


@pytest.fixture
def make(built):
    lib, pb = built

    def _make(rows=1, **kw):
        return World(lib, pb, rows=rows, **kw)
    return _make


def known_gap(issue):
    return pytest.mark.xfail(strict=True, raises=AssertionError, reason=issue)


def settle(w, ms=15_000):
    w.run(ms)
    assert w.rows[0].welcomed and w.reach(0) == "up"


# ---- control: no fault -------------------------------------------------------------


def test_control_clock_row_is_on_time_every_minute(make):
    w = make()
    settle(w)
    w.run(8 * MIN)
    row = w.rows[0]
    assert w.minute_report(row, 15_000, w.now) == []
    assert row.connect_count == 1 and row.drop_count == 0
    assert w.blank_after(row, 0) == []
    # one render per minute plus the first: nothing repainted twice
    assert len(row.renders) == 1 + 8 or len(row.renders) == 1 + 9
    assert w.reach(0) == "up"


# ---- the observed stall: a 2-3 s hole every 67.5 s ------------------------------------


@pytest.mark.parametrize("hole_ms", [2000, 3000])
def test_periodic_stall_keeps_the_connection_and_the_master_belief(make, hole_ms):
    """Short stalls trip no 25/30 s mark: one connection, row never lost."""
    w = make()
    w.net.periodic_blackhole(20_000, 67_500, hole_ms, 12 * MIN)
    settle(w, 19_000)
    seen = set()
    while w.now < 12 * MIN:
        w.run(w.now + 1000)
        seen.add(w.reach(0))
    row = w.rows[0]
    assert row.connect_count == 1 and row.drop_count == 0
    assert seen == {"up"}
    assert w.master_row(0)["hellos"] == 1
    assert w.blank_after(row, 0) == []


def test_two_second_stall_fits_inside_the_clock_lead(make):
    """The master hands a minute over 2-3 s ahead; a 2 s hole cannot make it late."""
    w = make()
    w.net.periodic_blackhole(20_000, 67_500, 2000, 12 * MIN)
    w.run(12 * MIN)
    assert w.minute_report(w.rows[0], 20_000, w.now) == []


@known_gap("#692")
def test_three_second_stall_never_shows_a_stale_minute(make):
    """A 3 s hole over the hand-over delivers the minute after its flip instant: the
    row shows the old minute until then. The row's own timebase must own the minute."""
    w = make()
    w.net.periodic_blackhole(20_000, 67_500, 3000, 12 * MIN)
    w.run(12 * MIN)
    assert w.minute_report(w.rows[0], 20_000, w.now) == []


# ---- plain blackhole ------------------------------------------------------------------


def test_short_blackhole_is_absorbed(make):
    w = make()
    settle(w)
    w.net.blackhole(w.now + 1000, w.now + 11_000)
    w.run(w.now + 40_000)
    row = w.rows[0]
    assert row.drop_count == 0 and row.connect_count == 1
    assert w.reach(0) == "up" and w.blank_after(row, 0) == []


def test_long_blackhole_reconnects_once_and_converges(make):
    w = make()
    settle(w)
    start = w.now + 5_000
    w.net.blackhole(start, start + 50_000)
    w.run(start + 50_000 + 30_000)
    row = w.rows[0]
    assert w.reach(0) == "up" and row.welcomed
    assert row.connect_count == 2  # one redial, no storm
    assert w.blank_after(row, 0) == []
    assert row.display_at(w.now) == ls.minute_text(ls.epoch_ms(w.now))


@known_gap("#692")
def test_clock_row_has_no_stale_minute_through_an_outage(make):
    w = make()
    settle(w)
    start = w.now + 5_000
    w.net.blackhole(start, start + 100_000)
    w.run(start + 100_000 + 30_000)
    assert w.minute_report(w.rows[0], start, w.now) == []


# ---- latency, short holds, partial delivery -----------------------------------------------


def test_latency_inside_the_lead_is_invisible(make):
    w = make()
    w.net.latency = {"m2r": 1500, "r2m": 1500}
    w.run(6 * MIN)
    assert w.minute_report(w.rows[0], 20_000, w.now) == []
    assert w.rows[0].drop_count == 0


def test_tcp_retransmit_sized_holds_are_invisible(make):
    w = make()
    w.net.periodic_blackhole(10_000, 5_300, 1200, 8 * MIN)
    w.run(8 * MIN)
    row = w.rows[0]
    assert w.minute_report(row, 20_000, w.now) == []
    assert row.drop_count == 0 and w.reach(0) == "up"


def test_messages_arriving_a_few_bytes_at_a_time_are_framed_correctly(make):
    w = make()
    w.net.chunk = 3  # partial reads, both ways, through the production reader
    w.run(5 * MIN)
    row = w.rows[0]
    assert row.drop_count == 0 and row.connect_count == 1
    assert w.minute_report(row, 30_000, w.now) == []
    assert w.master_row(0)["applied"] == 1


def test_a_frame_cut_by_a_reset_applies_nothing_and_the_text_returns(make):
    w = make(clock=False)
    w.lib.sh_set_text(0, b"AAAAA", 80, 0)
    settle(w)
    row = w.rows[0]
    assert row.display == "AAAAA"
    w.inject_to_row(row, partial=6, show=w.pb.Show(render_id=900, text="HALF!"))
    w.reset_conn(row)
    w.run(w.now + 20_000)
    assert "HALF!" not in [t for _, t, _ in row.timeline]
    assert row.connect_count == 2 and w.reach(0) == "up"
    assert row.display == "AAAAA"
    assert w.master_row(0)["applied"] == 1


def test_a_half_message_from_the_row_leaves_the_master_with_no_phantom(make):
    w = make(clock=False)
    w.lib.sh_set_text(0, b"AAAAA", 80, 0)
    settle(w)
    row = w.rows[0]
    status = io.frame(w.pb.ToMaster(status=w.pb.Status(up_s=5, heap=1)))
    w.inject_to_master(row, status[:4])
    row.reboot(w.now)  # the row dies mid-message: FIN after the cut frame
    w.run(w.now + 20_000)
    m = w.master_row(0)
    assert m["hellos"] == 2 and m["restarts"] == 1
    assert w.reach(0) == "up" and m["applied"] == 1 and m["conn"] >= 0
    assert w.rows[0].display == "AAAAA"


# ---- asymmetric stall, one-way ----------------------------------------------------------


def test_row_to_master_stall_inside_the_lost_mark_is_absorbed(make):
    w = make()
    settle(w)
    w.net.blackhole(w.now + 1000, w.now + 21_000, dirs="r2m")
    w.run(w.now + 60_000)
    assert w.rows[0].drop_count == 0 and w.master_row(0)["hellos"] == 1


def test_row_to_master_stall_past_the_lost_mark_ends_in_one_clean_redial(make):
    w = make()
    settle(w)
    start = w.now + 1000
    w.net.blackhole(start, start + 50_000, dirs="r2m")
    w.run(start + 50_000 + 30_000)
    row, m = w.rows[0], w.master_row(0)
    assert "not heard from" in w.notes()
    assert w.reach(0) == "up" and row.welcomed
    assert row.connect_count <= 3  # bounded, not a storm
    assert row.display_at(w.now) == ls.minute_text(ls.epoch_ms(w.now))
    assert w.blank_after(row, 0) == []


# ---- backpressure -------------------------------------------------------------------------


def test_a_row_that_does_not_read_gets_the_latest_text_only(make):
    w = make(clock=False)
    w.lib.sh_set_text(0, b"AAAAA", 80, 0)
    settle(w)
    row = w.rows[0]
    shows_before = len(row.shows)
    w.lib.sh_set_room(row.sock.mconn, 0)  # SIMULATED: the row's receive window is closed
    for text in (b"BBBBB", b"CCCCC", b"DDDDD"):
        w.run(w.now + 5000)
        w.lib.sh_set_text(0, text, 80, 0)
    assert w.master_row(0)["pending"] == 1  # one text waits, nothing queues behind it
    w.lib.sh_set_room(row.sock.mconn, -1)
    w.run(w.now + 5000)
    assert [t for _, _, t, _ in row.shows[shows_before:]] == ["DDDDD"]
    assert row.display == "DDDDD" and w.master_row(0)["applied"] == 1


# ---- restarts, duplicates, stale state --------------------------------------------------


def test_the_same_text_after_a_reconnect_moves_no_flap(make):
    w = make(clock=False)
    w.lib.sh_set_text(0, b"AAAAA", 80, 0)
    settle(w)
    row = w.rows[0]
    painted = len(row.renders)
    for _ in range(3):
        w.reset_conn(row)
        w.run(w.now + 12_000)
    assert row.welcomed and row.connect_count == 4
    assert len(row.renders) == painted  # an identical Show must not repaint the flaps


def test_a_stale_generation_replayed_after_a_reconnect_is_not_applied(make):
    w = make(clock=False)
    w.lib.sh_set_text(0, b"AAAAA", 80, 0)
    settle(w)
    row = w.rows[0]
    w.inject_to_row(row, show=w.pb.Show(render_id=50, gen=7, text="NEWER"))
    w.run(w.now + 2000)
    assert row.display == "NEWER"
    w.reset_conn(row)
    w.run(w.now + 3000)
    # SIMULATED replay: an old frame (gen 6) surfaces on the new connection
    w.inject_to_row(row, show=w.pb.Show(render_id=51, gen=6, text="STALE"))
    w.run(w.now + 2000)
    assert "STALE" not in [t for _, t, _ in row.timeline]


def test_a_reconnect_resends_only_when_the_applied_gen_differs(make):
    w = make(clock=False)
    w.lib.sh_set_text(0, b"AAAAA", 80, 0)
    settle(w)
    row = w.rows[0]

    def reconnect():
        seen, connects = len(row.shows), row.connect_count
        w.run(w.now + 12_000)
        assert row.connect_count == connects + 1 and w.master_row(0)["applied"] == 1
        return [(text, gen) for _, _, text, gen in row.shows[seen:]]

    w.reset_conn(row)
    assert reconnect() == []  # the row reports the desired gen: nothing is sent
    w.reset_conn(row)
    w.lib.sh_set_text(0, b"BBBBB", 80, 0)  # changed as the stream dies
    sent = reconnect()
    assert [text for text, _ in sent] == ["BBBBB"] and row.display == "BBBBB"
    row.reboot(w.now)  # holds nothing: the same gen again
    assert reconnect() == sent
    painted = len(row.renders)
    w.restart_master()  # another session numbers anew: sent again, no flap moves
    w.lib.sh_set_text(0, b"BBBBB", 80, 0)
    assert [text for text, _ in reconnect()] == ["BBBBB"]
    assert len(row.renders) == painted


def test_a_text_the_row_gave_up_for_its_clock_comes_back(make):
    w = make(clock=False)
    w.lib.sh_set_text(0, b"AAAAA", 80, 0)
    settle(w)
    row = w.rows[0]
    start = w.now + 1000
    w.net.blackhole(start, start + 200_000)
    w.run(start + 200_000)
    assert row.display != "AAAAA"  # the fallback clock took the flaps
    w.run(w.now + 30_000)
    assert row.welcomed and row.display == "AAAAA" and w.master_row(0)["applied"] == 1


def test_master_restart_converges_without_a_blank(make):
    w = make()
    settle(w)
    w.run(w.now + 20_000)
    w.restart_master()
    w.run(w.now + 40_000)
    row = w.rows[0]
    assert row.welcomed and w.reach(0) == "up"
    assert row.connect_count == 2
    assert w.blank_after(row, 0) == []
    assert row.display_at(w.now) == ls.minute_text(ls.epoch_ms(w.now))


def test_row_restart_keeps_the_flaps_and_the_master_sees_the_restart(make):
    w = make()
    settle(w)
    row = w.rows[0]
    shown = row.display
    w.run(w.now + 7000)
    row.reboot(w.now)
    assert row.display == shown  # the units hold their flaps while the row boots
    w.run(w.now + 25_000)
    m = w.master_row(0)
    assert m["hellos"] == 2 and m["restarts"] == 1 and w.reach(0) == "up"
    assert row.display_at(w.now) == ls.minute_text(ls.epoch_ms(w.now))
    assert w.blank_after(row, 0) == []


# ---- several rows, one unhealthy -----------------------------------------------------------


def test_one_unhealthy_row_does_not_disturb_the_others(make):
    w = make(rows=3)
    w.run(15_000)
    w.net.blackhole(20_000, 4 * MIN, row="row-b")
    w.run(4 * MIN)
    a, b, c = w.rows
    assert w.minute_report(a, 20_000, w.now) == [] and w.minute_report(c, 20_000, w.now) == []
    assert a.drop_count == 0 and c.drop_count == 0
    assert (w.reach(0), w.reach(1), w.reach(2)) == ("up", "lost", "up")
    assert b.drop_count <= 25  # redials back off, they do not hammer
    w.run(4 * MIN + 40_000)
    assert w.reach(1) == "up" and b.display_at(w.now) == ls.minute_text(ls.epoch_ms(w.now))


# ---- address change, outages ---------------------------------------------------------------


def test_a_row_back_from_another_address_is_taken_once_the_old_socket_ages_out(make):
    w = make(clock=False)
    w.lib.sh_set_text(0, b"AAAAA", 80, 0)
    settle(w)
    w.dhcp_change(w.rows[0])
    start = w.now
    w.run(start + 60_000)
    row = w.rows[0]
    assert "its row is connected from another address" in w.notes()
    assert row.welcomed and w.reach(0) == "up"
    assert w.master_row(0)["hellos"] == 2
    assert row.display == "AAAAA"


@known_gap("#692")
def test_a_clock_row_shows_no_stale_minute_through_an_address_change(make):
    w = make()
    settle(w)
    w.run(75_000)  # the boundary at 90 s falls inside the ~30 s the old socket holds the place
    w.dhcp_change(w.rows[0])
    w.run(w.now + 60_000)
    assert w.minute_report(w.rows[0], 75_000, w.now) == []


def test_ap_outage_longer_than_the_grace_recovers_with_the_current_minute(make):
    """SIMULATED as a two-way blackhole (no WiFi driver): both ends time out, one redial."""
    w = make()
    settle(w)
    start = w.now + 1000
    w.net.blackhole(start, start + 200_000)
    w.run(start + 200_000 + 30_000)
    row = w.rows[0]
    assert row.welcomed and w.reach(0) == "up"
    assert row.display_at(w.now) == ls.minute_text(ls.epoch_ms(w.now))
    assert w.blank_after(row, start) == []  # no blank, even through the 120 s mark


# ---- OTA download cut by connectivity loss (master side only) ---------------------------------


def test_a_row_mid_download_is_not_written_off_for_silence_but_is_after_a_reset(make):
    w = make(clock=False)
    w.lib.sh_set_text(0, b"AAAAA", 80, 0)
    settle(w)
    row = w.rows[0]
    row.send(w.now, update_state=w.pb.UpdateState(rev="x", phase=0))  # UPDATE_DOWNLOADING
    w.run(w.now + 1000)
    assert w.master_row(0)["busy"] == 1
    start = w.now
    w.net.blackhole(start, start + 100_000)
    w.run(start + 25_000)
    assert w.reach(0) == "busy"  # silence is expected while it downloads
    w.run(start + 100_000 + 30_000)  # the stream died (keepalive model), the row redialled
    m = w.master_row(0)
    assert row.welcomed and m["busy"] == 0 and w.reach(0) == "up"
    w.lib.sh_set_text(0, b"BBBBB", 80, 0)
    w.run(w.now + 3000)
    assert row.display == "BBBBB"
