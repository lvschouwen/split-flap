"""Deterministic wall-link fault injection (#690).

What runs for real: the master end. `shim/link_shim.cpp` wraps the production
WallLinkCore (connections, Hello, text, timers), WallShowPolicy.h's clock
target and WallLinkStream.h's framing; the row end's decisions come from the
production pure headers (FollowerLinkPolicy.h, ClusterMemberPhase.h,
FollowerClock.h, WallLinkGen.h, FollowerPolicy.h) through the same shim. What is Python: the sequencing of the
row board's glue (RowModel mirrors FollowerLink.cpp and FollowerCluster.cpp,
cited per method), the virtual clock, and the transport.

Not modelled: units that change on their own (so the row's one unit check
after a Welcome never finds anything), rescue mode, and re-pairing.

Simulated transport faults (not WiFi-driver behaviour): the transport is a
reliable ordered byte stream, as TCP is. A blackhole HOLDS bytes and delivers
them when it ends; nothing is dropped from the middle of a stream. A stream
ends in a reset only through a declared model rule (KEEPALIVE_DEAD_MS of a
two-way blackhole, a restart, a vanished socket). Duplicates are
application-level (a replayed frame is injected explicitly).
"""
from __future__ import annotations

import ctypes
import subprocess
import sys
import time
from pathlib import Path

import wall_link_io as io

LINK = Path(__file__).resolve().parents[1]
V2 = LINK.parent
STEP_MS = 50
EPOCH0_MS = 1_800_000_000_000 - (1_800_000_000_000 % 60000) + 30000  # mid-minute
WIDTH = 5
TAG = {"hello": 1, "pong": 2}  # replaced by the generated module's own numbers below
APPLY, DUPLICATE, LEGACY = 0, 1, 2  # WlShowVerdict


def epoch_ms(now: int) -> int:
    return EPOCH0_MS + now


