# Baseline: source revision unavailable

- Host: Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| runtime_hotpaths | ok | 2.5 |  |
| net_hotpaths | ok | 1.5 |  |
| components | ok | 0.7 |  |
| router | ok | 0.7 |  |
| inbox_allocations | ok | 0.2 |  |
| tcp_echo | ok | 6.8 |  |
| scaling | ok | 7.6 |  |
| websocket | ok | 29.7 |  |
| http_close | ok | 11.0 |  |
| protocol_multiplex | ok | 29.4 |  |
| gateway_components | ok | 16.7 |  |
| quic_transport | ok | 2.4 |  |
| http_gateway | ok | 443.8 |  |
| udp_throughput | ok | 4.9 |  |
| relay_throughput | ok | 3.1 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| runtime-hotpaths | cancel sparse / 0 background | p50_ns | 799.000 | 789.000 | 825.000 | 5 |
| runtime-hotpaths | cancel sparse / 0 background | p99_ns | 915.000 | 819.000 | 943.000 | 5 |
| runtime-hotpaths | cancel sparse / 65536 background | p50_ns | 1,015.000 | 995.000 | 1,078.000 | 5 |
| runtime-hotpaths | cancel sparse / 65536 background | p99_ns | 1,094.000 | 1,027.000 | 1,197.000 | 5 |
| runtime-hotpaths | readiness / 1 socket | p50_ns | 752.000 | 744.000 | 759.000 | 5 |
| runtime-hotpaths | readiness / 1 socket | p99_ns | 879.000 | 862.000 | 895.000 | 5 |
| runtime-hotpaths | readiness / 256 sockets | p50_ns | 33,557.000 | 33,377.000 | 34,101.000 | 5 |
| runtime-hotpaths | readiness / 256 sockets | p99_ns | 51,045.000 | 41,057.000 | 57,662.000 | 5 |
| runtime-hotpaths | inbox / 65536 roots | p50_ns | 11,300.000 | 11,203.000 | 11,421.000 | 5 |
| runtime-hotpaths | inbox / 65536 roots | p99_ns | 27,740.000 | 11,701.000 | 33,629.000 | 5 |
| net-hotpaths | poll-dense | ns_per_operation | 132.648 | 131.164 | 135.023 | 5 |
| net-hotpaths | poll-sparse | ns_per_operation | 762.000 | 756.000 | 773.000 | 5 |
| net-hotpaths | udp | ns_per_operation | 62,296.400 | 60,845.600 | 62,896.900 | 5 |
| router | 16 routes | ns_per_operation | 332.302 | 330.226 | 343.404 | 5 |
| router | 1024 routes | ns_per_operation | 349.510 | 349.162 | 350.445 | 5 |
| inbox-allocations | 10000 rounds | reactor_allocations | 625.000 | 625.000 | 625.000 | 1 |
| websocket | 64 B | roundtrips_per_second | 80,178.989 | 60,976.899 | 83,349.944 | 5 |
| websocket | 64 B | p50_us | 11.887 | 11.602 | 15.861 | 5 |
| websocket | 64 B | p99_us | 23.712 | 18.531 | 28.143 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 28,125.085 | 27,211.476 | 28,584.944 | 5 |
| websocket | 16 KiB | p50_us | 33.315 | 32.694 | 34.610 | 5 |
| websocket | 16 KiB | p99_us | 52.714 | 50.161 | 53.261 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,083.254 | 6,862.635 | 7,100.700 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 136.049 | 135.722 | 140.874 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 184.785 | 182.606 | 186.861 | 5 |
| http-close | tcp / length / peer close +0 ms | request_ms | 0.056 | 0.036 | 0.204 | 200 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.012 | 0.065 | 200 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.063 | 0.038 | 0.157 | 200 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.009 | 0.071 | 200 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.075 | 0.053 | 0.252 | 200 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.041 | 0.018 | 0.116 | 200 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.068 | 0.044 | 0.188 | 200 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.027 | 0.013 | 0.083 | 200 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.115 | 0.091 | 0.269 | 200 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.045 | 0.025 | 0.102 | 200 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.106 | 0.081 | 0.182 | 200 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.030 | 0.014 | 0.092 | 200 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.119 | 0.097 | 0.231 | 200 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.050 | 0.030 | 0.105 | 200 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.112 | 0.088 | 0.178 | 200 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.041 | 0.019 | 0.070 | 200 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.306 | 163.887 | 164.854 | 50 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.902 | 20.716 | 21.424 | 50 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.840 | 163.934 | 165.363 | 50 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.335 | 21.171 | 22.055 | 50 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.905 | 165.571 | 219.328 | 50 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 21.546 | 21.102 | 72.752 | 50 |
| gateway-components | fnv / 1 workers | operations_per_second | 179,387.000 | 179,132.000 | 179,759.000 | 5 |
| gateway-components | xxh / 1 workers | operations_per_second | 2,713,570.000 | 2,686,310.000 | 2,716,610.000 | 5 |
| gateway-components | shared / 1 workers | operations_per_second | 2,720,300.000 | 2,596,820.000 | 2,751,270.000 | 5 |
| gateway-components | local / 1 workers | operations_per_second | 2,923,630.000 | 2,727,980.000 | 2,924,180.000 | 5 |
| gateway-components | shared / 2 workers | operations_per_second | 2,279,300.000 | 2,039,660.000 | 2,637,740.000 | 5 |
| gateway-components | local / 2 workers | operations_per_second | 5,591,840.000 | 5,450,850.000 | 5,675,340.000 | 5 |
| gateway-components | shared / 4 workers | operations_per_second | 2,032,170.000 | 2,009,410.000 | 2,064,830.000 | 5 |
| gateway-components | local / 4 workers | operations_per_second | 6,831,690.000 | 5,272,970.000 | 7,327,130.000 | 5 |
| gateway-components | shared / 8 workers | operations_per_second | 1,629,970.000 | 1,609,330.000 | 1,657,020.000 | 5 |
| gateway-components | local / 8 workers | operations_per_second | 7,353,330.000 | 5,858,010.000 | 7,549,780.000 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 141.618 | 114.842 | 145.401 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,676.000 | 13,412.000 | 13,776.000 | 5 |
| quic-transport | latency 64 B request | rtt_p50_us | 46.447 | 45.393 | 48.485 | 5 |
| quic-transport | latency 64 B request | rtt_p99_us | 84.805 | 79.204 | 86.911 | 5 |
| quic-transport | latency 64 B request | peak_rss_kib | 13,124.000 | 13,072.000 | 13,424.000 | 5 |
| udp-throughput | udp-single | mib_per_s | 283.571 | 273.710 | 287.384 | 5 |
| udp-throughput | udp-mmsg | mib_per_s | 418.922 | 405.612 | 422.718 | 5 |
| udp-throughput | udp-offload | mib_per_s | 1,527.330 | 1,402.660 | 1,554.510 | 5 |
| relay-throughput | relay-copy | mib_per_s | 753.775 | 711.654 | 765.962 | 5 |
| relay-throughput | relay-splice | mib_per_s | 965.348 | 906.296 | 973.305 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
