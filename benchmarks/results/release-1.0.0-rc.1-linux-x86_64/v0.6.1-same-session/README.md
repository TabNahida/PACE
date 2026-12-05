# Baseline: v0.6.1

- Host: Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| runtime_hotpaths | ok | 2.5 |  |
| net_hotpaths | ok | 1.5 |  |
| components | ok | 0.7 |  |
| router | ok | 0.8 |  |
| inbox_allocations | ok | 0.2 |  |
| tcp_echo | ok | 7.0 |  |
| scaling | ok | 7.5 |  |
| websocket | ok | 28.8 |  |
| http_close | ok | 11.5 |  |
| protocol_multiplex | ok | 29.6 |  |
| gateway_components | ok | 16.3 |  |
| quic_transport | ok | 1.9 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| runtime-hotpaths | cancel sparse / 0 background | p50_ns | 780.000 | 776.000 | 807.000 | 5 |
| runtime-hotpaths | cancel sparse / 0 background | p99_ns | 819.000 | 790.000 | 1,191.000 | 5 |
| runtime-hotpaths | cancel sparse / 65536 background | p50_ns | 1,010.000 | 1,004.000 | 1,080.000 | 5 |
| runtime-hotpaths | cancel sparse / 65536 background | p99_ns | 1,039.000 | 1,021.000 | 1,214.000 | 5 |
| runtime-hotpaths | readiness / 1 socket | p50_ns | 758.000 | 744.000 | 774.000 | 5 |
| runtime-hotpaths | readiness / 1 socket | p99_ns | 889.000 | 870.000 | 1,189.000 | 5 |
| runtime-hotpaths | readiness / 256 sockets | p50_ns | 33,522.000 | 33,255.000 | 35,841.000 | 5 |
| runtime-hotpaths | readiness / 256 sockets | p99_ns | 41,819.000 | 39,122.000 | 48,444.000 | 5 |
| runtime-hotpaths | inbox / 65536 roots | p50_ns | 14,309.000 | 13,807.000 | 14,550.000 | 5 |
| runtime-hotpaths | inbox / 65536 roots | p99_ns | 24,519.000 | 15,991.000 | 30,276.000 | 5 |
| net-hotpaths | poll-dense | ns_per_operation | 143.109 | 140.328 | 145.328 | 5 |
| net-hotpaths | poll-sparse | ns_per_operation | 766.000 | 743.000 | 853.000 | 5 |
| net-hotpaths | udp | ns_per_operation | 63,009.000 | 58,346.400 | 64,927.900 | 5 |
| router | 16 routes | ns_per_operation | 333.196 | 331.784 | 336.748 | 5 |
| router | 1024 routes | ns_per_operation | 375.469 | 374.090 | 455.620 | 5 |
| inbox-allocations | 10000 rounds | reactor_allocations | 625.000 | 625.000 | 625.000 | 1 |
| websocket | 64 B | roundtrips_per_second | 78,842.502 | 74,067.812 | 80,608.842 | 5 |
| websocket | 64 B | p50_us | 12.318 | 12.008 | 13.049 | 5 |
| websocket | 64 B | p99_us | 20.482 | 19.330 | 21.153 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 31,177.957 | 30,194.360 | 31,857.763 | 5 |
| websocket | 16 KiB | p50_us | 30.466 | 29.757 | 31.232 | 5 |
| websocket | 16 KiB | p99_us | 47.763 | 46.244 | 51.278 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,133.522 | 7,011.045 | 7,215.477 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 135.313 | 134.345 | 137.894 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 183.015 | 180.536 | 184.907 | 5 |
| http-close | tcp / length / peer close +0 ms | request_ms | 0.054 | 0.035 | 0.133 | 200 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.011 | 0.083 | 200 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.055 | 0.037 | 0.127 | 200 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.008 | 0.070 | 200 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.067 | 0.045 | 0.131 | 200 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.037 | 0.017 | 0.084 | 200 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.061 | 0.036 | 0.138 | 200 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.024 | 0.010 | 0.094 | 200 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.350 | 0.300 | 0.578 | 200 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.104 | 0.071 | 0.204 | 200 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.335 | 0.301 | 0.501 | 200 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.095 | 0.071 | 0.161 | 200 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.344 | 0.306 | 0.466 | 200 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.106 | 0.074 | 0.165 | 200 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.337 | 0.305 | 0.436 | 200 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.099 | 0.075 | 0.146 | 200 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.067 | 163.359 | 164.523 | 50 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.861 | 20.686 | 21.145 | 50 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 165.468 | 164.815 | 166.238 | 50 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.719 | 21.474 | 22.609 | 50 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 176.134 | 174.051 | 177.522 | 50 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.612 | 22.237 | 22.918 | 50 |
| gateway-components | fnv / 1 workers | operations_per_second | 179,627.000 | 179,540.000 | 179,844.000 | 5 |
| gateway-components | xxh / 1 workers | operations_per_second | 2,690,710.000 | 2,683,970.000 | 2,710,660.000 | 5 |
| gateway-components | shared / 1 workers | operations_per_second | 2,841,760.000 | 2,359,760.000 | 2,849,630.000 | 5 |
| gateway-components | local / 1 workers | operations_per_second | 3,076,110.000 | 2,994,580.000 | 3,111,170.000 | 5 |
| gateway-components | shared / 2 workers | operations_per_second | 2,563,550.000 | 2,364,570.000 | 2,655,880.000 | 5 |
| gateway-components | local / 2 workers | operations_per_second | 5,491,700.000 | 5,126,130.000 | 5,598,580.000 | 5 |
| gateway-components | shared / 4 workers | operations_per_second | 2,056,160.000 | 1,996,270.000 | 2,135,160.000 | 5 |
| gateway-components | local / 4 workers | operations_per_second | 7,108,400.000 | 6,575,860.000 | 8,284,130.000 | 5 |
| gateway-components | shared / 8 workers | operations_per_second | 1,672,250.000 | 1,585,670.000 | 1,713,990.000 | 5 |
| gateway-components | local / 8 workers | operations_per_second | 7,912,750.000 | 7,130,100.000 | 9,359,830.000 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 118.692 | 115.726 | 121.239 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,232.000 | 12,028.000 | 12,400.000 | 5 |
| quic-transport | latency 64 B request | rtt_p50_us | 51.682 | 48.231 | 55.579 | 5 |
| quic-transport | latency 64 B request | rtt_p99_us | 114.381 | 109.419 | 120.756 | 5 |
| quic-transport | latency 64 B request | peak_rss_kib | 11,600.000 | 11,508.000 | 11,608.000 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
