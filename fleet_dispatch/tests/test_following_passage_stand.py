"""Verify that announced bases follow confirmed progress across a merge."""

import json
import os
from contextlib import ExitStack

import pytest

from test_deadlock_stand import released
from test_intersection_order_stand import crossing_grant, map_layout
from test_move_restart_stand import wait
from test_opposing_passage_stand import add_third, at_exit
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("FOLLOWING_PASSAGE_STAND") != "1",
                                reason="isolated simulator following passage stand")
LEAD = "following-lead"
NEAR = "following-near"
PEER = "following-peer"
POINTS = {"A": (2, 8), "D": (6, 2), "E": (6, 20), "P": (6, 8), "X": (9, 8),
          "W": (10.5, 8), "K": (12, 8), "T": (38, 8), "Z": (9, 11), "G": (42, 8),
          "Y": (38, 12), "H": (38, 4)}
ROADS = ("AP", "DP", "EP", "PX", "XW", "WK", "KT", "XZ", "TG", "TY", "TH")


@pytest.mark.parametrize("case", ["moving", "paused", "oncoming"])
def test_following_starts_before_leader_leaves_the_lane(case, tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path, max_state_interval_ms=30_000)
        stand.prepare(lead_start="A", peer_start="D", layout=map_layout(POINTS, ROADS, 900, 450))
        add_third(stand)
        if case == "oncoming":
            stand.place("E", "Z")
        stand.mark = stand.wire.mark()

        # Выданный D участок держит слияние P, пока A и E получают свои горизонты.
        stand.trip(LEAD, "D", "Y")
        wait(lambda: crossing_grant(stand.events(), LEAD, "X"), "leader reserves P and X", 20)
        stand.trip(NEAR, "A", "G")
        stand.trip(PEER, "E", "E" if case == "oncoming" else "H")
        for mid in (NEAR, PEER):
            stand.wire.state(stand.mark, lambda st: st["orderId"] == mid + "-s0"
                             and st["orderUpdateId"] == 0 and st.get("newBaseRequest")
                             and not st["driving"], f"{mid} waiting before the merge")
        stand.state("D", LEAD, lambda st: st["lastNodeId"] == "K" and st["driving"],
                    "leader enters K–T")
        events = stand.events()
        for mid in (NEAR, PEER):
            first_order = next(i + 1 for i, (kind, msg) in enumerate(events)
                               if kind == "order" and msg["orderId"] == mid + "-s0")
            assert first_order < at_exit(events, LEAD, "K")
        if case == "paused":
            # На длинном ребре останавливаем D. У A есть место W за пересечениями P и X.
            code, reply = stand.http("POST", "/api/fms/robots/D/pause", {})
            assert code == 202, reply
            stand.state("D", LEAD, lambda st: st["lastNodeId"] == "K"
                        and st.get("paused") and not st["driving"], "leader paused on K–T")

        if case == "oncoming":
            into_crossing = wait(lambda: crossing_grant(stand.events(), PEER, "X"),
                                 "opposing robot gets the exit from X towards P", 20)
            assert crossing_grant(stand.events(), NEAR, "X") is None
            stand.wire.state(stand.mark, lambda st: st["orderId"] == PEER + "-s0"
                             and st["lastNodeId"] == "E", "opposing robot clears P")
        else:
            into_crossing = wait(lambda: crossing_grant(stand.events(), NEAR, "X"),
                                 "nearest following robot gets the exit W", 20)
            events = stand.events()
            assert released(events[into_crossing - 1][1]) == ["A", "P", "X", "W"]
            assert crossing_grant(events, PEER, "X") is None

        if case == "paused":
            stand.state("A", NEAR, lambda st: st["lastNodeId"] == "W" and
                        st.get("newBaseRequest") and not st["driving"], "follower waits outside X at W")
            # Повтор старого state из X не освобождает текущий узел K.
            stale = next(msg for kind, msg in stand.events() if kind == "state"
                         and msg["orderId"] == LEAD + "-s0" and msg["lastNodeId"] == "X")
            sent = stand.wire.client.publish("amr/v3/ktc/amr102/state", json.dumps(stale), qos=1)
            sent.wait_for_publish(timeout=5)
            assert sent.is_published()
            stand.broker_barrier()
            assert crossing_grant(stand.events(), NEAR, "K") is None
            code, reply = stand.http("POST", "/api/fms/robots/D/resume", {})
            assert code == 202, reply

        allowed = wait(lambda: crossing_grant(stand.events(), NEAR, "K"), "release K after leader", 60)
        events = stand.events()
        # Встречному нужен X, попутному для остановки нужен ещё и W.
        clears_entry = at_exit(events, LEAD, "W" if case == "oncoming" else "K")
        assert clears_entry < into_crossing < at_exit(events, LEAD, "T") < allowed
        wait(lambda: all(stand.sealed(mid) for mid in (LEAD, NEAR, PEER)), "all three missions finish", 110)
        stand.broker_barrier()
        if case == "oncoming":
            events = stand.events()
            assert into_crossing < at_exit(events, PEER, "E") < crossing_grant(events, NEAR, "X")
