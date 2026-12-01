"""Translate the QUIC network simulator environment into arguments for the native test endpoint."""
import os
from pathlib import Path
import socket
import subprocess
import sys
from urllib.parse import urlsplit


def main():
    subprocess.run(["/setup.sh"], check=True)
    endpoint = str(Path(__file__).with_name("pace_quic_interop_endpoint"))
    if os.environ["ROLE"] == "server":
        if os.environ.get("TESTCASE") == "connectionmigration":
            for host, family, key in (("server4", socket.AF_INET, "PREFERRED_IPV4"),
                                      ("server6", socket.AF_INET6, "PREFERRED_IPV6")):
                os.environ[key] = socket.getaddrinfo(host, 443, family, socket.SOCK_DGRAM)[0][4][0]
        os.execv(endpoint, [endpoint, "443"])
    # The runner probes unknown test names with no requests and expects status 127.
    requests = [urlsplit(url) for url in os.environ.get("REQUESTS", "").split()]
    if not requests:
        os.execv(endpoint, [endpoint])
    subprocess.run(["/wait-for-it.sh", "sim:57832", "-s", "-t", "10"], check=True)
    first = requests[0]
    if any(url.scheme != "https" or url.netloc != first.netloc or url.query or url.fragment for url in requests):
        raise ValueError("expected HTTPS requests for a single authority")
    host, port = first.hostname, first.port or 443
    address = socket.getaddrinfo(host, port, type=socket.SOCK_DGRAM)[0][4][0]
    os.execv(endpoint, [endpoint, str(port), address, host, *(url.path for url in requests)])


if __name__ == "__main__":
    sys.exit(main())
