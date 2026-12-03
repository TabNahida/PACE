# Linux I/O paired trials

| Variant | Suite | Workload | Metric | Median | Min | Max | Trials |
|:--|:--|:--|:--|--:|--:|--:|--:|
| baseline-epoll | net-hotpaths | poll-dense | ns_per_operation | 139.867 | 137.977 | 147.531 | 5 |
| baseline-epoll | net-hotpaths | poll-sparse | ns_per_operation | 763.000 | 761.000 | 769.000 | 5 |
| baseline-epoll | net-hotpaths | udp | ns_per_operation | 60,529.100 | 59,813.200 | 66,774.600 | 5 |
| baseline-epoll | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 121.521 | 118.932 | 125.928 | 5 |
| baseline-epoll | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,020.000 | 11,952.000 | 12,076.000 | 5 |
| baseline-epoll | quic-transport | latency 64 B request | peak_rss_kib | 11,572.000 | 11,496.000 | 11,604.000 | 5 |
| baseline-epoll | quic-transport | latency 64 B request | rtt_p50_us | 53.287 | 47.954 | 56.587 | 5 |
| baseline-epoll | quic-transport | latency 64 B request | rtt_p99_us | 106.436 | 102.459 | 109.160 | 5 |
| baseline-uring | net-hotpaths | poll-dense | ns_per_operation | 366.836 | 361.625 | 372.141 | 5 |
| baseline-uring | net-hotpaths | poll-sparse | ns_per_operation | 979.000 | 974.000 | 1,041.000 | 5 |
| baseline-uring | net-hotpaths | udp | ns_per_operation | 58,088.800 | 57,413.900 | 63,744.500 | 5 |
| baseline-uring | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 125.578 | 120.204 | 129.352 | 5 |
| baseline-uring | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,012.000 | 11,992.000 | 12,364.000 | 5 |
| baseline-uring | quic-transport | latency 64 B request | peak_rss_kib | 11,596.000 | 11,504.000 | 11,632.000 | 5 |
| baseline-uring | quic-transport | latency 64 B request | rtt_p50_us | 57.012 | 54.124 | 58.997 | 5 |
| baseline-uring | quic-transport | latency 64 B request | rtt_p99_us | 94.780 | 90.800 | 98.839 | 5 |
| candidate-epoll | net-hotpaths | poll-dense | ns_per_operation | 139.406 | 135.688 | 146.234 | 5 |
| candidate-epoll | net-hotpaths | poll-sparse | ns_per_operation | 755.000 | 754.000 | 784.000 | 5 |
| candidate-epoll | net-hotpaths | udp | ns_per_operation | 66,828.200 | 63,666.700 | 70,247.100 | 5 |
| candidate-epoll | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 66.750 | 63.780 | 69.166 | 5 |
| candidate-epoll | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,224.000 | 13,136.000 | 13,356.000 | 5 |
| candidate-epoll | quic-transport | latency 64 B request | peak_rss_kib | 12,980.000 | 12,864.000 | 13,088.000 | 5 |
| candidate-epoll | quic-transport | latency 64 B request | rtt_p50_us | 52.720 | 49.781 | 58.605 | 5 |
| candidate-epoll | quic-transport | latency 64 B request | rtt_p99_us | 85.566 | 81.253 | 92.558 | 5 |
| candidate-epoll | relay-throughput | relay-copy | mib_per_s | 755.209 | 723.769 | 824.615 | 5 |
| candidate-epoll | relay-throughput | relay-splice | mib_per_s | 1,012.820 | 973.763 | 1,023.050 | 5 |
| candidate-epoll | udp-throughput | udp-mmsg | mib_per_s | 420.075 | 410.086 | 422.354 | 5 |
| candidate-epoll | udp-throughput | udp-offload | mib_per_s | 1,500.140 | 1,395.370 | 1,572.860 | 5 |
| candidate-epoll | udp-throughput | udp-single | mib_per_s | 268.857 | 261.289 | 276.012 | 5 |
| candidate-mmsg | net-hotpaths | poll-dense | ns_per_operation | 138.055 | 133.156 | 148.562 | 5 |
| candidate-mmsg | net-hotpaths | poll-sparse | ns_per_operation | 759.000 | 748.000 | 770.000 | 5 |
| candidate-mmsg | net-hotpaths | udp | ns_per_operation | 68,716.600 | 64,463.300 | 70,054.700 | 5 |
| candidate-mmsg | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 62.427 | 57.165 | 67.703 | 5 |
| candidate-mmsg | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,256.000 | 13,216.000 | 13,292.000 | 5 |
| candidate-mmsg | quic-transport | latency 64 B request | peak_rss_kib | 12,872.000 | 12,828.000 | 13,128.000 | 5 |
| candidate-mmsg | quic-transport | latency 64 B request | rtt_p50_us | 53.974 | 52.711 | 56.979 | 5 |
| candidate-mmsg | quic-transport | latency 64 B request | rtt_p99_us | 82.194 | 75.995 | 104.792 | 5 |
| candidate-mmsg | relay-throughput | relay-copy | mib_per_s | 758.223 | 746.014 | 774.288 | 5 |
| candidate-mmsg | relay-throughput | relay-splice | mib_per_s | 1,010.590 | 987.625 | 1,017.360 | 5 |
| candidate-mmsg | udp-throughput | udp-mmsg | mib_per_s | 416.327 | 407.989 | 421.677 | 5 |
| candidate-mmsg | udp-throughput | udp-offload | mib_per_s | 1,467.490 | 1,406.910 | 1,552.210 | 5 |
| candidate-mmsg | udp-throughput | udp-single | mib_per_s | 268.748 | 259.967 | 278.455 | 5 |
| candidate-msg-zc | net-hotpaths | poll-dense | ns_per_operation | 364.438 | 358.266 | 369.562 | 5 |
| candidate-msg-zc | net-hotpaths | poll-sparse | ns_per_operation | 988.000 | 980.000 | 1,041.000 | 5 |
| candidate-msg-zc | net-hotpaths | udp | ns_per_operation | 78,905.400 | 70,925.400 | 82,600.300 | 5 |
| candidate-msg-zc | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 61.654 | 48.343 | 63.004 | 5 |
| candidate-msg-zc | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,420.000 | 13,284.000 | 13,648.000 | 5 |
| candidate-msg-zc | quic-transport | latency 64 B request | peak_rss_kib | 12,964.000 | 12,900.000 | 13,192.000 | 5 |
| candidate-msg-zc | quic-transport | latency 64 B request | rtt_p50_us | 55.776 | 53.062 | 58.620 | 5 |
| candidate-msg-zc | quic-transport | latency 64 B request | rtt_p99_us | 85.581 | 74.401 | 94.928 | 5 |
| candidate-msg-zc | relay-throughput | relay-copy | mib_per_s | 511.946 | 504.146 | 531.728 | 5 |
| candidate-msg-zc | relay-throughput | relay-splice | mib_per_s | 853.904 | 823.230 | 865.675 | 5 |
| candidate-msg-zc | udp-throughput | udp-mmsg | mib_per_s | 413.171 | 402.939 | 424.207 | 5 |
| candidate-msg-zc | udp-throughput | udp-offload | mib_per_s | 967.148 | 859.703 | 1,003.780 | 5 |
| candidate-msg-zc | udp-throughput | udp-single | mib_per_s | 168.204 | 161.489 | 175.418 | 5 |
| candidate-multishot | net-hotpaths | poll-dense | ns_per_operation | 366.297 | 359.125 | 375.039 | 5 |
| candidate-multishot | net-hotpaths | poll-sparse | ns_per_operation | 984.000 | 946.000 | 1,031.000 | 5 |
| candidate-multishot | net-hotpaths | udp | ns_per_operation | 76,269.000 | 74,098.400 | 87,140.900 | 5 |
| candidate-multishot | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 55.944 | 44.822 | 56.829 | 5 |
| candidate-multishot | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,324.000 | 12,264.000 | 12,536.000 | 5 |
| candidate-multishot | quic-transport | latency 64 B request | peak_rss_kib | 12,028.000 | 11,964.000 | 12,332.000 | 5 |
| candidate-multishot | quic-transport | latency 64 B request | rtt_p50_us | 62.442 | 57.821 | 65.682 | 5 |
| candidate-multishot | quic-transport | latency 64 B request | rtt_p99_us | 89.667 | 76.977 | 94.835 | 5 |
| candidate-multishot | relay-throughput | relay-copy | mib_per_s | 544.981 | 512.370 | 563.683 | 5 |
| candidate-multishot | relay-throughput | relay-splice | mib_per_s | 998.323 | 971.574 | 1,015.830 | 5 |
| candidate-multishot | udp-throughput | udp-mmsg | mib_per_s | 421.778 | 395.426 | 428.264 | 5 |
| candidate-multishot | udp-throughput | udp-offload | mib_per_s | 969.015 | 849.750 | 1,044.660 | 5 |
| candidate-multishot | udp-throughput | udp-single | mib_per_s | 169.907 | 166.298 | 172.892 | 5 |
| candidate-send-zc | net-hotpaths | poll-dense | ns_per_operation | 369.281 | 360.000 | 371.430 | 5 |
| candidate-send-zc | net-hotpaths | poll-sparse | ns_per_operation | 999.000 | 977.000 | 1,024.000 | 5 |
| candidate-send-zc | net-hotpaths | udp | ns_per_operation | 80,012.800 | 73,721.900 | 82,332.500 | 5 |
| candidate-send-zc | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 61.008 | 56.680 | 62.571 | 5 |
| candidate-send-zc | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,392.000 | 13,248.000 | 13,580.000 | 5 |
| candidate-send-zc | quic-transport | latency 64 B request | peak_rss_kib | 13,028.000 | 12,868.000 | 13,108.000 | 5 |
| candidate-send-zc | quic-transport | latency 64 B request | rtt_p50_us | 58.403 | 51.718 | 62.063 | 5 |
| candidate-send-zc | quic-transport | latency 64 B request | rtt_p99_us | 88.744 | 77.648 | 114.359 | 5 |
| candidate-send-zc | relay-throughput | relay-copy | mib_per_s | 531.608 | 513.007 | 534.041 | 5 |
| candidate-send-zc | relay-throughput | relay-splice | mib_per_s | 864.660 | 827.446 | 870.704 | 5 |
| candidate-send-zc | udp-throughput | udp-mmsg | mib_per_s | 417.565 | 412.804 | 421.954 | 5 |
| candidate-send-zc | udp-throughput | udp-offload | mib_per_s | 943.344 | 863.724 | 1,021.780 | 5 |
| candidate-send-zc | udp-throughput | udp-single | mib_per_s | 171.388 | 159.766 | 179.060 | 5 |
| candidate-single | net-hotpaths | poll-dense | ns_per_operation | 139.414 | 135.938 | 143.531 | 5 |
| candidate-single | net-hotpaths | poll-sparse | ns_per_operation | 759.000 | 747.000 | 764.000 | 5 |
| candidate-single | net-hotpaths | udp | ns_per_operation | 65,546.300 | 63,109.000 | 68,329.100 | 5 |
| candidate-single | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 62.610 | 57.637 | 63.395 | 5 |
| candidate-single | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,268.000 | 12,220.000 | 12,648.000 | 5 |
| candidate-single | quic-transport | latency 64 B request | peak_rss_kib | 12,040.000 | 11,976.000 | 12,092.000 | 5 |
| candidate-single | quic-transport | latency 64 B request | rtt_p50_us | 51.312 | 47.311 | 52.095 | 5 |
| candidate-single | quic-transport | latency 64 B request | rtt_p99_us | 80.346 | 65.152 | 83.048 | 5 |
| candidate-single | relay-throughput | relay-copy | mib_per_s | 776.762 | 733.815 | 785.813 | 5 |
| candidate-single | relay-throughput | relay-splice | mib_per_s | 1,013.190 | 972.032 | 1,018.090 | 5 |
| candidate-single | udp-throughput | udp-mmsg | mib_per_s | 414.359 | 408.116 | 421.480 | 5 |
| candidate-single | udp-throughput | udp-offload | mib_per_s | 1,516.950 | 1,496.140 | 1,554.940 | 5 |
| candidate-single | udp-throughput | udp-single | mib_per_s | 272.056 | 268.617 | 277.918 | 5 |
| candidate-uring | net-hotpaths | poll-dense | ns_per_operation | 363.633 | 359.281 | 374.289 | 5 |
| candidate-uring | net-hotpaths | poll-sparse | ns_per_operation | 986.000 | 959.000 | 994.000 | 5 |
| candidate-uring | net-hotpaths | udp | ns_per_operation | 74,837.300 | 71,582.800 | 79,324.800 | 5 |
| candidate-uring | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 57.894 | 46.179 | 61.666 | 5 |
| candidate-uring | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,368.000 | 13,328.000 | 13,456.000 | 5 |
| candidate-uring | quic-transport | latency 64 B request | peak_rss_kib | 12,992.000 | 12,852.000 | 13,308.000 | 5 |
| candidate-uring | quic-transport | latency 64 B request | rtt_p50_us | 59.637 | 55.365 | 63.032 | 5 |
| candidate-uring | quic-transport | latency 64 B request | rtt_p99_us | 95.071 | 80.729 | 104.772 | 5 |
| candidate-uring | relay-throughput | relay-copy | mib_per_s | 547.652 | 496.358 | 562.128 | 5 |
| candidate-uring | relay-throughput | relay-splice | mib_per_s | 1,010.040 | 994.566 | 1,045.500 | 5 |
| candidate-uring | udp-throughput | udp-mmsg | mib_per_s | 415.053 | 407.629 | 422.238 | 5 |
| candidate-uring | udp-throughput | udp-offload | mib_per_s | 964.994 | 905.921 | 975.000 | 5 |
| candidate-uring | udp-throughput | udp-single | mib_per_s | 173.292 | 170.877 | 176.762 | 5 |
| parent-epoll | net-hotpaths | poll-dense | ns_per_operation | 136.375 | 135.359 | 142.969 | 5 |
| parent-epoll | net-hotpaths | poll-sparse | ns_per_operation | 762.000 | 747.000 | 765.000 | 5 |
| parent-epoll | net-hotpaths | udp | ns_per_operation | 65,053.300 | 61,712.700 | 68,913.900 | 5 |
| parent-epoll | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 64.995 | 61.047 | 67.868 | 5 |
| parent-epoll | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,384.000 | 12,172.000 | 12,500.000 | 5 |
| parent-epoll | quic-transport | latency 64 B request | peak_rss_kib | 11,972.000 | 11,904.000 | 12,064.000 | 5 |
| parent-epoll | quic-transport | latency 64 B request | rtt_p50_us | 48.241 | 48.008 | 52.790 | 5 |
| parent-epoll | quic-transport | latency 64 B request | rtt_p99_us | 78.782 | 69.906 | 85.127 | 5 |
| parent-epoll | relay-throughput | relay-copy | mib_per_s | 770.099 | 742.181 | 786.143 | 5 |
| parent-epoll | relay-throughput | relay-splice | mib_per_s | 1,008.880 | 995.226 | 1,009.380 | 5 |
| parent-epoll | udp-throughput | udp-mmsg | mib_per_s | 417.176 | 396.100 | 423.737 | 5 |
| parent-epoll | udp-throughput | udp-offload | mib_per_s | 1,536.810 | 1,407.690 | 1,615.830 | 5 |
| parent-epoll | udp-throughput | udp-single | mib_per_s | 279.974 | 269.013 | 282.277 | 5 |
| parent-uring | net-hotpaths | poll-dense | ns_per_operation | 364.539 | 360.188 | 375.242 | 5 |
| parent-uring | net-hotpaths | poll-sparse | ns_per_operation | 984.000 | 964.000 | 1,011.000 | 5 |
| parent-uring | net-hotpaths | udp | ns_per_operation | 60,925.000 | 58,951.900 | 63,936.000 | 5 |
| parent-uring | quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 63.170 | 61.032 | 64.052 | 5 |
| parent-uring | quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,428.000 | 12,220.000 | 12,532.000 | 5 |
| parent-uring | quic-transport | latency 64 B request | peak_rss_kib | 11,984.000 | 11,840.000 | 12,060.000 | 5 |
| parent-uring | quic-transport | latency 64 B request | rtt_p50_us | 50.514 | 47.371 | 52.356 | 5 |
| parent-uring | quic-transport | latency 64 B request | rtt_p99_us | 83.403 | 64.573 | 89.943 | 5 |
| parent-uring | relay-throughput | relay-copy | mib_per_s | 751.942 | 735.295 | 783.900 | 5 |
| parent-uring | relay-throughput | relay-splice | mib_per_s | 998.843 | 968.377 | 1,006.560 | 5 |
| parent-uring | udp-throughput | udp-mmsg | mib_per_s | 416.066 | 411.607 | 422.608 | 5 |
| parent-uring | udp-throughput | udp-offload | mib_per_s | 1,547.460 | 1,525.110 | 1,568.750 | 5 |
| parent-uring | udp-throughput | udp-single | mib_per_s | 280.007 | 275.546 | 281.216 | 5 |
