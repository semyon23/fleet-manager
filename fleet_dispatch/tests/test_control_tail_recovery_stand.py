"""Recover both sides of a journaled route replacement on a private WSL stand."""
import json
import os
import uuid
from contextlib import ExitStack

import grpc
import pytest

import fleet_database_pb2 as db
import fleet_dispatch_pb2 as dp
import fms_types_pb2 as fms
from test_control_checkpoint_stand import MID, OID, RID, Proxy, Stand
from test_move_restart_stand import BASE, stop, wait


pytestmark = pytest.mark.skipif(os.getenv("CONTROL_TAIL_RECOVERY_STAND") != "1",
                                reason="isolated WSL control route recovery stand")


class JournalGate(Proxy):
    def __init__(self, stack, upstream):
        self.hold_revision = 1
        super().__init__(stack, upstream)

    def service(self, details):
        handler = super().service(details)
        if details.method.rsplit("/", 1)[-1] != "PutControlCommand":
            return handler

        def unary(raw, ctx):
            cmd = db.PutControlCommandRequest.FromString(raw).command
            if (cmd.kind == db.CONTROL_COMMAND_KIND_EXTEND_MISSION and
                    cmd.revision == self.hold_revision):
                # Удерживаем обычную выдачу до записи, сохраняя старый VDA order.
                self.hit("held revision " + str(cmd.revision))
                ctx.abort(grpc.StatusCode.UNAVAILABLE, "test holds the next journal write")
            return handler.unary_unary(raw, ctx)

        return grpc.unary_unary_rpc_method_handler(unary)


class TailRecoveryStand(Stand):
    def control(self):
        if not isinstance(self.dbproxy, JournalGate):
            self.dbproxy = JournalGate(self.stack, self.dbaddr)
        super().control()

    def old_route(self):
        layout = dict(id="map_1", name="Tail recovery", width=400, height=100,
                      meta={"resolution": .05, "origin": [0, 0, 0]},
                      waypoints=[dict(id=name, u=u, v=v) for name, u, v in
                                 [("B", 20, 50), ("C", 220, 50), ("D", 100, 10)]],
                      edges=[dict(id=e, **{"from": e[0], "to": e[1]}) for e in
                             ("BC", "CB", "BD", "DB", "DC", "CD")],
                      stations=[], zones=[], assignedRobots=[])

        def save_map():
            code, body = self.http("POST", "/api/fms/maps", layout)
            if code == 503:
                return False
            assert code == 201, (code, body)
            return True

        wait(save_map, "map loaded")
        code, body = self.http("POST", "/api/fms/robots", dict(id=RID, manufacturer="ktc", serialNumber="amr101"))
        assert code == 201, (code, body)
        wait(lambda: (r := self.robot()) and r.connection == fms.CONNECTION_STATE_ONLINE, "robot online")
        code, body = self.http("POST", f"/api/fms/robots/{RID}/position", dict(mapId="map_1", nodeId="B"))
        assert code == 202, (code, body)
        wait(lambda: (r := self.robot()) and r.last_node_id == "B" and r.HasField("observed_order")
             and r.observed_order.idle, "robot localized at B")
        self.mark = self.wire.mark()
        code, body = self.http("POST", "/api/fms/missions", dict(id=MID, name="Tail recovery", mapId="map_1",
                               steps=[{"nodeId": "C"}], requestedRobotId=RID))
        assert code == 201, (code, body)
        self.at("B", 0, [("C", False)])
        wait(lambda: self.dbproxy.count("held revision 1"), "initial extension held before journal commit")

        def at_base():
            reply = self.api.GetMission(dp.GetMissionRequest(mission_id=MID), timeout=3)
            p = reply.status.steps[0].move
            return p.waiting_for_release and p.last_node_id == "B" and p.revision == p.confirmed_revision == 0

        wait(at_base, "dispatch verified the old boundary")

    def at(self, node, update, remaining):
        return self.wire.state(self.mark, lambda s: s["orderId"] == OID and s["orderUpdateId"] == update and
                               s["lastNodeId"] == node and not s["driving"] and
                               [(n["nodeId"], n["released"]) for n in s["nodeStates"]] == remaining,
                               f"robot stopped at {node}, update {update}")

    def save_detour(self):
        # Пока выбор объезда не подключён, создаём одну точную запись через API журнала.
        (stored,) = self.commands()
        assert stored.command.kind == db.CONTROL_COMMAND_KIND_ADD_MISSION and not stored.resolved
        add = dp.AddMissionRequest.FromString(stored.command.request_proto)
        original = add.mission.nodes[0].move
        assert [n.node_id for n in original.nodes] == ["B", "C"] and original.released_nodes == 1

        request = dp.ExtendMissionRequest(mission_id=MID, move_node_id="s0", revision=1, released_nodes=2)
        request.replace_tail.from_index = 0
        request.replace_tail.nodes.add(node_id="D", x=5., y=4.5, map_id="map_1")
        request.replace_tail.nodes.add().CopyFrom(original.nodes[-1])
        request.replace_tail.edges.add(edge_id="BD")
        request.replace_tail.edges.add(edge_id="DC")

        row = db.ControlCommandRecord()
        row.CopyFrom(stored.command)
        row.kind = db.CONTROL_COMMAND_KIND_EXTEND_MISSION
        row.move_node_id, row.revision = "s0", 1
        row.command_id = json.dumps([MID, row.attempt, row.kind, "s0", 1], separators=(",", ":"))
        row.request_proto = request.SerializeToString()
        snap = json.loads(row.recovery_json)
        snap["routes"][0], snap["edges"][0] = ["B", "D", "C"], ["BD", "DC"]
        snap["protectedBase"].update(nodes=[0, 2], edges=[2], reached=0)
        row.recovery_json = json.dumps(snap)
        saved = self.storage.PutControlCommand(db.PutControlCommandRequest(command=row), timeout=3)
        assert not saved.resolved
        return request

    def route(self, source):
        code, body = self.http("GET", "/api/fms/routes?mapId=map_1")
        if code == 200:
            return next((r for r in body["items"] if r["missionId"] == MID and r["progressSource"] == source), None)

    def updates(self):
        marker = uuid.uuid4().hex.encode()
        since = self.wire.mark()
        self.wire.client.publish(BASE + "barrier", marker, qos=1).wait_for_publish(3)
        wait(lambda: marker in self.wire.raw("barrier", since), "MQTT observer caught up")
        orders = (json.loads(raw) for raw in self.wire.raw("order", self.mark))
        return [o["orderUpdateId"] for o in orders if o["orderId"] == OID]


