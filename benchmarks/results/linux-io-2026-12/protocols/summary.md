# Linux I/O paired trials

| Variant | Suite | Workload | Metric | Median | Min | Max | Trials |
|:--|:--|:--|:--|--:|--:|--:|--:|
| candidate-epoll | http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.043 | 0.040 | 0.046 | 5 |
| candidate-epoll | http-close | tcp / chunked / peer close +0 ms | request_ms | 0.077 | 0.073 | 0.086 | 5 |
| candidate-epoll | http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.031 | 0.030 | 0.034 | 5 |
| candidate-epoll | http-close | tcp / chunked / peer close +10 ms | request_ms | 0.070 | 0.069 | 0.078 | 5 |
| candidate-epoll | http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.026 | 0.027 | 5 |
| candidate-epoll | http-close | tcp / length / peer close +0 ms | request_ms | 0.051 | 0.051 | 0.052 | 5 |
| candidate-epoll | http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.019 | 0.022 | 5 |
| candidate-epoll | http-close | tcp / length / peer close +10 ms | request_ms | 0.053 | 0.047 | 0.056 | 5 |
| candidate-epoll | http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.051 | 0.050 | 0.054 | 5 |
| candidate-epoll | http-close | tls / chunked / peer close +0 ms | request_ms | 0.124 | 0.119 | 0.129 | 5 |
| candidate-epoll | http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.038 | 0.035 | 0.039 | 5 |
| candidate-epoll | http-close | tls / chunked / peer close +10 ms | request_ms | 0.113 | 0.112 | 0.117 | 5 |
| candidate-epoll | http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.048 | 0.044 | 0.049 | 5 |
| candidate-epoll | http-close | tls / length / peer close +0 ms | request_ms | 0.123 | 0.119 | 0.136 | 5 |
| candidate-epoll | http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.032 | 0.031 | 0.035 | 5 |
| candidate-epoll | http-close | tls / length / peer close +10 ms | request_ms | 0.105 | 0.104 | 0.111 | 5 |
| candidate-epoll | protocol-multiplex | h2 / 1 handlers | batch_ms | 164.295 | 163.973 | 164.361 | 5 |
| candidate-epoll | protocol-multiplex | h2 / 8 handlers | batch_ms | 20.915 | 20.848 | 20.939 | 5 |
| candidate-epoll | protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.623 | 164.552 | 164.830 | 5 |
| candidate-epoll | protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.347 | 21.301 | 21.391 | 5 |
| candidate-epoll | protocol-multiplex | h3 / 1 handlers | batch_ms | 167.061 | 166.567 | 167.383 | 5 |
| candidate-epoll | protocol-multiplex | h3 / 8 handlers | batch_ms | 22.364 | 22.192 | 22.370 | 5 |
| candidate-epoll | scaling | caller / 1 workers | p50_us | 61.064 | 53.635 | 65.540 | 5 |
| candidate-epoll | scaling | caller / 1 workers | p99_us | 138.672 | 113.695 | 146.226 | 5 |
| candidate-epoll | scaling | caller / 1 workers | requests_per_second | 97,703.799 | 87,274.830 | 108,087.734 | 5 |
| candidate-epoll | scaling | caller / 2 workers | p50_us | 39.162 | 37.868 | 40.096 | 5 |
| candidate-epoll | scaling | caller / 2 workers | p99_us | 51.296 | 47.505 | 104.660 | 5 |
| candidate-epoll | scaling | caller / 2 workers | requests_per_second | 199,310.242 | 120,275.619 | 206,682.460 | 5 |
| candidate-epoll | scaling | caller / 4 workers | p50_us | 42.659 | 42.365 | 44.082 | 5 |
| candidate-epoll | scaling | caller / 4 workers | p99_us | 57.661 | 55.147 | 63.277 | 5 |
| candidate-epoll | scaling | caller / 4 workers | requests_per_second | 172,998.017 | 162,706.459 | 174,882.583 | 5 |
| candidate-epoll | scaling | caller / 8 workers | p50_us | 43.789 | 42.739 | 44.236 | 5 |
| candidate-epoll | scaling | caller / 8 workers | p99_us | 60.360 | 57.134 | 64.319 | 5 |
| candidate-epoll | scaling | caller / 8 workers | requests_per_second | 160,263.679 | 159,992.556 | 163,060.447 | 5 |
| candidate-epoll | scaling | external / 1 workers | p50_us | 55.062 | 54.127 | 56.490 | 5 |
| candidate-epoll | scaling | external / 1 workers | p99_us | 118.617 | 115.118 | 121.239 | 5 |
| candidate-epoll | scaling | external / 1 workers | requests_per_second | 106,091.486 | 99,190.238 | 107,035.543 | 5 |
| candidate-epoll | scaling | external / 2 workers | p50_us | 38.443 | 38.231 | 39.835 | 5 |
| candidate-epoll | scaling | external / 2 workers | p99_us | 53.144 | 48.447 | 102.945 | 5 |
| candidate-epoll | scaling | external / 2 workers | requests_per_second | 198,902.362 | 123,018.894 | 203,934.202 | 5 |
| candidate-epoll | scaling | external / 4 workers | p50_us | 43.201 | 41.200 | 44.420 | 5 |
| candidate-epoll | scaling | external / 4 workers | p99_us | 57.287 | 55.187 | 63.178 | 5 |
| candidate-epoll | scaling | external / 4 workers | requests_per_second | 172,836.638 | 162,742.772 | 178,328.402 | 5 |
| candidate-epoll | scaling | external / 8 workers | p50_us | 43.042 | 42.335 | 44.907 | 5 |
| candidate-epoll | scaling | external / 8 workers | p99_us | 57.834 | 53.099 | 62.735 | 5 |
| candidate-epoll | scaling | external / 8 workers | requests_per_second | 163,641.834 | 156,127.257 | 179,793.840 | 5 |
| candidate-epoll | scaling | runtime / 1 workers | p50_us | 54.468 | 53.748 | 65.722 | 5 |
| candidate-epoll | scaling | runtime / 1 workers | p99_us | 118.354 | 115.958 | 142.718 | 5 |
| candidate-epoll | scaling | runtime / 1 workers | requests_per_second | 107,338.516 | 84,604.866 | 108,353.095 | 5 |
| candidate-epoll | scaling | runtime / 2 workers | p50_us | 38.973 | 37.790 | 40.942 | 5 |
| candidate-epoll | scaling | runtime / 2 workers | p99_us | 73.412 | 47.456 | 101.240 | 5 |
| candidate-epoll | scaling | runtime / 2 workers | requests_per_second | 158,445.024 | 134,108.413 | 204,796.679 | 5 |
| candidate-epoll | scaling | runtime / 4 workers | p50_us | 43.133 | 42.303 | 44.629 | 5 |
| candidate-epoll | scaling | runtime / 4 workers | p99_us | 57.146 | 54.174 | 61.234 | 5 |
| candidate-epoll | scaling | runtime / 4 workers | requests_per_second | 167,006.544 | 165,283.859 | 180,945.173 | 5 |
| candidate-epoll | scaling | runtime / 8 workers | p50_us | 43.062 | 42.619 | 47.556 | 5 |
| candidate-epoll | scaling | runtime / 8 workers | p99_us | 56.724 | 56.500 | 58.158 | 5 |
| candidate-epoll | scaling | runtime / 8 workers | requests_per_second | 163,284.850 | 158,558.464 | 167,415.952 | 5 |
| candidate-epoll | tcp-echo | asio | p50_us | 76.800 | 75.711 | 95.434 | 5 |
| candidate-epoll | tcp-echo | asio | p99_us | 92.318 | 87.527 | 121.453 | 5 |
| candidate-epoll | tcp-echo | asio | requests_per_second | 102,917.942 | 82,384.374 | 104,451.956 | 5 |
| candidate-epoll | tcp-echo | libuv | p50_us | 69.501 | 69.323 | 71.221 | 5 |
| candidate-epoll | tcp-echo | libuv | p99_us | 145.363 | 141.884 | 150.038 | 5 |
| candidate-epoll | tcp-echo | libuv | requests_per_second | 90,772.280 | 86,766.426 | 92,802.049 | 5 |
| candidate-epoll | tcp-echo | pace | p50_us | 55.007 | 54.383 | 55.780 | 5 |
| candidate-epoll | tcp-echo | pace | p99_us | 119.009 | 115.699 | 121.664 | 5 |
| candidate-epoll | tcp-echo | pace | requests_per_second | 103,896.243 | 101,787.614 | 104,469.453 | 5 |
| candidate-epoll | websocket | 16 KiB | p50_us | 31.920 | 31.154 | 33.600 | 5 |
| candidate-epoll | websocket | 16 KiB | p99_us | 50.983 | 48.887 | 51.589 | 5 |
| candidate-epoll | websocket | 16 KiB | roundtrips_per_second | 29,570.070 | 28,251.437 | 30,392.077 | 5 |
| candidate-epoll | websocket | 16 KiB / 1 KiB fragments | p50_us | 135.502 | 134.050 | 139.562 | 5 |
| candidate-epoll | websocket | 16 KiB / 1 KiB fragments | p99_us | 188.427 | 180.281 | 194.571 | 5 |
| candidate-epoll | websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,114.215 | 6,891.317 | 7,169.782 | 5 |
| candidate-epoll | websocket | 64 B | p50_us | 12.384 | 12.164 | 13.399 | 5 |
| candidate-epoll | websocket | 64 B | p99_us | 22.283 | 18.483 | 27.765 | 5 |
| candidate-epoll | websocket | 64 B | roundtrips_per_second | 77,769.591 | 72,384.435 | 79,999.220 | 5 |
| candidate-uring | http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.041 | 0.039 | 0.041 | 5 |
| candidate-uring | http-close | tcp / chunked / peer close +0 ms | request_ms | 0.085 | 0.081 | 0.088 | 5 |
| candidate-uring | http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.026 | 0.024 | 0.028 | 5 |
| candidate-uring | http-close | tcp / chunked / peer close +10 ms | request_ms | 0.071 | 0.070 | 0.075 | 5 |
| candidate-uring | http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.026 | 0.025 | 0.026 | 5 |
| candidate-uring | http-close | tcp / length / peer close +0 ms | request_ms | 0.056 | 0.055 | 0.057 | 5 |
| candidate-uring | http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.015 | 0.013 | 0.017 | 5 |
| candidate-uring | http-close | tcp / length / peer close +10 ms | request_ms | 0.057 | 0.053 | 0.066 | 5 |
| candidate-uring | http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.057 | 0.050 | 0.060 | 5 |
| candidate-uring | http-close | tls / chunked / peer close +0 ms | request_ms | 0.156 | 0.139 | 0.158 | 5 |
| candidate-uring | http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.044 | 0.041 | 0.056 | 5 |
| candidate-uring | http-close | tls / chunked / peer close +10 ms | request_ms | 0.141 | 0.135 | 0.147 | 5 |
| candidate-uring | http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.053 | 0.052 | 0.062 | 5 |
| candidate-uring | http-close | tls / length / peer close +0 ms | request_ms | 0.154 | 0.149 | 0.155 | 5 |
| candidate-uring | http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.036 | 0.033 | 0.042 | 5 |
| candidate-uring | http-close | tls / length / peer close +10 ms | request_ms | 0.133 | 0.128 | 0.139 | 5 |
| candidate-uring | protocol-multiplex | h2 / 1 handlers | batch_ms | 163.289 | 163.199 | 163.387 | 5 |
| candidate-uring | protocol-multiplex | h2 / 8 handlers | batch_ms | 20.773 | 20.707 | 20.834 | 5 |
| candidate-uring | protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.871 | 163.568 | 163.958 | 5 |
| candidate-uring | protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.141 | 21.086 | 21.318 | 5 |
| candidate-uring | protocol-multiplex | h3 / 1 handlers | batch_ms | 166.420 | 166.043 | 166.727 | 5 |
| candidate-uring | protocol-multiplex | h3 / 8 handlers | batch_ms | 22.153 | 22.079 | 22.217 | 5 |
| candidate-uring | scaling | caller / 1 workers | p50_us | 67.609 | 67.426 | 86.851 | 5 |
| candidate-uring | scaling | caller / 1 workers | p99_us | 88.216 | 82.461 | 125.724 | 5 |
| candidate-uring | scaling | caller / 1 workers | requests_per_second | 113,143.245 | 93,373.068 | 116,601.655 | 5 |
| candidate-uring | scaling | caller / 2 workers | p50_us | 42.391 | 41.458 | 43.008 | 5 |
| candidate-uring | scaling | caller / 2 workers | p99_us | 62.934 | 56.585 | 69.435 | 5 |
| candidate-uring | scaling | caller / 2 workers | requests_per_second | 169,110.781 | 146,713.959 | 184,031.336 | 5 |
| candidate-uring | scaling | caller / 4 workers | p50_us | 45.235 | 44.626 | 46.237 | 5 |
| candidate-uring | scaling | caller / 4 workers | p99_us | 58.648 | 54.881 | 60.938 | 5 |
| candidate-uring | scaling | caller / 4 workers | requests_per_second | 176,305.812 | 168,501.233 | 180,850.177 | 5 |
| candidate-uring | scaling | caller / 8 workers | p50_us | 45.049 | 44.686 | 48.645 | 5 |
| candidate-uring | scaling | caller / 8 workers | p99_us | 60.171 | 57.655 | 61.652 | 5 |
| candidate-uring | scaling | caller / 8 workers | requests_per_second | 157,203.924 | 152,584.235 | 160,737.964 | 5 |
| candidate-uring | scaling | external / 1 workers | p50_us | 66.949 | 66.634 | 68.739 | 5 |
| candidate-uring | scaling | external / 1 workers | p99_us | 80.834 | 79.108 | 86.078 | 5 |
| candidate-uring | scaling | external / 1 workers | requests_per_second | 117,796.579 | 114,287.958 | 117,959.707 | 5 |
| candidate-uring | scaling | external / 2 workers | p50_us | 41.652 | 41.293 | 42.808 | 5 |
| candidate-uring | scaling | external / 2 workers | p99_us | 56.617 | 52.690 | 59.655 | 5 |
| candidate-uring | scaling | external / 2 workers | requests_per_second | 183,487.821 | 177,589.391 | 189,108.966 | 5 |
| candidate-uring | scaling | external / 4 workers | p50_us | 42.806 | 35.648 | 45.299 | 5 |
| candidate-uring | scaling | external / 4 workers | p99_us | 57.096 | 55.476 | 59.012 | 5 |
| candidate-uring | scaling | external / 4 workers | requests_per_second | 177,735.277 | 173,548.943 | 187,234.907 | 5 |
| candidate-uring | scaling | external / 8 workers | p50_us | 45.506 | 44.651 | 46.260 | 5 |
| candidate-uring | scaling | external / 8 workers | p99_us | 62.030 | 55.236 | 68.455 | 5 |
| candidate-uring | scaling | external / 8 workers | requests_per_second | 153,305.162 | 146,691.250 | 173,532.351 | 5 |
| candidate-uring | scaling | runtime / 1 workers | p50_us | 68.610 | 67.243 | 87.562 | 5 |
| candidate-uring | scaling | runtime / 1 workers | p99_us | 82.887 | 79.316 | 112.493 | 5 |
| candidate-uring | scaling | runtime / 1 workers | requests_per_second | 114,544.743 | 89,623.880 | 117,073.420 | 5 |
| candidate-uring | scaling | runtime / 2 workers | p50_us | 41.425 | 41.043 | 41.630 | 5 |
| candidate-uring | scaling | runtime / 2 workers | p99_us | 54.182 | 51.903 | 64.740 | 5 |
| candidate-uring | scaling | runtime / 2 workers | requests_per_second | 186,325.901 | 182,201.799 | 189,698.146 | 5 |
| candidate-uring | scaling | runtime / 4 workers | p50_us | 45.539 | 38.421 | 47.213 | 5 |
| candidate-uring | scaling | runtime / 4 workers | p99_us | 61.343 | 58.602 | 64.824 | 5 |
| candidate-uring | scaling | runtime / 4 workers | requests_per_second | 160,545.687 | 150,100.572 | 182,133.782 | 5 |
| candidate-uring | scaling | runtime / 8 workers | p50_us | 45.697 | 44.949 | 46.099 | 5 |
| candidate-uring | scaling | runtime / 8 workers | p99_us | 59.614 | 58.607 | 60.735 | 5 |
| candidate-uring | scaling | runtime / 8 workers | requests_per_second | 156,828.715 | 153,104.167 | 168,661.367 | 5 |
| candidate-uring | tcp-echo | asio | p50_us | 76.899 | 74.974 | 98.979 | 5 |
| candidate-uring | tcp-echo | asio | p99_us | 104.889 | 90.194 | 124.416 | 5 |
| candidate-uring | tcp-echo | asio | requests_per_second | 100,233.464 | 79,598.752 | 104,297.960 | 5 |
| candidate-uring | tcp-echo | libuv | p50_us | 75.624 | 69.549 | 89.993 | 5 |
| candidate-uring | tcp-echo | libuv | p99_us | 169.994 | 145.900 | 190.699 | 5 |
| candidate-uring | tcp-echo | libuv | requests_per_second | 82,922.110 | 75,186.673 | 89,642.812 | 5 |
| candidate-uring | tcp-echo | pace | p50_us | 69.771 | 68.343 | 90.091 | 5 |
| candidate-uring | tcp-echo | pace | p99_us | 82.428 | 82.127 | 117.026 | 5 |
| candidate-uring | tcp-echo | pace | requests_per_second | 113,029.715 | 87,317.138 | 114,111.372 | 5 |
| candidate-uring | websocket | 16 KiB | p50_us | 35.085 | 33.679 | 37.379 | 5 |
| candidate-uring | websocket | 16 KiB | p99_us | 52.175 | 51.324 | 56.568 | 5 |
| candidate-uring | websocket | 16 KiB | roundtrips_per_second | 27,139.690 | 25,303.973 | 28,168.613 | 5 |
| candidate-uring | websocket | 16 KiB / 1 KiB fragments | p50_us | 214.272 | 204.946 | 226.842 | 5 |
| candidate-uring | websocket | 16 KiB / 1 KiB fragments | p99_us | 278.170 | 272.822 | 303.367 | 5 |
| candidate-uring | websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 4,516.545 | 4,247.323 | 4,713.600 | 5 |
| candidate-uring | websocket | 64 B | p50_us | 14.445 | 14.207 | 15.056 | 5 |
| candidate-uring | websocket | 64 B | p99_us | 24.598 | 23.656 | 29.385 | 5 |
| candidate-uring | websocket | 64 B | roundtrips_per_second | 67,082.014 | 64,429.963 | 68,074.386 | 5 |
| parent-epoll | http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.042 | 0.039 | 0.044 | 5 |
| parent-epoll | http-close | tcp / chunked / peer close +0 ms | request_ms | 0.075 | 0.071 | 0.077 | 5 |
| parent-epoll | http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.030 | 0.028 | 0.032 | 5 |
| parent-epoll | http-close | tcp / chunked / peer close +10 ms | request_ms | 0.067 | 0.063 | 0.073 | 5 |
| parent-epoll | http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.026 | 0.027 | 5 |
| parent-epoll | http-close | tcp / length / peer close +0 ms | request_ms | 0.051 | 0.050 | 0.052 | 5 |
| parent-epoll | http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.019 | 0.020 | 5 |
| parent-epoll | http-close | tcp / length / peer close +10 ms | request_ms | 0.055 | 0.050 | 0.063 | 5 |
| parent-epoll | http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.046 | 0.044 | 0.050 | 5 |
| parent-epoll | http-close | tls / chunked / peer close +0 ms | request_ms | 0.120 | 0.117 | 0.125 | 5 |
| parent-epoll | http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.034 | 0.032 | 0.041 | 5 |
| parent-epoll | http-close | tls / chunked / peer close +10 ms | request_ms | 0.111 | 0.109 | 0.112 | 5 |
| parent-epoll | http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.046 | 0.045 | 0.051 | 5 |
| parent-epoll | http-close | tls / length / peer close +0 ms | request_ms | 0.122 | 0.119 | 0.134 | 5 |
| parent-epoll | http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.028 | 0.025 | 0.036 | 5 |
| parent-epoll | http-close | tls / length / peer close +10 ms | request_ms | 0.105 | 0.104 | 0.108 | 5 |
| parent-epoll | protocol-multiplex | h2 / 1 handlers | batch_ms | 164.234 | 164.012 | 164.294 | 5 |
| parent-epoll | protocol-multiplex | h2 / 8 handlers | batch_ms | 20.866 | 20.856 | 20.886 | 5 |
| parent-epoll | protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.605 | 164.405 | 164.701 | 5 |
| parent-epoll | protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.287 | 21.232 | 21.341 | 5 |
| parent-epoll | protocol-multiplex | h3 / 1 handlers | batch_ms | 166.681 | 166.416 | 167.109 | 5 |
| parent-epoll | protocol-multiplex | h3 / 8 handlers | batch_ms | 22.144 | 22.069 | 22.211 | 5 |
| parent-epoll | scaling | caller / 1 workers | p50_us | 54.664 | 54.030 | 72.346 | 5 |
| parent-epoll | scaling | caller / 1 workers | p99_us | 118.210 | 116.190 | 156.714 | 5 |
| parent-epoll | scaling | caller / 1 workers | requests_per_second | 102,857.676 | 78,577.062 | 107,724.424 | 5 |
| parent-epoll | scaling | caller / 2 workers | p50_us | 38.346 | 37.639 | 39.628 | 5 |
| parent-epoll | scaling | caller / 2 workers | p99_us | 66.322 | 49.382 | 96.963 | 5 |
| parent-epoll | scaling | caller / 2 workers | requests_per_second | 189,875.643 | 128,690.460 | 205,569.016 | 5 |
| parent-epoll | scaling | caller / 4 workers | p50_us | 43.068 | 42.592 | 44.430 | 5 |
| parent-epoll | scaling | caller / 4 workers | p99_us | 59.283 | 53.614 | 61.035 | 5 |
| parent-epoll | scaling | caller / 4 workers | requests_per_second | 168,313.527 | 161,586.741 | 179,157.666 | 5 |
| parent-epoll | scaling | caller / 8 workers | p50_us | 43.686 | 42.631 | 47.514 | 5 |
| parent-epoll | scaling | caller / 8 workers | p99_us | 57.841 | 56.597 | 62.478 | 5 |
| parent-epoll | scaling | caller / 8 workers | requests_per_second | 161,116.674 | 159,067.010 | 166,141.766 | 5 |
| parent-epoll | scaling | external / 1 workers | p50_us | 53.319 | 52.918 | 66.728 | 5 |
| parent-epoll | scaling | external / 1 workers | p99_us | 115.005 | 113.936 | 145.084 | 5 |
| parent-epoll | scaling | external / 1 workers | requests_per_second | 106,870.764 | 83,242.523 | 110,464.827 | 5 |
| parent-epoll | scaling | external / 2 workers | p50_us | 38.047 | 37.932 | 40.511 | 5 |
| parent-epoll | scaling | external / 2 workers | p99_us | 51.515 | 48.487 | 74.623 | 5 |
| parent-epoll | scaling | external / 2 workers | requests_per_second | 196,814.554 | 159,918.542 | 205,933.892 | 5 |
| parent-epoll | scaling | external / 4 workers | p50_us | 42.710 | 42.117 | 43.776 | 5 |
| parent-epoll | scaling | external / 4 workers | p99_us | 54.119 | 52.401 | 63.714 | 5 |
| parent-epoll | scaling | external / 4 workers | requests_per_second | 178,761.588 | 172,478.080 | 185,197.900 | 5 |
| parent-epoll | scaling | external / 8 workers | p50_us | 42.954 | 42.366 | 44.746 | 5 |
| parent-epoll | scaling | external / 8 workers | p99_us | 57.452 | 57.120 | 59.761 | 5 |
| parent-epoll | scaling | external / 8 workers | requests_per_second | 162,547.536 | 159,143.806 | 170,360.666 | 5 |
| parent-epoll | scaling | runtime / 1 workers | p50_us | 54.146 | 52.811 | 55.245 | 5 |
| parent-epoll | scaling | runtime / 1 workers | p99_us | 115.052 | 114.527 | 128.215 | 5 |
| parent-epoll | scaling | runtime / 1 workers | requests_per_second | 106,146.603 | 104,237.401 | 107,966.835 | 5 |
| parent-epoll | scaling | runtime / 2 workers | p50_us | 38.349 | 36.839 | 42.671 | 5 |
| parent-epoll | scaling | runtime / 2 workers | p99_us | 50.299 | 47.289 | 94.047 | 5 |
| parent-epoll | scaling | runtime / 2 workers | requests_per_second | 204,402.905 | 125,891.357 | 212,844.625 | 5 |
| parent-epoll | scaling | runtime / 4 workers | p50_us | 43.521 | 42.027 | 44.597 | 5 |
| parent-epoll | scaling | runtime / 4 workers | p99_us | 59.907 | 53.961 | 64.472 | 5 |
| parent-epoll | scaling | runtime / 4 workers | requests_per_second | 170,658.584 | 164,834.259 | 182,505.933 | 5 |
| parent-epoll | scaling | runtime / 8 workers | p50_us | 44.629 | 42.505 | 48.745 | 5 |
| parent-epoll | scaling | runtime / 8 workers | p99_us | 60.759 | 55.161 | 64.021 | 5 |
| parent-epoll | scaling | runtime / 8 workers | requests_per_second | 156,253.796 | 152,296.803 | 174,253.131 | 5 |
| parent-epoll | tcp-echo | asio | p50_us | 77.962 | 76.740 | 98.475 | 5 |
| parent-epoll | tcp-echo | asio | p99_us | 94.335 | 88.603 | 117.873 | 5 |
| parent-epoll | tcp-echo | asio | requests_per_second | 101,265.154 | 82,734.330 | 103,065.673 | 5 |
| parent-epoll | tcp-echo | libuv | p50_us | 69.397 | 68.687 | 70.592 | 5 |
| parent-epoll | tcp-echo | libuv | p99_us | 145.030 | 141.634 | 149.657 | 5 |
| parent-epoll | tcp-echo | libuv | requests_per_second | 94,521.112 | 87,408.213 | 95,013.867 | 5 |
| parent-epoll | tcp-echo | pace | p50_us | 54.948 | 54.398 | 72.617 | 5 |
| parent-epoll | tcp-echo | pace | p99_us | 116.852 | 116.071 | 165.523 | 5 |
| parent-epoll | tcp-echo | pace | requests_per_second | 101,888.494 | 84,646.507 | 106,709.733 | 5 |
| parent-epoll | websocket | 16 KiB | p50_us | 30.404 | 29.948 | 31.636 | 5 |
| parent-epoll | websocket | 16 KiB | p99_us | 48.209 | 45.882 | 49.996 | 5 |
| parent-epoll | websocket | 16 KiB | roundtrips_per_second | 31,310.094 | 29,890.493 | 31,629.375 | 5 |
| parent-epoll | websocket | 16 KiB / 1 KiB fragments | p50_us | 133.893 | 130.852 | 134.584 | 5 |
| parent-epoll | websocket | 16 KiB / 1 KiB fragments | p99_us | 184.871 | 179.627 | 196.744 | 5 |
| parent-epoll | websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,199.737 | 7,142.372 | 7,365.943 | 5 |
| parent-epoll | websocket | 64 B | p50_us | 12.539 | 11.791 | 13.151 | 5 |
| parent-epoll | websocket | 64 B | p99_us | 20.781 | 19.061 | 23.256 | 5 |
| parent-epoll | websocket | 64 B | roundtrips_per_second | 76,994.873 | 73,758.434 | 81,949.458 | 5 |
| parent-uring | http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.042 | 0.041 | 0.046 | 5 |
| parent-uring | http-close | tcp / chunked / peer close +0 ms | request_ms | 0.077 | 0.075 | 0.086 | 5 |
| parent-uring | http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.028 | 0.027 | 0.028 | 5 |
| parent-uring | http-close | tcp / chunked / peer close +10 ms | request_ms | 0.068 | 0.067 | 0.072 | 5 |
| parent-uring | http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.028 | 0.028 | 0.029 | 5 |
| parent-uring | http-close | tcp / length / peer close +0 ms | request_ms | 0.055 | 0.054 | 0.058 | 5 |
| parent-uring | http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.017 | 0.013 | 0.018 | 5 |
| parent-uring | http-close | tcp / length / peer close +10 ms | request_ms | 0.050 | 0.048 | 0.055 | 5 |
| parent-uring | http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.049 | 0.046 | 0.050 | 5 |
| parent-uring | http-close | tls / chunked / peer close +0 ms | request_ms | 0.128 | 0.122 | 0.130 | 5 |
| parent-uring | http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.032 | 0.030 | 0.038 | 5 |
| parent-uring | http-close | tls / chunked / peer close +10 ms | request_ms | 0.114 | 0.108 | 0.116 | 5 |
| parent-uring | http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.047 | 0.044 | 0.050 | 5 |
| parent-uring | http-close | tls / length / peer close +0 ms | request_ms | 0.128 | 0.126 | 0.136 | 5 |
| parent-uring | http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.027 | 0.021 | 0.029 | 5 |
| parent-uring | http-close | tls / length / peer close +10 ms | request_ms | 0.107 | 0.100 | 0.109 | 5 |
| parent-uring | protocol-multiplex | h2 / 1 handlers | batch_ms | 163.295 | 162.984 | 163.504 | 5 |
| parent-uring | protocol-multiplex | h2 / 8 handlers | batch_ms | 20.779 | 20.746 | 20.857 | 5 |
| parent-uring | protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.665 | 163.464 | 163.829 | 5 |
| parent-uring | protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.165 | 21.103 | 21.258 | 5 |
| parent-uring | protocol-multiplex | h3 / 1 handlers | batch_ms | 166.194 | 165.795 | 166.705 | 5 |
| parent-uring | protocol-multiplex | h3 / 8 handlers | batch_ms | 22.003 | 21.933 | 22.242 | 5 |
| parent-uring | scaling | caller / 1 workers | p50_us | 79.446 | 78.470 | 81.275 | 5 |
| parent-uring | scaling | caller / 1 workers | p99_us | 99.492 | 92.458 | 103.967 | 5 |
| parent-uring | scaling | caller / 1 workers | requests_per_second | 98,896.774 | 96,775.948 | 100,542.029 | 5 |
| parent-uring | scaling | caller / 2 workers | p50_us | 46.761 | 46.120 | 55.134 | 5 |
| parent-uring | scaling | caller / 2 workers | p99_us | 69.851 | 57.776 | 85.059 | 5 |
| parent-uring | scaling | caller / 2 workers | requests_per_second | 149,908.534 | 128,445.787 | 166,909.384 | 5 |
| parent-uring | scaling | caller / 4 workers | p50_us | 41.384 | 37.386 | 43.793 | 5 |
| parent-uring | scaling | caller / 4 workers | p99_us | 58.546 | 54.176 | 61.878 | 5 |
| parent-uring | scaling | caller / 4 workers | requests_per_second | 184,562.426 | 169,119.084 | 192,190.608 | 5 |
| parent-uring | scaling | caller / 8 workers | p50_us | 45.672 | 44.005 | 50.162 | 5 |
| parent-uring | scaling | caller / 8 workers | p99_us | 61.502 | 56.427 | 66.536 | 5 |
| parent-uring | scaling | caller / 8 workers | requests_per_second | 152,866.551 | 149,575.381 | 173,023.606 | 5 |
| parent-uring | scaling | external / 1 workers | p50_us | 83.284 | 79.083 | 100.322 | 5 |
| parent-uring | scaling | external / 1 workers | p99_us | 99.943 | 91.644 | 127.275 | 5 |
| parent-uring | scaling | external / 1 workers | requests_per_second | 94,928.726 | 77,360.412 | 100,424.865 | 5 |
| parent-uring | scaling | external / 2 workers | p50_us | 47.736 | 46.299 | 48.480 | 5 |
| parent-uring | scaling | external / 2 workers | p99_us | 59.213 | 56.982 | 64.902 | 5 |
| parent-uring | scaling | external / 2 workers | requests_per_second | 163,384.971 | 161,019.710 | 169,829.875 | 5 |
| parent-uring | scaling | external / 4 workers | p50_us | 45.042 | 43.708 | 48.965 | 5 |
| parent-uring | scaling | external / 4 workers | p99_us | 60.615 | 56.485 | 62.600 | 5 |
| parent-uring | scaling | external / 4 workers | requests_per_second | 161,251.871 | 158,518.945 | 172,629.435 | 5 |
| parent-uring | scaling | external / 8 workers | p50_us | 44.422 | 43.665 | 47.338 | 5 |
| parent-uring | scaling | external / 8 workers | p99_us | 60.513 | 57.667 | 65.611 | 5 |
| parent-uring | scaling | external / 8 workers | requests_per_second | 153,255.332 | 142,269.586 | 165,122.719 | 5 |
| parent-uring | scaling | runtime / 1 workers | p50_us | 81.033 | 78.168 | 82.218 | 5 |
| parent-uring | scaling | runtime / 1 workers | p99_us | 98.237 | 95.350 | 98.886 | 5 |
| parent-uring | scaling | runtime / 1 workers | requests_per_second | 97,624.186 | 96,100.689 | 100,577.095 | 5 |
| parent-uring | scaling | runtime / 2 workers | p50_us | 45.777 | 45.295 | 47.057 | 5 |
| parent-uring | scaling | runtime / 2 workers | p99_us | 59.798 | 58.879 | 71.838 | 5 |
| parent-uring | scaling | runtime / 2 workers | requests_per_second | 167,800.887 | 137,824.896 | 173,960.243 | 5 |
| parent-uring | scaling | runtime / 4 workers | p50_us | 37.469 | 36.519 | 38.538 | 5 |
| parent-uring | scaling | runtime / 4 workers | p99_us | 57.649 | 54.295 | 63.203 | 5 |
| parent-uring | scaling | runtime / 4 workers | requests_per_second | 178,530.783 | 159,258.718 | 188,249.851 | 5 |
| parent-uring | scaling | runtime / 8 workers | p50_us | 46.121 | 43.962 | 47.992 | 5 |
| parent-uring | scaling | runtime / 8 workers | p99_us | 61.068 | 59.201 | 62.452 | 5 |
| parent-uring | scaling | runtime / 8 workers | requests_per_second | 159,993.730 | 150,209.229 | 161,491.498 | 5 |
| parent-uring | tcp-echo | asio | p50_us | 78.037 | 75.733 | 78.714 | 5 |
| parent-uring | tcp-echo | asio | p99_us | 90.551 | 89.185 | 99.493 | 5 |
| parent-uring | tcp-echo | asio | requests_per_second | 101,295.779 | 99,481.186 | 104,206.874 | 5 |
| parent-uring | tcp-echo | libuv | p50_us | 71.883 | 68.961 | 72.196 | 5 |
| parent-uring | tcp-echo | libuv | p99_us | 151.135 | 141.158 | 152.819 | 5 |
| parent-uring | tcp-echo | libuv | requests_per_second | 89,525.811 | 85,561.171 | 92,561.395 | 5 |
| parent-uring | tcp-echo | pace | p50_us | 81.540 | 79.978 | 98.056 | 5 |
| parent-uring | tcp-echo | pace | p99_us | 95.076 | 92.806 | 121.609 | 5 |
| parent-uring | tcp-echo | pace | requests_per_second | 96,971.390 | 84,423.222 | 98,934.783 | 5 |
| parent-uring | websocket | 16 KiB | p50_us | 34.691 | 32.784 | 37.488 | 5 |
| parent-uring | websocket | 16 KiB | p99_us | 55.612 | 50.935 | 63.348 | 5 |
| parent-uring | websocket | 16 KiB | roundtrips_per_second | 27,101.304 | 25,394.995 | 28,706.465 | 5 |
| parent-uring | websocket | 16 KiB / 1 KiB fragments | p50_us | 140.146 | 138.659 | 142.429 | 5 |
| parent-uring | websocket | 16 KiB / 1 KiB fragments | p99_us | 193.106 | 190.770 | 202.690 | 5 |
| parent-uring | websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 6,852.496 | 6,731.341 | 6,932.708 | 5 |
| parent-uring | websocket | 64 B | p50_us | 15.506 | 14.960 | 17.239 | 5 |
| parent-uring | websocket | 64 B | p99_us | 28.726 | 26.076 | 31.767 | 5 |
| parent-uring | websocket | 64 B | roundtrips_per_second | 62,237.105 | 56,174.414 | 64,796.733 | 5 |
