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
| scaling | ok | 7.6 |  |
| websocket | ok | 28.7 |  |
| http_close | ok | 11.5 |  |
| protocol_multiplex | ok | 29.5 |  |
| gateway_components | ok | 16.4 |  |
| quic_transport | ok | 1.9 |  |
| http_gateway | ok | 457.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| runtime-hotpaths | cancel sparse / 0 background | p50_ns | 791.000 | 783.000 | 805.000 | 5 |
| runtime-hotpaths | cancel sparse / 0 background | p99_ns | 916.000 | 815.000 | 1,318.000 | 5 |
| runtime-hotpaths | cancel sparse / 65536 background | p50_ns | 1,021.000 | 1,010.000 | 1,039.000 | 5 |
| runtime-hotpaths | cancel sparse / 65536 background | p99_ns | 1,101.000 | 1,024.000 | 1,214.000 | 5 |
| runtime-hotpaths | readiness / 1 socket | p50_ns | 764.000 | 761.000 | 772.000 | 5 |
| runtime-hotpaths | readiness / 1 socket | p99_ns | 893.000 | 877.000 | 899.000 | 5 |
| runtime-hotpaths | readiness / 256 sockets | p50_ns | 33,594.000 | 33,388.000 | 35,559.000 | 5 |
| runtime-hotpaths | readiness / 256 sockets | p99_ns | 45,846.000 | 42,563.000 | 51,952.000 | 5 |
| runtime-hotpaths | inbox / 65536 roots | p50_ns | 14,226.000 | 13,828.000 | 14,342.000 | 5 |
| runtime-hotpaths | inbox / 65536 roots | p99_ns | 15,894.000 | 15,038.000 | 29,618.000 | 5 |
| net-hotpaths | poll-dense | ns_per_operation | 139.883 | 132.633 | 140.492 | 5 |
| net-hotpaths | poll-sparse | ns_per_operation | 771.000 | 766.000 | 805.000 | 5 |
| net-hotpaths | udp | ns_per_operation | 61,668.300 | 60,978.300 | 64,561.100 | 5 |
| router | 16 routes | ns_per_operation | 335.713 | 334.164 | 338.545 | 5 |
| router | 1024 routes | ns_per_operation | 378.365 | 374.942 | 381.705 | 5 |
| inbox-allocations | 10000 rounds | reactor_allocations | 625.000 | 625.000 | 625.000 | 1 |
| websocket | 64 B | roundtrips_per_second | 78,104.412 | 76,484.534 | 83,329.475 | 5 |
| websocket | 64 B | p50_us | 12.372 | 11.539 | 12.597 | 5 |
| websocket | 64 B | p99_us | 22.400 | 20.237 | 25.426 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 31,205.800 | 30,114.123 | 31,489.912 | 5 |
| websocket | 16 KiB | p50_us | 30.242 | 29.966 | 31.330 | 5 |
| websocket | 16 KiB | p99_us | 49.139 | 48.288 | 57.658 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,201.712 | 7,022.267 | 7,264.187 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 133.369 | 131.723 | 135.901 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 194.856 | 187.896 | 197.479 | 5 |
| http-close | tcp / length / peer close +0 ms | request_ms | 0.052 | 0.033 | 0.123 | 200 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.025 | 0.011 | 0.079 | 200 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.056 | 0.035 | 0.142 | 200 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.022 | 0.008 | 0.075 | 200 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.068 | 0.045 | 0.164 | 200 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.037 | 0.016 | 0.082 | 200 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.058 | 0.036 | 0.132 | 200 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.022 | 0.010 | 0.106 | 200 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.354 | 0.299 | 0.507 | 200 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.107 | 0.071 | 0.178 | 200 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.334 | 0.306 | 0.474 | 200 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.097 | 0.072 | 0.161 | 200 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.347 | 0.304 | 0.526 | 200 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.107 | 0.075 | 0.185 | 200 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.334 | 0.305 | 0.464 | 200 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.099 | 0.075 | 0.164 | 200 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.916 | 163.017 | 164.763 | 50 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.872 | 20.659 | 21.249 | 50 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 165.443 | 164.830 | 165.972 | 50 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.667 | 21.432 | 22.473 | 50 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 176.027 | 172.010 | 177.163 | 50 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.465 | 22.144 | 22.865 | 50 |
| gateway-components | fnv / 1 workers | operations_per_second | 178,195.000 | 175,046.000 | 179,639.000 | 5 |
| gateway-components | xxh / 1 workers | operations_per_second | 2,675,780.000 | 2,626,130.000 | 2,698,590.000 | 5 |
| gateway-components | shared / 1 workers | operations_per_second | 2,827,920.000 | 2,759,200.000 | 2,851,320.000 | 5 |
| gateway-components | local / 1 workers | operations_per_second | 3,063,880.000 | 2,994,070.000 | 3,092,980.000 | 5 |
| gateway-components | shared / 2 workers | operations_per_second | 2,682,500.000 | 2,540,790.000 | 2,712,380.000 | 5 |
| gateway-components | local / 2 workers | operations_per_second | 5,347,960.000 | 5,311,880.000 | 5,497,940.000 | 5 |
| gateway-components | shared / 4 workers | operations_per_second | 1,974,080.000 | 1,953,700.000 | 2,048,820.000 | 5 |
| gateway-components | local / 4 workers | operations_per_second | 6,861,740.000 | 6,443,750.000 | 7,778,320.000 | 5 |
| gateway-components | shared / 8 workers | operations_per_second | 1,636,730.000 | 1,608,160.000 | 1,675,750.000 | 5 |
| gateway-components | local / 8 workers | operations_per_second | 7,965,520.000 | 7,029,630.000 | 9,464,620.000 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 120.946 | 118.429 | 121.395 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,072.000 | 12,012.000 | 12,192.000 | 5 |
| quic-transport | latency 64 B request | rtt_p50_us | 50.637 | 48.400 | 54.467 | 5 |
| quic-transport | latency 64 B request | rtt_p99_us | 106.709 | 94.635 | 110.753 | 5 |
| quic-transport | latency 64 B request | peak_rss_kib | 11,604.000 | 11,508.000 | 11,824.000 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