@pytest.mark.parametrize("case", ["journal_only", "confirmed"])
def test_control_recovers_journaled_tail(case, tmp_path):
    with ExitStack() as stack:
        s = TailRecoveryStand(stack, tmp_path)
        s.old_route()
        stop(s.ctl, abrupt=True)
        request = s.save_detour()
        assert s.updates() == [0]
        if case == "journal_only":
            # Прямое наблюдение во время сверки должно показать, что робот ещё на старой ревизии.
            s.fdproxy.disconnect_missions()
            s.dbproxy.hold_revision = None
            before = s.fdproxy.count("GetExecutionCheckpoint")
            s.control()
            route = wait(lambda: s.route("scoped_read"), "old route during command reconciliation", 30)
            assert route["released"] == {"nodes": ["B"], "edges": []}
            assert route["planned"] == {"nodes": ["B", "C"], "edges": ["BC"]}

            def assessment():
                code, body = s.http("GET", f"/api/fms/routes/recovery-assessment?missionId={MID}&robotId={RID}")
                if code == 200 and body["reason"] == "route replacement is awaiting confirmation":
                    return body

            assert not wait(assessment, "unconfirmed tail blocks another extension", 20)["granted"]
            wait(lambda: s.fdproxy.count("GetExecutionCheckpoint") >= before + 2, "pending command rechecked", 20)
            assert s.fdproxy.count("ExtendMission") == s.fdproxy.count("ExtendMissionDuringRecovery") == 0
            assert s.updates() == [0]
            rows = s.commands()
            assert len(rows) == 2 and all(not row.resolved for row in rows)
            assert rows[-1].command.request_proto == request.SerializeToString()
            return

        s.api.ExtendMission(request, timeout=8)
        s.at("D", 1, [("C", False)])
        s.dbproxy.hold_revision = 2
        s.control()
        route = wait(lambda: s.route("mission_stream"), "control resumed the confirmed detour", 30)
        assert route["released"] == {"nodes": ["D"], "edges": []}
        assert route["planned"] == {"nodes": ["D", "C"], "edges": ["DC"]}
        assert s.updates() == [0, 1]

        s.dbproxy.hold_revision = None
        s.at("C", 2, [])
        s.wait_final("COMPLETED")
        rows = wait(lambda: (r := s.commands()) and len(r) == 3 and all(row.resolved for row in r) and r,
                    "control closed original Add, tail and subsequent extension", 25)
        assert rows[1].command.request_proto == request.SerializeToString()
        last = dp.ExtendMissionRequest.FromString(rows[2].command.request_proto)
        assert last.revision == 2 and last.released_nodes == 3 and not last.HasField("replace_tail")
        assert s.updates() == [0, 1, 2]
