#!/usr/bin/env python3
"""Single-slot llama-server fixture for integration tests on Linux."""

import argparse
import bisect
import json
import math
import os
import select
import signal
import sys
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


def _split_csv(text):
    return [item.strip() for item in text.split(",") if item.strip()]


def emit_placement_diagnostics(cfg):
    """Emit llama-server-compatible placement diagnostics to stderr.

    Reproduces the pinned revision's llama-model.cpp placement math:
      i_gpu_start = max(N + 1 - ngl, 0)
      act_gpu_layers = min(ngl, N + 1)
      GPU device = upper_bound(normalized cumulative tensor_split,
                               (layer - i_gpu_start) / act_gpu_layers)
    The output layer has il == N and follows the same device rule.
    """
    if cfg.placement_mode == "none":
        return

    if cfg.noise_bytes:
        line = b"0.00.000.000 D ggml_noise: " + b"x" * 200 + b"\n"
        written = 0
        while written < cfg.noise_bytes:
            chunk = line * min(64, (cfg.noise_bytes - written + len(line) - 1) // len(line))
            sys.stderr.buffer.write(chunk)
            written += len(chunk)
        sys.stderr.buffer.flush()

    layers = cfg.placement_layers
    endpoints = _split_csv(cfg.rpc)
    splits = []
    for item in _split_csv(cfg.tensor_split):
        try:
            value = int(item)
        except ValueError:
            value = 0
        splits.append(value if value > 0 else 0)

    mode = cfg.placement_mode
    use_rpc = bool(endpoints) and mode != "cpu"
    using_lines = []
    devices = ["CPU"] * layers
    output_device = "CPU"

    if use_rpc:
        ngl = cfg.n_gpu_layers if cfg.n_gpu_layers is not None else 0
        if len(splits) != len(endpoints) or sum(splits) <= 0:
            raw_splits = [1] * len(endpoints)
        else:
            raw_splits = splits
        total_weight = sum(raw_splits)
        cumulative = []
        running = 0
        for weight in raw_splits:
            running += weight
            cumulative.append(running / total_weight)

        i_gpu_start = max(layers + 1 - ngl, 0)
        act_gpu_layers = min(ngl, layers + 1) if ngl > 0 else 0

        def device_for(il):
            if il < i_gpu_start or (il - i_gpu_start) >= act_gpu_layers:
                return "CPU"
            position = float(il - i_gpu_start) / float(act_gpu_layers)
            index = bisect.bisect_right(cumulative, position)
            return f"RPC{min(index, len(endpoints) - 1)}"

        devices = [device_for(il) for il in range(layers)]
        output_device = device_for(layers)
        for index, endpoint in enumerate(endpoints):
            using_endpoint = endpoint
            if mode == "wrong_endpoint" and index == 0:
                using_endpoint = "10.255.255.1:50052"
            using_lines.append((f"RPC{index}", using_endpoint))
    else:
        if mode == "wrong_endpoint":
            using_lines.append(("RPC0", "10.255.255.1:50052"))

    # Negative test modes. They keep the diagnostic syntax valid unless the
    # mode explicitly targets parser completeness.
    if mode == "unknown_device" and devices:
        devices[-1] = "RPC9"
    if mode == "missing_node":
        for index, device in enumerate(devices):
            if device != "CPU":
                devices[index] = "CPU"
                break
    if mode == "extra_node":
        extra_endpoint = (cfg.placement_extra_endpoint or "").strip()
        if extra_endpoint:
            extra_device = f"RPC{len(endpoints)}"
            using_lines.append((extra_device, extra_endpoint))
            if devices:
                devices[-1] = extra_device
    if mode == "range_mismatch":
        for index in range(len(devices) - 1, 0, -1):
            if devices[index - 1] != devices[index]:
                devices[index - 1], devices[index] = devices[index], devices[index - 1]
                break
    if mode == "output_mismatch":
        if len(endpoints) >= 2:
            output_device = "RPC0" if output_device != "RPC0" else f"RPC{len(endpoints) - 1}"
        elif endpoints:
            output_device = "RPC1"
        else:
            output_device = "RPC9"

    for name, endpoint in using_lines:
        sys.stderr.write(
            f"0.00.000.001 I llama_prepare_model_devices: using device {name} ({endpoint}) "
            f"(unknown id) - 5250 MiB free\n"
        )
    for index, device in enumerate(devices):
        if mode == "incomplete" and index == layers - 1:
            continue
        sys.stderr.write(
            f"0.00.000.002 D load_tensors: layer {index:3d} assigned to device {device}, is_swa = 0\n"
        )
    sys.stderr.write(
        f"0.00.000.002 D load_tensors: layer {layers:3d} assigned to device {output_device}, is_swa = 0\n"
    )
    if mode == "parse_error":
        sys.stderr.write(
            f"0.00.000.002 D load_tensors: layer {layers + 50:3d} assigned to device CPU, is_swa = 0\n"
        )
    sys.stderr.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8081)
    parser.add_argument("--scenario", choices=SCENARIOS, default="normal")
    parser.add_argument("--load-seconds", type=float)
    parser.add_argument("--chunk-delay", type=float, default=0.1)
    parser.add_argument("--chunks", type=int, default=4)
    parser.add_argument("--input-tokens", type=int)
    # llama-server / diagnostic flags accepted for wrapper parity.
    parser.add_argument("-lv", "--log-verbosity", dest="log_verbosity", type=int, default=3)
    parser.add_argument("--verbose", nargs="?", const=5, type=int, default=None)
    parser.add_argument("--placement-mode",
                        choices=("auto", "none", "cpu", "incomplete", "unknown_device", "wrong_endpoint",
                                 "range_mismatch", "output_mismatch", "parse_error", "missing_node", "extra_node"),
                        default="auto")
    parser.add_argument("--placement-layers", type=int, default=2)
    parser.add_argument("--placement-extra-endpoint", default="")
    parser.add_argument("--rpc", default="")
    parser.add_argument("--tensor-split", default="")
    parser.add_argument("-ngl", "--n-gpu-layers", dest="n_gpu_layers", type=int, default=None)
    parser.add_argument("--noise-bytes", type=int, default=0)
    # Unknown llama-server flags (from LaunchConfig::build_args) are ignored.
    cfg, _unknown = parser.parse_known_args()
    if cfg.load_seconds is None:
        cfg.load_seconds = 10.0 if cfg.scenario == "slow_load" else 0.2
    for delay in (cfg.load_seconds, cfg.chunk_delay):
        if not math.isfinite(delay) or delay < 0:
            parser.error("delays must be finite and non-negative")
    if cfg.chunks < 1 or (cfg.input_tokens is not None and cfg.input_tokens < 0):
        parser.error("--chunks must be positive and --input-tokens non-negative")
    if cfg.placement_layers < 1:
        parser.error("--placement-layers must be positive")
    if cfg.noise_bytes < 0:
        parser.error("--noise-bytes must be non-negative")
    emit_placement_diagnostics(cfg)
    with Engine(cfg) as server:
        print(f"listening {cfg.host}:{server.server_port}", flush=True)
        server.serve_forever()


if __name__ == "__main__":
    main()
