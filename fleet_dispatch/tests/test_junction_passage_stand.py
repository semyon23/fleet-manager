"""A real dispatch, control and two competing orders, using event-driven state."""

import os
import signal
from contextlib import ExitStack

import pytest

import fleet_database_pb2 as db
import fleet_dispatch_pb2 as dp
from test_deadlock_stand import released
from test_intersection_order_stand import map_layout
from test_move_restart_stand import wait
from test_opposing_passage_stand import add_third
from test_shared_service_stop_stand import mission, robot_at, task
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("JUNCTION_PASSAGE_STAND") != "1",
                                reason="isolated junction passage stand")
THROUGH, LOAD = "through-junction", "load-at-entrance"
POINTS = {"A": (1, 5), "B": (7, 5), "C": (18, 5), "X": (20, 5), "D": (24, 5),
          "Y": (28, 5), "G": (31, 5), "E": (28, 10), "P": (20, 8), "Q": (20, 1)}
ROADS = ("AB", "BC", "CX", "XD", "DY", "YG", "PX", "XQ", "YE")


def event(events, kind, oid, match):
    return next(((i, msg) for i, (topic, msg) in enumerate(events)
                 if topic == kind and msg.get("orderId") == oid and match(msg)), None)


def action(state, value):
    return any(a.get("actionType") == "pick" and a.get("actionStatus") == value
               for a in state.get("actionStates", []))


@pytest.mark.parametrize("ready", [False, True], ids=["pick-running", "pick-finished"])
def test_junction_passage(ready, tmp_path):
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path, max_state_interval_ms=30_000)
        s.prepare(lead_start="A", peer_start="P", layout=map_layout(POINTS, ROADS, 660, 240))
        if ready:
            add_third(s)  # E откроет X, когда обе заявки можно сравнить в одном проходе.
        a, pick, leave = THROUGH + "-s0", LOAD + "-s0", LOAD + "-s1"
        mission(s, LOAD, "D", [task("P", "pick", "pallet"), task("Q", "drop", "pallet")])
        wait(lambda: event(s.events(), "state", pick, lambda m: action(m, "RUNNING")), "pick running", 30)
        os.killpg(s.peer.pid, signal.SIGSTOP)
        try:
            if ready:
                s.place("E", "X")
                wait(lambda: robot_at(s, "E", "X", idle=True), "occupied X recorded")
                os.killpg(s.peer.pid, signal.SIGCONT)
                wait(lambda: event(s.events(), "state", pick, lambda m: action(m, "FINISHED")), "pick finished", 25)
                wait(lambda: event(s.events(), "state", leave, lambda m: m["lastNodeId"] == "P"
                                   and m.get("newBaseRequest")), "next move ready at P", 25)
            s.trip(THROUGH, "A", "G")
            wait(lambda: event(s.events(), "state", a, lambda m: m["lastNodeId"] == "B"), "A reaches B", 30)
            if ready:
                s.broker_barrier()
                assert all(event(s.events(), "order", oid, lambda m: "X" in released(m)) is None for oid in (a, leave))
                s.place("E", "E")
            else:
                # До этого физического события сосед всё ещё держит незаконченный pick.
                wait(lambda: event(s.events(), "state", a, lambda m: m["lastNodeId"] == "D"),
                     "A clears X while pick is held", 45)
                assert event(s.events(), "state", pick, lambda m: action(m, "FINISHED")) is None
        finally:
            os.killpg(s.peer.pid, signal.SIGCONT)

        wait(lambda: s.sealed(THROUGH) and s.sealed(LOAD), "both original missions completed", 80)
        s.broker_barrier()
        events = s.events()

        def find(kind, oid, predicate):
            found = event(events, kind, oid, predicate)
            assert found is not None, (kind, oid)
            return found

        def at(oid, node):
            return find("state", oid, lambda m: m["lastNodeId"] == node)[0]

        first = find("order", a, lambda m: m["orderUpdateId"] == 1)[1]
        assert released(first) == list("ABC")
        cross, order = find("order", a, lambda m: "X" in released(m))
        assert released(order)[-2:] == ["X", "D"]
        assert any(n["nodeId"] == "Y" and not n["released"] for n in order["nodes"])
        later = find("order", a, lambda m: "Y" in released(m))[0]
        assert cross < at(a, "D") < later
        other = find("order", leave, lambda m: "X" in released(m))[0]
        finished = find("state", pick, lambda m: action(m, "FINISHED"))[0]
        if ready:
            assert finished < at(a, "B") < other < at(leave, "Q") < cross
        else:
            assert at(a, "B") < cross < at(a, "C")
            assert at(a, "D") < finished < other
        # У dispatch может быть укороченная геометрия MQTT от точки сшивки.
        # В журнале control число разрешённых узлов считается от старта A.
        records = s.storage.ListControlCommands(db.ListControlCommandsRequest(
            mission_id=THROUGH, include_resolved=True), timeout=3).commands
        (saved,) = [row.command for row in records if row.command.kind == db.CONTROL_COMMAND_KIND_EXTEND_MISSION
                    and row.command.move_node_id == "s0" and row.command.revision == order["orderUpdateId"]]
        assert dp.ExtendMissionRequest.FromString(saved.request_proto).released_nodes == 5


def test_free_junction_waits_for_occupied_exit(tmp_path):
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path, max_state_interval_ms=30_000)
        s.prepare(lead_start="A", peer_start="D", layout=map_layout(POINTS, ROADS, 660, 240))
        wait(lambda: robot_at(s, "D", "D", idle=True), "D occupies the exit")
        s.trip(THROUGH, "A", "G")
        s.state("A", THROUGH, lambda m: m["lastNodeId"] == "C" and not m["driving"]
                and m.get("newBaseRequest"), "A waits before the free crossing")
        s.broker_barrier()
        oid = THROUGH + "-s0"
        assert event(s.events(), "order", oid, lambda m: "X" in released(m)) is None
        s.place("D", "P")
        _, order = wait(lambda: event(s.events(), "order", oid, lambda m: "X" in released(m)),
                        "A receives the crossing and the exit together", 25)
        assert released(order)[-2:] == ["X", "D"]
        wait(lambda: s.sealed(THROUGH), "original trip completed", 65)
