#!/usr/bin/env python3
"""wall_report: one health report for the whole wall, from its read-only APIs.

    wall_report.py LEADER [--json] [--timeout S] [--no-rows] [--fixtures DIR]

Only ever sends GET (the opener below has no other verb). Reads, from the
leader: /api/v2/wall, /api/v2/firmware, /api/v2/board/<id>, /api/v2/log?kind=
flash; from each row board: /log and /settings. Any one of them may fail; the
report says which sources it had and carries on with the rest.

Per board it names the layer that is failing now (the first that applies, in
the order of LAYERS), the last failure seen in the logs, and the numbers an
operator asks for. Log lines that match no known format are counted, never
fatal. Memory is bounded: a log is read through a tail window, history is a
fixed ring, and every counter is per board.

Layers: wifi (association / signal), ip (address unreachable), tcp (link
transport), protocol (a message that is not the link's), ack (data written
and not acknowledged, failed offers), clock (time not synced), i2c (the unit
bus), mechanics (a unit that moves badly), config (pairing / rows table:
a deliberate close, not a fault).
"""
import argparse
import collections
import http.client
import json
import re
import sys
from pathlib import Path

LAYERS = ("wifi", "ip", "tcp", "protocol", "ack", "clock", "i2c", "mechanics", "config")
LOG_TAIL_BYTES = 256 * 1024
HARD_READ_BYTES = 8 * 1024 * 1024
JSON_MAX_BYTES = 1024 * 1024
HISTORY_LEN = 12
WEAK_RSSI_DBM = -80  # a signal this weak is read as a WiFi problem

# --- sources ---------------------------------------------------------------


class HttpSource:
    """GET-only reader. http.client with a fixed method: nothing else is sent."""

    def __init__(self, timeout):
        self.timeout = timeout

    def get(self, host, path, tail=0):
        """Body bytes: the whole of it capped at JSON_MAX_BYTES, or with
        tail the last `tail` bytes (reading at most HARD_READ_BYTES)."""
        port = 80
        if host.count(":") == 1:
            host, p = host.split(":")
            port = int(p)
        conn = http.client.HTTPConnection(host, port, timeout=self.timeout)
        try:
            conn.request("GET", path, headers={"Accept": "*/*"})
            resp = conn.getresponse()
            if resp.status != 200:
                raise OSError(f"HTTP {resp.status}")
            kept, total = b"", 0
            limit = HARD_READ_BYTES if tail else JSON_MAX_BYTES
            while total < limit:
                chunk = resp.read(16384)
                if not chunk:
                    break
                total += len(chunk)
                kept += chunk
                if tail and len(kept) > 2 * tail:
                    kept = kept[-tail:]
            if tail:
                return kept[-tail:]
            if total >= limit:
                raise OSError("response too large")
            return kept
        finally:
            conn.close()


class DirSource:
    """Replay of a saved capture: files named like the endpoints (see FILES)."""

    def __init__(self, root):
        self.root = Path(root)

    def get(self, host, path, tail=0):
        name = self.file_for(host, path)
        data = (self.root / name).read_bytes()
        return data[-tail:] if tail else data

    @staticmethod
    def file_for(host, path):
        row = host.split("@", 1)[0] if "@" in host else None
        if path.startswith("/api/v2/wall"):
            return "wall.json"
        if path.startswith("/api/v2/firmware"):
            return "firmware.json"
        if path.startswith("/api/v2/board/"):
            return f"board-{path.rsplit('/', 1)[1]}.json"
        if path.startswith("/api/v2/log"):
            return "flash-log.txt"
        if row and path == "/log":
            return f"row-{row}-log.txt"
        if row and path == "/settings":
            return f"row-{row}-settings.json"
        raise OSError("no such capture")


# --- log lines -------------------------------------------------------------

