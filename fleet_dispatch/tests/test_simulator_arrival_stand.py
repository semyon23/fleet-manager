"""Drive the warehouse's n023–n024 segment on an isolated WSL stand."""

import math
import os
from contextlib import ExitStack

import pytest

import fms_types_pb2 as fms
from test_control_checkpoint_stand import MID, OID, RID, Stand
from test_move_restart_stand import wait


pytestmark = pytest.mark.skipif(os.getenv("SIMULATOR_ARRIVAL_STAND") != "1",
                                reason="private WSL simulator stand")


def test_mission_arrives_at_n024(tmp_path):
    resolution = 0.05
    height = 840
    origin = [-0.776263189315796, -41.24541773796082, 0.0]
    start = dict(id="n023", u=886.83984375, v=204.0022430419922)
    goal = dict(id="n024", u=882.6770629882812, v=102.70824432373047, theta=-math.pi / 2)
    layout = dict(id="map_1", name="Warehouse arrival", width=1240, height=height,
                  meta=dict(resolution=resolution, origin=origin), waypoints=[start, goal],
                  edges=[{"id": "forward", "from": "n023", "to": "n024"},
                         {"id": "back", "from": "n024", "to": "n023"}],
                  stations=[], zones=[], assignedRobots=[])

    with ExitStack() as stack:
        stand = Stand(stack, tmp_path)

        def save_map():
            code, body = stand.http("POST", "/api/fms/maps", layout)
            if code in (0, 503):
                return False
            assert code == 201, (code, body)
            return True

        wait(save_map, "arrival map")
        reply = stand.http("POST", "/api/fms/robots",
                           dict(id=RID, manufacturer="ktc", serialNumber="amr101"))
        assert reply[0] == 201, reply
        wait(lambda: (robot := stand.robot()) and robot.connection == fms.CONNECTION_STATE_ONLINE,
             "simulator online", 25)
        reply = stand.http("POST", f"/api/fms/robots/{RID}/position",
                           dict(mapId="map_1", nodeId="n023", theta=1.58))
        assert reply[0] == 202, reply
        wait(lambda: (robot := stand.robot()) and robot.last_node_id == "n023"
             and robot.HasField("observed_order") and robot.observed_order.idle,
             "fresh start pose at n023", 25)

        mark = stand.wire.mark()
        reply = stand.http("POST", "/api/fms/missions",
                           dict(id=MID, name="Arrive at n024", mapId="map_1", requestedRobotId=RID,
                                steps=[{"nodeId": "n024"}]))
        assert reply[0] == 201, reply
        state = stand.wire.state(mark, lambda sample: sample["orderId"] == OID
                                 and sample["lastNodeId"] == "n024" and not sample["driving"],
                                 "stopped at n024", timeout=30)
        pos = state["mobileRobotPosition"]
        target_x = origin[0] + goal["u"] * resolution
        target_y = origin[1] + (height - goal["v"]) * resolution
        assert math.hypot(pos["x"] - target_x, pos["y"] - target_y) <= 0.02
        assert abs(math.remainder(pos["theta"] - goal["theta"], 2 * math.pi)) <= 0.01
        stand.wait_final("COMPLETED")
