#!/usr/bin/env python3
"""RPC process fixture. SIGTERM/SIGINT stop it, SIGUSR1 simulates a crash."""

import argparse
import os
import signal
import socketserver
import sys


class Probe(socketserver.BaseRequestHandler):
    def handle(self):
        # Accept a TCP readiness probe. No GGML handshake or computation.
        pass


class Listener(socketserver.TCPServer):
    allow_reuse_address = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-H", "--host", default="127.0.0.1")
    parser.add_argument("-p", "--port", default=50052, type=int)
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    signal.signal(signal.SIGINT, lambda *_: sys.exit(0))
    signal.signal(signal.SIGUSR1, lambda *_: os._exit(1))
    with Listener((args.host, args.port), Probe) as server:
        print(f"listening {args.host}:{server.server_address[1]}", flush=True)
        server.serve_forever()


if __name__ == "__main__":
    main()
