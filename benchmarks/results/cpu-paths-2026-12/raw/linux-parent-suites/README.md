# Baseline: None

- Host: NAS Linux x86_64 parent ddb6d58 OpenSSL (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 3
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| runtime_hotpaths | ok | 1.6 |  |
| net_hotpaths | ok | 0.9 |  |
| components | ok | 0.5 |  |
| router | ok | 0.4 |  |
| gateway_components | ok | 9.9 |  |
| http_close | ok | 6.6 |  |
| protocol_multiplex | ok | 17.7 |  |
| websocket | ok | 17.7 |  |
| quic_transport | ok | 2.3 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| runtime-hotpaths | cancel sparse / 0 background | p50_ns | 799.000 | 793.000 | 838.000 | 3 |
| runtime-hotpaths | cancel sparse / 0 background | p99_ns | 849.000 | 812.000 | 922.000 | 3 |
| runtime-hotpaths | cancel sparse / 65536 background | p50_ns | 1,035.000 | 1,015.000 | 1,089.000 | 3 |
| runtime-hotpaths | cancel sparse / 65536 background | p99_ns | 1,120.000 | 1,051.000 | 1,268.000 | 3 |
| runtime-hotpaths | readiness / 1 socket | p50_ns | 767.000 | 766.000 | 768.000 | 3 |
| runtime-hotpaths | readiness / 1 socket | p99_ns | 897.000 | 889.000 | 1,066.000 | 3 |
| runtime-hotpaths | readiness / 256 sockets | p50_ns | 34,421.000 | 33,594.000 | 35,406.000 | 3 |
| runtime-hotpaths | readiness / 256 sockets | p99_ns | 67,996.000 | 45,083.000 | 68,524.000 | 3 |
| runtime-hotpaths | inbox / 65536 roots | p50_ns | 14,308.000 | 13,918.000 | 14,493.000 | 3 |
| runtime-hotpaths | inbox / 65536 roots | p99_ns | 17,589.000 | 15,745.000 | 18,982.000 | 3 |
| net-hotpaths | poll-dense | ns_per_operation | 140.562 | 131.789 | 142.648 | 3 |
| net-hotpaths | poll-sparse | ns_per_operation | 766.000 | 742.000 | 767.000 | 3 |
| net-hotpaths | udp | ns_per_operation | 62,548.900 | 61,822.800 | 63,029.500 | 3 |
| router | 16 routes | ns_per_operation | 293.285 | 292.778 | 300.251 | 3 |
| router | 1024 routes | ns_per_operation | 303.824 | 302.321 | 305.504 | 3 |
| gateway-components | fnv / 1 workers | operations_per_second | 178,561.000 | 175,710.000 | 179,264.000 | 3 |
| gateway-components | xxh / 1 workers | operations_per_second | 2,709,310.000 | 2,690,990.000 | 2,720,790.000 | 3 |
| gateway-components | shared / 1 workers | operations_per_second | 2,838,160.000 | 2,823,440.000 | 2,854,960.000 | 3 |
| gateway-components | local / 1 workers | operations_per_second | 3,173,800.000 | 3,171,770.000 | 3,180,530.000 | 3 |
| gateway-components | shared / 2 workers | operations_per_second | 2,461,640.000 | 2,414,020.000 | 2,536,920.000 | 3 |
| gateway-components | local / 2 workers | operations_per_second | 5,609,670.000 | 5,561,870.000 | 5,704,020.000 | 3 |
| gateway-components | shared / 4 workers | operations_per_second | 2,008,340.000 | 1,979,280.000 | 2,063,650.000 | 3 |
| gateway-components | local / 4 workers | operations_per_second | 7,906,460.000 | 6,954,420.000 | 7,915,980.000 | 3 |
| gateway-components | shared / 8 workers | operations_per_second | 1,601,460.000 | 1,598,020.000 | 1,601,640.000 | 3 |
| gateway-components | local / 8 workers | operations_per_second | 8,397,940.000 | 7,313,880.000 | 9,518,910.000 | 3 |
| http-close | tcp / length / peer close +0 ms | request_ms | 0.054 | 0.037 | 0.189 | 120 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.028 | 0.012 | 0.077 | 120 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.065 | 0.039 | 0.127 | 120 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.023 | 0.009 | 0.059 | 120 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.073 | 0.049 | 0.147 | 120 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.040 | 0.018 | 0.098 | 120 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.068 | 0.043 | 0.152 | 120 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.028 | 0.013 | 0.063 | 120 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.115 | 0.090 | 0.230 | 120 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.044 | 0.024 | 0.097 | 120 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.105 | 0.082 | 0.187 | 120 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.034 | 0.014 | 0.081 | 120 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.121 | 0.100 | 0.148 | 120 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.048 | 0.031 | 0.068 | 120 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.110 | 0.088 | 0.177 | 120 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.035 | 0.019 | 0.077 | 120 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.358 | 163.870 | 165.809 | 30 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.882 | 20.699 | 21.349 | 30 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.792 | 164.073 | 165.677 | 30 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.342 | 21.153 | 21.816 | 30 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 167.030 | 166.353 | 219.784 | 30 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.124 | 21.940 | 74.503 | 30 |
| websocket | 64 B | roundtrips_per_second | 80,601.434 | 76,026.980 | 80,970.842 | 3 |
| websocket | 64 B | p50_us | 11.986 | 11.850 | 12.710 | 3 |
| websocket | 64 B | p99_us | 22.171 | 20.234 | 23.970 | 3 |
| websocket | 16 KiB | roundtrips_per_second | 30,743.763 | 28,823.774 | 30,972.628 | 3 |
| websocket | 16 KiB | p50_us | 30.675 | 30.367 | 32.439 | 3 |
| websocket | 16 KiB | p99_us | 50.647 | 49.205 | 58.420 | 3 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,055.071 | 6,774.398 | 7,118.106 | 3 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 136.995 | 134.975 | 139.877 | 3 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 191.066 | 187.663 | 215.936 | 3 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 62.638 | 61.251 | 63.776 | 3 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,364.000 | 12,356.000 | 12,388.000 | 3 |
| quic-transport | latency 64 B request | rtt_p50_us | 45.980 | 44.928 | 49.517 | 3 |
| quic-transport | latency 64 B request | rtt_p99_us | 70.135 | 63.906 | 83.175 | 3 |
| quic-transport | latency 64 B request | peak_rss_kib | 11,948.000 | 11,908.000 | 11,984.000 | 3 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