TS = re.compile(r"^\[(?:(\d\d):(\d\d):(\d\d)|\+(\d+)\.\d+|(\d+))\]\s?(.*)$")
DAY = re.compile(r"^=+ (\d{4}-\d\d-\d\d) =+$")
ID = r"(?P<id>[A-Za-z0-9_-]+)"
LINE_RES = (
    ("closed", re.compile(r"^link: closed \S+ (?P<why>.*?) \(up (?P<up>\d+) s(?P<rest>.*)\)$")),
    ("closed_more", re.compile(r"^link: closed (?P<n>\d+) more time")),
    ("not_heard", re.compile(rf"^link: {ID}: not heard from(?: \(heard (?P<heard>\d+) s ago\))?")),
    ("lost_back", re.compile(rf"^link: {ID}: lost and back (?P<n>\d+) more")),
    ("connected", re.compile(rf"^link: {ID} connected from (?P<addr>\S+)")),
    ("row_note", re.compile(rf"^link: {ID}: (?P<what>.+?)(?: \(heard (?P<heard>\d+) s ago\))?$")),
    ("offers", re.compile(rf"^link: {ID} (?P<state>\S+) \(rev \S+, (?P<failed>\d+) of \d+ failed")),
    ("pairing", re.compile(rf"^wall: {ID} is lost, pairing posted again to \S+: (?P<status>-?\d+)")),
    ("phase", re.compile(r"^cluster: phase -> (?P<phase>\S+)")),
    ("leader_lost", re.compile(r"^cluster: leader lost")),
    ("row_connected", re.compile(r"^link: connected to the master")),
    ("wifi_row", re.compile(r"^wifi: (?P<what>.*)")),
    ("unit", re.compile(r"^Unit 0x(?P<addr>[0-9a-fA-F]+)(?::| drifted:)\s*(?P<what>.*)")),
)
RSSI = re.compile(r"rssi (-?\d+)")
UNACKED = re.compile(r"(\d+) B unacknowledged")
HEARD = re.compile(r"master heard (\d+) s ago")

PROTOCOL_WORDS = ("not a link message", "another link protocol", "malformed message",
                  "no welcome", "no hello", "a second hello", "hello without an id",
                  "first message that is no hello")
CONFIG_WORDS = ("not the master this row is paired", "paired with another master",
                "does not know", "another address", "released by the master",
                "rows table changed", "no master to talk to", "made way for",
                "replaced by a newer")
TCP_WORDS = ("connection lost", "closed by the row", "lost while writing", "write failed",
             "master not reachable", "closed by the master before welcome", "refused")


def classify_reason(why, unacked=0, rssi=None, wifi_down=False):
    """The layer a close/drop reason points at, or None when not known."""
    w = why.lower()
    if wifi_down:
        return "wifi"
    if any(k in w for k in PROTOCOL_WORDS):
        return "protocol"
    if any(k in w for k in CONFIG_WORDS):
        return "config"
    if "welcome not written" in w:
        return "ack"
    if "not heard from" in w or "not heard" in w:
        if rssi is not None and rssi <= WEAK_RSSI_DBM:
            return "wifi"
        return "tcp"
    if any(k in w for k in TCP_WORDS):
        if unacked > 0:
            return "ack"
        if rssi is not None and rssi <= WEAK_RSSI_DBM:
            return "wifi"
        return "tcp"
    return None


class Clock:
    """Turns the log's stamps into seconds on one timeline.

    [HH:MM:SS] stamps are time of day: a day marker line or a stamp that goes
    back by more than 12 h moves to the next day. [+s.mmm] and [N] stamps are
    since boot and carry no date; they give a position, not a rate."""

    def __init__(self):
        self.day = 0
        self.last = None

    def stamp(self, m):
        if m.group(1) is not None:
            sod = int(m.group(1)) * 3600 + int(m.group(2)) * 60 + int(m.group(3))
            if self.last is not None and self.last - sod > 43200:
                self.day += 1
            self.last = sod
            return "wall", self.day * 86400 + sod, f"{m.group(1)}:{m.group(2)}:{m.group(3)}"
        sec = int(m.group(4) if m.group(4) is not None else m.group(5))
        return "boot", sec, f"+{sec}s"


class Board:
    def __init__(self, bid):
        self.id = bid
        self.history = collections.deque(maxlen=HISTORY_LEN)
        self.connects = 0
        self.closes = 0
        self.pairing_fail = 0
        self.pairing_streak = 0  # failed posts since the last connect
        self.unit_events = 0
        self.last_failure = None  # {layer, reason, at}
        self.last_reason = None
        self.last_up_s = None
        self.last_rssi = None
        self.wifi_down = False
        self.first_wall = None
        self.last_wall = None
        self.last_connect = None
        self.unknown = 0
        self.lines = 0

    def event(self, at, kind, text, layer=None):
        self.history.append({"at": at, "kind": kind, "text": text, "layer": layer})

    def failure(self, at, layer, reason):
        self.last_failure = {"layer": layer, "reason": reason, "at": at}
        self.last_reason = reason


