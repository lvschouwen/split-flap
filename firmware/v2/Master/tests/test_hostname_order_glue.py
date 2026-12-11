"""#686: WiFi.setHostname() must run before WiFi.mode(WIFI_STA).

Arduino-ESP32 copies the stored hostname to the station netif only when STA
is enabled, so a later setHostname never reaches DHCP.
"""
import re
from pathlib import Path

V2 = Path(__file__).resolve().parent.parent.parent


def _body(path, signature):
    code = re.sub(r"//[^\n]*", "", (V2 / path).read_text())
    start = code.index(signature)
    i = code.index("{", start)
    depth = 0
    for j in range(i, len(code)):
        depth += {"{": 1, "}": -1}.get(code[j], 0)
        if depth == 0:
            return code[i + 1:j]
    raise AssertionError(signature)


def _check(path):
    body = _body(path, "static void startJoin(")
    assert body.count("WiFi.setHostname(") == 1
    assert body.index("WiFi.setHostname(") < body.index("WiFi.mode(WIFI_STA)")


def test_master_sets_hostname_before_sta_mode():
    _check("Master/WifiService.cpp")


def test_rescue_sets_hostname_before_sta_mode():
    _check("Rescue/main.cpp")
