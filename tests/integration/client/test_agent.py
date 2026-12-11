import json
import unittest
from io import BytesIO
from unittest.mock import patch

from .agent import AgentClient


class AgentClientTest(unittest.TestCase):
    @patch("client.http.urlopen")
    def test_join_heartbeat_and_leave(self, open_url):
        registration = {
            "swarm_id": "swarm-1", "node_id": "node-1", "token": "test-token",
            "heartbeat_ms": 1000, "loss_timeout_ms": 3000,
            "desired": {"action": "measure", "deployment_id": 0},
        }
        running = {"action": "rpc_running", "deployment_id": 1}
        leaving = {"action": "leave_allowed", "deployment_id": 1}
        open_url.side_effect = [
            BytesIO(json.dumps(registration).encode()),
            BytesIO(json.dumps({"desired": running}).encode()),
            BytesIO(),
            BytesIO(json.dumps({"desired": leaving}).encode()),
        ]
        agent = AgentClient("http://localhost:1042")
        observed = {"rpc": {"state": "stopped"}}

        result = agent.join(node_hw_id="test-hw", hostname="test-host", engine={}, caps={}, listen={})
        self.assertEqual(result, registration)
        self.assertEqual(agent.heartbeat(observed), running)
        agent.leave()
        self.assertEqual(agent.heartbeat(observed), leaving)

        join, first, leave, second = (call.args[0] for call in open_url.call_args_list)
        self.assertEqual([request.selector for request in (join, first, leave, second)], [
            "/agent/v1/join", "/agent/v1/heartbeat", "/agent/v1/leave", "/agent/v1/heartbeat",
        ])
        self.assertEqual(json.loads(join.data)["protocol_version"], 1)
        self.assertEqual(first.get_header("Authorization"), "Bearer test-token")
        self.assertEqual(first.get_header("X-protocol-version"), "1")
        identity = {"swarm_id": "swarm-1", "node_id": "node-1"}
        self.assertEqual(json.loads(leave.data), identity)
        for seq, request in enumerate((first, second), 1):
            body = json.loads(request.data)
            self.assertIsInstance(body.pop("ts_mono_ns"), int)
            self.assertEqual(body, {**observed, **identity, "seq": seq})

    def test_requires_registration(self):
        agent = AgentClient("http://localhost:1042")
        with self.assertRaises(RuntimeError):
            agent.heartbeat({})