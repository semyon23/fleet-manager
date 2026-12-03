"""Keep a departure from an already granted intermediate destination."""

import os
import threading
from contextlib import ExitStack

import grpc
import pytest

import fleet_database_pb2 as db
from test_control_checkpoint_stand import Proxy
from test_deadlock_stand import create, released
from test_move_restart_stand import wait
from test_multi_release_forecast_stand import add_free_robot
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("PARKING_EXIT_STAND") != "1",
                                reason="isolated parking exit stand")
LEAD, PARK = "parking-lead", "parking-terminal"


def layout():
    points = {"S": (1, 4), "L": (14, 4), "X": (17, 4), "G": (20, 4),
              "P": (16, 8), "J": (19, 8), "T": (16, 11), "E": (23, 4)}
    roads = ("SL", "LX", "XG", "LP", "PJ", "JG", "TP", "GE")
    return dict(id="map_1", name="Parking exit", width=550, height=300,
                meta={"resolution": .05, "origin": [0, 0, 0]},
                waypoints=[dict(id=node, u=round(x / .05), v=300 - round(y / .05))
                           for node, (x, y) in points.items()],
                edges=[dict(id=e, **{"from": e[0], "to": e[1]})
                       for road in roads for e in (road, road[::-1])],
                stations=[], zones=[], assignedRobots=[])


class ParkingAck(Proxy):
    def __init__(self, stack, upstream):
        self.armed = False
        self.committed = threading.Event()
        self.release = threading.Event()
        super().__init__(stack, upstream)
        stack.callback(self.release.set)

    def service(self, details):
        handler = super().service(details)
        if not details.method.endswith("/PutControlCommand"):
            return handler

        def unary(raw, context):
            command = db.PutControlCommandRequest.FromString(raw).command
            reply = handler.unary_unary(raw, context)
            if (self.armed and command.mission_id == PARK and
                    command.kind == db.CONTROL_COMMAND_KIND_EXTEND_MISSION):
                self.armed = False
                self.committed.set()
                while not self.release.wait(.02):
                    if not context.is_active():
                        context.abort(grpc.StatusCode.CANCELLED, "parking ACK hold expired")
            return reply

        return grpc.unary_unary_rpc_method_handler(unary)


class ParkingStand(SippStand):
    def control(self):
        self.parking_ack = ParkingAck(self.stack, self.dbaddr)
        self.ctl = self.launch("control", ["stdbuf", "-oL", self.build / "fleet_control/fleet_control"],
                               DATABASE_ADDRESS=f"127.0.0.1:{self.parking_ack.port}",
                               DISPATCH_ADDRESS=self.fdaddr, HTTP_ADDRESS=self.ctladdr)
        wait(lambda: self.http("GET", "/api/health")[0] == 200, "control HTTP", 25)


def grant(stand, mid, step, node):
    return next((i + 1 for i, (kind, msg) in enumerate(stand.events())
                 if kind == "order" and msg["orderId"] == f"{mid}-s{step}" and node in released(msg)), None)


def parked_denial(stand):
    return ("parking at P would close the exit from L to G for mission " + LEAD
            in (stand.tmp / "control.log").read_text())


@pytest.mark.parametrize("case", ["occupied", "free", "after-journal"])
def test_parking_exit(case, tmp_path):
    with ExitStack() as stack:
        stand = ParkingStand(stack, tmp_path)
        stand.prepare(lead_start="S", peer_start="T", layout=layout())
        add_free_robot(stand)
        if case == "occupied":
            stand.place("E", "X")

        create(stand, LEAD, "A", "L", "G")
        wait(lambda: grant(stand, LEAD, 0, "L"), "A has permission to arrive at L")
        if case == "after-journal":
            stand.parking_ack.armed = True
        stand.trip(PARK, "D", "P")

        if case == "after-journal":
            # На первой проверке X свободен. Перекрываем X между COMMIT
            # и отправкой парковки. D должен дождаться повторного освобождения.
            try:
                assert stand.parking_ack.committed.wait(10), "the parking grant was not journaled"
                stand.place("E", "X")
                stand.broker_barrier()
            finally:
                stand.parking_ack.release.set()
            wait(lambda: parked_denial(stand), "parking was rechecked after journal ACK", 6)
            stand.broker_barrier()
            assert not grant(stand, PARK, 0, "P")
            stand.place("E", "E")

        if case == "occupied":
            wait(lambda: parked_denial(stand), "protection starts while A is approaching L")
            stand.broker_barrier()
            assert not grant(stand, PARK, 0, "P")
            stand.wire.state(stand.mark, lambda st: st["orderId"] == LEAD + "-s1"
                             and st["lastNodeId"] == "J", "A clears P via J", timeout=40)

        wait(lambda: stand.sealed(LEAD) and stand.sealed(PARK), "both missions completed", 55)
        stand.broker_barrier()
        parking_order = grant(stand, PARK, 0, "P")
        assert parking_order is not None
        if case == "occupied":
            clear = next(i + 1 for i, (kind, msg) in enumerate(stand.events())
                         if kind == "state" and msg["orderId"] == LEAD + "-s1" and msg["lastNodeId"] == "J")
            assert clear < parking_order
        elif case == "free":
            assert parking_order < grant(stand, LEAD, 1, "X")
        stand.check_grants("D", PARK, ["T", "P"])
