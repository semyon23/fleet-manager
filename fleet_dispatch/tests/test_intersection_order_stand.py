"""Choose who crosses first using two real orders and confirmed robot state."""

import json
import os
from contextlib import ExitStack
from urllib.request import urlopen

import pytest

from test_deadlock_stand import create, released
from test_move_restart_stand import wait
from test_multi_release_forecast_stand import add_free_robot
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("INTERSECTION_ORDER_STAND") != "1",
                                reason="isolated crossing order stand")
FAR, NEAR = "crossing-far", "crossing-near"
THIRD = "crossing-third"


def map_layout(points, roads, width, height):
    return dict(id="map_1", name="Intersection order", width=width, height=height,
                meta={"resolution": .05, "origin": [0, 0, 0]},
                waypoints=[dict(id=node, u=round(x / .05), v=height - round(y / .05))
                           for node, (x, y) in points.items()],
                edges=[dict(id=edge, **{"from": edge[0], "to": edge[1]})
                       for road in roads for edge in (road, road[::-1])],
                stations=[], zones=[], assignedRobots=[])


def layout(*, separate_junction=False):
    # У D есть 17 м уже выданного подъезда S–C. A должен проехать 25 м до X.
    points = {"S": (1, 8), "C": (18, 8), "X": (22, 8), "Y": (27, 8),
              "A": (22, 33), "Z": (22, 3), "H": (18, 12), "E": (30, 8)}
    roads = ("SC", "CX", "XY", "AX", "XZ", "CH", "YE")
    width = 660
    if separate_junction:
        # A проходит через W и X. Третий робот идёт только через W.
        # Длинный подъезд к Q удерживает W вне его первого разрешения.
        points.update(W=(22, 22), E=(59, 22), Q=(30, 22), V=(16, 22), K=(30, 27))
        roads = ("SC", "CX", "XY", "AW", "WX", "XZ", "CH", "EQ", "QW", "WV", "QK")
        width = 1250
    return map_layout(points, roads, width, 700)


def detour_layout():
    # Старый второй шаг A идёт через E–Q–Y до Z. Объезд через L–X обходит Y.
    # C — точка перед первым перекрёстком X, поэтому первая base D заканчивается в C.
    points = {"I": (19, 34), "A": (21, 34), "L": (8, 31), "Z": (22, 3),
              "S": (1, 8), "C": (18, 8), "X": (22, 8),
              "Y": (27, 8), "T": (60, 8), "E": (24, 35), "Q": (26, 14),
              "R": (29, 14), "U": (33, 4)}
    roads = ("IA", "AE", "EQ", "QY", "QR", "YZ", "XZ",
             "SC", "CX", "XY", "YT", "YU")
    layout = map_layout(points, roads, 1240, 740)
    # Односторонний подъезд позволяет A ждать на L, пока X физически занят.
    layout["edges"].extend(dict(id=edge, **{"from": edge[0], "to": edge[1]}) for edge in ("AL", "LX"))
    return layout


def connected_layout():
    # A едет через W и X. Третий робот подходит к W по отдельной ветке.
    points = {"I": (17, 36), "A": (22, 36), "W": (22, 22), "X": (22, 8),
              "Z": (22, 3), "S": (1, 8), "C": (18, 8), "H": (18, 12),
              "Y": (27, 8), "Q": (29, 22), "K": (29, 27), "E": (55, 22),
              "V": (16, 22)}
    roads = ("IA", "AW", "WX", "XZ", "SC", "CX", "CH", "XY", "WQ", "QK", "EQ", "WV")
    return map_layout(points, roads, 1140, 760)


def crossing_grant(events, mission, node="X", *, step="s0"):
    return next((index + 1 for index, (kind, msg) in enumerate(events)
                 if kind == "order" and msg["orderId"] == f"{mission}-{step}" and node in released(msg)), None)


