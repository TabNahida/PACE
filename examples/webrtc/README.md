# Local WebRTC DataChannel check

[中文](README.zh.md)

Run a browser and PACE on the **same machine**. They exchange an offer and answer for one data section over a loopback WebSocket. Each peer opens a reliable, ordered channel over SCTP and authenticated DTLS 1.2. The WebSocket closes before the data checks. Each channel carries UTF-8 text, empty text, empty binary and a 64 KiB binary message in both directions.

PACE then closes its channel, reuses the stream ID and requests a file from the browser. Optionally select a local file up to 65536 bytes before starting, or let the page generate a 49153-byte sample. PACE processes the bytes in memory and returns the length and SHA-256 digest over the new channel. The browser compares both values and confirms the result.

## Run

From the repository root, build the example and serve only this example's directory.

```sh
xmake f -c -m release --webrtc=y --websocket=y --examples=y --http1=n --tls=n -y
xmake build webrtc_signaling
python3 -m http.server 8000 --bind 127.0.0.1 --directory examples/webrtc
```

In another terminal, substitute your machine's active IPv4 address for the example address. Browsers often omit loopback candidates.

```sh
xmake run webrtc_signaling 192.168.1.20 8000
```

Open the single-use URL printed by PACE. Choose **Browser offers** or **PACE offers**. Restart the C++ program and open its new URL for another attempt. Use the same page port in both commands. The example requires the exact page origin, WebSocket Host and random path. Do not share the URL. PACE generates a fresh P-256 key and self-signed certificate for every run. The peers exchange SHA-256 fingerprints over signaling. For remote deployments, use confidential, authenticated signaling.

## Interpret the result

- `host/host mdns=1/1` means one privacy hostname was resolved. By default the signaling server only dials a host candidate matching the chosen local interface. A browser may also provide a numeric host directly.
- `host/prflx` means an authenticated inbound ICE request revealed the peer address. This can work even when multicast is unavailable.
- `DTLS verified role=active` means the browser offered and PACE initiated DTLS. When PACE offers, the browser initiates DTLS and PACE reports `role=passive`.
- `DCEP opened` means each peer has opened a channel. The DTLS client uses even IDs and the server uses odd IDs.
- `Bidirectional DataChannel passed` in the page and `DataChannel passed reopened=...` in PACE confirm both transfers and the file check on the reopened stream. The driver also calculates the digest independently.

The [browser driver](../../tests/interop/webrtc_browser.py) serves this page on a random loopback port and checks both offer directions. It requires Python 3.10+ and Playwright. Install the browser dependencies in a test environment.

```sh
python3 -m pip install playwright==1.66.1
python3 -m playwright install --with-deps --only-shell chromium firefox
python3 tests/interop/webrtc_browser.py build/linux/x86_64/release/webrtc_signaling --address 192.168.1.20 --require-mdns
```

Adjust the binary path to match the build. The optional `--require-mdns` flag requires at least one successful multicast lookup across the runs. No public signaling, STUN or TURN service is needed.

## Linux network tests

Use a disposable Linux VM with Python 3.12+, Playwright browsers, iproute2, nftables, setpriv and coturn. The NAT driver requires sudo for namespaces and traffic shaping. It drops privileges before starting the browsers, PACE and coturn. Run it with the same Python interpreter used to install Playwright.

```sh
peer=build/linux/arm64/release/webrtc_signaling
PACE_WEBRTC_RESTART=1 python3 tests/interop/webrtc_browser.py "$peer" --address 192.168.5.15 --require-mdns
sudo env PACE_IO_BACKEND=epoll "$(command -v python3)" tests/interop/webrtc_nat.py "$peer"
sudo env PACE_IO_BACKEND=io_uring "$(command -v python3)" tests/interop/webrtc_nat.py "$peer" --relay --weak
```

Adjust the local interface and binary path. With `PACE_WEBRTC_RESTART=1` the original offerer initiates a fresh ICE generation. The browser sends a restart offer in the first direction. PACE sends a new offer in the other. Both keep the existing channels open. The NAT driver uses separate UDP network namespaces behind two routers. Only signaling and the test page use shared loopback. The driver supplies isolated STUN, passes pre-bound UDP sockets to PACE and allows only the lab peer's public address. Chromium disables host obfuscation for this isolated test. The regular local test still exercises mDNS.

`--relay` blocks direct UDP between routers and requires PACE to allocate, renew and release a TURN relay. `--weak` adds 25 ms delay with 5 ms jitter, 1% loss and 5% reordering on each WAN egress. During channel reuse the browser confirms closure on the surviving stream before PACE reopens the ID.

