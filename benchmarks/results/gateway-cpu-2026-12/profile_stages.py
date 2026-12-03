#!/usr/bin/env python3
"""Group weighted perf stack samples and estimate CPU per validated request by stage."""

import argparse
from collections import Counter
import csv
import gzip
import json
from pathlib import Path
import re
import sys


# Order matters when one sample has several identifiable callers.
PATTERNS = [
    ("Accept and connection setup", r"listener::accept|tcp::stream::connect|(?:sys_|inet_|tcp_)accept\b|sys_accept4\b|sys_connect\b"),
    ("Poll and readiness syscalls", r"epoll_ctl|epoll_wait|ep_poll\b|io_uring_enter"),
    ("TCP send syscalls", r"sys_send(?:to|msg)\b|tcp_sendmsg\b|__send\b"),
    ("TCP receive syscalls", r"sys_recv(?:from|msg)\b|tcp_recvmsg\b|__recv\b"),
]
USER_PATTERNS = [
    ("Coroutine frames", r"allocate_coroutine_frame|deallocate_coroutine_frame|frame_pool|promise_(?:base|type)::operator (?:new|delete)"),
    ("Timers and cancellation", r"timer_handle|call_at\(|callback_timers|cancellation_(?:state|token|source|registration)|io_context::on_cancel"),
    ("Allocation and release", r"\b(?:malloc|calloc|realloc|cfree|free|_int_malloc|_int_free)\b|operator (?:new|delete)\("),
    ("Header copies and serialization", r"header_map::|header_field::|encode_(?:request|response)|strip_headers|prepare_request"),
    ("HTTP/1 parsing", r"parse_framing|parse_field|read_head|read_request_head|header_scan::|read_response|read_trailers"),
    ("Upstream exchange and pooling", r"implementation::(?:exchange|select|acquire)|upstream_state::|connection_client::send"),
    ("Routing and policy", r"implementation::serve\(|select_stream|router::|find_local_state|wants_upgrade|cache_request"),
    ("Forwarding and TCP userspace", r"serve_stream|write_response|tcp::stream::(?:read|write)|consume_buffered_body|body_writer::"),
    ("Reactor and dispatch", r"io_context::(?:run_loop|arm|disarm)|native_poller::|poller::|task_access::"),
]
PATTERNS = [(stage, re.compile(pattern)) for stage, pattern in PATTERNS]
USER_PATTERNS = [(stage, re.compile(pattern)) for stage, pattern in USER_PATTERNS]


def classify(frames):
    for stage, pattern in PATTERNS:
        if any(pattern.search(frame) for frame in frames):
            return stage
    if frames and "[kernel.kallsyms]" in frames[0]:
        return "Other kernel"
    # Prefer the nearest attributable user operation. Allocation may be inside a
    # frame allocator or cancellation callback, and those are counted by caller.
    for stage, pattern in USER_PATTERNS[:3]:
        if any(pattern.search(frame) for frame in frames):
            return stage
    for frame in frames:
        for stage, pattern in USER_PATTERNS[3:]:
            if pattern.search(frame):
                return stage
    return "Other userspace"


def summarize(path):
    counts = Counter()
    with gzip.open(path, "rt") as samples:
        period = None
        frames = []
        for line in samples:
            if not line.strip():
                if period is not None:
                    counts[classify(frames)] += period
                period, frames = None, []
            elif period is None:
                period = int(line)
            else:
                frames.append(line)
        if period is not None:
            counts[classify(frames)] += period
    return counts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile_dir", type=Path)
    args = parser.parse_args()
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(("variant", "backend", "workers", "stage", "sampled_cycles", "percent", "estimated_cpu_us_per_request"))
    for line in (args.profile_dir / "trials.jsonl").read_text().splitlines():
        row = json.loads(line)
        if row["diagnostic"] != "record":
            continue
        counts = summarize(args.profile_dir / f'{row["profile"]}.samples.gz')
        total = sum(counts.values())
        cpu = row["server_cpu_seconds"] * 1e6 / row["completed_requests"]
        for stage, cycles in counts.most_common():
            share = cycles / total
            writer.writerow((row["variant"], row["backend"], row["workers"], stage, cycles, f"{100 * share:.2f}",
                             f"{cpu * share:.2f}"))


if __name__ == "__main__":
    main()
