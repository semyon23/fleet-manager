"""Wait for a short passage or reroute through the real control on WSL."""

import json
import os
import signal
from contextlib import ExitStack

import pytest

import fleet_database_pb2 as db
import fleet_dispatch_pb2 as dp
import fms_types_pb2 as fms
from test_independent_motion_stand import MotionStand, SERIAL
from test_move_restart_stand import wait


pytestmark = pytest.mark.skipif(os.getenv("SIPP_DETOUR_STAND") != "1",
                                reason="private WSL SIPP detour stand")
MID, OID = "timed-trip", "timed-trip-s1"
PEER = "clear-crossing"


class SippStand(MotionStand):
    def control(self):
        # MotionStand подключает сервисы напрямую. Строчный буфер нужен для
        # синхронизации теста по сообщению о решении SIPP.
        self.ctl = self.launch("control", ["stdbuf", "-oL", self.build / "fleet_control/fleet_control"],
                               DATABASE_ADDRESS=self.dbaddr, DISPATCH_ADDRESS=self.fdaddr,
                               HTTP_ADDRESS=self.ctladdr)
        wait(lambda: self.http("GET", "/api/health")[0] == 200, "control HTTP", 25)

    def prepare(self):
        import yaml

        cfg = yaml.safe_load((self.tmp / "simulator.yaml").read_text())
        cfg["mqtt"]["client_id"] = "sipp-peer"
        cfg["robots"][0]["serial_number"] = "102"
        path = self.tmp / "simulator-peer.yaml"
        path.write_text(yaml.safe_dump(cfg))
        target = "/home/ubuntu/fleet-manager/robot_simulation/config/config.yaml"
        self.peer = self.launch("simulator-peer", ["proot", "-b", f"{path}:{target}",
                                self.build / "robot_simulation/robot_simulation"], PROOT_NO_SECCOMP="1")
        self.wire.client.on_message = lambda c, u, m: None if m.dup else self.wire.message(c, u, m)
        self.wire.sub.clear()
        rc, _ = self.wire.client.subscribe("amr/v3/ktc/amr102/#", qos=1)
        assert rc == 0 and self.wire.sub.wait(5)

        # B–X–C занимает 6 м. Свободный обход через D длиннее, чем
        # короткая ветка плюс оставшееся время выезда второго робота из X.
        points = {"A": (1, 4), "B": (2, 4), "X": (4, 4), "C": (8, 4),
                  "D": (4, 17), "Y": (4, 15)}
        edges = ["AB", "BA", "BX", "XB", "XC", "CX", "BD", "DB", "DC", "CD", "XY", "YX"]
        layout = dict(id="map_1", name="SIPP detour", width=220, height=380,
                      meta={"resolution": .05, "origin": [0, 0, 0]},
                      waypoints=[dict(id=node, u=round(x / .05), v=380 - round(y / .05))
                                 for node, (x, y) in points.items()],
                      edges=[{"id": e, "from": e[0], "to": e[1]} for e in edges],
                      stations=[], zones=[], assignedRobots=[])

        def save_map():
            code, body = self.http("POST", "/api/fms/maps", layout)
            if code in (0, 503):
                return False
            assert code == 201, (code, body)
            return True

        wait(save_map, "map saved")
        for robot, start in (("A", "A"), ("D", "X")):
            reply = self.http("POST", "/api/fms/robots",
                              dict(id=robot, manufacturer="ktc", serialNumber=SERIAL[robot]))
            assert reply[0] == 201, reply
            wait(lambda: (r := self.status(robot)) and r.connection == fms.CONNECTION_STATE_ONLINE,
                 f"{robot} online", 25)
            reply = self.http("POST", f"/api/fms/robots/{robot}/position",
                              dict(mapId="map_1", nodeId=start))
            assert reply[0] == 202, reply
            wait(lambda: (r := self.status(robot)) and r.last_node_id == start and
                 r.HasField("observed_order") and r.observed_order.idle, f"{robot} positioned", 25)
        self.mark = self.wire.mark()

    def lead(self):
        reply = self.http("POST", "/api/fms/missions",
                          dict(id=MID, name=MID, requestedRobotId="A", mapId="map_1",
                               steps=[{"nodeId": "B"}, {"nodeId": "C"}]))
        assert reply[0] == 201, reply

    def events(self):
        with self.wire.lock:
            events = list(self.wire.events[self.mark:])
        return [(kind, json.loads(raw)) for kind, raw in events if kind in {"order", "state"}]

    def commands(self):
        return self.storage.ListControlCommands(db.ListControlCommandsRequest(
            mission_id=MID, include_resolved=True), timeout=3).commands


@pytest.mark.parametrize("case", ["soon", "parked", "late"])
def test_wait_or_detour(case, tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare()
        if case != "parked":
            stand.trip(PEER, "D", "Y")
            stand.state("D", PEER, lambda s: s["driving"] and s["lastNodeId"] == "X" and
                        s["mobileRobotPosition"]["y"] > 4.5, "peer is moving out of X")
        stand.lead()
        if case != "parked":
            wait(lambda: any(f"mission {MID}:" in line and "SIPP waits for confirmed release" in line
                             for line in (tmp_path / "control.log").read_text().splitlines()),
                 "SIPP chooses to wait at B", 15)
        if case == "late":
            # Останавливаем только процесс второго симулятора до финала A.
            # Старый прогноз истечёт, подтверждённого освобождения X не будет.
            os.killpg(stand.peer.pid, signal.SIGSTOP)
            stack.callback(os.killpg, stand.peer.pid, signal.SIGCONT)

        via = "X" if case == "soon" else "D"
        first_grant = wait(lambda: next((data for kind, data in stand.events()
                           if kind == "order" and data["orderId"] == OID
                           and data["orderUpdateId"] > 0), None),
                           "first grant from B", 45)
        assert [node["nodeId"] for node in first_grant["nodes"] if node["released"]] == [
            "B", via, "C"]
        stand.wire.state(stand.mark, lambda s: s["orderId"] == OID and s["lastNodeId"] == via,
                         f"A passes {via} on the original mission", timeout=55)
        stand.wire.state(stand.mark, lambda s: s["orderId"] == OID and s["lastNodeId"] == "C"
                         and not s["driving"] and not s["nodeStates"],
                         "A completes the original order", timeout=55)
        wait(lambda: stand.sealed(MID), "original mission completed", 20)
        stand.broker_barrier()
        events = stand.events()
        orders = [(i, data) for i, (kind, data) in enumerate(events)
                  if kind == "order" and data["orderId"] == OID]
        assert [data["orderUpdateId"] for _, data in orders] == [0, 1]
        assert [[n["nodeId"] for n in data["nodes"] if n["released"]] for _, data in orders] == [
            ["B"], ["B", via, "C"]]
        peer_arrival = [i for i, (kind, data) in enumerate(events) if kind == "state"
                        and data["serialNumber"] == SERIAL["D"] and data["orderId"] == PEER + "-s0"
                        and data["lastNodeId"] == "Y" and not data["driving"]]
        if case == "soon":
            assert peer_arrival and peer_arrival[0] < orders[1][0]
        if case == "late":
            assert not peer_arrival

        (command,) = [row.command for row in stand.commands() if row.command.move_node_id == "s1"]
        request = dp.ExtendMissionRequest.FromString(command.request_proto)
        assert request.revision == 1
        assert request.HasField("replace_tail") == (case != "soon")