@pytest.mark.parametrize("blocked", [False, True], ids=["near-robot-first", "exit-occupied"])
def test_intersection_order(blocked, tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(lead_start="A", peer_start="S", layout=layout())
        add_free_robot(stand)
        if blocked:
            stand.place("E", "Y")

        stand.trip(NEAR, "D", "Y")
        stand.state("D", NEAR, lambda state: state["orderUpdateId"] == 1 and state["driving"]
                    and state["lastNodeId"] == "S" and 7.5 < state["mobileRobotPosition"]["x"] < 10.0,
                    "D is moving toward C with the crossing outside its base")
        stand.trip(FAR, "A", "Z")

        winner, loser = (FAR, NEAR) if blocked else (NEAR, FAR)
        wait(lambda: crossing_grant(stand.events(), winner), f"first crossing grant for {winner}", 20)
        if blocked:
            wait(lambda: stand.sealed(FAR), "A completed while the exit for D was occupied", 55)
            stand.place("E", "E")

        wait(lambda: stand.sealed(FAR) and stand.sealed(NEAR), "both original missions completed", 70)
        stand.broker_barrier()
        events = stand.events()
        first = crossing_grant(events, winner)
        second = crossing_grant(events, loser)
        assert first is not None and second is not None
        exit_node = "Z" if blocked else "Y"
        clear = next(index + 1 for index, (kind, msg) in enumerate(events)
                     if kind == "state" and msg["orderId"] == winner + "-s0" and msg["lastNodeId"] == exit_node)
        assert first < clear < second
        if not blocked:
            # Первое разрешение включает и перекрёсток, и его выход.
            assert released(events[first - 1][1])[-2:] == ["X", "Y"]
            assert "[traffic] intersection X: D before A" in (tmp_path / "control.log").read_text()


def test_intersection_order_with_a_peer_on_another_junction(tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(lead_start="A", peer_start="S", layout=layout(separate_junction=True))
        add_free_robot(stand)
        stand.wire.sub.clear()
        rc, _ = stand.wire.client.subscribe("amr/v3/ktc/amr103/#", qos=1)
        assert rc == 0 and stand.wire.sub.wait(5)

        stand.trip(THIRD, "E", "V")
        first_third = wait(lambda: crossing_grant(stand.events(), THIRD, "Q"), "E received the approach to Q")
        _, third_order = stand.events()[first_third - 1]
        assert released(third_order) == ["E", "Q"]
        assert any(node["nodeId"] == "W" and not node["released"] for node in third_order["nodes"])

        stand.trip(NEAR, "D", "Y")
        stand.state("D", NEAR, lambda state: state["orderUpdateId"] == 1 and state["driving"]
                    and state["lastNodeId"] == "S" and 7.5 < state["mobileRobotPosition"]["x"] < 10.0,
                    "D is moving toward C with X outside its base")
        stand.trip(FAR, "A", "Z")

        def first_through_x():
            events = stand.events()
            crossings = [(index, mid) for mid in (NEAR, FAR)
                         if (index := crossing_grant(events, mid)) is not None]
            return min(crossings) if crossings else None

        index, winner = wait(first_through_x, "first grant through X", 25)
        assert winner == NEAR
        assert not crossing_grant(stand.events()[:index], THIRD, "W")
        wait(lambda: all(stand.sealed(mid) for mid in (NEAR, FAR, THIRD)), "all three missions completed", 90)
        stand.broker_barrier()
        events = stand.events()
        clear = next(i + 1 for i, (kind, msg) in enumerate(events)
                     if kind == "state" and msg["orderId"] == NEAR + "-s0" and msg["lastNodeId"] == "Y")
        assert index < clear < crossing_grant(events, FAR)
        assert "[traffic] intersection X: D before A" in (tmp_path / "control.log").read_text()


@pytest.mark.parametrize("third_needs_exit", [False, True], ids=["exit-free", "third-needs-exit"])
def test_intersection_exit_after_detour(third_needs_exit, tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(lead_start="I", peer_start="S", layout=detour_layout())
        add_free_robot(stand)
        # Удерживаем X до подтверждения подъезда A по объезду.
        # На свободной карте D может продлить base сразу после начала движения.
        add_free_robot(stand, robot="F", serial=104, at="X")

        def blocker_at_x():
            with urlopen(f"http://{stand.dbhttpaddr}/api/fms/robots/F", timeout=3) as reply:
                robot = json.load(reply)
            status = robot.get("status") or {}
            return status.get("lastNodeId") == "X" and status.get("driving") is False

        wait(blocker_at_x, "fleet records F stopped on X")
        if third_needs_exit:
            stand.wire.sub.clear()
            rc, _ = stand.wire.client.subscribe("amr/v3/ktc/amr103/#", qos=1)
            assert rc == 0 and stand.wire.sub.wait(5)
            # У E отдельный текущий шаг до Q. Y нужен в следующем шаге.
            create(stand, THIRD, "E", "Q", "U")
            index = wait(lambda: crossing_grant(stand.events(), THIRD, "Q"), "E got its approach to Q")
            _, order = stand.events()[index - 1]
            assert released(order) == ["E", "Q"]

        # У D проезд до Y — отдельный шаг. Пока T занят, остановка для D
        # допустима только если она сохраняет проезд E через Y.
        create(stand, NEAR, "D", "Y", "T")
        near_approach = wait(lambda: crossing_grant(stand.events(), NEAR, "C"), "D receives its approach to C")
        assert released(stand.events()[near_approach - 1][1]) == ["S", "C"]
        stand.state("D", NEAR, lambda state: state["orderUpdateId"] == 1 and state["driving"],
                    "D is approaching C before the crossing")
        create(stand, FAR, "A", "A", "Z")

        def original_order():
            return next((msg for kind, msg in stand.events() if kind == "order"
                         and msg["orderId"] == f"{FAR}-s1" and msg["orderUpdateId"] == 0), None)

        original = wait(original_order, "A starts its second step while X is held")
        assert [node["nodeId"] for node in original["nodes"]] == ["A", "E", "Q", "Y", "Z"]
        far_approach = wait(lambda: crossing_grant(stand.events(), FAR, "L", step="s1"),
                            "A receives its detour approach to L")
        detour = stand.events()[far_approach - 1][1]
        assert [node["nodeId"] for node in detour["nodes"]] == ["A", "L", "X", "Z"]
        assert released(detour) == ["A", "L"]
        stand.wire.state(stand.mark, lambda s: s["orderId"] == f"{FAR}-s1" and
                         s["orderUpdateId"] == detour["orderUpdateId"], "A confirmed its detour approach")
        assert crossing_grant(stand.events(), NEAR) is None
        assert crossing_grant(stand.events(), FAR, step="s1") is None
        if third_needs_exit:
            assert crossing_grant(stand.events(), THIRD, "Y", step="s1") is None
        # Пока T занят, Y остаётся единственным выходом D из X.
        stand.place("F", "T")
        if third_needs_exit:
            reason = f"mission {NEAR}: waiting at Y would close the exit from Q to U for mission {THIRD}"
            wait(lambda: reason in (tmp_path / "control.log").read_text(), "D preserves E's exit through Y")

        def first_through_x():
            events = stand.events()
            return min(((i, mid) for mid, step in ((FAR, "s1"), (NEAR, "s0"))
                        if (i := crossing_grant(events, mid, step=step)) is not None), default=None)

        first, winner = wait(first_through_x, "first released X after A has to detour", 25)
        events = stand.events()
        if third_needs_exit:
            assert winner == FAR
            exit_order, exit_node = f"{FAR}-s1", "Z"
        else:
            assert winner == NEAR
            assert released(events[first - 1][1]) == ["C", "X", "Y"]
            exit_order, exit_node = f"{NEAR}-s0", "Y"
        stand.wire.state(stand.mark, lambda s: s["orderId"] == exit_order and s["lastNodeId"] == exit_node,
                         f"{winner} clears X", timeout=60)
        stand.place("F", "I")

        missions = (NEAR, FAR, THIRD) if third_needs_exit else (NEAR, FAR)
        wait(lambda: all(stand.sealed(mid) for mid in missions), "original missions completed", 110)
        stand.broker_barrier()
        events = stand.events()
        far_grant = crossing_grant(events, FAR, step="s1")
        near_grant = crossing_grant(events, NEAR)
        assert far_grant is not None and near_grant is not None
        z_grant = crossing_grant(events, FAR, "Z", step="s1")
        far_at_z = next(i + 1 for i, (kind, msg) in enumerate(events)
                        if kind == "state" and msg["orderId"] == f"{FAR}-s1" and msg["lastNodeId"] == "Z")
        assert z_grant is not None and far_grant <= z_grant < far_at_z

        if third_needs_exit:
            third_grant = crossing_grant(events, THIRD, "Y", step="s1")
            assert third_grant is not None and third_grant < near_grant
            assert first < far_at_z < near_grant
            return

        clear = next(i + 1 for i, (kind, msg) in enumerate(events)
                     if kind == "state" and msg["orderId"] == f"{NEAR}-s0" and msg["lastNodeId"] == "Y")
        assert first < clear < far_grant


@pytest.mark.parametrize("dependent", [False, True], ids=["independent-approach", "waiting-for-exit"])
def test_intersection_compares_connected_waits(dependent, tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(lead_start="I", peer_start="S", layout=connected_layout())
        add_free_robot(stand)
        stand.wire.sub.clear()
        rc, _ = stand.wire.client.subscribe("amr/v3/ktc/amr103/#", qos=1)
        assert rc == 0 and stand.wire.sub.wait(5)
        if dependent:
            stand.place("E", "Q")
        else:
            stand.trip(THIRD, "E", "V")
            approach = wait(lambda: crossing_grant(stand.events(), THIRD, "Q"), "E got its approach to Q")
            assert released(stand.events()[approach - 1][1]) == ["E", "Q"]

        stand.trip(NEAR, "D", "Y")
        stand.state("D", NEAR, lambda state: state["orderUpdateId"] == 1 and state["driving"]
                    and state["lastNodeId"] == "S" and 4.0 < state["mobileRobotPosition"]["x"] < 6.5,
                    "D is on its way to C")
        code, result = stand.http("POST", "/api/fms/missions",
                                  dict(id=FAR, name=FAR, requestedRobotId="A", mapId="map_1",
                                       steps=[{"nodeId": "A"}, {"nodeId": "Z"}]))
        assert code == 201, result
        if dependent:
            # У A уже защищено прибытие к началу второго шага. Стоянка E на W
            # закрыла бы его единственный выезд. E запрашивает W до выбора у X.
            wait(lambda: crossing_grant(stand.events(), FAR, "A"), "A got its first step")
            stand.trip(THIRD, "E", "W")

        def first_through_x():
            events = stand.events()
            return min(((i, mid) for mid, step in ((FAR, "s1"), (NEAR, "s0"))
                        if (i := crossing_grant(events, mid, step=step)) is not None), default=None)

        first, winner = wait(first_through_x, "first released X on the connected layout", 30)
        events = stand.events()
        assert crossing_grant(events[:first], THIRD, "W") is None
        if dependent:
            assert any(kind == "state" and msg["orderId"] == f"{THIRD}-s0"
                       and msg["lastNodeId"] == "Q" and msg.get("newBaseRequest")
                       for kind, msg in events[:first])
            assert winner == FAR
        else:
            assert winner == NEAR

        wait(lambda: all(stand.sealed(mid) for mid in (FAR, NEAR, THIRD)), "all three missions completed", 115)
        stand.broker_barrier()
        events = stand.events()
        winner_step = "s1" if dependent else "s0"
        winner_exit = "Z" if dependent else "Y"
        clear = next(i + 1 for i, (kind, msg) in enumerate(events)
                     if kind == "state" and msg["orderId"] == f"{winner}-{winner_step}"
                     and msg["lastNodeId"] == winner_exit)
        loser_grant = crossing_grant(events, NEAR) if dependent else crossing_grant(events, FAR, step="s1")
        assert loser_grant is not None and first < clear < loser_grant
        if dependent:
            # W освобождается, когда A дошёл до следующего узла X.
            past_w = next(i + 1 for i, (kind, msg) in enumerate(events)
                          if kind == "state" and msg["orderId"] == f"{FAR}-s1" and msg["lastNodeId"] == "X")
            third_grant = crossing_grant(events, THIRD, "W")
            assert third_grant is not None and past_w < third_grant
            assert "[traffic] crossing wait X: A before D" in (tmp_path / "control.log").read_text()
        else:
            assert "[traffic] intersection X: D before A" in (tmp_path / "control.log").read_text()
