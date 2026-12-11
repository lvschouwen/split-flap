"""Fault injection on the wall link (#690): production master code against a
modelled row, over a deterministic transport. See linksim.py for what is real
and what is simulated. Every transport fault here is SIMULATED.

xfail(strict) marks a scenario that fails on today's code for the named issue:
the lane that fixes it must flip it (a strict xfail that passes fails the run).
"""
import pytest

pytest.importorskip("grpc_tools", reason="needs grpcio-tools to generate the Python protobuf module")

import linksim as ls  # noqa: E402
from linksim import World  # noqa: E402

MIN = 60_000


@pytest.fixture(scope="session")
def built(tmp_path_factory):
    return ls.build(tmp_path_factory.mktemp("linksim"))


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
