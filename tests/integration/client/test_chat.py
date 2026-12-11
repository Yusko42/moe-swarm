import json
import unittest
from email.message import Message
from io import BytesIO
from unittest.mock import patch
from urllib.error import HTTPError

from .chat import ChatClient


class ChatClientTest(unittest.TestCase):
    def setUp(self):
        self.chat = ChatClient("http://localhost:1042")
        self.messages = [{"role": "user", "content": "Привет"}]

    @patch("client.http.urlopen")
    def test_chat_and_events(self, open_url):
        events_url = "/api/v1/chat/test-1/events"
        reply = BytesIO(json.dumps({"events_url": events_url}).encode("utf-8"))
        stream = BytesIO('event: token\ndata: {"text":"Привет"}\n\n'.encode("utf-8"))
        stream.headers = Message()
        stream.headers["Content-Type"] = "text/event-stream; charset=utf-8"
        open_url.side_effect = [reply, stream]

        url = self.chat.send_chat(self.messages, "test-1")
        events = list(self.chat.read_events(url))

        post, get = (call.args[0] for call in open_url.call_args_list)
        self.assertEqual(post.full_url, "http://localhost:1042/api/v1/chat")
        self.assertEqual(post.get_method(), "POST")
        self.assertEqual(json.loads(post.data), {
            "request_id": "test-1", "messages": self.messages, "params": {},
        })
        self.assertEqual(get.full_url, f"http://localhost:1042{events_url}")
        self.assertEqual(get.get_header("Accept"), "text/event-stream")
        self.assertEqual([(event.event_type, event.data) for event in events], [
            ("token", {"text": "Привет"}),
        ])

    @patch("client.http.urlopen")
    def test_keeps_http_status(self, open_url):
        for status in (400, 409, 413, 429):
            with self.subTest(status=status):
                failure = HTTPError("http://localhost:1042/api/v1/chat", status, "", None, BytesIO())
                with failure:
                    open_url.side_effect = failure
                    with self.assertRaises(HTTPError) as error:
                        self.chat.send_chat(self.messages, "test-1")
                    self.assertEqual(error.exception.code, status)
