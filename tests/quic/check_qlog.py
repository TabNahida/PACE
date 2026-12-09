"""Run the native qlog integration case and check its JSON records against the P6 IETF CDDL and PACE's extensions."""
import argparse
import functools
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

import cbor2
from pycddl import Schema


def schema_rules(directory):
    blocks = []
    for draft in ("main-schema", "quic-events"):
        source = (directory / f"draft-ietf-quic-qlog-{draft}.md").read_text()
        blocks.extend(re.findall(r"^~~~ cddl\n(.*?)^~~~", source, re.MULTILINE | re.DOTALL))
    rules = "\n".join(blocks)
    # Expand the CDDL map unwrap for pycddl. Validate each discriminated union below
    # by its wire name, so a frame/event cannot match the schema for a different type.
    logfile = re.search(r"^LogFile = \{([^}]+)\}", rules, re.MULTILINE)[1]
    # Bare map key "time" collides with the CBOR prelude in this validator.
    rules = re.sub(r'^( +)time:', r'\1"time":', rules, flags=re.MULTILINE)
    return rules.replace("~LogFile", logfile).replace("data: $ProtocolEventData", "data: any").replace(
        "[* $QuicFrame]", "[* any]")


def merge_group_plugs(rules):
    """Join the plugs of each group socket into one group of optional fields.

    Two schemas that extend one event each add a plug, such as ACK Frequency's min_ack_delay and multipath's
    initial_max_path_id for parameters_set. A record that uses both schemas carries both fields, which main-schema
    section 8.2 allows, but pycddl matches all occurrences of `* $$socket` against one plug and rejects the other's
    field. One plug with every field is what the main schema says the combination is equivalent to.
    """
    plug = re.compile(r"^\$\$([\w-]+) //= \(([^()]*)\)\n?", re.MULTILINE)
    fields = {}
    for name, group in plug.findall(rules):
        fields.setdefault(name, []).append(group.strip())
    rules = plug.sub("", rules)
    merged = ("$$" + name + " //= (" + ",\n    ".join(groups) + ")" for name, groups in fields.items())
    return rules + "\n" + "\n".join(merged) + "\n"


def check_path_counters(events):
    """Reconstruct protected packet counts from this endpoint's trace, including handshake packets on path 0."""
    fields = ("packets_sent", "packets_received", "packets_lost", "bytes_sent", "bytes_received")
    expected, latest = {}, {}
    for event in events:
        d = event["data"]
        name = event["name"]
        if name == "quic:recovery_metrics_updated" and "path_id" in d:
            path = d["path_id"]
            snapshot = {field: d[field] for field in fields}
            assert all(value >= latest.get(path, {}).get(field, 0) for field, value in snapshot.items())
            latest[path] = snapshot
        header = d.get("header", {})
        if "packet_number" not in header:
            continue
        trigger = d.get("trigger")
        if name == "quic:packet_lost":
            field = "packets_lost"
        elif name == "quic:packet_sent" or (name == "quic:packet_dropped" and trigger == "internal_error"):
            field = "packets_sent"
        elif name == "quic:packet_received" or (name == "quic:packet_dropped" and trigger == "duplicate"):
            field = "packets_received"
        else:
            continue
        counts = expected.setdefault(header.get("path_id", 0), dict.fromkeys(fields, 0))
        counts[field] += 1
        if field != "packets_lost":
            counts[field.replace("packets_", "bytes_")] += d["raw"]["length"]
    assert latest == expected, (latest, expected)