def parse_log(lines, boards, default_id, source):
    """Fold log lines into `boards` (dict id -> Board). Returns the span of
    wall-clock seconds seen and the number of unparsed lines."""
    clock = Clock()
    lo = hi = None
    unknown = 0
    for raw in lines:
        raw = raw.rstrip("\r\n")
        if not raw.strip():
            continue
        d = DAY.match(raw)
        if d:
            clock.day += 1 if clock.last is not None else 0
            clock.last = None
            continue
        m = TS.match(raw)
        if not m:
            unknown += 1
            continue
        kind, t, at = clock.stamp(m)
        if kind == "wall":
            lo = t if lo is None else min(lo, t)
            hi = t if hi is None else max(hi, t)
        text = m.group(6)
        if not text.strip():
            continue
        if not fold_line(text, boards, default_id, kind, t, at):
            unknown += 1
            if default_id in boards:
                boards[default_id].unknown += 1
    return (hi - lo) if lo is not None else 0, unknown


class Ctx:
    def __init__(self, host, src, boards, span, sources, with_rows):
        self.host, self.src, self.boards, self.span = host, src, boards, span
        self.sources, self.with_rows = sources, with_rows


def board_of(boards, bid):
    b = boards.get(bid)
    if b is None:
        b = boards[bid] = Board(bid)
    return b


def on_closed(b, g, at):
    rest = g["rest"]
    unacked = int(UNACKED.search(rest).group(1)) if UNACKED.search(rest) else 0
    rssi = int(RSSI.search(rest).group(1)) if RSSI.search(rest) else None
    down = "WiFi down" in rest
    layer = classify_reason(g["why"], unacked, rssi, down)
    b.closes += 1
    b.last_up_s = int(g["up"])
    b.last_rssi = rssi if rssi is not None else b.last_rssi
    b.wifi_down = down
    b.event(at, "closed", g["why"], layer)
    if layer and layer != "config":
        b.failure(at, layer, g["why"])
    else:
        b.last_reason = g["why"]


def on_closed_more(b, g, at):
    b.closes += int(g["n"])
    b.event(at, "closed-repeated", f"{g['n']} more", None)


def on_not_heard(b, g, at):
    b.closes += 1
    b.event(at, "silent", "not heard from", "tcp")
    b.failure(at, "tcp", "not heard from")


def on_lost_back(b, g, at):
    b.closes += int(g["n"])
    b.connects += int(g["n"])
    b.event(at, "lost-and-back", f"{g['n']} more", None)


def on_pairing(b, g, at):
    ok = g["status"] == "200"
    if not ok:
        b.pairing_fail += 1
        b.pairing_streak += 1
        # a row that cannot be posted to is unreachable at IP level; WiFi
        # evidence from the row's own log upgrades this to wifi
        b.failure(at, "ip", "pairing post failed (no answer)")
    b.event(at, "pairing", f"post status {g['status']}", None if ok else "ip")


def on_connected(b, g, at):
    b.connects += 1
    b.pairing_streak = 0
    b.last_connect = at
    b.event(at, "connected", g.get("addr") or "to the master", None)


def on_row_note(b, g, at):
    layer = classify_reason(g["what"])
    if not layer:
        return False
    b.closes += 1
    b.event(at, "dropped", g["what"], layer)
    if layer != "config":
        b.failure(at, layer, g["what"])
    else:
        b.last_reason = g["what"]
    return True


def on_offers(b, g, at):
    failed = int(g["failed"])
    b.event(at, "offer", f"{g['state']}, {failed} failed", "ack" if failed else None)
    if failed:
        b.failure(at, "ack", f"{g['state']} after {failed} failed offers")


def on_phase(b, g, at):
    b.event(at, "phase", g["phase"], None)


def on_leader_lost(b, g, at):
    b.event(at, "leader-lost", "local clock fallback", None)


def on_wifi_row(b, g, at):
    w = g["what"].lower()
    if not any(k in w for k in ("disconnect", "lost", "no ap", "failed", "timeout")):
        return False  # routine wifi chatter is neither history nor a failure
    b.wifi_down = True
    b.event(at, "wifi", g["what"], "wifi")
    b.failure(at, "wifi", g["what"])
    return True


def on_unit(b, g, at):
    b.unit_events += 1
    b.event(at, "unit", f"0x{g['addr']} {g['what']}"[:100], "mechanics")


