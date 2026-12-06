# December 2026 performance campaign against 1.0.0-rc.1, macOS arm64

[1.0.0-rc.1 record](../release-1.0.0-rc.1-macos-arm64/README.md) · [Linux campaign](../external-perf-2026-12/README.md) ·
[Manifest](manifest.json) · [Raw samples](raw)

PACE `8dcf70cc` (`v1.0.0-rc.1-36-g8dcf70cc`) ran on 6 December on the Apple M6 that recorded rc.1 the day before.
The Mac had 12 logical CPUs, 16 GiB of memory, macOS 27.2.1 and Apple Clang 21.0.0. It ran on AC power with no
other builds or measurements running. Both builds used the same [release configuration](../../../docs/performance/README.md#run-the-measurements)
and `scripts/run_baseline.py` with five repeats.

## Headline

| Workload | 1.0.0-rc.1 | 8dcf70cc |
|:--|--:|--:|
| Coroutine yield and resume | 4.65 ns | 4.49 ns |
| Task spawn and completion | 11.08 ns | 12.16 ns |
| TCP echo, 8 connections, 64 B | 237,246 req/s | 258,567 req/s |
| TCP echo p50 / p99 | 30.75 / 80.58 µs | 28.21 / 72.96 µs |
| WebSocket, 64 B | 104,287 round trips/s | 101,504 round trips/s |
| HTTP/2 batch, 8 handlers | 24.86 ms | 24.88 ms |
| HTTP/3 batch, 8 handlers | 25.58 ms | 25.26 ms |
| QUIC bulk, 32 MiB | 236.2 MiB/s | 268.1 MiB/s |
| QUIC 64 B round trip, p50 / p99 | 61.33 / 75.50 µs | 15.58 / 25.12 µs |

PACE's median TCP echo rate rose 9.0% from rc.1. In the new run libuv served 261,433 req/s, 1.1% above PACE,
with overlapping trial ranges. Asio served 199,545 req/s. [TCP echo trials and ranges](tcp-echo/summary.md)

In interleaved runs in the same session, Darwin `write()` cost the 64-byte WebSocket round trip 2–3% while TCP
echo moved by less than its run-to-run spread, so `8dcf70cc` uses `send()` again.

## How to read the comparison

The reference is the archived rc.1 session. For WebSocket we use its
[copy-free echo validation rerun](../release-1.0.0-rc.1-macos-arm64/websocket-without-copy/1.0.0-rc.1/README.md).
For QUIC we use its [test-CA-only rerun](../release-1.0.0-rc.1-macos-arm64/quic-transport-test-ca/1.0.0-rc.1/README.md).
These probes match the campaign. The original rc.1 run measured 105,082 round trips/s for 64-byte WebSocket
and 235.6 MiB/s for bulk QUIC.

Each cell gives the median over the recorded samples and their minimum–maximum. The rc.1 comparison rule calls
a change when the trial-median ranges are disjoint and the medians differ by at least 3%. These builds were
measured a day apart. The QUIC p50 and p99 ranges separate, while bulk goodput ranges overlap. A coroutine switch
cost 3.3% less time, task spawn and completion cost 9.8% more, and a zero-length timer cost 6.2% more.

The gateway comparison runs only on Linux. The UDP and relay throughput suites were skipped because this build
did not contain `pace_socket_throughput`. [Runner manifest and suite status](manifest.json)

## All workloads

The tables use the rc.1 record's [comparison script](../release-1.0.0-rc.1-linux-x86_64/compare.py).
The [component](components.json), [scaling](scaling.json) and [TCP echo](tcp-echo/raw.jsonl) records retain each trial.

### components

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| lazy_task | ns_per_operation | 15.68 (15.24–18.47) | 17.04 (16.36–17.43) | +8.7% | within noise |
| await_chain | ns_per_operation | 71.75 (69.56–92.49) | 78.00 (74.37–80.15) | +8.7% | within noise |
| empty_poll | ns_per_operation | 11,803 (11,788–11,983) | 11,881 (11,834–11,964) | +0.7% | within noise |
| yield | ns_per_operation | 4.645 (4.617–4.666) | 4.493 (4.399–4.591) | -3.3% | **better** |
| post | ns_per_operation | 5.698 (5.507–5.924) | 5.821 (5.597–6.140) | +2.2% | within noise |
| cross_thread_post | ns_per_operation | 6.540 (6.334–6.906) | 6.683 (6.609–6.798) | +2.2% | within noise |
| spawn_completion | ns_per_operation | 11.08 (10.92–11.41) | 12.16 (11.95–12.32) | +9.8% | **worse** |
| zero_timer | ns_per_operation | 28.02 (27.97–28.14) | 29.77 (29.21–30.43) | +6.2% | **worse** |

### runtime-hotpaths

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| cancel sparse / 0 background | p50_ns | 250.0 (250.0–1,291) | 250.0 (250.0–625.0) | +0.0% | within noise |
| cancel sparse / 0 background | p99_ns | 292.0 (250.0–1,416) | 250.0 (250.0–625.0) | -14.4% | within noise |
| cancel sparse / 65536 background | p50_ns | 291.0 (250.0–666.0) | 375.0 (375.0–666.0) | +28.9% | within noise |
| cancel sparse / 65536 background | p99_ns | 292.0 (292.0–750.0) | 417.0 (375.0–667.0) | +42.8% | within noise |
| readiness / 1 socket | p50_ns | 2,042 (1,792–13,291) | 11,583 (1,917–12,333) | +467.2% | within noise |
| readiness / 1 socket | p99_ns | 20,750 (14,167–23,042) | 17,500 (15,292–22,750) | -15.7% | within noise |
| readiness / 256 sockets | p50_ns | 25,375 (25,042–90,208) | 26,292 (26,208–103,582) | +3.6% | within noise |
| readiness / 256 sockets | p99_ns | 31,583 (29,125–95,501) | 44,833 (31,834–107,666) | +42.0% | within noise |
| inbox / 65536 roots | p50_ns | 2,833 (2,667–2,958) | 2,875 (2,792–2,958) | +1.5% | within noise |
| inbox / 65536 roots | p99_ns | 4,584 (4,292–6,541) | 4,750 (4,584–5,167) | +3.6% | within noise |

### net-hotpaths

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| poll-dense | ns_per_operation | 119.5 (114.9–345.7) | 123.0 (119.1–428.4) | +3.0% | within noise |
| poll-sparse | ns_per_operation | 2,334 (1,792–13,583) | 2,583 (1,875–12,916) | +10.7% | within noise |
| udp | ns_per_operation | 47,288 (46,791–53,728) | 50,480 (49,675–65,894) | +6.7% | within noise |

### router

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| 16 routes | ns_per_operation | 65.29 (64.85–125.6) | 58.38 (57.28–111.6) | -10.6% | within noise |
| 1024 routes | ns_per_operation | 74.19 (72.68–98.28) | 66.83 (65.15–88.99) | -9.9% | within noise |

### inbox-allocations

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| 10000 rounds | reactor_allocations | 2.000 (2.000–2.000) | 2.000 (2.000–2.000) | +0.0% | within noise |

### tcp-echo

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| pace | requests_per_second | 237,246 (235,712–237,674) | 258,567 (257,456–260,176) | +9.0% | **better** |
| pace | p50_us | 30.75 (30.67–31.08) | 28.21 (28.12–28.29) | -8.3% | **better** |
| pace | p99_us | 80.58 (78.96–81.75) | 72.96 (70.00–73.54) | -9.5% | **better** |
| asio | requests_per_second | 195,289 (193,490–197,368) | 199,545 (198,824–200,244) | +2.2% | within noise (<3%) |
| asio | p50_us | 38.96 (38.33–39.38) | 37.96 (37.62–38.33) | -2.6% | within noise |
| asio | p99_us | 79.29 (77.96–79.54) | 78.42 (77.50–80.62) | -1.1% | within noise |
| libuv | requests_per_second | 258,486 (256,313–259,889) | 261,433 (259,359–262,317) | +1.1% | within noise |
| libuv | p50_us | 28.29 (28.17–28.62) | 28.17 (27.92–28.38) | -0.4% | within noise |
| libuv | p99_us | 72.21 (69.42–75.79) | 71.46 (71.08–73.12) | -1.0% | within noise |

### scaling

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| runtime / 1 workers | requests_per_second | 236,009 (222,178–239,377) | 257,429 (234,635–259,434) | +9.1% | within noise |
| runtime / 1 workers | p50_us | 30.88 (30.58–31.42) | 28.33 (28.12–29.67) | -8.2% | **better** |
| runtime / 1 workers | p99_us | 79.50 (78.00–82.46) | 73.42 (69.17–74.83) | -7.7% | **better** |
| caller / 1 workers | requests_per_second | 237,321 (234,760–238,533) | 256,375 (255,408–260,746) | +8.0% | **better** |
| caller / 1 workers | p50_us | 30.71 (30.50–31.00) | 28.38 (27.88–28.54) | -7.6% | **better** |
| caller / 1 workers | p99_us | 81.79 (80.21–82.83) | 73.25 (72.96–74.75) | -10.4% | **better** |
| external / 1 workers | requests_per_second | 236,804 (234,317–238,969) | 257,066 (255,667–258,876) | +8.6% | **better** |
| external / 1 workers | p50_us | 30.67 (30.62–31.00) | 28.33 (28.08–28.46) | -7.6% | **better** |
| external / 1 workers | p99_us | 79.50 (76.46–87.08) | 72.50 (69.79–74.83) | -8.8% | **better** |
| runtime / 2 workers | requests_per_second | 272,436 (261,064–276,811) | 292,171 (290,081–293,407) | +7.2% | **better** |
| runtime / 2 workers | p50_us | 27.79 (27.38–28.46) | 25.88 (25.71–26.04) | -6.9% | **better** |
| runtime / 2 workers | p99_us | 54.46 (53.75–63.00) | 49.62 (49.29–50.75) | -8.9% | **better** |
| caller / 2 workers | requests_per_second | 272,384 (267,984–274,342) | 291,273 (288,736–292,715) | +6.9% | **better** |
| caller / 2 workers | p50_us | 27.75 (27.58–28.29) | 25.96 (25.75–26.04) | -6.5% | **better** |
| caller / 2 workers | p99_us | 54.67 (53.04–57.00) | 51.00 (49.00–51.33) | -6.7% | **better** |
| external / 2 workers | requests_per_second | 271,420 (267,504–272,420) | 290,703 (290,343–292,806) | +7.1% | **better** |
| external / 2 workers | p50_us | 27.71 (27.62–28.12) | 25.96 (25.83–26.12) | -6.3% | **better** |
| external / 2 workers | p99_us | 55.33 (54.79–56.46) | 50.29 (49.96–50.54) | -9.1% | **better** |
| runtime / 4 workers | requests_per_second | 243,499 (242,327–244,535) | 275,093 (272,985–275,293) | +13.0% | **better** |
| runtime / 4 workers | p50_us | 31.29 (31.17–31.50) | 27.79 (27.67–28.00) | -11.2% | **better** |
| runtime / 4 workers | p99_us | 57.54 (57.29–57.96) | 49.71 (49.04–50.75) | -13.6% | **better** |
| caller / 4 workers | requests_per_second | 243,344 (242,442–244,623) | 273,691 (272,673–276,092) | +12.5% | **better** |
| caller / 4 workers | p50_us | 31.33 (31.17–31.38) | 27.96 (27.67–28.04) | -10.8% | **better** |
| caller / 4 workers | p99_us | 57.83 (56.54–57.96) | 49.33 (48.38–49.88) | -14.7% | **better** |
| external / 4 workers | requests_per_second | 244,784 (243,620–245,268) | 274,358 (273,245–275,116) | +12.1% | **better** |
| external / 4 workers | p50_us | 31.08 (30.88–31.29) | 27.79 (27.71–27.96) | -10.6% | **better** |
| external / 4 workers | p99_us | 57.29 (56.92–58.38) | 49.75 (49.33–50.29) | -13.2% | **better** |
| runtime / 8 workers | requests_per_second | 218,490 (183,711–219,654) | 254,284 (251,743–255,215) | +16.4% | **better** |
| runtime / 8 workers | p50_us | 35.25 (35.00–40.83) | 30.17 (30.00–30.33) | -14.4% | **better** |
| runtime / 8 workers | p99_us | 60.50 (60.00–90.08) | 52.00 (51.33–52.54) | -14.0% | **better** |
| caller / 8 workers | requests_per_second | 219,733 (217,773–221,095) | 254,779 (253,133–256,985) | +15.9% | **better** |
| caller / 8 workers | p50_us | 35.04 (34.75–35.42) | 30.04 (29.79–30.25) | -14.3% | **better** |
| caller / 8 workers | p99_us | 59.71 (58.75–61.21) | 51.67 (50.79–52.62) | -13.5% | **better** |
| external / 8 workers | requests_per_second | 219,222 (218,257–221,344) | 254,896 (251,163–256,748) | +16.3% | **better** |
| external / 8 workers | p50_us | 35.08 (34.88–35.21) | 30.04 (29.83–30.50) | -14.4% | **better** |
| external / 8 workers | p99_us | 60.58 (59.54–61.00) | 51.67 (50.75–52.29) | -14.7% | **better** |

### websocket

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| 64 B | roundtrips_per_second | 104,287 (96,743–105,184) | 101,504 (98,210–102,504) | -2.7% | within noise |
| 64 B | p50_us | 9.166 (9.083–9.167) | 9.666 (9.416–9.792) | +5.5% | **worse** |
| 64 B | p99_us | 16.04 (15.96–23.08) | 16.04 (15.83–18.88) | +0.0% | within noise |
| 16 KiB | roundtrips_per_second | 56,952 (55,894–57,211) | 56,048 (55,920–56,231) | -1.6% | within noise |
| 16 KiB | p50_us | 16.92 (16.83–17.00) | 17.12 (17.08–17.17) | +1.2% | within noise (<3%) |
| 16 KiB | p99_us | 22.25 (22.08–25.88) | 22.83 (22.67–23.17) | +2.6% | within noise |
| 16 KiB / 1 KiB fragments | roundtrips_per_second | 23,743 (23,623–23,824) | 23,413 (23,186–23,549) | -1.4% | within noise (<3%) |
| 16 KiB / 1 KiB fragments | p50_us | 40.83 (40.50–41.33) | 41.42 (41.29–41.58) | +1.4% | within noise |
| 16 KiB / 1 KiB fragments | p99_us | 55.12 (52.92–71.67) | 54.62 (53.46–87.50) | -0.9% | within noise |

### http-close

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| tcp / length / peer close +0 ms | request_ms | 0.064 (0.027–0.105) | 0.047 (0.031–0.156) | -25.8% | within noise |
| tcp / length / peer close +0 ms | after_response_written_ms | 0.028 (0.008–0.048) | 0.020 (0.012–0.046) | -28.3% | within noise |
| tcp / length / peer close +10 ms | request_ms | 0.086 (0.034–0.139) | 0.094 (0.036–0.150) | +9.1% | **worse** |
| tcp / length / peer close +10 ms | after_response_written_ms | 0.038 (0.015–0.082) | 0.038 (0.011–0.066) | +1.3% | within noise |
| tcp / chunked / peer close +0 ms | request_ms | 0.040 (0.029–0.085) | 0.041 (0.031–0.089) | +2.5% | within noise |
| tcp / chunked / peer close +0 ms | after_response_written_ms | 0.020 (0.012–0.035) | 0.019 (0.010–0.039) | -1.6% | within noise |
| tcp / chunked / peer close +10 ms | request_ms | 0.090 (0.041–0.210) | 0.095 (0.050–0.138) | +6.4% | **worse** |
| tcp / chunked / peer close +10 ms | after_response_written_ms | 0.043 (0.018–0.075) | 0.043 (0.020–0.077) | -0.8% | within noise |
| tls / length / peer close +0 ms | request_ms | 0.077 (0.032–0.157) | 0.076 (0.030–0.218) | -0.6% | within noise |
| tls / length / peer close +0 ms | after_response_written_ms | 0.033 (0.014–0.100) | 0.032 (0.010–0.059) | -2.8% | within noise |
| tls / length / peer close +10 ms | request_ms | 0.096 (0.048–0.136) | 0.097 (0.047–0.151) | +1.0% | within noise |
| tls / length / peer close +10 ms | after_response_written_ms | 0.039 (0.017–0.075) | 0.039 (0.017–0.071) | +0.6% | within noise |
| tls / chunked / peer close +0 ms | request_ms | 0.075 (0.036–0.157) | 0.076 (0.030–0.113) | +0.6% | within noise |
| tls / chunked / peer close +0 ms | after_response_written_ms | 0.033 (0.016–0.119) | 0.035 (0.011–0.094) | +3.4% | within noise |
| tls / chunked / peer close +10 ms | request_ms | 0.100 (0.033–0.347) | 0.107 (0.047–0.162) | +7.0% | within noise |
| tls / chunked / peer close +10 ms | after_response_written_ms | 0.041 (0.013–0.224) | 0.043 (0.021–0.096) | +5.2% | within noise |

### protocol-multiplex

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| h2 / 1 handlers | batch_ms | 192.8 (189.3–196.3) | 191.1 (187.1–196.0) | -0.9% | within noise |
| h2 / 8 handlers | batch_ms | 24.86 (21.71–25.31) | 24.88 (22.85–25.21) | +0.1% | within noise |
| h2tls / 1 handlers | batch_ms | 193.2 (189.7–195.8) | 191.0 (186.0–194.7) | -1.2% | within noise (<3%) |
| h2tls / 8 handlers | batch_ms | 25.71 (23.29–25.90) | 25.38 (23.12–26.01) | -1.3% | within noise |
| h3 / 1 handlers | batch_ms | 195.5 (191.0–252.5) | 196.9 (190.3–253.1) | +0.7% | within noise (<3%) |
| h3 / 8 handlers | batch_ms | 25.58 (22.81–79.73) | 25.26 (22.58–80.68) | -1.2% | within noise (<3%) |

### gateway-components

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| fnv / 1 workers | operations_per_second | 294,039 (281,264–294,838) | 294,542 (280,640–294,668) | +0.2% | within noise |
| xxh / 1 workers | operations_per_second | 7,286,890 (7,272,790–7,294,090) | 7,268,760 (7,262,910–7,281,620) | -0.2% | within noise |
| shared / 1 workers | operations_per_second | 6,974,560 (6,733,380–7,104,400) | 6,767,840 (6,659,810–6,941,580) | -3.0% | within noise |
| local / 1 workers | operations_per_second | 6,749,550 (6,708,080–6,858,360) | 6,656,930 (6,518,360–6,939,670) | -1.4% | within noise |
| shared / 2 workers | operations_per_second | 3,833,930 (3,820,830–4,575,690) | 4,249,530 (4,040,950–4,282,700) | +10.8% | within noise |
| local / 2 workers | operations_per_second | 9,698,110 (6,375,380–10,090,300) | 9,143,950 (8,812,700–9,188,410) | -5.7% | within noise |
| shared / 4 workers | operations_per_second | 3,726,360 (3,685,230–3,834,550) | 3,886,700 (3,825,000–4,009,900) | +4.3% | within noise |
| local / 4 workers | operations_per_second | 23,016,500 (22,320,200–23,201,100) | 22,879,300 (22,465,600–23,197,600) | -0.6% | within noise |
| shared / 8 workers | operations_per_second | 2,683,920 (2,659,280–2,708,180) | 2,710,670 (2,689,330–2,735,890) | +1.0% | within noise |
| local / 8 workers | operations_per_second | 32,268,300 (28,225,000–33,384,700) | 31,960,900 (30,995,700–34,184,200) | -1.0% | within noise |

### quic-transport

| Workload | Metric | 1.0.0-rc.1 | 8dcf70cc | Change | Verdict |
|:--|:--|--:|--:|--:|:--|
| bulk 32 MiB / 16 KiB writes | goodput_mib_s | 236.2 (221.0–237.6) | 268.1 (218.1–273.4) | +13.5% | within noise |
| bulk 32 MiB / 16 KiB writes | peak_rss_kib | 11,328 (11,232–11,360) | 11,616 (11,520–11,664) | +2.5% | within noise (<3%) |
| latency 64 B request | rtt_p50_us | 61.33 (61.33–61.33) | 15.58 (14.83–16.58) | -74.6% | **better** |
| latency 64 B request | rtt_p99_us | 75.50 (74.38–146.1) | 25.12 (22.50–26.21) | -66.7% | **better** |
| latency 64 B request | peak_rss_kib | 10,464 (10,400–10,496) | 10,448 (10,432–10,480) | -0.2% | within noise |

## Reproduce

Build `8dcf70cc` with the release configuration linked above, then run:

```sh
python3 scripts/run_baseline.py --source . --build-dir build/baseline \
    --output benchmarks/results/perf-2026-12-macos-arm64 --label "<host>" --repeats 5
```
