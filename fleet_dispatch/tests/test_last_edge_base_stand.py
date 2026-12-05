"""Renew a base on an ordinary simulator state, with no injected MQTT messages."""

import os
from contextlib import ExitStack
from datetime import datetime

import pytest

from test_base_request_stand import long_approach
from test_move_restart_stand import wait
from test_rolling_grant_stand import released, updates
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("LAST_EDGE_BASE_STAND") != "1",
                                reason="private WSL last-edge base stand")
LEAD = "last-edge-lead"
PEER = "last-edge-clear-x"
ORDER_ID = LEAD + "-s0"


@pytest.mark.parametrize("blocked", [False, True], ids=["free", "blocked"])
def test_last_edge_base(blocked, tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path, max_state_interval_ms=30_000)
        stand.prepare(lead_start="S", peer_start="X" if blocked else "P", layout=long_approach())
        stand.trip(LEAD, "A", "G")
        _, initial = wait(lambda: updates(stand, LEAD), "first grant to J", 20)[0]
        assert initial["orderUpdateId"] == 1 and released(initial) == ["S", "J"]
        approach = stand.state("A", LEAD, lambda state: state["orderUpdateId"] == 1
                               and state["lastNodeId"] == "S" and state["driving"],
                               "A starts driving along S–J")
        assert not approach.get("newBaseRequest")

        if blocked:
            stand.state("A", LEAD, lambda state: state["lastNodeId"] == "J" and not state["driving"]
                        and state.get("newBaseRequest"), "A waits for the blocked exit at J")
            assert not any("X" in released(order) for _, order in updates(stand, LEAD))
            stand.trip(PEER, "D", "P")
            stand.arrived("D", PEER, "P")

        stand.state("A", LEAD, lambda state: state["lastNodeId"] == "G" and not state["driving"]
                    and not state["nodeStates"] and not state["edgeStates"], "A arrives at G")
        wait(lambda: stand.sealed(LEAD), "original mission sealed at G", 25)

        events = stand.events()
        grants = [(i, message) for i, (kind, message) in enumerate(events)
                  if kind == "order" and message["orderId"] == ORDER_ID and message["orderUpdateId"] > 0]
        assert [order["orderUpdateId"] for _, order in grants] == list(range(1, len(grants) + 1))
        take_x, grant = next((i, order) for i, order in grants if "X" in released(order))
        if blocked:
            clear_x = next(i for i, (kind, message) in enumerate(events)
                           if kind == "state" and message["orderId"] == PEER + "-s0"
                           and message["lastNodeId"] == "P")
            assert clear_x < take_x
        else:
            enter_j, arrival = next((i, message) for i, (kind, message) in enumerate(events)
                                    if kind == "state" and message["orderId"] == ORDER_ID
                                    and message["lastNodeId"] == "J")
            assert take_x < enter_j and arrival["driving"]
            assert not any(kind == "state" and message["orderId"] == ORDER_ID
                           and message.get("newBaseRequest") for kind, message in events[:take_x])
            # At x < 4 m and at most 1 m/s, reaching J (x=13 m) is over 9 s away.
            # This rules out a grant triggered only by the old five-second window.
            assert approach["mobileRobotPosition"]["x"] < 4
            delay = datetime.fromisoformat(grant["timestamp"].replace("Z", "+00:00")) - \
                datetime.fromisoformat(approach["timestamp"].replace("Z", "+00:00"))
            assert 0 <= delay.total_seconds() < 4
