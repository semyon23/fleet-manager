"""Check which robot enters a shared corridor using orders and simulator state."""

import os
from contextlib import ExitStack

import pytest

from test_deadlock_stand import create, released
from test_intersection_order_stand import crossing_grant, map_layout
from test_move_restart_stand import wait
from test_opposing_passage_stand import add_third, at_exit
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("GROUP_PASSAGE_STAND") != "1",
                                reason="isolated opposing passage group stand")
LEAD, PEER, THIRD = "group-six", "group-nine", "group-eight"


@pytest.mark.parametrize("distant", [True, False], ids=["nine-far", "nine-near"])
def test_group_passage_uses_current_and_future_approaches(distant, tmp_path):
    # A проходит L–M–R слева направо. D и E хотят пройти навстречу после
    # независимых первых шагов. У всех свой выезд за общим участком.
    points = {"A": (2, 14), "P": (6, 14), "L": (18, 14), "M": (21, 14),
              "R": (24, 14), "Z": (28, 14), "B": (6, 10),
              "C": (24, 18), "S": (24, 60 if distant else 24), "Y": (18, 18),
              "E": (66, 10), "T": (24, 10), "W": (18, 10)}
    layout = map_layout(points, ("AP", "PL", "LM", "MR", "RZ", "PB",
                                "SC", "CR", "LY", "ET", "TR", "LW"), 1400, 1300)
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(lead_start="A", peer_start="S", layout=layout)
        add_third(stand)
        stand.mark = stand.wire.mark()

        for mid, robot, start, approach, goal in (
                (THIRD, "E", "E", "T", "W"), (PEER, "D", "S", "C", "Y")):
            create(stand, mid, robot, approach, goal)
            stand.wire.state(stand.mark, lambda s: s["orderId"] == f"{mid}-s0"
                             and s["orderUpdateId"] == 1 and s["driving"] and s["lastNodeId"] == start,
                             f"{robot} driving on its independent first step")
        create(stand, LEAD, "A", "Z")

        def passage_grants():
            events = stand.events()
            return sorted((index, mission, step, exit_node)
                          for mission, step, exit_node in ((LEAD, "s0", "Z"),
                                                           (PEER, "s1", "Y"),
                                                           (THIRD, "s1", "W"))
                          if (index := crossing_grant(events, mission, "M", step=step))
                          is not None)

        first, winner, step, exit_node = wait(passage_grants, "first corridor grant", 30)[0]
        assert winner == (LEAD if distant else PEER)
        expected = ["L", "M", "R", "Z"] if distant else ["R", "M", "L", "Y"]
        assert released(stand.events()[first - 1][1])[-4:] == expected
        log = (tmp_path / "control.log").read_text()
        assert f"opposing group: {winner} goes first to {exit_node}" in log

        wait(lambda: all(stand.sealed(mid) for mid in (LEAD, PEER, THIRD)),
             "all three missions completed", 125)
        stand.broker_barrier()
        events = stand.events()
        grants = passage_grants()
        assert len(grants) == 3
        cleared = at_exit(events, winner, exit_node, step=step)
        assert first < cleared < grants[1][0]
        if not distant:
            # A может подъехать до P, пока D удерживает общий проезд.
            approach = crossing_grant(events, LEAD, "P")
            assert approach is not None and approach < cleared
