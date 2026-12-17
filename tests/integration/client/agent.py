from time import monotonic_ns

from .http import HttpClient


class AgentClient:
    def __init__(self, base_url: str, *, timeout: float = 5):
        self._http = HttpClient(base_url, timeout=timeout)
        self._registration = None
        self._seq = 0

    def join(self, *, node_hw_id: str, hostname: str, engine: dict, caps: dict, listen: dict) -> dict:
        response = self._http.json("POST", "/agent/v1/join", {
            "protocol_version": 1,
            "node_hw_id": node_hw_id,
            "hostname": hostname,
            "engine": engine,
            "caps": caps,
            "listen": listen,
        }, headers={"X-Protocol-Version": "1"})

        self._registration = (response["swarm_id"], response["node_id"], response["token"])
        self._seq = 0
        return response

    def heartbeat(self, observed: dict) -> dict:
        self._seq += 1
        response = self._post("heartbeat", {**observed, "seq": self._seq, "ts_mono_ns": monotonic_ns()})
        return response["desired"]

    def leave(self) -> None:
        self._post("leave", {})

    def _post(self, operation: str, payload: dict):
        if self._registration is None:
            raise RuntimeError("Call join() before sending agent messages")

        swarm_id, node_id, token = self._registration
        return self._http.json(
            "POST",
            f"/agent/v1/{operation}",
            {**payload, "swarm_id": swarm_id, "node_id": node_id},
            headers={"X-Protocol-Version": "1", "Authorization": f"Bearer {token}"},
        )