def minute_text(epoch_ms_: int) -> str:
    t = time.gmtime(epoch_ms_ // 1000)
    return f"{t.tm_hour:02d}:{t.tm_min:02d}"


# ---- build ---------------------------------------------------------------------


class NanopbMissing(Exception):
    pass


def build(out: Path):
    """Compile the shim against the pinned nanopb runtime (Master/.pio/libdeps/native)."""
    master = V2 / "Master"
    nanopb = master / ".pio/libdeps/native/Nanopb"
    if not (nanopb / "pb_decode.c").exists():
        # The master step of scripts/check.sh installs the pinned Nanopb; tests never
        # install or fetch anything themselves.
        raise NanopbMissing(f"pinned Nanopb not installed at {nanopb}: run the Master native step first")
    gen = out / "gen"
    gen.mkdir(parents=True, exist_ok=True)
    subprocess.run([sys.executable, str(nanopb / "generator/nanopb_generator.py"), "-I", str(LINK),
                    "-D", str(gen), "-f", str(LINK / "wall_link.options"), str(LINK / "wall_link.proto")],
                   check=True, capture_output=True)
    subprocess.run([sys.executable, "-m", "grpc_tools.protoc", f"--proto_path={LINK}",
                    f"--python_out={out}", "wall_link.proto"], check=True)
    so = out / "link_shim.so"
    subprocess.run(["g++", "-std=gnu++17", "-shared", "-fPIC", "-O1",
                    "-I", str(master), "-I", str(V2 / "FollowerEsp01"), "-I", str(V2 / "shared"),
                    "-I", str(LINK), "-I", str(nanopb), "-I", str(gen),
                    str(LINK / "tests/shim/link_shim.cpp"), str(gen / "wall_link.pb.c"),
                    *(str(nanopb / f"{n}.c") for n in ("pb_encode", "pb_decode", "pb_common")),
                    "-o", str(so)], check=True, capture_output=True)
    sys.path.insert(0, str(out))
    import wall_link_pb2 as pb  # noqa: E402
    return load(so), pb


def load(so: Path):
    lib = ctypes.CDLL(str(so))
    u32, u64, i64 = ctypes.c_uint32, ctypes.c_uint64, ctypes.c_int64
    sig = {
        "sh_accept": (ctypes.c_int, [u32, ctypes.c_int]),
        "sh_closed": (None, [ctypes.c_int]),
        "sh_bytes": (None, [ctypes.c_int, ctypes.c_char_p, ctypes.c_size_t, u32]),
        "sh_tick": (None, [u32]),
        "sh_take": (ctypes.c_size_t, [ctypes.c_int, ctypes.c_char_p, ctypes.c_size_t]),
        "sh_master_closed": (ctypes.c_int, [ctypes.c_int]),
        "sh_set_room": (None, [ctypes.c_int, i64]),
        "sh_set_text": (None, [ctypes.c_int, ctypes.c_char_p, u32, u64]),
        "sh_set_config": (None, [ctypes.c_int, ctypes.c_char_p]),
        "sh_row": (None, [ctypes.c_int, u32, ctypes.POINTER(i64)]),
        "sh_message_count": (ctypes.c_int, [ctypes.c_int, ctypes.c_int]),
        "sh_note_count": (ctypes.c_int, []),
        "sh_note": (ctypes.c_int, [ctypes.c_int, ctypes.c_char_p, ctypes.c_int]),
        "sh_clock_target": (None, [u64, ctypes.POINTER(u64), ctypes.POINTER(u64)]),
        "sh_const": (u32, [ctypes.c_char_p]),
        "sh_backoff": (u32, [u32]),
        "sh_master_silent": (ctypes.c_int, [u32, u32]),
        "sh_master_accepted": (ctypes.c_int, [ctypes.c_char_p, ctypes.c_char_p]),
        "sh_cf_boot": (None, [ctypes.c_int, u32, ctypes.c_int]),
        "sh_cf_join": (None, [ctypes.c_int, u32, u32]),
        "sh_cf_contact": (ctypes.c_int, [ctypes.c_int, u32]),
        "sh_cf_accept": (ctypes.c_int, [ctypes.c_int, u32, u32, u32]),
        "sh_cf_tick": (ctypes.c_int, [ctypes.c_int, u32]),
        "sh_cf_phase": (ctypes.c_int, [ctypes.c_int]),
        "sh_phase_blank": (ctypes.c_int, [ctypes.c_int]),
        "sh_render_delay": (u32, [u64, u64, ctypes.c_int]),
        "sh_clock_eligible": (ctypes.c_int, [ctypes.c_int] * 5),
        "sh_clock_text": (None, [ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_char_p]),
        "sh_row_judge_show": (ctypes.c_int, [ctypes.c_int, u32, u32]),
        "sh_row_note_taken": (None, [ctypes.c_int, u32, u32]),
        "sh_row_forget": (None, [ctypes.c_int]),
        "sh_row_tell": (None, [ctypes.c_int, ctypes.POINTER(u32)]),
        "sh_row_untell": (None, [ctypes.c_int]),
        "sh_row_must_redial": (ctypes.c_int, [ctypes.c_int]),
        "sh_frame_unchanged": (ctypes.c_int, [ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]),
    }
    for name, (res, args) in sig.items():
        fn = getattr(lib, name)
        fn.restype, fn.argtypes = res, args
    return lib


# ---- transport -------------------------------------------------------------------


class Pipe:
    """One direction of a stream: ordered, reliable, held by blackholes."""

    def __init__(self) -> None:
        self.items: list[list] = []  # [ready_ms, bytes]
        self.fin = False  # the sender closed after what is queued

    def write(self, data: bytes, ready: int) -> None:
        if data:
            self.items.append([ready, data])

    def pull(self, now: int, blocked: bool, chunk: int | None) -> bytes:
        if blocked or not self.items or self.items[0][0] > now:
            return b""
        ready, data = self.items[0]
        if chunk and len(data) > chunk:
            self.items[0][1] = data[chunk:]
            return data[:chunk]
        self.items.pop(0)
        return data

    @property
    def drained(self) -> bool:
        return not self.items


class Conn:
    def __init__(self, row: "RowModel", mconn: int) -> None:
        self.row, self.mconn = row, mconn
        self.m2r, self.r2m = Pipe(), Pipe()
        self.reset = False  # torn down with no flush (both ends learn at once)
        self.master_gone = False  # the master's core let the connection go
        self.row_gone = False  # the row side closed or vanished
        self.held_since: int | None = None


class Net:
    def __init__(self) -> None:
        self.holes: list[tuple[int, int, str, str | None]] = []  # start, end, dirs, row id
        self.latency = {"m2r": 0, "r2m": 0}
        self.chunk: int | None = None  # max bytes per delivery step (partial messages)
        self.keepalive_dead_ms = 30000  # a two-way blackhole this long resets the stream
        self.conns: list[Conn] = []

    def blackhole(self, start: int, end: int, dirs: str = "both", row: str | None = None) -> None:
        self.holes.append((start, end, dirs, row))

    def periodic_blackhole(self, first: int, period: int, length: int, until: int,
                           dirs: str = "both", row: str | None = None) -> None:
        t = first
        while t < until:
            self.blackhole(t, t + length, dirs, row)
            t += period

    def blocked(self, row: str, direction: str, now: int) -> bool:
        return any(s <= now < e and d in ("both", direction) and r in (None, row)
                   for s, e, d, r in self.holes)


# ---- the row board ---------------------------------------------------------------


class RowModel:
    """The row's glue. Decisions are the production headers' (through the shim);
    the order of steps mirrors FollowerLink.cpp linkLoopTick and
    FollowerCluster.cpp clusterLoopTick."""

    def __init__(self, world: "World", index: int, fallback_clock: bool = True) -> None:
        self.w, self.index, self.id = world, index, f"row-{chr(97 + index)}"
        self.boot_id = (0x1000 + index * 0x111) | 1
        self.peer = 0
        self.display = ""  # what the flaps show; the units keep it across a reboot
        self.timeline: list[tuple[int, str, str]] = []
        self.renders: list[tuple[int, str]] = []
        self.fallback_clock = fallback_clock
        self.shows: list[tuple[int, int, str, int]] = []  # arrival, render_id, text, gen
        self.tz_known = False
        self.boot(0)
        self.connect_count = 0
        self.drop_count = 0

    def boot(self, now: int) -> None:
        self.sock: Conn | None = None
        self.dialled = self.welcomed = False
        self.backoff = 0
        self.next_dial = 0
        self.blocked_until = 0
        self.reader = io.Splitter()
        self.last_heard = self.connected_at = self.last_status = 0
        self.pending: tuple[str, int] | None = None  # text, due
        self.clock_showing = False
        self.shown_minute = None
        self.last_phase_tick = now
        self.link_session = 0
        self.last_frame: str | None = None  # the board's RAM: gone with a reboot
        self.w.lib.sh_row_forget(self.index)
        self.w.lib.sh_row_untell(self.index)
        self.w.lib.sh_cf_boot(self.index, now, 1)  # a stored membership boots into Grace

    def reboot(self, now: int) -> None:
        if self.sock:
            self.sock.row_gone = True
            self.sock.r2m.fin = True
        self.boot_id = (self.boot_id + 0x2000) | 1
        self.boot(now)

    @property
    def phase(self) -> int:
        return self.w.lib.sh_cf_phase(self.index)

    # -- output
    def paint(self, now: int, text: str, source: str) -> None:
        self.display = self.last_frame = text
        self.timeline.append((now, text, source))
        self.renders.append((now, text))

    def send(self, now: int, **body) -> None:
        self.sock.r2m.write(io.frame(self.w.pb.ToMaster(**body)), now + self.w.net.latency["r2m"])

    # -- FollowerLink.cpp
    def drop(self, now: int, why: str) -> None:
        if self.sock:
            self.sock.row_gone = True
            self.sock.r2m.fin = True
        self.sock = None
        self.reader = io.Splitter()
        self.welcomed = self.dialled = False
        self.w.lib.sh_row_untell(self.index)
        self.drop_count += 1
        self.backoff = self.w.lib.sh_backoff(self.backoff)
        self.next_dial = now + self.backoff
        self.w.events.append((now, self.id, "row-drop", why))

    def vanish(self) -> None:
        """The row's socket disappears with no FIN (a re-association): the master still holds it."""
        self.sock = None
        self.reader = io.Splitter()
        self.welcomed = self.dialled = False
        self.w.lib.sh_row_untell(self.index)

    def tell(self) -> tuple[int, int]:
        """(session, gen) the row holds, noted as told to this connection's master."""
        out = (ctypes.c_uint32 * 2)()
        self.w.lib.sh_row_tell(self.index, out)
        return out[0], out[1]

    def link_tick(self, now: int) -> None:
        w, lib = self.w, self.w.lib
        if now < self.blocked_until:
            return  # a connect attempt blocks loop()
        if self.sock is None:
            if now < self.next_dial:
                return
            if w.net.blocked(self.id, "m2r", now) or w.net.blocked(self.id, "r2m", now):
                self.blocked_until = now + lib.sh_const(b"FOLLOWER_LINK_CONNECT_TIMEOUT_MS")
                self.drop(self.blocked_until, "master not reachable")
                return
            self.sock = w.connect(self)
            if self.sock is None:
                self.drop(now, "master not reachable")
                return
            self.connected_at = self.last_heard = now
            self.dialled = True
            session, gen = self.tell()
            self.send(now, hello=w.pb.Hello(protocol=io.PROTOCOL, id=self.id, boot_id=self.boot_id,
                                            width=WIDTH, applied_session=session, applied_gen=gen))
            return
        c = self.sock
        gap = w.net.blocked(self.id, "m2r", now)
        data = c.m2r.pull(now, gap, w.net.chunk)
        if data:
            for body in self.reader.feed(data):
                self.handle(now, w.pb.ToRow.FromString(body))
                if self.sock is not c:
                    return
        elif not gap and c.m2r.drained and (c.m2r.fin or c.reset):
            self.drop(now, "connection lost" if self.welcomed else "closed before Welcome")
            return
        if lib.sh_row_must_redial(self.index):
            self.drop(now, "the text it was told of is no longer shown")
            return
        if not self.welcomed:
            if now - self.connected_at >= lib.sh_const(b"FOLLOWER_LINK_WELCOME_TIMEOUT_MS"):
                self.drop(now, "no Welcome")
            return
        if lib.sh_master_silent(now, self.last_heard):
            self.drop(now, "master not heard from")
            return
        if now - self.last_status >= lib.sh_const(b"FOLLOWER_LINK_STATUS_INTERVAL_MS"):
            self.last_status = now
            self.send(now, status=w.pb.Status(up_s=now // 1000, heap=33000, time_synced=True))

    def handle(self, now: int, m) -> None:
        w, lib = self.w, self.w.lib
        self.last_heard = now
        kind = m.WhichOneof("body")
        if not self.welcomed:
            if kind != "welcome" or not lib.sh_master_accepted(b"master-x", m.welcome.master_id.encode()):
                self.drop(now, "not the master this row is paired with")
                return
            self.welcomed = True
            self.link_session = m.welcome.session
            self.connect_count += 1
            self.backoff = 0
            lib.sh_cf_join(self.index, now, self.boot_id + self.connect_count)
            self.last_status = now
            self.send(now, status=w.pb.Status(up_s=now // 1000, heap=33000, time_synced=True))
            return
        lib.sh_cf_contact(self.index, now)
        if kind == "show":
            self.handle_show(now, m.show)
        elif kind == "config":
            self.tz_known = bool(m.config.tz)
            self.fallback_clock = m.config.fallback != 0
        elif kind == "ping":
            self.send(now, pong=w.pb.Pong())

    def stage(self, now: int, s) -> None:
        delay = self.w.lib.sh_render_delay(s.commit_at_ms, epoch_ms(now), 1)
        self.pending = (s.text, now + min(delay, 5000))

    def handle_show(self, now: int, s) -> None:
        lib = self.w.lib
        self.shows.append((now, s.render_id, s.text, s.gen))
        verdict = lib.sh_row_judge_show(self.index, self.link_session, s.gen)
        if verdict == LEGACY:
            epoch = self.boot_id + self.connect_count
            if lib.sh_cf_accept(self.index, now, epoch, s.render_id) != 0:  # not Apply
                return
            self.stage(now, s)
            lib.sh_row_forget(self.index)
        elif verdict == APPLY:
            if not lib.sh_cf_contact(self.index, now):
                return
            self.stage(now, s)
            lib.sh_row_note_taken(self.index, self.link_session, s.gen)
        self.send(now, shown=self.w.pb.Shown(render_id=s.render_id, gen=s.gen))
        self.tell()

    # -- FollowerCluster.cpp
    def cluster_tick(self, now: int) -> None:
        lib = self.w.lib
        if now - self.last_phase_tick >= 1000:
            self.last_phase_tick = now
            if lib.sh_cf_tick(self.index, now) and lib.sh_phase_blank(self.phase):
                lib.sh_row_forget(self.index)
        if lib.sh_phase_blank(self.phase):
            if lib.sh_clock_eligible(self.phase, 1, int(self.tz_known), 1, int(self.fallback_clock)):
                t = time.gmtime(epoch_ms(now) // 1000)
                minute = epoch_ms(now) // 60000
                if self.clock_showing and minute == self.shown_minute or self.pending:
                    return
                buf = ctypes.create_string_buffer(WIDTH + 1)
                lib.sh_clock_text(t.tm_hour, t.tm_min, WIDTH, buf)
                self.paint(now, buf.value.decode(), "fallback-clock")
                self.clock_showing, self.shown_minute = True, minute
            elif self.display != "" and not self.pending:
                self.paint(now, "", "blank")
                self.clock_showing = False
            return
        if self.clock_showing and not self.pending:
            self.paint(now, "", "blank")
            self.clock_showing = False
        if self.pending and now >= self.pending[1]:
            text, _ = self.pending
            self.pending = None
            last = self.last_frame
            if not lib.sh_frame_unchanged(last is not None, (last or "").encode(), text.encode(), WIDTH):
                self.paint(now, text, "show")
            self.clock_showing = False

    def display_at(self, t: int) -> str:
        shown = ""
        for when, text, _ in self.timeline:
            if when <= t:
                shown = text
        return shown


# ---- the world -------------------------------------------------------------------


class World:
    def __init__(self, lib, pb, rows: int = 1, clock: bool = True, tz: str = "UTC0") -> None:
        self.lib, self.pb = lib, pb
        lib.sh_reset()
        self.net = Net()
        self.now = 0
        self.events: list[tuple] = []
        self.clock = clock
        # The ticker's phase against the minute is arbitrary on a real master (it
        # runs once a second from boot): the master sees the hand-over window up to
        # 1 s late.
        self.clock_phase_ms = 500
        self.tz = tz
        self.rows = [RowModel(self, i) for i in range(rows)]
        self.master_boots = 0
        self.master_start()

    def master_start(self) -> None:
        self.lib.sh_set_config(1, self.tz.encode())  # fallback: the row's own clock

    # -- master end, production code
    def connect(self, row: RowModel) -> Conn | None:
        m = self.lib.sh_accept(self.now, row.peer)
        if m < 0:
            return None
        c = Conn(row, m)
        self.net.conns.append(c)
        return c

    def step(self) -> None:
        self.now += STEP_MS
        now, lib, net = self.now, self.lib, self.net
        for c in list(net.conns):
            if c.master_gone:
                continue
            blocked = net.blocked(c.row.id, "r2m", now)
            both = blocked and net.blocked(c.row.id, "m2r", now)
            c.held_since = (c.held_since if c.held_since is not None else now) if both else None
            if both and now - c.held_since >= net.keepalive_dead_ms and not c.reset:
                c.reset = True  # model rule: keepalive probes unanswered
                c.m2r.fin = c.r2m.fin = True
                c.m2r.items.clear()
                c.r2m.items.clear()
            data = c.r2m.pull(now, blocked, net.chunk)
            if data:
                lib.sh_bytes(c.mconn, data, len(data), now)
            if (c.r2m.fin and c.r2m.drained) or c.reset:
                if not c.master_gone:
                    lib.sh_closed(c.mconn)
                    c.master_gone = True
        if self.clock and now % 1000 == self.clock_phase_ms:
            self.drive_clock()
        lib.sh_tick(now)
        buf = ctypes.create_string_buffer(2048)
        for c in net.conns:
            if c.master_gone:
                continue
            while True:
                n = lib.sh_take(c.mconn, buf, len(buf))
                if not n:
                    break
                if not c.row_gone:
                    c.m2r.write(buf.raw[:n], now + net.latency["m2r"])
            if lib.sh_master_closed(c.mconn):
                c.master_gone = True
                c.m2r.fin = True
        for row in self.rows:
            row.link_tick(now)
            row.cluster_tick(now)
        net.conns = [c for c in net.conns if not (c.master_gone and (c.row_gone or c.row.sock is not c))]

    def drive_clock(self) -> None:
        """The master's clock ticker: wallClockTarget once a second, text deduplicated by the core."""
        minute, commit = ctypes.c_uint64(), ctypes.c_uint64()
        self.lib.sh_clock_target(epoch_ms(self.now), ctypes.byref(minute), ctypes.byref(commit))
        text = minute_text(minute.value * 1000).encode()
        for i in range(len(self.rows)):
            self.lib.sh_set_text(i, text, 80, commit.value)

    def run(self, until: int) -> None:
        while self.now < until:
            self.step()

    # -- what the master believes
    def master_row(self, i: int) -> dict:
        out = (ctypes.c_int64 * 13)()
        self.lib.sh_row(i, self.now, out)
        keys = "conn connected hello busy ever_heard last_heard reach render_id shown_id pending applied hellos restarts".split()
        return dict(zip(keys, out))

    def reach(self, i: int) -> str:
        return ["never", "up", "busy", "away", "lost"][self.master_row(i)["reach"]]

    def notes(self) -> list[str]:
        buf = ctypes.create_string_buffer(128)
        out = []
        for i in range(self.lib.sh_note_count()):
            self.lib.sh_note(i, buf, 128)
            out.append(buf.value.decode())
        return out

    def restart_master(self) -> None:
        for c in self.net.conns:
            c.reset = True
            c.m2r.fin = c.r2m.fin = True
            c.m2r.items.clear()
            c.r2m.items.clear()
            c.master_gone = True
        self.lib.sh_reset()
        self.master_boots += 1
        self.master_start()

    # -- injected faults (all SIMULATED)
    def reset_conn(self, row: RowModel) -> None:
        """A stream torn down with no flush, both ends learn at once."""
        if row.sock:
            row.sock.reset = True

    def inject_to_row(self, row: RowModel, partial: int | None = None, **body) -> None:
        """Bytes the master's core never wrote (a replayed or truncated frame)."""
        frame = io.frame(self.pb.ToRow(**body))
        row.sock.m2r.write(frame if partial is None else frame[:partial], self.now)

    def inject_to_master(self, row: RowModel, data: bytes) -> None:
        row.sock.r2m.write(data, self.now)

    def dhcp_change(self, row: RowModel) -> None:
        """The row comes back from another address; its old socket is gone without a FIN."""
        row.vanish()
        row.peer += 1
        row.next_dial = self.now

    def close_notes(self) -> list[str]:
        return self.notes()

    # -- the timeline helpers
    def minute_report(self, row: RowModel, start: int, end: int, tol: int = 200) -> list[tuple[int, str]]:
        """Every minute boundary in [start, end): the row's text `tol` ms after it (the flip instant is honoured within one scheduling step), if wrong."""
        bad = []
        boundary = (epoch_ms(start) // 60000 + 1) * 60000 - EPOCH0_MS
        while boundary + tol < end:
            want = minute_text(epoch_ms(boundary))
            got = row.display_at(boundary + tol)
            if got != want:
                bad.append((boundary, got))
            boundary += 60000
        return bad

    def blank_after(self, row: RowModel, since: int) -> list[int]:
        return [t for t, text, _ in row.timeline if t >= since and text == ""]
