"""wall_report classifies a failing board by layer from recorded captures.

The captures are in tests/fixtures/wall_report: healthy (real, scrubbed) and
three hand-made faults. Assertions are on the classification, never on log
text.
"""
import http.server
import json
import subprocess
import sys
import threading
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import wall_report as wr  # noqa: E402

FIX = HERE / "fixtures" / "wall_report"
ROW = "split-flap-bbbbbb"


def report(name, **kw):
    return wr.build_report("fixture", wr.DirSource(FIX / name), **kw)


def row(rep):
    return next(b for b in rep["boards"] if b["id"] == ROW)


def test_healthy_wall_has_no_failing_link_layer():
    r = row(report("healthy"))
    assert r["level"] in ("ok", "note")
    assert r["layer"] in (None, "mechanics")
    assert not any(x["layer"] in ("wifi", "ip", "tcp", "protocol", "ack") for x in r["failingNow"])
    assert r["lastGoodContactS"] == pytest.approx(0.3, abs=0.1)
    assert r["sessionUptimeS"] == 569


def test_real_leader_log_history_and_rate():
    r = row(report("healthy"))
    assert r["connects"] >= 10
    assert r["lastFailure"]["layer"] in ("tcp", "ip")
    assert r["pairingFailures"] > 0
    assert r["reconnectsPerHour"] and r["reconnectsPerHour"] > 0
    assert 0 < len(r["history"]) <= wr.HISTORY_LEN


def test_master_mechanics_note_from_the_dragging_unit():
    m = next(b for b in report("healthy")["boards"] if b["kind"] == "master")
    assert m["layer"] == "mechanics" and m["level"] == "note"


def test_wifi_stall_is_wifi():
    r = row(report("wifi_stall"))
    assert r["level"] == "fault"
    assert r["layer"] == "wifi"
    assert r["lastFailure"]["layer"] == "wifi"
    assert r["pairingFailures"] == 3


def test_protocol_error_is_protocol():
    r = row(report("protocol_error"))
    assert r["level"] == "fault"
    assert r["layer"] == "protocol"


def test_bus_fault_is_i2c():
    r = row(report("bus_fault"))
    assert r["level"] == "fault"
    assert r["layer"] == "i2c"


def test_the_three_faults_differ():
    layers = {n: row(report(n))["layer"] for n in ("wifi_stall", "protocol_error", "bus_fault")}
    assert len(set(layers.values())) == 3


def test_unknown_lines_are_counted_not_fatal():
    r = row(report("wifi_stall"))
    assert r["unknownLines"] >= 2
    assert report("wifi_stall")["flashLog"]["unknownLines"] >= 1


def test_missing_sources_degrade_instead_of_failing(tmp_path):
    (tmp_path / "wall.json").write_text((FIX / "wifi_stall" / "wall.json").read_text())
    rep = wr.build_report("fixture", wr.DirSource(tmp_path))
    assert rep["sources"]["flash-log"].startswith("error")
    assert row(rep)["layer"] == "tcp"  # reach lost, no log evidence to name a lower layer


def test_wall_unreadable_reports_a_note(tmp_path):
    rep = wr.build_report("fixture", wr.DirSource(tmp_path))
    assert rep["boards"] == [] and rep["notes"]


@pytest.mark.parametrize("why,layer", [
    ("not a link message", "protocol"), ("another link protocol", "protocol"),
    ("connection lost", "tcp"), ("write failed", "tcp"),
    ("released by the master", "config"), ("something new", None)])
def test_classify_reason(why, layer):
    assert wr.classify_reason(why) == layer


def test_unacknowledged_bytes_point_at_ack_and_weak_rssi_at_wifi():
    assert wr.classify_reason("connection lost", unacked=300) == "ack"
    assert wr.classify_reason("connection lost", rssi=-88) == "wifi"


def test_midnight_rollover_keeps_the_span_monotonic():
    boards = {}
    span, _ = wr.parse_log(["[23:50:00] link: a: not heard from", "[00:10:00] link: a: not heard from"],
                           boards, "a", "t")
    assert span == 20 * 60


def test_cli_json_and_text_from_fixtures():
    for extra in ([], ["--json"]):
        out = subprocess.run([sys.executable, str(HERE.parent / "wall_report.py"), "--fixtures",
                              str(FIX / "protocol_error")] + extra,
                             capture_output=True, text=True, check=True).stdout
        if extra:
            assert json.loads(out)["boards"]
        else:
            assert ROW in out


def test_http_source_only_sends_get():
    seen = []

    class H(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            seen.append("GET")
            body = b"[00:00:01] x\n" * 5
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *a):
            pass

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    try:
        data = wr.HttpSource(2).get(f"127.0.0.1:{srv.server_address[1]}", "/x", tail=20)
        assert len(data) == 20
    finally:
        srv.shutdown()
    assert seen == ["GET"]
