"""Drive the nxtor benchmark over the LAN using synthetic data."""

import argparse
import hashlib
import ipaddress
import re
import socket
import struct
import time
from concurrent.futures import ThreadPoolExecutor
from threading import Barrier


CONTROL_PORT = 62154
PIECE_SIZE = 512 * 1024
BLOCK_SIZE = 16 * 1024
PIECE_COUNT = 256 * 1024 * 1024 // PIECE_SIZE
PAYLOAD = hashlib.shake_256(b"nxtor LAN benchmark").digest(PIECE_SIZE)
PIECE_HASHES = hashlib.sha1(PAYLOAD).digest() * PIECE_COUNT
NAME = b"nxtor-benchmark.bin"
INFO = (
    b"d6:lengthi" + str(PIECE_SIZE * PIECE_COUNT).encode() + b"e4:name"
    + str(len(NAME)).encode() + b":" + NAME
    + b"12:piece lengthi" + str(PIECE_SIZE).encode()
    + b"e6:pieces" + str(len(PIECE_HASHES)).encode() + b":" + PIECE_HASHES + b"e"
)
INFO_HASH = hashlib.sha1(INFO).digest()
PROTOCOL = b"\x13BitTorrent protocol"
HANDSHAKE_PREFIX = PROTOCOL + bytes(5) + b"\x10" + bytes(2) + INFO_HASH
EXTENSIONS = b"d1:mde4:reqqi64ee"
LISTENER = re.compile(rb"benchmark: torrent listen_port=([0-9]+) peers=([0-9]+)\s*")
CHOOSE = re.compile(rb"benchmark: choose round=([1-3])\s*")
FIELDS = re.compile(rb"([a-z_]+)=([0-9]+)")


def frame(payload):
    return struct.pack("!I", len(payload)) + payload


def connect(host, switch, port, seconds):
    deadline = time.monotonic() + seconds
    while True:
        try:
            return socket.create_connection((switch, port), timeout=1, source_address=(host, 0))
        except OSError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.1)


def send_pieces(connection, peer, ready):
    connection.settimeout(25)
    connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    connection.sendall(HANDSHAKE_PREFIX + f"-NX0001-bench-{peer:06d}".encode())
    with connection.makefile("rb") as reader:
        handshake = reader.read(68)
        if handshake[:20] != PROTOCOL or handshake[28:48] != INFO_HASH:
            raise RuntimeError("The Switch returned an invalid benchmark handshake")
        ready.wait()
        started = time.monotonic()
        sent = 0
        connection.sendall(
            frame(b"\x05" + b"\xff" * (PIECE_COUNT // 8)) + frame(b"\x14\x00" + EXTENSIONS)
        )
        while prefix := reader.read(4):
            if len(prefix) != 4:
                break
            size = struct.unpack("!I", prefix)[0]
            if size > 65536:
                break
            message = reader.read(size)
            if message == b"\x02":
                connection.sendall(frame(b"\x01"))
            elif len(message) == 13 and message[0] == 6:
                piece, offset, length = struct.unpack("!III", message[1:])
                if piece >= PIECE_COUNT or not 0 < length <= BLOCK_SIZE or offset + length > PIECE_SIZE:
                    break
                connection.sendall(frame(b"\x07" + message[1:9] + PAYLOAD[offset:offset + length]))
                sent += length
        print(f"Seed {peer} sent {sent} bytes in {time.monotonic() - started:.2f} s.", flush=True)


def seed_round(host, switch, port, peers, pausing):
    ready = Barrier(peers, timeout=15)

    def serve(peer):
        try:
            with connect(host, switch, port, 10) as connection:
                send_pieces(connection, peer, ready)
        except (BrokenPipeError, ConnectionAbortedError, ConnectionResetError):
            if not pausing:
                raise

    with ThreadPoolExecutor(max_workers=peers) as pool:
        for _ in pool.map(serve, range(1, peers + 1)):
            pass


def choose_variant(round_number, timing, variant):
    if round_number != 2:
        return 0
    if variant != "auto":
        print(f"Variant B: {variant} (fixed for this series).", flush=True)
        return {"prefetch": 1, "eager": 2}[variant]
    if not timing or not timing["pieces"]:
        raise RuntimeError("The first baseline produced no piece timings")
    wait = timing["write_wait_ms"]
    gap = timing["gap_ms"]
    if wait >= max(500, gap // 2):
        print(f"Variant B: write as soon as possible (writer wait {wait} ms, piece gaps {gap} ms).", flush=True)
        return 2
    print(f"Variant B: request four blocks of the next piece early (writer wait {wait} ms, piece gaps {gap} ms).",
          flush=True)
    return 1


def run(host, switch, peers, variant, pause_resume, check_write_policy):
    with connect(host, switch, CONTROL_PORT, 30) as control, control.makefile("rb") as results:
        control.settimeout(120)
        first = results.readline(1024)
        print(first.decode(errors="replace").rstrip(), flush=True)
        if not first.startswith(b"benchmark: ready protocol=3 "):
            print("The Switch needs a benchmark build with protocol 3.", flush=True)
            return 1
        for _ in range(PIECE_COUNT):
            control.sendall(PAYLOAD)
        metainfo = b"d4:info" + INFO + b"e"
        plan = bytes([peers, pause_resume, check_write_policy])
        control.sendall(struct.pack("!I", len(metainfo)) + metainfo + plan)
        timing = None
        pausing = False
        while line := results.readline(1024):
            print(line.decode(errors="replace").rstrip(), flush=True)
            if line.startswith(b"benchmark: timing"):
                timing = {key.decode(): int(value) for key, value in FIELDS.findall(line)}
            if line.startswith(b"benchmark: pause starting"):
                pausing = True
            if line.startswith(b"benchmark: resume starting"):
                pausing = False
            if match := CHOOSE.fullmatch(line):
                control.sendall(bytes([choose_variant(int(match[1]), timing, variant)]))
            if match := LISTENER.fullmatch(line):
                seed_round(host, switch, int(match[1]), int(match[2]), pausing)
            if line.startswith(b"benchmark: done"):
                expected = f"benchmark: done lan=1 sd=1 torrent=1 pause_resume={int(pause_resume)} cleaned=1"
                return 0 if line.rstrip() == expected.encode() else 1
        return 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pc_address", type=ipaddress.IPv4Address)
    parser.add_argument("switch_address", type=ipaddress.IPv4Address)
    parser.add_argument("--peers", type=int, default=1, metavar="1-32")
    parser.add_argument("--variant", choices=("auto", "eager", "prefetch"), default="auto")
    parser.add_argument("--pause-resume", action="store_true")
    parser.add_argument("--check-write-policy", action="store_true",
                        help="check default write batching with one and four peers")
    args = parser.parse_args()
    if not 1 <= args.peers <= 32:
        parser.error("--peers must be between 1 and 32")
    if args.check_write_policy and (args.peers != 1 or args.variant != "auto" or args.pause_resume):
        parser.error("--check-write-policy runs its own one- and four-peer trials")
    try:
        return run(str(args.pc_address), str(args.switch_address), args.peers, args.variant,
                   args.pause_resume, args.check_write_policy)
    except (OSError, RuntimeError) as error:
        parser.exit(1, f"Benchmark failed: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
