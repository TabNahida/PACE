"""Run balanced pairs of verified TLS 1.3 handshakes with matching wire settings."""
import argparse
import csv
from itertools import permutations
import random
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GROUPS = {"x": 29, "hybrid": 0x11ec}
GREASE = {"off": None, "aes": 1, "chacha": 3}

class Reader:
    def __init__(self, data):
        self.data = memoryview(data)

    def take(self, n):
        if n > len(self.data):
            raise ValueError("truncated TLS data")
        result, self.data = self.data[:n], self.data[n:]
        return result

    def integer(self, n):
        return int.from_bytes(self.take(n), "big")

    def vector(self, n):
        return self.take(self.integer(n))

def check_hello(wire, group, grease):
    records = Reader(wire)
    frames = bytearray()
    while records.data:
        kind = records.integer(1)
        records.take(2)
        payload = records.vector(2)
        if kind != 22:
            raise ValueError("unexpected initial record")
        frames.extend(payload)
    frame = Reader(frames)
    if frame.integer(1) != 1:
        raise ValueError("missing ClientHello")
    hello = Reader(frame.vector(3))
    hello.take(34)
    hello.vector(1)
    suites = Reader(hello.vector(2))
    offered = []
    while suites.data:
        offered.append(suites.integer(2))
    if [s for s in offered if s in (0x1301, 0x1302, 0x1303)] != [0x1301]:
        raise ValueError("unexpected TLS 1.3 cipher suites")
    hello.vector(1)
    tail = Reader(hello.vector(2))
    extensions = {}
    while tail.data:
        tag = tail.integer(2)
        if tag in extensions:
            raise ValueError("duplicate extension")
        extensions[tag] = tail.vector(2)
    share = Reader(Reader(extensions[51]).vector(2))
    if share.integer(2) != GROUPS[group] or not share.vector(2) or share.data:
        raise ValueError("expected exactly one share for the selected group")
    aead = GREASE[grease]
    if (0xfe0d in extensions) != (aead is not None):
        raise ValueError("unexpected ECH offer")
    if aead is None:
        return 0
    ech = Reader(extensions[0xfe0d])
    if (ech.integer(1), ech.integer(2), ech.integer(2)) != (0, 1, aead):
        raise ValueError("unexpected ECH type, KDF or AEAD")
    ech.take(1)
    if len(ech.vector(2)) != 32:
        raise ValueError("unexpected ECH encapsulated key length")
    payload = ech.vector(2)
    if not payload or ech.data:
        raise ValueError("invalid GREASE payload")
    return len(payload)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pace", type=Path)
    parser.add_argument("rustls", type=Path)
    parser.add_argument("output", type=Path)
    third = parser.add_mutually_exclusive_group()
    third.add_argument("--pace-before", type=Path)
    third.add_argument("--pace-same-crypto", type=Path, help="PACE linked to the very same aws-lc-sys archive")
    parser.add_argument("--rounds", type=int, default=12)
    parser.add_argument("--count", type=int, default=2400)
    parser.add_argument("--verification-timing", action="store_true")
    parser.add_argument("--rotate", action="store_true", help="alternate two verified P-256 identities")
    parser.add_argument("--detail", action="store_true")
    args = parser.parse_args()
    if min(args.rounds, args.count) < 1:
        parser.error("rounds and count must be positive")
    rng = random.Random(117)
    builds = [("pace", args.pace), ("rustls", args.rustls)]
    if args.pace_same_crypto:
        builds.append(("pace-same-crypto", args.pace_same_crypto))
    if args.pace_before:
        builds.append(("pace-before", args.pace_before))
    orders = list(permutations(builds))
    with args.output.open("w", newline="") as f:
        writer = csv.writer(f, lineterminator="\n")
        verification = ["chain_and_name_us", "certificate_verify_us"] if args.verification_timing or args.detail else []
        if args.detail:
            verification += ["leaf_us", "chain_excluding_name_us", "name_us", "client_kx_us",
                             "ecdh_us", "decapsulation_us", "transcript_us", "issuer_signature_us"]
        writer.writerow(["round", "stack", "group", "grease", "count", "handshakes_per_second", "client_hello_us",
                         "server_flight_us", "client_finish_us", "server_finish_and_drop_us", *verification, "hello_bytes",
                         "grease_payload_bytes", "identities"])
        for i in range(args.rounds):
            modes = [(g, e) for g in GROUPS for e in GREASE]
            rng.shuffle(modes)
            for group, grease in modes:
                for stack, path in orders[i % len(orders)]:
                    line = subprocess.check_output([path.resolve(), group, grease, str(args.count),
                                                    *(["rotate"] if args.rotate else [])], cwd=ROOT,
                                                   text=True, timeout=120).strip()
                    *numbers, encoded = line.split(",")
                    if args.detail and stack == "rustls" and len(numbers) == 9:
                        # WebPKI reports one aggregate; KX is the native provider's complete call.
                        numbers = [*numbers[:7], "", "", "", numbers[7], "", "", numbers[8], ""]
                    if len(numbers) != 5 + len(verification):
                        raise ValueError("unexpected benchmark output columns")
                    wire = bytes.fromhex(encoded)
                    payload = check_hello(wire, group, grease)
                    writer.writerow([i+1, stack, group, grease, args.count, *numbers, len(wire), payload,
                                     "alternating" if args.rotate else "localhost"])
                    f.flush()

if __name__ == "__main__":
    main()
