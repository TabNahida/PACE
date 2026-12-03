#!/usr/bin/env python3
"""Summarize HTTP/3 paired trials, UDP counters, and sampled server CPU."""
import argparse
from collections import Counter
import csv
import gzip
import json
from pathlib import Path
import re
from statistics import median
import sys


# Attribute leaf work to the closest recognisable stage. Allocation and packet
# protection take precedence over their callers. Unresolved stacks stay visible.
STAGES = {
    "UDP send (userspace)": r"batch_access::try_send|udp::.*send_to|write_packets|connection_state::transmit|"
                            r"ngx_sendmsg|ngx_quic_frame_sendto|^(__)?(sendmsg|sendmmsg|sendto)$",
    "UDP receive (userspace)": r"batch_access::try_receive|udp::.*receive_from|decode_control\(|"
                               r"ngx_quic_recvmsg|ngx_event_recvmsg|^(__)?(recvmsg|recvmmsg|recvfrom)$",
    "Packet protection (send)": r"protection::seal|crypto::aead::seal|ngx_quic_encrypt|ngtcp2_crypto_encrypt|EVP_Encrypt",
    "Packet protection (receive)": r"protection::open|crypto::aead::open|ngx_quic_decrypt|ngtcp2_crypto_decrypt|EVP_Decrypt",
    "Packet protection (unresolved direction)": r"EVP_Cipher|aesni|gcm_|chacha|crypto::header_protection|"
                                                 r"ngtcp2_crypto_hp_mask|EVP_CIPHER_CTX",
    "ACK generation and ranges": r"packet_space::(remember|ack_frame)|ngtcp2_acktr|conn_create_ack_frame|"
                                  r"ngx_quic_send_ack|ngx_quic_ack_packet",
    "Received ACK and loss recovery": r"connection_state::(ack|acknowledge|settle|lost|detect_loss)\b|"
                                       r"loss_history::resolve|ngtcp2_rtb|ngx_quic_resend_frames|ngx_quic_handle_ack",
    "Stream and flow control": r"stream_buffer::|connection_state::(stream_frame|stream_for|stream_closed|release|consumed|"
                               r"new_stream|send_stream|get_stream|collect)\b|receive_window::|native::stream::|"
                               r"quic::stream::|quic::native::\(anonymous namespace\)::(read|write)\b|"
                               r"retire_streams\(|ngtcp2_(strm|rob|idtr)|ngx_quic_\w*stream|ngx_quic_(read|write)_buffer",
    "QUIC receive and frames": r"::(engine|connection_state)::receive(?:<|\()|connection_state::(frames|handle)<|"
                               r"quic::wire::(read_frame|inspect)|ngtcp2_conn_read_pkt|conn_recv|ngx_quic_parse",
    "QUIC packet writer": r"connection_state::(send_packet|send_on|flush|enqueue|bundle|schedule)\b|"
                          r"ngtcp2_(conn_write|pkt_encode)|conn_write_pkt|ngx_quic_(output|create_frame|queue_frame)",
    "QPACK": r"::qpack::|http::compression::|nghttp3_qpack|ngx_http_v3_\w*(prefix_int|field_l|lookup_static)|ngx_http_huff",
    "HTTP/3 framing": r"pace::http3::(wire::|.*session::)|nghttp3_conn|ngx_http_v3_",
    "Request routing and handler": r"http::http_dispatch::|http::router::|namespace\)::respond\(|"
                                   r"ngx_http_(core_|parse_uri|static_|update_location_config)|ngx_open_cached_file",
    "Coroutine and event scheduling": r"pace::io_context::|pace::task|pace::task_group::|sequence_event::|"
                                      r"ngx_process_events_and_timers|ngx_event_process_posted|ngx_rbtree_insert_timer",
}
MATCHERS = [(stage, re.compile(regex)) for stage, regex in STAGES.items()]
ALLOCATION = re.compile(r"^(?:_+libc_)?(?:malloc|calloc|realloc|cfree|free)(?:@plt)?$|"
                        r"^operator (?:new|delete)|^ngx_(?:palloc|pnalloc|pcalloc|alloc|memalign)")
CRYPTO = re.compile(r"protection::(?:seal|open)|crypto::(?:aead|header_protection)|ngx_quic_(?:encrypt|decrypt)|"
                    r"ngtcp2_crypto_(?:encrypt|decrypt|hp_mask)|EVP_(?:Cipher|Encrypt|Decrypt|CIPHER)|"
                    r"(?:^|\b)(?:_?aesni|CRYPTO_gcm|gcm_)")
