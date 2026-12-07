"""Opposing horizons across two junctions, with a real control, dispatch and MQTT."""

import os
from contextlib import ExitStack

import pytest

from test_deadlock_stand import released
from test_intersection_order_stand import map_layout
from test_junction_passage_stand import event
from test_move_restart_stand import wait
from test_opposing_passage_stand import add_third
from test_shared_service_stop_stand import check_one_action, mission, robot_at, task, waiting_at
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("JUNCTION_STALL_STAND") != "1",
                                reason="isolated opposing junction stand")
POINTS = {"A": (2, 7), "X": (5, 7), "M": (8, 7), "Y": (11, 7), "D": (11, 10),
          "Z": (14, 7), "K": (17, 7), "G": (20, 7), "E": (17, 4),
          "B": (5, 10), "T": (5, 13), "F": (5, 16), "W": (2, 13)}
ROADS = ("AX", "XM", "MY", "YD", "YZ", "ZK", "KG", "KE", "XB", "BT", "TF", "TW")
LEFT, RIGHT = "strip-left", "strip-right"
ROUTES = {LEFT: ("A", "G", "AXMYZ", "K"), RIGHT: ("D", "F", "DYMXB", "T")}


def first_crossing(events, mid):
    entrance = ROUTES[mid][2][1]
    return event(events, "order", mid + "-s1", lambda order: entrance in released(order))


def wait_for_both_horizons(stand, missions):
    def ready():
        code, routes = stand.http("GET", "/api/fms/routes?mapId=map_1")
        if code != 200:
            return False
        return {r["missionId"] for r in routes["items"] if r["missionId"] in missions
                and r["stepIndex"] == 1 and r["progressSource"] == "mission_stream"
                and r["released"]["nodes"] == [missions[r["missionId"]][0]]} == set(missions)

    wait(ready, "control sees both stops on the delivery step")


@pytest.mark.parametrize("blocked", [False, True], ids=["clear", "occupied-exit"])
def test_opposing_junctions_have_one_passable_exit(blocked, tmp_path):
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path, max_state_interval_ms=30_000)
        s.prepare(lead_start="A", peer_start="D", layout=map_layout(POINTS, ROADS, 470, 370))
        add_third(s)
        s.place("E", "M")
        wait(lambda: robot_at(s, "E", "M", idle=True), "control sees the blocked corridor")
        # Действие на конечной точке есть у обоих роботов, как на складской карте.
        for mid, (start, goal, _, _) in ROUTES.items():
            mission(s, mid, start, [task(start, "pick", mid), task(goal, "drop", mid)])
        for mid, (start, _, _, _) in ROUTES.items():
            waiting_at(s, mid, 1, start)
        wait_for_both_horizons(s, ROUTES)
        s.broker_barrier()
        assert all(first_crossing(s.events(), mid) is None for mid in ROUTES)

        s.place("E", "Z" if blocked else "E")

        def crossings():
            events = s.events()
            return sorted((entry[0], mid, entry[1]) for mid in ROUTES
                          if (entry := first_crossing(events, mid)) is not None)

        _, first, order = wait(crossings, "one robot gets the whole shared strip and an exit", 35)[0]
        if blocked:
            assert first == RIGHT  # Выход Z для левого занят, B для правого свободен.
        other = RIGHT if first == LEFT else LEFT
        _, _, section, next_junction = ROUTES[first]
        assert released(order) == list(section)
        assert any(n["nodeId"] == next_junction and not n["released"] for n in order["nodes"])
        wait(lambda: event(s.events(), "state", first + "-s1", lambda m: m["lastNodeId"] == section[-1]),
             "winner has physically left the shared strip", 45)
        if blocked:
            assert not any(k == "order" and m.get("orderId") == LEFT + "-s1" and "Z" in released(m)
                           for k, m in s.events())
            s.place("E", "E")
        wait(lambda: s.sealed(LEFT) and s.sealed(RIGHT), "both original missions completed", 80)
        s.broker_barrier()
        events = s.events()
        cleared, _ = event(events, "state", first + "-s1", lambda m: m["lastNodeId"] == section[-1])
        second, _ = first_crossing(events, other)
        assert cleared < second
        for mid in ROUTES:
            check_one_action(events, mid, 0, "pick")
            check_one_action(events, mid, 1, "drop")


@pytest.mark.parametrize("blocked", [False, True], ids=["free-exits", "one-exit-occupied"])
def test_following_through_to_separate_exits(blocked, tmp_path):
    # Два разных въезда в R. Остановившийся в M закроет путь обоим.
    points = {"A": (2, 6), "D": (5, 3), "R": (5, 6), "M": (8, 6), "L": (11, 6),
              "Y": (14, 6), "W": (11, 9), "E": (14, 3)}
    routes = {"merge-left": ("A", "Y"), "merge-right": ("D", "W")}
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path, max_state_interval_ms=30_000)
        s.prepare(lead_start="A", peer_start="D", layout=map_layout(
            points, ("AR", "DR", "RM", "ML", "LY", "LW", "YE"), 330, 220))
        add_third(s)
        s.place("E", "M")
        wait(lambda: robot_at(s, "E", "M", idle=True), "M is occupied")
        for mid, (start, goal) in routes.items():
            mission(s, mid, start, [task(start, "pick", mid), task(goal, "drop", mid)])
        for mid, (start, _) in routes.items():
            waiting_at(s, mid, 1, start)
        wait_for_both_horizons(s, routes)

        def grants():
            events = s.events()
            return sorted((entry[0], mid, entry[1]) for mid in routes if (entry := event(
                events, "order", mid + "-s1", lambda m: "M" in released(m))) is not None)

        s.broker_barrier()
        assert not grants()
        s.place("E", "Y" if blocked else "E")
        _, first, order = wait(grants, "first robot cleared through M to its own exit", 25)[0]
        if blocked:
            assert first == "merge-right"
        start, goal = routes[first]
        whole = [start, "R", "M", "L", goal]
        if blocked:
            # Пока Y занят, остановка ведущего в M не отрезает доступный выезд
            # соседу. Допустим как обычный префикс, так и выдача до W.
            assert released(order) in (whole[:3], whole)
        else:
            assert released(order) == whole
        wait(lambda: s.sealed(first), "first delivery finished", 45)
        if blocked:
            assert not any(k == "order" and m.get("orderId") == "merge-left-s1" and "Y" in released(m)
                           for k, m in s.events())
            s.place("E", "E")
        wait(lambda: all(s.sealed(mid) for mid in routes), "both deliveries finished", 60)
        s.broker_barrier()
        # Второй может следовать за первым, как только state освободил M.
        left_m, _ = event(s.events(), "state", first + "-s1", lambda m: m["lastNodeId"] == "L")
        assert left_m < grants()[1][0]
        for mid in routes:
            check_one_action(s.events(), mid, 0, "pick")
            check_one_action(s.events(), mid, 1, "drop")