def validate(paths, rules, multipath=False, failover=False, path_limits=False):
    rules = merge_group_plugs(rules)

    @functools.lru_cache(None)
    def validator(name):
        return Schema("record = " + name + "\n" + rules)

    def check(rule, value):
        validator(rule).validate_cbor(cbor2.dumps(value))

    def type_name(wire_name):
        if not re.fullmatch("[a-z_]+", wire_name):
            raise ValueError(f"Unexpected wire name {wire_name!r}")
        return "".join(part.title() for part in wire_name.split("_")).replace("ConnectionId", "ConnectionID").replace("Mtu", "MTU").replace("Ecn", "ECN")

    groups = {}
    total = 0
    for path in paths:
        body = path.read_bytes()
        prefix, *records = body.split(b"\x1e")
        assert not prefix and len(records) > 1 and all(r.endswith(b"\n") for r in records)
        header, *events = [json.loads(record) for record in records]
        check("QlogFileSeq", header)
        assert header["file_schema"] == "urn:ietf:params:qlog:file:sequential"
        assert header["serialization_format"] == "application/qlog+json-seq"
        trace = header["trace"]
        schemas = ["urn:ietf:params:qlog:events:quic-14"]
        if multipath:
            schemas.append("urn:pace:qlog:multipath-1")
        # Endpoints advertise min_ack_delay by default, and record ACK Frequency frames with PACE's extension.
        schemas.append("urn:pace:qlog:ack-frequency-1")
        assert trace["event_schemas"] == schemas
        groups.setdefault(trace["common_fields"]["group_id"], set()).add(trace["vantage_point"]["type"])
        assert events[0]["name"] == "quic:connection_started" and events[-1]["name"] == "quic:connection_closed"
        assert [e["time"] for e in events] == sorted(e["time"] for e in events)
        tuples = {e["data"]["tuple_id"]: e["data"] for e in events if e["name"] == "quic:tuple_assigned"}
        if multipath:
            check_path_counters(events)
            sent = {(d["header"]["path_id"], d["header"]["packet_number"]): e for e in events
                    if e["name"] == "quic:packet_sent" and "path_id" in (d := e["data"])["header"]}
            selected = [e for e in events if e["name"] == "pace:path_selected"]
            assert selected
            for e in selected:
                d = e["data"]
                packet = sent[d["path_id"], d["packet_number"]]
                assert e["tuple"] == packet["tuple"] and e["tuple"] in tuples
            estimates = {}
            probes = {}
            states = {}
            acked = set()
            routes, transitions, probing = {}, {}, {}
            metrics = {}
            for e in events:
                name, d = e["name"], e["data"]
                if name == "pace:path_state_updated" and d["state"] in ("negotiated", "validated"):
                    routes[d["path_id"]] = e["tuple"]
                if name == "pace:path_state_updated" and d["state"] == "validating":
                    probing[d["path_id"]] = e["tuple"]
                if name in ("quic:recovery_metrics_updated", "quic:congestion_state_updated"):
                    if not routes:
                        assert "path_id" not in d
                        continue
                    path_id = d["path_id"]
                    assert routes.get(path_id, probing.get(path_id)) == e["tuple"]
                    if name == "quic:recovery_metrics_updated" and "congestion_window" not in d:
                        continue  # Counter-only update between recovery samples.
                    if name == "quic:recovery_metrics_updated":
                        assert d["congestion_window"] > 0 and d["pacing_rate"] > 0
                        assert d["bytes_in_flight"] >= 0 and d["pto_count"] >= 0
                        if path_id:
                            assert 0 < d["min_rtt"] <= d["latest_rtt"]
                            assert d["smoothed_rtt"] > 0 and d["rtt_variance"] >= 0
                        metrics[path_id] = d
                    else:
                        assert d.get("old") == transitions.get(path_id)
                        assert d["new"] and d["new"] != d.get("old")
                        transitions[path_id] = d["new"]
                if name == "pace:path_selected":
                    path_id = d["path_id"]
                    snapshot = metrics[path_id]
                    packet = sent[path_id, d["packet_number"]]
                    assert snapshot["bytes_in_flight"] >= packet["data"]["raw"]["length"]
                    if "smoothed_rtt" in snapshot:
                        assert round(snapshot["smoothed_rtt"] * 1000) == d["smoothed_rtt_us"]
                if name in ("quic:mtu_updated", "quic:ecn_state_updated"):
                    path_id = d["path_id"]
                    assert e["tuple"] in tuples
                    if name == "quic:ecn_state_updated":
                        assert d.get("old") == states.get(path_id)
                        states[path_id] = d["new"]
                    else:
                        assert d.get("old") == estimates.get(path_id)
                        if d["new"] > estimates.get(path_id, 1200):
                            assert any(key[0] == path_id and probes[key] == (e["tuple"], d["new"]) for key in acked)
                        estimates[path_id] = d["new"]
                if name == "quic:packet_lost" and d.get("is_mtu_probe_packet"):
                    key = d["header"]["path_id"], d["header"]["packet_number"]
                    assert key in probes and probes[key][0] == e["tuple"]
                if name == "quic:packet_received":
                    for f in d.get("frames", []):
                        if f["frame_type"] == "path_ack":
                            acked.update(key for key in probes if key[0] == f["path_id"]
                                         and any(lo <= key[1] <= hi for lo, hi in f["acked_ranges"]))
                if name == "quic:packet_sent" and "path_id" in d["header"]:
                    path_id = d["header"]["path_id"]
                    if d.get("is_mtu_probe_packet"):
                        key = path_id, d["header"]["packet_number"]
                        assert [f["frame_type"] for f in d["frames"]] == ["ping", "padding"]
                        probes[key] = e["tuple"], d["raw"]["length"]
                    else:
                        assert d["raw"]["length"] <= estimates.get(path_id, 1200)
            assert metrics.keys() == transitions.keys() == routes.keys()
        if path_limits:
            assert set(estimates) == {0, 1}
            if trace["vantage_point"]["type"] == "client":
                assert 1435 <= estimates[0] <= 1450 and estimates[1] == 1472
                assert states == {0: "failed", 1: "capable"}
                for frame_type, path_id in [("datagram", 1), ("stream", 0)]:
                    packets = [e for (p, n), e in sent.items()
                               if any(f["frame_type"] == frame_type for f in e["data"].get("frames", []))]
                    assert packets and all(e["data"]["header"]["path_id"] == path_id for e in packets)
                    if frame_type == "datagram":
                        assert all(e["data"]["raw"]["length"] > estimates[0] for e in packets)
        elif failover:
            switches = [e["data"] for e in events if e["name"] == "pace:path_switched"]
            reason = "probe_timeout" if trace["vantage_point"]["type"] == "client" else "peer_abandoned"
            assert any(d == {"old_path_id": 0, "path_id": 1, "policy": "primary_backup", "reason": reason}
                       for d in switches)
            stream_paths = {p for (p, n), e in sent.items()
                            if any(f["frame_type"] == "stream" for f in e["data"].get("frames", []))}
            assert 1 in stream_paths
            if trace["vantage_point"]["type"] == "client":
                assert 0 in stream_paths
                datagrams = [p for (p, n), e in sent.items()
                             if any(f["frame_type"] == "datagram" for f in e["data"].get("frames", []))]
                assert sorted(datagrams) == [0, 1]
        elif multipath:
            states = [e for e in events if e["name"] == "pace:path_state_updated"]
            assert any(e["data"] == {"path_id": 0, "state": "negotiated"} for e in states)
            assert any(e["data"] == {"path_id": 2, "state": "abandoned"} for e in states)
            active = {e["data"]["path_id"]: e["tuple"] for e in states if e["data"]["state"] == "validated"}
            assert set(active) == {1, 3}
            assert active[1] != active[3]
            assert active[3] == states[0]["tuple"]
            if trace["vantage_point"]["type"] == "client":
                announcements = {}
                confirmed = set()
                for e in events:
                    d = e["data"]
                    for f in d.get("frames", []):
                        # One packet may announce CIDs for several paths.
                        if e["name"] == "quic:packet_sent" and f["frame_type"] == "path_new_connection_id":
                            announcements.setdefault(d["header"]["packet_number"], set()).add(f["path_id"])
                        if (e["name"] == "quic:packet_received" and f["frame_type"] == "path_ack"
                                and f["path_id"] == 0):
                            for pn, announced in announcements.items():
                                if any(lo <= pn <= hi for lo, hi in f["acked_ranges"]):
                                    confirmed |= announced
                        if e["name"] == "quic:packet_sent" and f["frame_type"] == "path_challenge":
                            assert d["header"]["path_id"] in confirmed
            for path_id, route in active.items():
                packets = [e for e in events if e["name"] == "quic:packet_sent"
                           and e["data"]["header"].get("path_id") == path_id]
                assert packets[0]["data"]["header"]["packet_number"] == 0
                assert all(e["tuple"] == route for e in packets)
                challenges = {f["data"] for e in packets for f in e["data"]["frames"]
                              if f["frame_type"] == "path_challenge"}
                assert any(f["data"] in challenges for e in events if e["name"] == "quic:packet_received"
                           and e["data"]["header"].get("path_id") == path_id
                           for f in e["data"]["frames"] if f["frame_type"] == "path_response")
                assert any(f.get("path_id") == path_id and f["frame_type"] == "path_ack"
                           for e in events for f in e["data"].get("frames", []))
        else:
            moves = [e for e in events if e["name"] == "quic:migration_state_updated"]
            assert {e["data"]["new"] for e in moves} >= {
                "probing_started", "probing_successful", "migration_started", "migration_complete"}
            moved, = {e["data"]["tuple_id"] for e in moves}
            assert moved != events[1]["data"]["tuple_id"] and moved in tuples
            assert all(e["tuple"] == moved for e in moves)
            assert any(e.get("tuple") == moved for e in events if e["name"] == "quic:packet_sent")
            def probe_values(event_name, frame_type):
                return {frame["data"] for e in events if e["name"] == event_name
                        for frame in e["data"].get("frames", []) if frame["frame_type"] == frame_type}

            matched = probe_values("quic:packet_sent", "path_challenge") & probe_values("quic:packet_received", "path_response")
            assert matched and all(re.fullmatch("[0-9a-fA-F]{16}", value) for value in matched)
            ecn_states = {}
            for e in events:
                if e["name"] == "quic:ecn_state_updated":
                    d, route = e["data"], e["tuple"]
                    assert route in tuples and d.get("old") == ecn_states.get(route)
                    assert d["trigger"]
                    ecn_states[route] = d["new"]
            assert ecn_states == {route: "capable" for route in tuples}
            assert any(f.get("ect0", 0) > 0 for e in events for f in e["data"].get("frames", []))
            probes = {}
            lost_probes = set()
            estimates = {}
            acks = []
            for e in events:
                d = e["data"]
                if e["name"] == "quic:packet_sent" and d.get("is_mtu_probe_packet"):
                    assert [f["frame_type"] for f in d["frames"]] == ["ping", "padding"]
                    probes[d["header"]["packet_number"]] = (e["tuple"], d["raw"]["length"])
                if e["name"] == "quic:packet_lost" and d.get("is_mtu_probe_packet"):
                    pn = d["header"]["packet_number"]
                    assert pn in probes and e["tuple"] == probes[pn][0]
                    lost_probes.add(pn)
                if e["name"] == "quic:packet_received" and d["header"]["packet_type"] == "1RTT":
                    acks.extend(r for f in d["frames"] if f["frame_type"] == "ack" for r in f["acked_ranges"])
                if e["name"] == "quic:mtu_updated":
                    route = e["tuple"]
                    assert route in tuples and d.get("old") == estimates.get(route)
                    if route not in estimates:
                        assert d["new"] == 1200
                    if d["new"] > estimates.get(route, 1200):
                        assert any(value == (route, d["new"]) and any(lo <= pn <= hi for lo, hi in acks)
                                   for pn, value in probes.items())
                    estimates[route] = d["new"]
            if trace["vantage_point"]["type"] == "client":
                assert lost_probes
            assert estimates[moved] == 1472
            assert any(e["name"] == "quic:mtu_updated" and e["tuple"] == moved and e["data"].get("done") for e in events)
        for event in events:
            namespace, name = event["name"].split(":")
            assert namespace == "quic" or (multipath and namespace == "pace")
            check("Event", event)
            check(("QUIC" if namespace == "quic" else "PACE") + type_name(name), event["data"])
            for frame in event["data"].get("frames", []):
                check(type_name(frame["frame_type"]) + "Frame", frame)
                if frame["frame_type"] == "path_ack":
                    assert len({"ect0", "ect1", "ce"}.intersection(frame)) in (0, 3)
        total += len(events)
    assert len(paths) == 2 and list(groups.values()) == [{"client", "server"}]
    schemas = "IETF and PACE multipath CDDL" if multipath else "IETF CDDL"
    print(f"Validated two connection traces and {total} events against {schemas}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("schema_checkout", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        subprocess.run([args.binary.resolve(), "--test-case=native qlog records*"], check=True,
                       env={**os.environ, "QLOGDIR": directory, "PACE_TEST_QLOGDIR": "1"}, timeout=60)
        reference = Path(__file__).resolve().parents[2] / "docs/reference/quic"
        rules = schema_rules(args.schema_checkout) + "\n" + (reference / "ack-frequency.cddl").read_text()
        validate(list(Path(directory).glob("*.sqlog")), rules)
    with tempfile.TemporaryDirectory() as directory:
        subprocess.run([args.binary.resolve(), "--test-case=native multipath establishes*"], check=True,
                       env={**os.environ, "QLOGDIR": directory}, timeout=60)
        extended = rules + "\n" + (reference / "multipath.cddl").read_text()
        validate(list(Path(directory).glob("*.sqlog")), extended, multipath=True)
    with tempfile.TemporaryDirectory() as directory:
        subprocess.run([args.binary.resolve(), "--test-case=native primary backup delivers*", "--subcase=three probe timeouts"],
                       check=True, env={**os.environ, "QLOGDIR": directory}, timeout=60)
        validate(list(Path(directory).glob("*.sqlog")), extended, multipath=True, failover=True)
    with tempfile.TemporaryDirectory() as directory:
        subprocess.run([args.binary.resolve(), "--test-case=native multipath isolates MTU*"], check=True,
                       env={**os.environ, "QLOGDIR": directory}, timeout=60)
        validate(list(Path(directory).glob("*.sqlog")), extended, multipath=True, path_limits=True)


if __name__ == "__main__":
    main()