HANDLERS = {
    "closed": on_closed, "closed_more": on_closed_more, "not_heard": on_not_heard,
    "lost_back": on_lost_back, "pairing": on_pairing, "connected": on_connected,
    "row_connected": on_connected, "row_note": on_row_note, "offers": on_offers,
    "phase": on_phase, "leader_lost": on_leader_lost, "wifi_row": on_wifi_row,
    "unit": on_unit,
}


def fold_line(text, boards, default_id, kind, t, at):
    """Fold one log line into its board. False when it is not a known format."""
    for name, rx in LINE_RES:
        m = rx.match(text)
        if m:
            break
    else:
        return False
    g = m.groupdict()
    bid = g.get("id") or default_id
    if bid is None:
        return True
    b = board_of(boards, bid)
    handled = HANDLERS[name](b, g, at)
    if handled is False:
        return False
    b.lines += 1
    if kind == "wall":
        b.first_wall = t if b.first_wall is None else b.first_wall
        b.last_wall = t
    return True


# --- assembling the report -------------------------------------------------


def read_json(src, host, path, sources, key):
    try:
        data = json.loads(src.get(host, path).decode("utf-8", "replace"))
        sources[key] = "ok"
        return data
    except (OSError, ValueError, http.client.HTTPException) as e:
        sources[key] = f"error: {type(e).__name__}"
        return None


def read_log(src, host, path, sources, key):
    try:
        data = src.get(host, path, tail=LOG_TAIL_BYTES)
        sources[key] = "ok"
        text = data.decode("utf-8", "replace")
        lines = text.splitlines()
        if len(data) >= LOG_TAIL_BYTES and lines:
            lines = lines[1:]  # the cut line
        return lines
    except (OSError, http.client.HTTPException) as e:
        sources[key] = f"error: {type(e).__name__}"
        return None


def status_layers(status):
    out = []
    if status.get("busDead"):
        out.append(("i2c", "fault", "unit bus dead"))
    elif status.get("busEpisodes"):
        out.append(("i2c", "note", f"{status['busEpisodes']} bus episode(s) since boot"))
    elif status.get("busErrors"):
        out.append(("i2c", "note", f"{status['busErrors']} bus error(s) since boot"))
    if status.get("timeSynced") is False:
        out.append(("clock", "fault", "time not synced"))
    rssi = status.get("rssi")
    if isinstance(rssi, (int, float)) and rssi <= WEAK_RSSI_DBM:
        out.append(("wifi", "note", f"weak signal {rssi} dBm"))
    return out


def unit_layers(entry, rows):
    out = []
    for lvl, reason, _, addr in rows:
        layer = "i2c" if reason in ("no-unit", "not-answering", "wrong-protocol") else "mechanics"
        out.append((layer, "note" if lvl == "note" else "fault", f"unit {addr}: {reason}"))
    levels = entry.get("unitLevels") or ""
    if not rows and levels.strip("w"):
        bad = [c for c in levels if c != "w"]
        why = (entry.get("verdict") or {}).get("reason") or "see units"
        out.append(("mechanics", "fault" if any(c != "n" for c in bad) else "note",
                    f"{len(bad)} unit(s) not working ({why})"))
    return out


def live_layers(entry, status, rows):
    """(layer, level, reason) tuples that apply to the board right now."""
    out = []
    reach = entry.get("reach")
    if reach in ("lost", "never", "away"):
        out.append(("tcp", "fault", f"link {reach}"))
    out += status_layers(status or {})
    reason = (entry.get("verdict") or {}).get("reason", "")
    named = {"bus-dead": ("i2c", "unit bus dead"), "clock-not-set": ("clock", "clock not set")}
    if reason in named and not any(x[0] == named[reason][0] for x in out):
        out.append((named[reason][0], "fault", named[reason][1]))
    return out + unit_layers(entry, rows)


def unit_rows(board_doc):
    """[(level, reason, level-as-seen, address)] from a board document."""
    units = (board_doc or {}).get("units") or {}
    fields, rows = units.get("fields") or [], units.get("rows") or []
    try:
        ia, il, ir = fields.index("address"), fields.index("level"), fields.index("reason")
    except ValueError:
        return []
    return [(r[il], r[ir], r[il], r[ia]) for r in rows if len(r) > max(ia, il, ir)
            and r[il] != "working"]


