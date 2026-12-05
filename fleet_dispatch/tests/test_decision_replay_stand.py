"""Record real traffic decisions, replay them offline, and demonstrate a mismatch."""
import json
import os
import subprocess

import pytest

import test_opposing_passage_stand as opposing
import test_sipp_detour_stand as sipp
from test_dispatch_startup import ROOT

pytestmark = pytest.mark.skipif(os.getenv("DECISION_REPLAY_STAND") != "1",
                                reason="isolated WSL decision-recording stand")
ENTRY = "[traffic-replay] "
MAP = "[traffic-replay-map] "


def replay(log):
    binary = ROOT / "cmake-build-debug/fleet_control/fleet_control_unit"
    return subprocess.run([binary, "[decision-replay-file]"], text=True, capture_output=True,
                          env={**os.environ, "FMS_TRAFFIC_REPLAY_LOG": str(log)}, timeout=60)


@pytest.mark.parametrize("case", ["parked", "soon", "near"])
def test_decision_replay(case, tmp_path, monkeypatch):
    mission = "current-passage" if case == "near" else sipp.MID
    monkeypatch.setenv("FMS_TRAFFIC_REPLAY_MISSIONS", "absent-mission," + mission)
    # The existing scenarios also verify arrival and grant order on real MQTT.
    if case == "near":
        opposing.test_future_opposing_step_depends_on_approach_time(False, tmp_path)
    else:
        sipp.test_wait_or_detour(case, tmp_path)
    log = tmp_path / "control.log"
    lines = log.read_text().splitlines()
    frames = [json.loads(line.split(ENTRY, 1)[1]) for line in lines if ENTRY in line]
    assert frames and {frame["mission"] for frame in frames} == {mission}
    if case == "parked":
        assert any(frame["gate"]["detour"] for frame in frames)
    elif case == "soon":
        assert any(frame["gate"]["wait"] and frame["observations"] for frame in frames)
    else:
        assert any(claim["future"] and claim["mission"] == "future-opposing-step"
                   for frame in frames for claim in frame["opposing"])
    result = replay(log)
    assert result.returncode == 0, result.stdout + result.stderr

    # Change only the claimed outcome. Recomputed inputs must expose the mismatch.
    header = next(line for line in lines if MAP in line)
    frame = next(frame for frame in frames if "window_edges" in frame)
    frame["window_edges"] += 1
    altered = tmp_path / "altered.log"
    altered.write_text(header + "\n" + ENTRY + json.dumps(frame) + "\n")
    result = replay(altered)
    assert result.returncode != 0 and "window_edges" in result.stdout, result.stdout + result.stderr
