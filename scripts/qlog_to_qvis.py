"""Convert a PACE .sqlog into a qlog 0.3 JSON text sequence for qvis."""
import argparse
from datetime import datetime
import json
from pathlib import Path
import sys


CATEGORIES = {
    "connection_started": "connectivity", "connection_closed": "connectivity",
    "mtu_updated": "connectivity", "migration_state_updated": "connectivity", "tuple_assigned": "connectivity", "key_updated": "security",
    "recovery_metrics_updated": "recovery", "congestion_state_updated": "recovery",
    "packet_lost": "recovery", "ecn_state_updated": "recovery",
}


def convert(source):
    # PACE emits compact RFC 7464 records with one trailing LF per record.
    def records():
        for line in source:
            if not line.startswith(b"\x1e") or not line.endswith(b"\n"):
                raise ValueError("expected a complete PACE JSON text sequence record")
            yield json.loads(line[1:])

    events = records()
    header = next(events)
    trace = header["trace"]
    if (header["file_schema"] != "urn:ietf:params:qlog:file:sequential"
            or "urn:ietf:params:qlog:events:quic-14" not in trace["event_schemas"]):
        raise ValueError("expected a PACE QUIC draft-14 trace")
    common = trace["common_fields"]
    wall_time = common["reference_time"].get("wall_clock_time")
    epoch = datetime.fromisoformat(wall_time.replace("Z", "+00:00")).timestamp() * 1000 if wall_time else 0
    yield {"qlog_version": "0.3", "qlog_format": "JSON-SEQ",
           "trace": {"vantage_point": trace["vantage_point"],
                     "common_fields": {"time_format": "relative", "reference_time": str(epoch),
                                       "group_id": common["group_id"], "protocol_type": ["QUIC"]}}}
    for event in events:
        _, name = event["name"].split(":")
        data = event["data"]
        category = CATEGORIES.get(name, "transport")
        if name == "recovery_metrics_updated":
            name = "metrics_updated"
        elif name == "connection_started":
            for side, prefix in [("local", "src"), ("remote", "dst")]:
                endpoint = data.pop(side)
                version = "v4" if "address_v4" in endpoint else "v6"
                addr = endpoint["address_" + version]
                data["ip_version"] = "ipv" + version[1]
                data[prefix + "_ip"] = addr["ip"]
                data[prefix + "_port"] = addr["port"]
                if endpoint.get("connection_ids"):
                    data[prefix + "_cid"] = endpoint["connection_ids"][0]
        elif name == "parameters_set":
            data["owner"] = data.pop("initiator")
        for frame in data.get("frames", []):
            raw = frame.get("raw", {})
            if "payload_length" in raw:
                frame["length"] = raw["payload_length"]
        yield {**event, "name": category + ":" + name}


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("input", type=Path)
    with args.parse_args().input.open("rb") as source:
        for record in convert(source):
            sys.stdout.buffer.write(b"\x1e" + json.dumps(record, separators=(",", ":")).encode() + b"\n")


if __name__ == "__main__":
    main()