def pick(live, last_failure, board):
    """Current layer: a fault now beats a note; else a recent failure that the
    board has not recovered from; else none."""
    order = {n: i for i, n in enumerate(LAYERS)}
    faults = sorted((x for x in live if x[1] == "fault"), key=lambda x: order[x[0]])
    notes = sorted((x for x in live if x[1] == "note"), key=lambda x: order[x[0]])
    if faults:
        layer = faults[0]
        # the log can say which transport layer: wifi/ip/protocol/ack beat plain tcp
        if layer[0] == "tcp" and last_failure and last_failure["layer"] in (
                "wifi", "ip", "protocol", "ack"):
            return last_failure["layer"], "fault", f"{last_failure['reason']} ({layer[2]})"
        return layer
    if notes:
        return notes[0]
    return None, "ok", ""


def reconnects_per_hour(board, span_s):
    if board.connects == 0 or not span_s or span_s < 600:
        return None  # under ten minutes of log: a rate would be noise
    return round(board.connects / (span_s / 3600.0), 2)


def build_report(host, src, with_rows=True):
    sources = {}
    wall = read_json(src, host, "/api/v2/wall", sources, "wall")
    firmware = read_json(src, host, "/api/v2/firmware", sources, "firmware")
    report = {"leader": "leader", "sources": sources, "boards": [], "notes": []}
    if not wall:
        report["notes"].append("the wall document could not be read; nothing to report on")
        return report
    master = wall.get("master") or {}
    report["leader"] = master.get("id", "leader")
    report["wall"] = {"verdict": wall.get("verdict"), "rev": master.get("rev"),
                      "update": (wall.get("update") or {}).get("phase")}
    if firmware:
        report["firmware"] = {"release": (firmware.get("release") or {}).get("state"),
                              "boards": [{"id": x.get("id"), "rev": x.get("rev"),
                                          "current": x.get("current")}
                                         for x in firmware.get("boards") or []]}
    boards = {}
    flash = read_log(src, host, "/api/v2/log?kind=flash", sources, "flash-log")
    span, unknown = 0, 0
    if flash is not None:
        span, unknown = parse_log(flash, boards, master.get("id"), "leader")
    report["flashLog"] = {"spanS": span, "unknownLines": unknown}
    for entry in wall.get("rows") or []:
        bid = entry.get("id") or master.get("id")
        report["boards"].append(board_report(Ctx(host, src, boards, span, sources, with_rows), entry, bid))
    return report


def board_report(ctx, entry, bid):
    host, src, boards, span = ctx.host, ctx.src, ctx.boards, ctx.span
    sources, with_rows = ctx.sources, ctx.with_rows
    own = bool(entry.get("own"))
    b = boards.get(bid) or Board(bid)
    doc = read_json(src, host, f"/api/v2/board/{bid}", sources, f"board:{bid}")
    status = entry.get("status") or {}
    row_unknown = 0
    settings = None
    addr = entry.get("address")
    if with_rows and not own and addr:
        rhost = f"{bid}@{addr}" if isinstance(src, DirSource) else addr
        rlines = read_log(src, rhost, "/log", sources, f"row-log:{bid}")
        settings = read_json(src, rhost, "/settings", sources, f"row-settings:{bid}")
        if rlines is not None:
            rb = {}
            rspan, row_unknown = parse_log(rlines, rb, bid, "row")
            merge_row_log(b, rb.get(bid))
    live = live_layers(entry, status, unit_rows(doc))
    stats = ((doc or {}).get("stats") or {}).get("now") or {}
    if own and stats.get("i2cErr"):
        live.append(("i2c", "note", f"{stats['i2cErr']} I2C error(s) since boot"))
    layer, level, why = pick(live, b.last_failure, b)
    uptime = status.get("uptimeS", stats.get("uptime", (settings or {}).get("up")))
    heard = entry.get("heardMsAgo")
    rate = reconnects_per_hour(b, span)
    rep = {
        "id": bid, "kind": "master" if own else "row", "place": {"row": entry.get("row"),
                                                              "col": entry.get("col")},
        "reach": entry.get("reach", "own" if own else None),
        "level": level, "layer": layer,
        "failingNow": [{"layer": x[0], "level": x[1], "reason": x[2]} for x in live],
        "lastGoodContactS": None if heard is None else round(heard / 1000.0, 1),
        "sessionUptimeS": uptime,
        "lastSessionUpS": b.last_up_s,
        "disconnectReason": b.last_reason,
        "lastFailure": b.last_failure,
        "lastConnect": b.last_connect,
        "connects": b.connects, "closes": b.closes, "pairingFailures": b.pairing_fail,
        "reconnectsPerHour": rate,
        "rssi": status.get("rssi", stats.get("rssi", b.last_rssi)),
        "history": list(b.history),
        "unknownLines": b.unknown + row_unknown,
    }
    rep["verdict"] = verdict_line(rep, why)
    return rep