Use `--restart` in place of `--relay` to interrupt the old direct mapping when PACE starts its new TURN allocation. Both offer directions must migrate the existing channels to the relay. Add `--keep-direct` to leave the old path available. For this relay-only restart the example calls `prefer_for_restart()` before building SDP so the browser can prioritize the new relay over the old server-reflexive candidate. Ordinary relay fallback keeps its lower preference. See the [test report](../../tests/results/webrtc-1.3.0/README.md).

## Delivery modes and timings

`--profiles` adds reliable unordered delivery and all four combinations of ordered or unordered delivery
with a retransmission or lifetime limit. Each peer opens each type and checks the negotiated settings and
4097-byte fragmented transfers. Run this on a clean path. Loss is allowed for the limited modes.
The default reliable channels still exercise empty, large and binary messages, reset and stream reuse.

```sh
PACE_WEBRTC_RESTART=1 python3 tests/interop/webrtc_browser.py "$peer" \
  --address 192.168.1.20 --profiles --require-mdns --repeat 3 --report local.json
sudo "$(command -v python3)" tests/interop/webrtc_nat.py "$peer" --automatic --profiles --repeat 3 --report direct.json
sudo "$(command -v python3)" tests/interop/webrtc_nat.py "$peer" --automatic --relay --profiles --repeat 3 --report fallback.json
sudo "$(command -v python3)" tests/interop/webrtc_nat.py "$peer" --relay --permission-cycle --report renewal.json
```

`--automatic` preallocates a relay and signals both candidates. The test checks direct selection with a
working path and automatic relay selection with `--relay`. The latter blocks the direct mapping. The
longer forced relay test keeps a Chromium browser offer alive for 305 s and verifies data after permission
renewal. Namespace commands need a disposable Linux host. Each report is written as the invoking user.

Both drivers accept `--repeat` for each browser and offer direction. The namespace driver supports
1–10 repetitions, allocating fresh sockets for every direct path, relay or restart. To regenerate the
[measurements](../../tests/results/webrtc-1.3.0/measurements.md) from your own runs, place only browser
reports in a directory and run `python3 scripts/report_webrtc.py DIRECTORY`. Use lowercase scenario names
such as `direct.json`. Add `--check` to compare an existing table against its source data.

The JSON `attempts` include browser and version, offerer, backend, selected PACE-local and remote candidate
types, mDNS counts, retransmissions, outcome and the phase reached. `elapsed_ms` entries are cumulative from
the button click. `ice` is the browser's first connected or completed state, `dtls` and `dcep` are the
browser's receipt of PACE's verification and channel-open notifications. `restart` and `restarted` mark the
start of renegotiation and confirmation of the new path. Subtract the two for the switch time. The
`restart_remote` field records the new remote candidate type. On restart, checks can learn an authorized
peer-reflexive endpoint before a repeat mDNS answer arrives. In that case the lookup is cancelled.
`transfer` includes stream reuse
and file verification. Failed attempts retain available timings. The report excludes addresses, URLs,
SDP, passwords and file data. Use the exit status for run-wide checks such as `--require-mdns`.

## Two hosts with authenticated signaling

On the browser machine, configure an SSH alias for an authorized test machine with a verified host key
and noninteractive login. Put the matching example binary at the absolute path on that machine. The
driver starts one peer per attempt and forwards a single WebSocket port between the two loopback
interfaces. The HTTP page stays on the browser machine. ICE, DTLS and SCTP use the network directly.

```sh
python3 tests/interop/webrtc_browser.py /opt/pace/webrtc_signaling \
  --peer-host pace-test --peer-bind 192.168.1.21 --address 192.168.1.20 \
  --profiles --repeat 3 --report lan.json
```

Replace `pace-test` and both addresses. `--peer-bind` is the interface on the remote PACE host.
`--address` is the only browser IPv4 address PACE may use. The driver accepts an optional `--ssh-config`.
On a host with multiple interfaces, Chromium and Firefox may choose different source addresses.
Run `--browser chromium` and `--browser firefox` separately in that case, specifying the authorized
source address for each and a different `--report` path. A browser can report ICE connected before
PACE accepts the peer address. Look for the `selected` line in the PACE log before diagnosing DTLS.

For a cross-NAT test, add `--stun IPv4:port` for a STUN server both hosts are authorized to use and
set `--address` to the browser's expected **public** IPv4 address. Both endpoints must gather distinct
reflexive mappings. This test measures direct connectivity. There is no default public service or
automatic TURN fallback. Record the network type separately and avoid putting contact details or
credentials into reports. A failed direct test can be a legitimate NAT or filtering outcome.