RX = re.compile(r"udp_recvmsg|__\w*sys_(?:recvmmsg|recvmsg|recvfrom)")
TX = re.compile(r"udp_sendmsg|__\w*sys_(?:sendmmsg|sendmsg|sendto)")
POLL = re.compile(r"__\w*sys_(?:epoll|timerfd)|ep_poll\b")


def identify(symbols, kernel):
    stack = "\n".join(symbols)
    if kernel:
        if TX.search(stack):
            return "UDP send (kernel)"
        if RX.search(stack):
            return "UDP receive (kernel)"
        if POLL.search(stack):
            return "Event polling (kernel)"
        return "Other kernel"
    leaf = symbols[0]
    if ALLOCATION.search(leaf):
        return "Allocation"
    for index, symbol in enumerate(symbols):
        if index and re.search(r"pace::io_context::run|ngx_process_events_and_timers|^main$", symbol):
            break
        # When crypto primitives are shared by both directions, identify the
        # direction from the nearest enclosing QUIC protection function.
        if CRYPTO.search(symbol):
            for caller in symbols:
                for direction in ("send", "receive"):
                    stage = f"Packet protection ({direction})"
                    if re.search(STAGES[stage], caller):
                        return stage
            return "Packet protection (unresolved direction)"
        for stage, matcher in MATCHERS:
            if matcher.search(symbol):
                return stage
    return "Other userspace"


def stacks(path):
    with gzip.open(path, "rt") as source:
        for sample in source.read().split("\n\n"):
            if not sample.strip():
                continue
            header, *frames = sample.splitlines()
            symbols = [row.strip().partition(" ")[2].rsplit(" (", 1)[0] for row in frames]
            if not symbols:
                raise ValueError(f"missing stack frames in {path}")
            yield int(header.split()[0]), symbols, "([kernel.kallsyms])" in frames[0]


def rows(directory):
    for line in (directory / "trials.jsonl").read_text().splitlines():
        entry = json.loads(line)
        if "error" in entry:
            raise ValueError(entry)
        yield entry


def profile(directory, writer):
    writer.writerow(("peer", "stage", "samples", "sampled_cycles", "cycle_percent", "estimated_cpu_us_per_request"))
    for row in rows(directory):
        peer = row["peer"]
        samples, periods = Counter(), Counter()
        for period, symbols, kernel in stacks(directory / f"{row['trial']}-{peer}.stacks.gz"):
            stage = identify(symbols, kernel)
            samples[stage] += 1
            periods[stage] += period
        total = sum(periods.values())
        for stage in sorted(periods):
            fraction = periods[stage] / total
            writer.writerow((peer, stage, samples[stage], periods[stage], round(100 * fraction, 2),
                             round(row["server_cpu_us"] * fraction, 3)))


def calls(directory, writer):
    writer.writerow(("peer", "trial", "counter", "total", "per_request"))
    for row in rows(directory):
        raw = directory / f"{row['trial']}-{row['peer']}.calls"
        for counter, value in json.loads(raw.read_text()).items():
            rate = "" if counter.endswith("_max_datagram") else round(value / row["requests"], 5)
            writer.writerow((row["peer"], row["trial"], counter, value, rate))


def stat(directory, writer):
    writer.writerow(("peer", "event", "trials", "median_per_request", "min_per_request", "max_per_request"))
    events = {}
    for row in rows(directory):
        raw = directory / f"{row['trial']}-{row['peer']}.stat"
        for fields in csv.reader(raw.read_text().splitlines()):
            if len(fields) >= 3:
                value, _, event = fields[:3]
                events.setdefault((row["peer"], event), []).append(float(value) / row["requests"])
    for (peer, event), values in sorted(events.items()):
        writer.writerow((peer, event, len(values), median(values), min(values), max(values)))


def pairs(directory, writer):
    writer.writerow(("candidate", "trials", "median_ratio", "min_ratio", "max_ratio", "faster_pairs"))
    by_peer = {}
    for row in rows(directory):
        by_peer.setdefault(row["peer"], {})[row["trial"]] = row["requests_per_s"]
    parent = by_peer.pop("parent")
    for peer, rates in by_peer.items():
        if parent.keys() != rates.keys():
            raise ValueError(f"incomplete {peer} pairs")
        ratios = [rates[index] / parent[index] for index in rates]
        writer.writerow((peer, len(ratios), median(ratios), min(ratios), max(ratios),
                         sum(value > 1 for value in ratios)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("profile", "calls", "stat", "pairs"))
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    {"profile": profile, "calls": calls, "stat": stat, "pairs": pairs}[args.mode](
        args.directory, csv.writer(sys.stdout, lineterminator="\n")
    )
