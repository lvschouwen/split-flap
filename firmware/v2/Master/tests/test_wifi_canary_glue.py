"""#682: the keepalive switch and the gap detector are wired (glue only).

The logic is natively tested in test_wifi_canary_policy; this pins that the
tick runs, the board JSON carries the detector, and the runtime switch is a
listed action that validates through the policy.
"""
from pathlib import Path

M = Path(__file__).resolve().parent.parent


def _t(name):
    return (M / name).read_text(encoding="utf-8")


def test_the_tick_runs_from_the_wifi_service():
    assert "wifiCanaryTick();" in _t("WifiService.cpp")


def test_board_stats_carry_the_detector():
    assert 'root["wifiCanary"] = serialized(wifiCanaryJson());' in _t("WebBoard.cpp")


def test_the_runtime_switch_is_a_listed_action():
    assert 'strcmp(name, "uplink-keepalive") == 0' in _t("WebWall.cpp")
    assert "uplink-keepalive" in _t("ApiIndex.h")
    assert "wifiKeepaliveValid" in _t("WifiCanary.cpp")


def test_the_session_is_off_while_the_link_is_down():
    cpp = _t("WifiCanary.cpp")
    assert "WiFi.gatewayIP() : 0" in cpp and "keepaliveTick(up);" in cpp