def merge_row_log(b, rb):
    """The row's own account of its closes: evidence of the same board."""
    if rb is None:
        return
    for ev in rb.history:
        b.history.append(ev)
    b.closes += rb.closes
    b.connects += 0  # connects are counted from the leader's log; the row repeats them
    b.wifi_down = b.wifi_down or rb.wifi_down
    if rb.last_up_s is not None:
        b.last_up_s = rb.last_up_s
    if rb.last_rssi is not None:
        b.last_rssi = rb.last_rssi
    if rb.last_failure:
        rl = rb.last_failure
        if rl["layer"] == "wifi" or not b.last_failure or b.last_failure["layer"] in ("ip", "tcp"):
            b.last_failure = rl
            b.last_reason = rb.last_reason
    elif rb.last_reason:
        b.last_reason = rb.last_reason


def verdict_line(rep, why):
    who = rep["id"]
    if rep["level"] == "ok":
        tail = ""
        lf = rep["lastFailure"]
        if lf:
            tail = f"; last failure {lf['layer']} at {lf['at']}"
        if rep["reconnectsPerHour"]:
            tail += f", {rep['reconnectsPerHour']} reconnect/h"
        return f"{who}: healthy{tail}"
    return f"{who}: {rep['level']} at the {rep['layer']} layer, {why}"


def render_text(rep):
    out = []
    w = rep.get("wall") or {}
    out.append(f"Wall {rep['leader']}  verdict={w.get('verdict')}  rev={w.get('rev')}  "
               f"update={w.get('update')}")
    bad = {k: v for k, v in rep["sources"].items() if v != "ok"}
    out.append("sources: " + (", ".join(f"{k} {v}" for k, v in bad.items()) or "all read"))
    for n in rep.get("notes", []):
        out.append(n)
    for b in rep["boards"]:
        out.append("")
        out.append(b["verdict"])
        out.append(f"  {b['kind']}, grid row {b['place']['row']}, reach={b['reach']} "
                   f"layer={b['layer'] or '-'} rssi={b['rssi']}")
        out.append(f"  last good contact {fmt(b['lastGoodContactS'], 's ago')}, session up "
                   f"{fmt(b['sessionUptimeS'], 's')}, last link session {fmt(b['lastSessionUpS'], 's')}")
        out.append(f"  disconnect reason: {b['disconnectReason'] or 'none seen'}; "
                   f"connects {b['connects']}, closes {b['closes']}, "
                   f"reconnects/h {fmt(b['reconnectsPerHour'], '')}")
        for x in b["failingNow"]:
            out.append(f"  now: [{x['layer']}] {x['level']}: {x['reason']}")
        for ev in b["history"][-8:]:
            out.append(f"  {ev['at']:>9} {ev['kind']:<14} {ev['text']}"
                       + (f"  [{ev['layer']}]" if ev["layer"] else ""))
        if b["unknownLines"]:
            out.append(f"  ({b['unknownLines']} log line(s) not recognised)")
    fl = rep.get("flashLog") or {}
    out.append("")
    out.append(f"flash log span {fl.get('spanS', 0)} s, {fl.get('unknownLines', 0)} unrecognised lines")
    return "\n".join(out)


def fmt(v, unit):
    return "n/a" if v is None else f"{v}{unit if unit.startswith(' ') else (' ' + unit if unit else '')}"


def main(argv=None):
    ap = argparse.ArgumentParser(description="Wall health report (read-only, GET only).")
    ap.add_argument("leader", nargs="?", help="leader host[:port]")
    ap.add_argument("--json", action="store_true", help="print JSON instead of text")
    ap.add_argument("--timeout", type=float, default=5.0)
    ap.add_argument("--no-rows", action="store_true", help="do not read the row boards")
    ap.add_argument("--fixtures", metavar="DIR", help="replay a saved capture instead of HTTP")
    args = ap.parse_args(argv)
    if args.fixtures:
        src, host = DirSource(args.fixtures), "fixture"
    elif args.leader:
        src, host = HttpSource(args.timeout), args.leader
    else:
        ap.error("a leader host or --fixtures DIR is required")
    rep = build_report(host, src, with_rows=not args.no_rows)
    print(json.dumps(rep, indent=2) if args.json else render_text(rep))
    return 0


if __name__ == "__main__":
    sys.exit(main())
