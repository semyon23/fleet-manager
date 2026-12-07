"""Use real MQTT orders to check partial grants and renewal while moving."""

import os
from contextlib import ExitStack

import pytest

from test_move_restart_stand import wait
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("ROLLING_GRANT_STAND") != "1",
                                reason="isolated two-simulator rolling grant stand")
LEAD = "rolling-lead"
PEER = "rolling-crossing"
POINTS = {"S": (1, 5), "M": (5, 5), "J": (11, 5), "X": (18, 5), "G": (24, 5),
          "H": (11, 9), "P": (18, 4), "Y": (18, 6)}
ROADS = ("SM", "MJ", "JX", "XG", "JH", "PX", "XY")


def layout():
    return dict(id="map_1", name="Rolling grant", width=500, height=240,
                meta={"resolution": .05, "origin": [0, 0, 0]},
                waypoints=[dict(id=node, u=round(x / .05), v=240 - round(y / .05))
                           for node, (x, y) in POINTS.items()],
                edges=[dict(id=e, **{"from": e[0], "to": e[1]})
                       for road in ROADS for e in (road, road[::-1])],
                stations=[], zones=[], assignedRobots=[])


def updates(s, mid):
    return [(i, msg) for i, (kind, msg) in enumerate(s.events())
            if kind == "order" and msg["orderId"] == mid + "-s0" and msg["orderUpdateId"] > 0]


def released(order):
    return [n["nodeId"] for n in order["nodes"] if n["released"]]


def check_grant_timing(stand, order):
    # Revision 1 of this first MoveStep corresponds to its first MQTT update.
    control = (stand.tmp / "control.log").read_text()
    line = next((line for line in control.splitlines() if "[grant-timing]" in line
                 and f"mission={LEAD} " in line and "step=s0 " in line
                 and "revision=1 " in line and "phase=dispatch status=0" in line), None)
    assert line, "control did not record timing for the first successful extension"
    payload = line.split("[grant-timing]", 1)[1]
    fields = dict(field.split("=", 1) for field in payload.split())
    phases = ("enqueue_us", "command_age_us", "precheck_us", "journal_us", "recheck_us", "rpc_us")
    assert all(int(fields[phase]) >= 0 for phase in ("planning_us", *phases))
    assert abs(sum(int(fields[phase]) for phase in phases) - int(fields["ready_to_end_us"])) <= len(phases)

    dispatch = (stand.tmp / "dispatch-1.log").read_text()
    prefix = f"order {order['orderId']} update {order['orderUpdateId']} sent"
    line = next((line for line in dispatch.splitlines() if prefix in line and "move_revision=1 " in line), None)
    assert line, "dispatch did not record when the first update entered the MQTT queue"
    mqtt_queued = int(line.rsplit("mqtt_queued_unix_us=", 1)[1])
    assert mqtt_queued >= int(fields["ready_unix_us"])


@pytest.mark.parametrize("crossing", [False, True], ids=["on-the-move", "crossing"])
def test_rolling_grant(crossing, tmp_path):
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path)
        s.prepare(lead_start="S", peer_start="P", layout=layout())
        s.trip(LEAD, "A", "G")
        _, initial = wait(lambda: updates(s, LEAD), "first moving order", 20)[0]
        assert initial["orderUpdateId"] == 1
        # J — первый перекрёсток. Подъезд заканчивается перед ним, в M.
        assert released(initial) == ["S", "M"]
        assert [n["nodeId"] for n in initial["nodes"] if not n["released"]] == ["J", "X", "G"]

        if crossing:
            s.trip(PEER, "D", "Y")
            s.arrived("D", PEER, "Y")
        s.state("A", LEAD, lambda state: state["lastNodeId"] == "G"
                and not state["driving"] and not state["nodeStates"] and not state["edgeStates"],
                "A reaches G after renewing its base")
        wait(lambda: s.sealed(LEAD), "A's original mission completed", 25)
        s.broker_barrier()
        events = s.events()
        lead = [(i, msg) for i, (kind, msg) in enumerate(events)
                if kind == "order" and msg["orderId"] == LEAD + "-s0"
                and msg["orderUpdateId"] > 0]
        assert [o["orderUpdateId"] for _, o in lead] == list(range(1, len(lead) + 1))
        take_x = next(i for i, order in lead if "X" in released(order))
        if crossing:
            clear_x = next(i for i, (kind, msg) in enumerate(events) if kind == "state"
                           and msg["orderId"] == PEER + "-s0" and msg["lastNodeId"] == "Y"
                           and not msg["driving"])
            assert clear_x < take_x
        else:
            enter_j = next(i for i, (kind, msg) in enumerate(events) if kind == "state"
                           and msg["orderId"] == LEAD + "-s0" and msg["lastNodeId"] == "J")
            assert take_x < enter_j
            assert any(kind == "state" and msg["orderId"] == LEAD + "-s0"
                       and msg["orderUpdateId"] == 1 and msg["driving"]
                       for kind, msg in events[:take_x])
        check_grant_timing(s, initial)
