from collections.abc import Iterator
from io import TextIOWrapper
from urllib.parse import quote

from .http import HttpClient
from .sse import ChatEvent, parse_events


class ChatClient:
    def __init__(self, base_url: str, *, timeout: float = 30):
        self._http = HttpClient(base_url, timeout=timeout)

    def send_chat(self, messages, request_id, *, page_id=None, max_new_tokens=None, params=None) -> str:
        payload = {
            "request_id": request_id,
            "messages": messages,
            "params": {} if params is None else params,
        }
        if page_id is not None:
            payload["page_id"] = page_id
        if max_new_tokens is not None:
            payload["max_new_tokens"] = max_new_tokens

        result = self._http.json("POST", "/api/v1/chat", payload)
        return result["events_url"]

    def read_events(self, events_url: str) -> Iterator[ChatEvent]:
        with self._http.open("GET", events_url, accept="text/event-stream") as response:
            if response.headers.get_content_type() != "text/event-stream":
                raise ValueError("Expected a text/event-stream response")
            with TextIOWrapper(response, encoding="utf-8") as lines:
                yield from parse_events(lines)

    def cancel(self, request_id: str) -> None:
        self._http.json("POST", f"/api/v1/chat/{quote(request_id, safe='')}/cancel")

    def get_state(self) -> dict:
        return self._http.json("GET", "/api/v1/state")

    def estimate(self, messages) -> dict:
        return self._http.json("POST", "/api/v1/context/estimate", {"messages": messages})