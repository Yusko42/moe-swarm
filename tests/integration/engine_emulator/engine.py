#!/usr/bin/env python3
"""Single-slot llama-server fixture for integration tests on Linux."""

import argparse
import json
import math
import os
import select
import signal
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CONTEXT = 8192
SCENARIOS = ("normal", "slow_load", "never_ready", "crash_after_k", "hang",
             "ignore_cancel", "oom_exit")


def render_prompt(messages):
    if not isinstance(messages, list) or not messages:
        raise ValueError("messages must be a non-empty array")
    turns = []
    for msg in messages:
        if not isinstance(msg, dict) or not all(isinstance(msg.get(key), str)
                                                for key in ("role", "content")):
            raise ValueError("each message needs string role and content")
        turns.append(f"<|im_start|>{msg['role']}\n{msg['content']}<|im_end|>\n")
    return "".join(turns) + "<|im_start|>assistant\n<think>\n\n</think>\n\n"


def encode(value):
    return json.dumps(value, ensure_ascii=False).encode("utf-8")


class Engine(ThreadingHTTPServer):
    def __init__(self, config):
        super().__init__((config.host, config.port), Request)
        self.config = config
        self.ready_at = time.monotonic() + config.load_seconds
        self.slot = threading.Lock()

    def count_tokens(self, prompt):
        if not isinstance(prompt, str):
            raise ValueError("expected a string prompt")
        if self.config.input_tokens is not None:
            return self.config.input_tokens
        return len(prompt.split())


class Request(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def reply(self, status, value):
        body = encode(value)
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        if self.close_connection:
            self.send_header("Connection", "close")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def error(self, code, message, kind="invalid_request_error", **fields):
        self.reply(code, {"error": dict(code=code, message=message, type=kind, **fields)})

    def ready(self):
        if (self.server.config.scenario == "never_ready"
                or time.monotonic() < self.server.ready_at):
            self.close_connection = True  # A rejected POST may still have an unread body.
            self.error(503, "Loading model", "unavailable_error")
            return False
        return True

    def do_GET(self):
        if not self.ready():
            return
        if self.path == "/health":
            self.reply(200, {"status": "ok"})
        elif self.path == "/slots":
            self.reply(200, [{"id": 0, "n_ctx": CONTEXT,
                              "is_processing": self.server.slot.locked()}])
        else:
            self.error(404, "Unknown endpoint")

    do_HEAD = do_GET

    def do_POST(self):
        if not self.ready():
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if length <= 0:
                raise ValueError("expected a JSON body with Content-Length")
            body = json.loads(self.rfile.read(length))
            if not isinstance(body, dict):
                raise ValueError("expected a JSON object")
            if self.path == "/apply-template":
                self.reply(200, {"prompt": render_prompt(body.get("messages"))})
            elif self.path == "/tokenize":
                count = self.server.count_tokens(body.get("content"))
                self.reply(200, {"tokens": list(range(count))})
            elif self.path == "/completion":
                self.completion(body)
            else:
                self.error(404, "Unknown endpoint")
        except ValueError as exc:
            self.close_connection = True
            self.error(400, str(exc))

    def event(self, data):
        payload = b"data: " + encode(data) + b"\n\n"
        self.wfile.write(f"{len(payload):x}\r\n".encode() + payload + b"\r\n")

    def completion(self, body):
        prompt = body.get("prompt")
        if isinstance(prompt, list) and all(type(token) is int for token in prompt):
            count = len(prompt)
        else:
            count = self.server.count_tokens(prompt)
        if body.get("stream") is not True:
            raise ValueError("expected stream: true")
        requested = body.get("n_predict", -1)
        if type(requested) is not int or requested < -1:
            raise ValueError("n_predict must be -1 or a non-negative integer")
        if count >= CONTEXT:
            self.error(400, "Prompt exceeds context size", "exceed_context_size_error",
                       n_prompt_tokens=count, n_ctx=CONTEXT)
            return
        budget = CONTEXT - count
        if requested >= 0:
            budget = min(requested, budget)

        # A disconnect must wake even a silent stream or a long token delay.
        peer = select.poll()
        peer.register(self.connection, select.POLLRDHUP | select.POLLHUP | select.POLLERR)
        while not self.server.slot.acquire(timeout=0.05):
            if peer.poll(0):
                return
        try:
            if not peer.poll(0):
                self.stream(count, budget, peer)
        except ConnectionError:
            self.close_connection = True
        finally:
            self.server.slot.release()

    def stream(self, count, budget, peer):
        cfg = self.server.config
        if cfg.scenario == "oom_exit":
            os.kill(os.getpid(), signal.SIGKILL)

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()

        total = min(cfg.chunks, budget)
        connected = True
        start = time.monotonic()
        for index in range(1, total + 1):
            if connected:
                deadline = time.monotonic() + cfg.chunk_delay
                if peer.poll(math.ceil(cfg.chunk_delay * 1000)):
                    if cfg.scenario != "ignore_cancel":
                        return
                    connected = False
                    time.sleep(max(0, deadline - time.monotonic()))
            else:
                time.sleep(cfg.chunk_delay)

            if connected:
                try:
                    self.event({"index": 0, "id_slot": 0, "content": f" фрагмент{index}",
                                "tokens": [index], "stop": False,
                                "tokens_predicted": index, "tokens_evaluated": count})
                except ConnectionError:
                    if cfg.scenario != "ignore_cancel":
                        raise
                    connected = False

        if cfg.scenario == "crash_after_k" and total == cfg.chunks:
            os._exit(1)
        if cfg.scenario == "hang" and total == cfg.chunks:
            peer.poll()
            return
        if not connected:
            self.log_message("ignore_cancel finished generation (%d tokens)", total)
            return

        elapsed = (time.monotonic() - start) * 1000
        self.event({"index": 0, "id_slot": 0, "content": "", "tokens": [], "stop": True,
                    "stop_type": "limit" if total == budget else "eos",
                    "tokens_evaluated": count, "tokens_predicted": total,
                    "timings": {"cache_n": 0, "prompt_n": count, "prompt_ms": float(count),
                                "prompt_per_token_ms": 1.0 if count else 0.0,
                                "prompt_per_second": 1000.0 if count else 0.0,
                                "predicted_n": total, "predicted_ms": elapsed,
                                "predicted_per_token_ms": elapsed / total if total else 0.0,
                                "predicted_per_second": 1000 * total / elapsed if elapsed else 0.0}})
        self.wfile.write(b"0\r\n\r\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8081)
    parser.add_argument("--scenario", choices=SCENARIOS, default="normal")
    parser.add_argument("--load-seconds", type=float)
    parser.add_argument("--chunk-delay", type=float, default=0.1)
    parser.add_argument("--chunks", type=int, default=4)
    parser.add_argument("--input-tokens", type=int)
    cfg = parser.parse_args()
    if cfg.load_seconds is None:
        cfg.load_seconds = 10.0 if cfg.scenario == "slow_load" else 0.2
    for delay in (cfg.load_seconds, cfg.chunk_delay):
        if not math.isfinite(delay) or delay < 0:
            parser.error("delays must be finite and non-negative")
    if cfg.chunks < 1 or (cfg.input_tokens is not None and cfg.input_tokens < 0):
        parser.error("--chunks must be positive and --input-tokens non-negative")
    with Engine(cfg) as server:
        print(f"listening {cfg.host}:{server.server_port}", flush=True)
        server.serve_forever()


if __name__ == "__main__":
    main()
