"""Group sampled cycles by their nearest recognizable operation."""

import argparse
from collections import Counter
import csv
import gzip
from pathlib import Path
import re
import sys

# Match leaf frames first. Inlined, unidentified and truncated stacks can fall
# back to their caller's category. The resulting categories are estimates.
STAGES = [
    ("UDP syscalls", r"\b(?:\w*sys_)?(?:sendto|recvfrom|sendmsg|recvmsg|sendmmsg|recvmmsg)\b|\budp_(?:send|recv)msg\b"),
    ("Timers / reactor", r"\b(?:\w*sys_)?(?:epoll_\w+|timerfd_\w+)\b|poller::(?:wait|update)|pollset::wait|io_context::run_loop|connection_state::(?:refresh|timeout)|call_at|ngtcp2_conn_get_expiry"),
    ("Crypto", r"\baesni|\b_aesni|\bEVP_|\bossl_|\bCRYPTO_|\bgcm_|\bRAND_|ngtcp2_crypto_|protection::(?:seal|open)|crypto::(?:aead|random_bytes|header_protection)"),
    ("Congestion / pacing", r"pace_packet|pacing_rate|\bngtcp2_\w*(?:cc_cubic|cc_reno|pacing)|quic::cc::"),
    ("ACK / loss", r"packet_space::(?:ack_frame|remember)|connection_state::(?:ack<|detect_loss|retransmit|resolve|settle)|loss_history::|ngtcp2_(?:acktr|rtb|gaptr)_"),
    ("Stream / flow control", r"stream_buffer::|receive_window::|native::assembler::|connection_state::(?:stream_frame|send_stream|consumed|get_stream|stream_for)|ngtcp2_(?:conn_extend_max|strm_|rob_)|quic::(?:native::)?stream::"),
    ("Packet build / parse", r"connection_state::(?:send_packet|frames|receive<|flush|bundle|fit_application_frame)|quic::wire::|ngtcp2_(?:conn_write|conn_read|pkt_|ppe_)|\bconn_(?:recv|write)_pkt\b|quic::native::engine::(?:send|receive)"),
    ("UDP userspace", r"udp::(?:socket|batch_access)::|receive_packets|send_packets|connection_state::transmit"),
    ("Harness / setup", r"\bread_checked\b|\bmain\b|trust_store::|crypto::credentials::"),
]
PATTERNS = [(stage, re.compile(pattern)) for stage, pattern in STAGES]


def classify(frames):
    kernel = frames and "[kernel.kallsyms]" in frames[0]
    patterns = PATTERNS[:2] if kernel else PATTERNS
    for frame in frames:
        if kernel and "[kernel.kallsyms]" not in frame:
            continue
        for stage, pattern in patterns:
            if pattern.search(frame):
                return stage
    return "Other kernel" if kernel else "Other userspace"


def summarize(path):
    read = gzip.open if path.suffix == ".gz" else open
    with read(path, "rt", encoding="utf-8") as samples:
        counts = Counter()
        for sample in samples.read().strip().split("\n\n"):
            period, *frames = sample.splitlines()
            counts[classify(frames)] += int(period)
    return counts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("samples", type=Path, nargs="+")
    args = parser.parse_args()
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(("profile", "stage", "sampled_cycles", "percent"))
    for path in args.samples:
        counts = summarize(path)
        total = sum(counts.values())
        for stage, cycles in counts.most_common():
            writer.writerow((path.name.split(".")[0], stage, cycles, f"{100 * cycles / total:.2f}"))


if __name__ == "__main__":
    main()
