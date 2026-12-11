import unittest

from .sse import ChatEvent, parse_events


REBUILD_STREAM = """\
: ping
retry: 3000

id: 1
event: accepted
data: {"request_id": "test-1", "attempt": 1}

id: 2
event: queued
data: {"position": 1, "reason": "busy"}

id: 3
event: started
data: {"input_tokens": 9, "attempt": 1, "deployment_id": 1}

id: 4
event: token
data: {"text": "Старый ответ"}

id: 5
event: notice
data: {"code": "rebuild"}

id: 6
event: reset
data: {"attempt": 2, "deployment_id": 2}

id: 7
event: started
data: {"input_tokens": 9, "attempt": 2, "deployment_id": 2}

id: 8
event: token
data: {"text": "Новый ответ"}

id: 9
event: done
data: {"reason": "eos", "output_tokens": 2, "context_tokens": 11, "predicted_tok_s": 3.5}

"""


class ParseEventsTest(unittest.TestCase):
    def test_rebuild_stream(self):
        events = list(parse_events(REBUILD_STREAM.splitlines(keepends=True)))
        self.assertEqual([event.event_type for event in events], [
            "accepted", "queued", "started", "token", "notice", "reset",
            "started", "token", "done",
        ])
        self.assertEqual([event.event_id for event in events], list(map(str, range(1, 10))))
        self.assertEqual(events[5].data, {"attempt": 2, "deployment_id": 2})
        self.assertEqual(events[7].data, {"text": "Новый ответ"})

    def test_error_with_multiline_data(self):
        stream = (
            "\ufeffid: 7\r\n"
            "event: error\r\n"
            'data: {"code": "too_long",\r\n'
            'data: "message": "Слишком длинный запрос"}\r\n\r\n'
        )
        self.assertEqual(list(parse_events(stream.splitlines(keepends=True))), [
            ChatEvent("error", {"code": "too_long", "message": "Слишком длинный запрос"}, "7"),
        ])

    def test_discards_unfinished_frame_at_eof(self):
        self.assertEqual(list(parse_events(['event: token\n', 'data: {"text": "Hi"}\n'])), [])