#!/usr/bin/env python3
"""Finds the rates at which the server ends slow transfers, with its default limits.

Usage: measure_minimum_rate.py TCLI_SERVER WORK_DIR [SECONDS]

Every rate runs in both directions at the same time, so the whole takes SECONDS, by default
300, which is five windows. WORK_DIR must not exist. The peers are slow by reading or writing
slowly over loopback TLS, not because of a slow network.

The table shows when the client noticed the end. That can be minutes after the server ended a
download, because the client first reads what the kernel holds. The log below it has the time
and the bytes of each end on the server.
"""
import hashlib
import json
import os
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time

RATES = [32, 48, 56, 60, 64, 68, 72, 80, 96]  # KiB/s
AUTH, UPLOAD, DOWNLOAD, READY = 1, 2, 3, 6
STEP = 0.1  # Seconds between two pieces.


class Peer:
    def __init__(self, port, context, token):
        raw = socket.create_connection(("127.0.0.1", port))
        self.stream = context.wrap_socket(raw, server_hostname="localhost")
        self.ask(AUTH, token=token)

    def send(self, kind, **fields):
        data = json.dumps(fields).encode()
        self.stream.sendall(struct.pack(">4sBBHI", b"TCLI", 1, kind, 0, len(data)) + data)

    def take(self, size):
        data = b""
        while len(data) < size:
            part = self.stream.recv(size - len(data))
            if not part:
                raise ConnectionError
            data += part
        return data

    def ask(self, kind, **fields):
        self.send(kind, **fields)
        header = self.take(12)
        reply = json.loads(self.take(struct.unpack(">I", header[8:])[0]))
        if header[5] == 10:
            raise RuntimeError(reply)
        return reply


def paced(rate, seconds, move):
    """Calls move(bytes) at this rate. Returns the seconds until it failed, or None."""
    piece = int(rate * 1024 * STEP)
    start = time.monotonic()
    turn = 0
    while (now := time.monotonic() - start) < seconds:
        if now < turn * STEP:
            time.sleep(turn * STEP - now)
        try:
            move(piece)
        except (ConnectionError, ssl.SSLError, OSError):
            return time.monotonic() - start
        turn += 1
    return None


def main():
    server, work = os.path.abspath(sys.argv[1]), sys.argv[2]
    seconds = int(sys.argv[3]) if len(sys.argv) > 3 else 300
    os.mkdir(work)
    process = None
    try:
        cert, key, data = (os.path.join(work, name) for name in ("cert", "key", "data"))
        subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt",
             "ec_paramgen_curve:prime256v1", "-nodes", "-keyout", key, "-subj", "/CN=localhost",
             "-addext", "subjectAltName=DNS:localhost", "-days", "2", "-out", cert],
            check=True, stderr=subprocess.DEVNULL)
        # Every peer is a user of its own, so that only the rate matters.
        tokens = [subprocess.run([server, "user", "add", f"u{i}", "--data", data], check=True,
                                 capture_output=True, text=True).stdout.strip()
                  for i in range(2 * len(RATES))]
        process = subprocess.Popen(
            [server, "serve", "--data", data, "--cert", cert, "--key", key, "--listen",
             "127.0.0.1", "--port", "0", "--transfers", str(2 * len(RATES))],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        port = int(process.stdout.readline().split()[-1])
        context = ssl.create_default_context(cafile=cert)
        content = os.urandom(1 << 20) * (max(RATES) * seconds // 1024 + 48)
        results = {}
        log = []
        begin = time.monotonic()

        def follow():
            for line in process.stderr:
                log.append(f"{time.monotonic() - begin:.0f} s: {line.split(maxsplit=2)[2].strip()}")

        threading.Thread(target=follow, daemon=True).start()

        def upload(rate, token):
            peer = Peer(port, context, token)
            peer.ask(UPLOAD, filename="slow", file_size=1 << 30)
            block = os.urandom(1 << 20)
            results["upload", rate] = paced(
                rate, seconds, lambda size: peer.stream.sendall(block[:size]))

        def download(rate, token):
            peer = Peer(port, context, token)
            peer.ask(UPLOAD, filename="file", file_size=len(content))
            peer.stream.sendall(content + hashlib.sha256(content).digest())
            header = peer.take(12)
            peer.take(struct.unpack(">I", header[8:])[0])
            peer.ask(DOWNLOAD, filename="file")
            peer.send(READY)
            results["download", rate] = paced(rate, seconds, peer.take)

        threads = []
        for i, rate in enumerate(RATES):
            threads.append(threading.Thread(target=upload, args=(rate, tokens[2 * i])))
            threads.append(threading.Thread(target=download, args=(rate, tokens[2 * i + 1])))
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        print("| KiB/s | Upload | Download |\n| --- | --- | --- |")
        for rate in RATES:
            cells = [results.get((way, rate), "failed") for way in ("upload", "download")]
            print(f"| {rate} | " + " | ".join(
                "kept" if cell is None else cell if isinstance(cell, str)
                else f"ended after {cell:.0f} s" for cell in cells) + " |")
        print("\n" + "\n".join(log))
    finally:
        if process:
            process.terminate()
            process.wait()
        shutil.rmtree(work)


if __name__ == "__main__":
    main()
