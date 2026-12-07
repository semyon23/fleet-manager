"""Exercise an early VDA state request with real control, dispatch and MQTT orders."""

import json
import os
from contextlib import ExitStack
from datetime import datetime, timezone

import pytest

import fleet_dispatch_pb2 as dp
from test_dispatch_startup import first
from test_move_restart_stand import BASE, wait
from test_rolling_grant_stand import layout, released, updates
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("BASE_REQUEST_STAND") != "1",
                                reason="private WSL base request stand")
LEAD = "request-lead"
PEER = "request-clear-x"
ORDER_ID = LEAD + "-s0"


def long_approach(*, split=False):
    # J is the last ordinary node before X. D can leave X via P.
    points = {"S": (1, 5), "J": (13, 5), "X": (19, 5), "G": (23, 5),
              "H": (13, 9), "P": (19, 2)}
    approach = ("SJ",)
    if split:
        # A request at S with two released edges exercises the explicit request only.
        points["B"] = (7, 5)
        approach = ("SB", "BJ")
    # X — первый перекрёсток. В варианте split до J выданы ровно два длинных
    # ребра, поэтому ранний запрос можно отличить от продления на последнем ребре.
    roads = approach + ("JX", "XG", "XH", "XP")
    document = layout()
    document["waypoints"] = [dict(id=node, u=round(x / .05), v=240 - round(y / .05))
                             for node, (x, y) in points.items()]
    document["edges"] = [dict(id=e, maxSpeed=1., **{"from": e[0], "to": e[1]})
                         for road in roads for e in (road, road[::-1])]
    return document


def publish_early_request(stand):
    before = next(message for kind, message in reversed(stand.events())
                  if kind == "state" and message["orderId"] == ORDER_ID
                  and message["orderUpdateId"] == 1 and message["driving"])
    assert before["lastNodeId"] == "S" and before["mobileRobotPosition"]["x"] < 4
    # Keep the actual order acknowledgement and pose far outside the five-second window.
    # The lead simulator is suspended so it cannot overwrite this one event.
    stamp = datetime.now(timezone.utc).isoformat(timespec="milliseconds").replace("+00:00", "Z")
    event = dict(before, headerId=before["headerId"] + 1, timestamp=stamp, newBaseRequest=True)
    publish = stand.wire.client.publish(BASE + "state", json.dumps(event), qos=1)
    publish.wait_for_publish(3)
    assert publish.is_published()


def lead_progress(stand):
    reply = first(stand.api.StreamMissionStatus, dp.StreamMissionStatusRequest(robot_ids=["A"]))
    return next((step.move for mission in reply.snapshot.missions if mission.mission_id == LEAD
                 for step in mission.steps if step.node_id == "s0"), None)


@pytest.mark.parametrize("blocked", [False, True], ids=["free", "blocked"])
def test_early_base_request(blocked, tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path, max_state_interval_ms=30_000)
        stand.prepare(lead_start="S", peer_start="X" if blocked else "P", layout=long_approach(split=True))
        stand.trip(LEAD, "A", "G")
        _, initial = wait(lambda: updates(stand, LEAD), "first grant to J", 20)[0]
        assert released(initial) == ["S", "B", "J"]
        stand.state("A", LEAD, lambda state: state["orderUpdateId"] == 1 and state["driving"],
                    "A drives on the released approach")

        stand.frozen_sim(True)
        try:
            publish_early_request(stand)
            if blocked:
                wait(lambda: (p := lead_progress(stand)) and p.base_requested,
                     "dispatch sees the early request", 10)
                assert not any("X" in released(order) for _, order in updates(stand, LEAD))
            else:
                wait(lambda: any("X" in released(order) for _, order in updates(stand, LEAD)),
                     "X is released on the early request before A reaches J", 10)
        finally:
            stand.frozen_sim(False)

        if blocked:
            stand.state("A", LEAD, lambda state: state["lastNodeId"] == "J" and not state["driving"],
                        "A stops at J while X is occupied")
            stand.trip(PEER, "D", "P")
            stand.arrived("D", PEER, "P")

        stand.state("A", LEAD, lambda state: state["lastNodeId"] == "G" and not state["driving"]
                    and not state["nodeStates"] and not state["edgeStates"], "A arrives at G")
        wait(lambda: stand.sealed(LEAD), "mission sealed at G", 25)

        events = stand.events()
        take_x = next(i for i, order in updates(stand, LEAD) if "X" in released(order))
        if blocked:
            clear_x = next(i for i, (kind, message) in enumerate(events) if kind == "state"
                           and message["orderId"] == PEER + "-s0" and message["lastNodeId"] == "P")
            assert clear_x < take_x
        else:
            enter_j, arrival = next((i, message) for i, (kind, message) in enumerate(events)
                                    if kind == "state" and message["orderId"] == ORDER_ID
                                    and message["lastNodeId"] == "J")
            assert take_x < enter_j and arrival["driving"]
