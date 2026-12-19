# WebRTC browser measurements

Times are medians in ms over successful attempts, measured by the browser. ICE, DTLS, DCEP and total transfer times start at the click and include signaling. Restart measures just the interval between the restart request and PACE confirming the new path. All transfers finish after signaling closes. Retransmits sum PACE SCTP DATA retransmissions across successful attempts.

Pairs list the PACE and browser candidates in that order. An arrow marks a restart. Outcomes use the final path. A relay at either end counts as relayed. Failure stages indicate the first incomplete check. See the [test conditions](README.md) before comparing runs.

## [linux-auto-direct-epoll-trigger](linux-auto-direct-epoll-trigger.json)

epoll, all six delivery modes. Final paths across 12 attempts included 12 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 3/3 | 201.7 | 206.4 | 212.4 | – | 297.3 | 0 | srflx/srflx × 3 | – |
| chromium 161.0.8219.4 | pace | 3/3 | 209.2 | 213.3 | 226.6 | – | 308.6 | 0 | srflx/srflx × 3 | – |
| firefox 162.0.1 | browser | 3/3 | 62.0 | 96.0 | 102.0 | – | 230.0 | 0 | srflx/srflx × 3 | – |
| firefox 162.0.1 | pace | 3/3 | 139.0 | 182.0 | 184.0 | – | 303.0 | 0 | srflx/srflx × 3 | – |

## [linux-auto-direct-epoll](linux-auto-direct-epoll.json)

epoll, all six delivery modes. Final paths across 8 attempts included 6 direct and 0 relayed successes. 2 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 195.4 | 686.8 | 690.2 | – | 712.8 | 0 | srflx/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 191.8 | 254.8 | 255.9 | – | 282.8 | 0 | srflx/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 46.5 | 577.5 | 579.0 | – | 619.0 | 0 | srflx/srflx × 2 | – |
| firefox 162.0.1 | pace | 0/2 | – | – | – | – | – | – | – | verification × 2 |

## [linux-auto-direct-io_uring-trigger](linux-auto-direct-io_uring-trigger.json)

io_uring, all six delivery modes. Final paths across 12 attempts included 12 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 3/3 | 201.0 | 206.3 | 216.0 | – | 313.4 | 0 | srflx/srflx × 3 | – |
| chromium 161.0.8219.4 | pace | 3/3 | 206.5 | 218.7 | 228.6 | – | 304.2 | 0 | srflx/srflx × 3 | – |
| firefox 162.0.1 | browser | 3/3 | 75.0 | 105.0 | 108.0 | – | 204.0 | 0 | srflx/srflx × 3 | – |
| firefox 162.0.1 | pace | 3/3 | 133.0 | 176.0 | 177.0 | – | 282.0 | 0 | srflx/srflx × 3 | – |

## [linux-auto-direct-io_uring](linux-auto-direct-io_uring.json)

io_uring, all six delivery modes. Final paths across 8 attempts included 8 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 197.4 | 663.7 | 665.0 | – | 690.9 | 0 | srflx/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 197.9 | 229.6 | 231.1 | – | 273.3 | 0 | srflx/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 56.0 | 527.0 | 529.0 | – | 591.0 | 0 | srflx/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 566.5 | 610.0 | 610.0 | – | 666.0 | 0 | srflx/srflx × 2 | – |

## [linux-auto-relay-epoll-trigger](linux-auto-relay-epoll-trigger.json)

epoll, all six delivery modes. Final paths across 4 attempts included 0 direct and 4 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 1/1 | 264.4 | 273.6 | 279.9 | – | 346.5 | 0 | relay/srflx × 1 | – |
| chromium 161.0.8219.4 | pace | 1/1 | 333.9 | 1,117.7 | 1,121.3 | – | 1,211.2 | 0 | relay/srflx × 1 | – |
| firefox 162.0.1 | browser | 1/1 | 105.0 | 129.0 | 129.0 | – | 244.0 | 0 | relay/srflx × 1 | – |
| firefox 162.0.1 | pace | 1/1 | 638.0 | 682.0 | 682.0 | – | 814.0 | 0 | relay/srflx × 1 | – |

## [linux-auto-relay-epoll](linux-auto-relay-epoll.json)

epoll, all six delivery modes. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 255.5 | 256.9 | 258.5 | – | 299.1 | 0 | relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 320.9 | 1,101.5 | 1,105.3 | – | 1,135.8 | 0 | relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 63.5 | 78.5 | 81.5 | – | 170.0 | 0 | relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 620.0 | 662.5 | 662.5 | – | 731.0 | 0 | relay/srflx × 2 | – |

## [linux-auto-relay-io_uring-trigger](linux-auto-relay-io_uring-trigger.json)

io_uring, all six delivery modes. Final paths across 4 attempts included 0 direct and 4 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 1/1 | 267.3 | 274.2 | 279.9 | – | 377.2 | 0 | relay/srflx × 1 | – |
| chromium 161.0.8219.4 | pace | 1/1 | 335.2 | 1,120.4 | 1,132.3 | – | 1,224.8 | 0 | relay/srflx × 1 | – |
| firefox 162.0.1 | browser | 1/1 | 131.0 | 148.0 | 150.0 | – | 306.0 | 0 | relay/srflx × 1 | – |
| firefox 162.0.1 | pace | 1/1 | 631.0 | 673.0 | 673.0 | – | 777.0 | 0 | relay/srflx × 1 | – |

## [linux-auto-relay-io_uring](linux-auto-relay-io_uring.json)

io_uring, all six delivery modes. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 262.2 | 264.0 | 266.2 | – | 307.8 | 0 | relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 328.7 | 1,112.7 | 1,117.7 | – | 1,172.4 | 0 | relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 89.0 | 100.0 | 107.0 | – | 166.5 | 0 | relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 572.5 | 613.5 | 614.0 | – | 662.5 | 0 | relay/srflx × 2 | – |

## [linux-direct-epoll](linux-direct-epoll.json)

epoll, all six delivery modes. Final paths across 8 attempts included 8 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 202.5 | 639.8 | 641.1 | – | 673.8 | 0 | srflx/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 209.9 | 212.4 | 217.4 | – | 252.4 | 0 | srflx/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 40.0 | 521.5 | 524.0 | – | 794.0 | 0 | srflx/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 568.5 | 611.0 | 611.0 | – | 858.5 | 0 | srflx/srflx × 2 | – |

## [linux-direct-io_uring](linux-direct-io_uring.json)

io_uring, all six delivery modes. Final paths across 8 attempts included 8 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 194.4 | 638.3 | 644.0 | – | 682.9 | 0 | srflx/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 201.9 | 203.9 | 206.3 | – | 245.0 | 0 | srflx/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 50.5 | 529.0 | 532.0 | – | 589.5 | 0 | srflx/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 569.5 | 611.0 | 611.0 | – | 651.0 | 0 | srflx/srflx × 2 | – |

## [linux-host-epoll-packed](linux-host-epoll-packed.json)

epoll, all six delivery modes. Final paths across 8 attempts included 8 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 142.2 | 181.2 | 181.3 | 163.2 | 371.0 | 0 | host/host → host/prflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 139.1 | 310.4 | 312.1 | 190.6 | 737.2 | 0 | host/host → host/prflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 1,020.0 | 1,022.5 | 1,024.5 | 43.5 | 1,099.0 | 0 | host/host → host/host × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 1,063.0 | 1,103.5 | 1,104.0 | 54.5 | 1,222.5 | 0 | host/host → host/host × 2 | – |

## [linux-host-epoll](linux-host-epoll.json)

epoll, all six delivery modes. Final paths across 12 attempts included 12 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 3/3 | 138.8 | 176.6 | 176.8 | 189.9 | 408.0 | 0 | host/host → host/prflx × 3 | – |
| chromium 161.0.8219.4 | pace | 3/3 | 143.2 | 314.0 | 314.3 | 186.2 | 584.9 | 0 | host/host → host/prflx × 3 | – |
| firefox 162.0.1 | browser | 3/3 | 1,016.0 | 1,019.0 | 1,021.0 | 45.0 | 1,112.0 | 0 | host/host → host/host × 3 | – |
| firefox 162.0.1 | pace | 3/3 | 1,071.0 | 1,112.0 | 1,112.0 | 59.0 | 1,252.0 | 0 | host/host → host/host × 3 | – |

## [linux-host-io_uring-packed](linux-host-io_uring-packed.json)

io_uring, all six delivery modes. Final paths across 8 attempts included 8 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 140.1 | 180.4 | 180.4 | 138.2 | 333.8 | 0 | host/host → host/prflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 134.9 | 337.5 | 338.9 | 182.5 | 537.2 | 0 | host/host → host/prflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 1,011.5 | 1,014.5 | 1,015.0 | 42.5 | 1,076.5 | 0 | host/host → host/host × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 61.5 | 103.0 | 103.0 | 54.0 | 219.5 | 0 | host/host → host/host × 2 | – |

## [linux-host-io_uring](linux-host-io_uring.json)

io_uring, all six delivery modes. Final paths across 12 attempts included 12 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 3/3 | 138.3 | 177.4 | 177.5 | 190.2 | 397.4 | 0 | host/host → host/prflx × 3 | – |
| chromium 161.0.8219.4 | pace | 3/3 | 140.2 | 310.4 | 314.0 | 190.8 | 537.9 | 0 | host/host → host/prflx × 3 | – |
| firefox 162.0.1 | browser | 3/3 | 1,018.0 | 1,023.0 | 1,024.0 | 44.0 | 1,108.0 | 0 | host/host → host/host × 3 | – |
| firefox 162.0.1 | pace | 3/3 | 68.0 | 111.0 | 112.0 | 55.0 | 249.0 | 0 | host/host → host/host × 3 | – |

## [linux-keep-direct-epoll-priority](linux-keep-direct-epoll-priority.json)

epoll, all six delivery modes. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 199.9 | 201.2 | 202.3 | 239.3 | 460.1 | 0 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 202.2 | 203.4 | 205.0 | 177.7 | 610.4 | 0 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 31.0 | 61.5 | 63.0 | 74.5 | 157.5 | 0 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 112.5 | 153.0 | 153.0 | 74.0 | 290.5 | 0 | srflx/srflx → relay/srflx × 2 | – |

## [linux-keep-direct-epoll](linux-keep-direct-epoll.json)

epoll, reliable ordered channels. Final paths across 4 attempts included 0 direct and 2 relayed successes. 2 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 0/1 | – | – | – | – | – | – | – | restart × 1 |
| chromium 161.0.8219.4 | pace | 0/1 | – | – | – | – | – | – | – | restart × 1 |
| firefox 162.0.1 | browser | 1/1 | 33.0 | 65.0 | 66.0 | 74.0 | 150.0 | 0 | srflx/srflx → relay/srflx × 1 | – |
| firefox 162.0.1 | pace | 1/1 | 112.0 | 154.0 | 154.0 | 77.0 | 285.0 | 0 | srflx/srflx → relay/srflx × 1 | – |

## [linux-keep-direct-io_uring-priority](linux-keep-direct-io_uring-priority.json)

io_uring, all six delivery modes. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 197.9 | 198.9 | 199.9 | 240.4 | 456.1 | 0 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 193.7 | 194.5 | 195.6 | 180.4 | 394.0 | 0 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 31.0 | 62.0 | 63.5 | 74.5 | 156.5 | 0 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 110.0 | 150.5 | 150.5 | 74.5 | 286.5 | 0 | srflx/srflx → relay/srflx × 2 | – |

## [linux-keep-direct-io_uring](linux-keep-direct-io_uring.json)

io_uring, reliable ordered channels. Final paths across 4 attempts included 0 direct and 2 relayed successes. 2 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 0/1 | – | – | – | – | – | – | – | restart × 1 |
| chromium 161.0.8219.4 | pace | 0/1 | – | – | – | – | – | – | – | restart × 1 |
| firefox 162.0.1 | browser | 1/1 | 40.0 | 71.0 | 72.0 | 75.0 | 166.0 | 0 | srflx/srflx → relay/srflx × 1 | – |
| firefox 162.0.1 | pace | 1/1 | 110.0 | 151.0 | 151.0 | 75.0 | 279.0 | 0 | srflx/srflx → relay/srflx × 1 | – |

## [linux-permission-epoll](linux-permission-epoll.json)

epoll, reliable ordered channels. Final paths across 2 attempts included 0 direct and 2 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 1/1 | 142.6 | 640.6 | 648.5 | – | 305,691.1 | 0 | relay/srflx × 1 | – |
| chromium 161.0.8219.4 | pace | 1/1 | 196.9 | 199.9 | 202.7 | – | 234.8 | 0 | relay/srflx × 1 | – |

## [linux-permission-io_uring](linux-permission-io_uring.json)

io_uring, reliable ordered channels. Final paths across 2 attempts included 0 direct and 2 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 1/1 | 145.0 | 645.8 | 647.2 | – | 305,710.1 | 0 | relay/srflx × 1 | – |
| chromium 161.0.8219.4 | pace | 1/1 | 197.9 | 200.9 | 204.6 | – | 237.4 | 0 | relay/srflx × 1 | – |

## [linux-relay-epoll](linux-relay-epoll.json)

epoll, all six delivery modes. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 144.0 | 646.8 | 647.8 | – | 7,233.6 | 0 | relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 200.2 | 202.6 | 204.8 | – | 242.2 | 0 | relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 35.5 | 308.5 | 309.5 | – | 7,090.0 | 0 | relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 70.5 | 112.0 | 112.0 | – | 147.5 | 0 | relay/srflx × 2 | – |

## [linux-relay-io_uring](linux-relay-io_uring.json)

io_uring, all six delivery modes. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 133.8 | 641.7 | 646.8 | – | 7,201.6 | 0 | relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 205.9 | 239.1 | 244.3 | – | 320.1 | 0 | relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 19.0 | 520.5 | 524.0 | – | 7,072.0 | 0 | relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 74.0 | 116.0 | 116.0 | – | 161.5 | 0 | relay/srflx × 2 | – |

## [linux-restart-epoll-priority](linux-restart-epoll-priority.json)

epoll, all six delivery modes. Final paths across 4 attempts included 0 direct and 4 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 1/1 | 193.4 | 194.4 | 194.9 | 242.6 | 451.4 | 0 | srflx/srflx → relay/srflx × 1 | – |
| chromium 161.0.8219.4 | pace | 1/1 | 191.7 | 254.5 | 255.7 | 180.3 | 448.7 | 0 | srflx/srflx → relay/srflx × 1 | – |
| firefox 162.0.1 | browser | 1/1 | 30.0 | 61.0 | 62.0 | 73.0 | 155.0 | 0 | srflx/srflx → relay/srflx × 1 | – |
| firefox 162.0.1 | pace | 1/1 | 109.0 | 150.0 | 150.0 | 74.0 | 282.0 | 0 | srflx/srflx → relay/srflx × 1 | – |

## [linux-restart-epoll](linux-restart-epoll.json)

epoll, all six delivery modes. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 197.5 | 637.1 | 638.5 | 4,875.6 | 5,537.5 | 0 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 193.6 | 224.9 | 226.2 | 3,676.8 | 4,151.6 | 0 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 53.5 | 541.0 | 550.0 | 539.5 | 1,410.5 | 0 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 600.5 | 642.0 | 642.5 | 99.0 | 1,089.0 | 0 | srflx/srflx → relay/srflx × 2 | – |

## [linux-restart-io_uring-priority](linux-restart-io_uring-priority.json)

io_uring, all six delivery modes. Final paths across 4 attempts included 0 direct and 4 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 1/1 | 198.1 | 199.1 | 199.7 | 242.5 | 455.8 | 0 | srflx/srflx → relay/srflx × 1 | – |
| chromium 161.0.8219.4 | pace | 1/1 | 196.2 | 258.9 | 259.8 | 180.0 | 453.3 | 0 | srflx/srflx → relay/srflx × 1 | – |
| firefox 162.0.1 | browser | 1/1 | 33.0 | 64.0 | 64.0 | 73.0 | 158.0 | 0 | srflx/srflx → relay/srflx × 1 | – |
| firefox 162.0.1 | pace | 1/1 | 109.0 | 150.0 | 150.0 | 74.0 | 287.0 | 0 | srflx/srflx → relay/srflx × 1 | – |

## [linux-restart-io_uring](linux-restart-io_uring.json)

io_uring, all six delivery modes. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 203.6 | 645.0 | 646.5 | 4,876.7 | 5,568.5 | 0 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 194.4 | 195.5 | 199.2 | 3,677.9 | 3,942.2 | 0 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 69.0 | 542.0 | 547.5 | 543.5 | 1,183.5 | 0 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 590.5 | 636.0 | 636.0 | 86.0 | 885.0 | 0 | srflx/srflx → relay/srflx × 2 | – |

## [linux-weak-direct-epoll-packed](linux-weak-direct-epoll-packed.json)

epoll, reliable ordered channels. Final paths across 4 attempts included 4 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 1/1 | 252.4 | 346.7 | 451.2 | – | 2,296.3 | 9 | srflx/srflx × 1 | – |
| chromium 161.0.8219.4 | pace | 1/1 | 270.5 | 445.6 | 591.3 | – | 2,173.2 | 8 | srflx/srflx × 1 | – |
| firefox 162.0.1 | browser | 1/1 | 152.0 | 272.0 | 388.0 | – | 2,518.0 | 4 | srflx/srflx × 1 | – |
| firefox 162.0.1 | pace | 1/1 | 133.0 | 210.0 | 371.0 | – | 2,204.0 | 10 | srflx/srflx × 1 | – |

## [linux-weak-direct-epoll-trigger](linux-weak-direct-epoll-trigger.json)

epoll, reliable ordered channels. Final paths across 8 attempts included 8 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 253.4 | 1,368.2 | 1,481.3 | – | 3,359.4 | 17 | srflx/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 274.6 | 413.3 | 662.2 | – | 2,610.1 | 22 | srflx/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 113.5 | 5,233.5 | 5,350.5 | – | 8,029.5 | 12 | srflx/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 193.5 | 4,324.5 | 4,495.5 | – | 6,298.5 | 11 | srflx/srflx × 2 | – |

## [linux-weak-direct-epoll](linux-weak-direct-epoll.json)

epoll, reliable ordered channels. Final paths across 8 attempts included 8 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 247.4 | 1,064.5 | 1,182.5 | – | 2,957.0 | 12 | srflx/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 273.1 | 1,115.8 | 1,332.0 | – | 3,045.9 | 16 | srflx/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 121.5 | 2,443.5 | 3,051.0 | – | 5,029.5 | 13 | srflx/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 148.0 | 5,253.5 | 5,421.5 | – | 7,271.0 | 10 | srflx/srflx × 2 | – |

## [linux-weak-direct-io_uring-packed](linux-weak-direct-io_uring-packed.json)

io_uring, reliable ordered channels. Final paths across 4 attempts included 4 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 1/1 | 246.3 | 342.6 | 452.8 | – | 2,098.5 | 10 | srflx/srflx × 1 | – |
| chromium 161.0.8219.4 | pace | 1/1 | 245.0 | 373.7 | 501.1 | – | 2,134.6 | 12 | srflx/srflx × 1 | – |
| firefox 162.0.1 | browser | 1/1 | 116.0 | 1,193.0 | 1,337.0 | – | 3,649.0 | 6 | srflx/srflx × 1 | – |
| firefox 162.0.1 | pace | 1/1 | 191.0 | 311.0 | 907.0 | – | 2,903.0 | 6 | srflx/srflx × 1 | – |

## [linux-weak-direct-io_uring](linux-weak-direct-io_uring.json)

io_uring, reliable ordered channels. Final paths across 8 attempts included 8 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 253.5 | 1,568.4 | 1,935.7 | – | 3,690.9 | 21 | srflx/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 258.9 | 396.9 | 1,102.8 | – | 3,631.9 | 22 | srflx/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 119.0 | 2,938.0 | 3,040.0 | – | 4,940.5 | 23 | srflx/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 141.0 | 2,247.0 | 2,397.0 | – | 4,286.0 | 14 | srflx/srflx × 2 | – |

## [linux-weak-relay-epoll-packed](linux-weak-relay-epoll-packed.json)

epoll, reliable ordered channels. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 213.6 | 317.8 | 676.4 | – | 9,449.5 | 22 | relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 251.4 | 451.8 | 593.8 | – | 2,266.0 | 19 | relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 137.0 | 242.0 | 601.5 | – | 9,161.5 | 11 | relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 175.0 | 276.5 | 633.5 | – | 2,558.5 | 13 | relay/srflx × 2 | – |

## [linux-weak-relay-epoll-trigger](linux-weak-relay-epoll-trigger.json)

epoll, reliable ordered channels. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 194.4 | 1,323.2 | 1,436.7 | – | 9,950.0 | 12 | relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 309.7 | 495.6 | 1,384.4 | – | 3,236.3 | 13 | relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 137.5 | 3,257.0 | 3,373.5 | – | 12,317.0 | 16 | relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 248.0 | 5,336.0 | 5,697.5 | – | 8,009.5 | 16 | relay/srflx × 2 | – |

## [linux-weak-relay-epoll](linux-weak-relay-epoll.json)

epoll, reliable ordered channels. Final paths across 8 attempts included 0 direct and 7 relayed successes. 1 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 241.3 | 811.5 | 1,170.0 | – | 9,934.0 | 15 | relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 272.8 | 456.6 | 664.3 | – | 2,331.1 | 13 | relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 141.0 | 5,233.5 | 5,587.5 | – | 14,301.0 | 16 | relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 1/2 | 226.0 | 3,317.0 | 3,475.0 | – | 5,459.0 | 7 | relay/srflx × 1 | dtls × 1 |

## [linux-weak-relay-io_uring-packed](linux-weak-relay-io_uring-packed.json)

io_uring, reliable ordered channels. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 185.1 | 298.4 | 664.2 | – | 8,912.6 | 16 | relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 306.4 | 481.8 | 634.8 | – | 2,514.3 | 16 | relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 133.0 | 265.5 | 379.0 | – | 8,911.5 | 8 | relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 192.0 | 293.5 | 666.5 | – | 2,555.5 | 11 | relay/srflx × 2 | – |

## [linux-weak-relay-io_uring](linux-weak-relay-io_uring.json)

io_uring, reliable ordered channels. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 209.7 | 316.8 | 440.1 | – | 9,309.6 | 16 | relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 271.8 | 461.1 | 670.9 | – | 2,571.3 | 16 | relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 143.5 | 3,748.0 | 3,854.0 | – | 12,862.5 | 15 | relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 275.5 | 2,384.0 | 2,574.0 | – | 4,529.5 | 11 | relay/srflx × 2 | – |

## [linux-weak-restart-epoll-packed](linux-weak-restart-epoll-packed.json)

epoll, reliable ordered channels. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 239.2 | 357.9 | 487.5 | 4,864.6 | 7,331.7 | 21 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 265.4 | 499.6 | 884.1 | 2,737.0 | 5,957.1 | 12 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 112.5 | 229.0 | 379.0 | 176.5 | 2,298.0 | 24 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 145.5 | 248.5 | 404.5 | 261.5 | 2,561.5 | 15 | srflx/srflx → relay/srflx × 2 | – |

## [linux-weak-restart-epoll-priority](linux-weak-restart-epoll-priority.json)

epoll, reliable ordered channels. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 243.3 | 357.0 | 956.6 | 268.7 | 3,391.1 | 17 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 267.7 | 388.5 | 543.4 | 338.0 | 3,171.3 | 17 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 111.5 | 184.0 | 547.0 | 166.5 | 3,382.5 | 18 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 167.5 | 269.0 | 390.0 | 262.5 | 3,037.0 | 17 | srflx/srflx → relay/srflx × 2 | – |

## [linux-weak-restart-epoll-trigger](linux-weak-restart-epoll-trigger.json)

epoll, reliable ordered channels. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 260.1 | 1,371.9 | 1,507.9 | 4,977.5 | 8,172.3 | 14 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 356.7 | 502.3 | 707.2 | 3,024.3 | 6,257.8 | 22 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 166.0 | 3,294.5 | 3,657.0 | 431.0 | 6,246.5 | 12 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 218.5 | 2,302.0 | 2,459.0 | 269.0 | 4,675.5 | 14 | srflx/srflx → relay/srflx × 2 | – |

## [linux-weak-restart-epoll](linux-weak-restart-epoll.json)

epoll, reliable ordered channels. Final paths across 8 attempts included 0 direct and 6 relayed successes. 2 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 273.2 | 1,085.5 | 1,200.4 | 4,805.2 | 9,975.2 | 19 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 295.5 | 535.4 | 681.4 | 3,830.4 | 6,532.0 | 13 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 0/2 | – | – | – | – | – | – | – | dtls × 2 |
| firefox 162.0.1 | pace | 2/2 | 158.5 | 7,275.0 | 7,431.0 | 268.5 | 9,557.0 | 12 | srflx/srflx → relay/srflx × 2 | – |

## [linux-weak-restart-io_uring-packed](linux-weak-restart-io_uring-packed.json)

io_uring, reliable ordered channels. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 249.3 | 353.8 | 469.1 | 4,851.2 | 7,701.6 | 18 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 273.1 | 819.3 | 976.2 | 2,869.6 | 6,261.4 | 18 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 110.5 | 221.0 | 598.5 | 208.5 | 2,736.5 | 25 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 183.0 | 292.0 | 889.0 | 238.0 | 3,097.5 | 16 | srflx/srflx → relay/srflx × 2 | – |

## [linux-weak-restart-io_uring-priority](linux-weak-restart-io_uring-priority.json)

io_uring, reliable ordered channels. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 251.5 | 347.2 | 706.4 | 259.1 | 3,419.3 | 18 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 273.6 | 459.9 | 603.8 | 330.0 | 2,669.4 | 17 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 111.0 | 191.5 | 777.0 | 156.5 | 3,104.5 | 9 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 164.0 | 279.0 | 655.5 | 280.5 | 2,864.0 | 12 | srflx/srflx → relay/srflx × 2 | – |

## [linux-weak-restart-io_uring](linux-weak-restart-io_uring.json)

io_uring, reliable ordered channels. Final paths across 8 attempts included 0 direct and 8 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 268.8 | 1,597.8 | 1,729.8 | 4,819.0 | 8,779.8 | 16 | srflx/srflx → relay/srflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 269.2 | 541.8 | 691.7 | 3,813.1 | 6,731.1 | 18 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 166.5 | 2,749.0 | 3,105.5 | 197.0 | 5,452.5 | 14 | srflx/srflx → relay/srflx × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 161.5 | 4,278.5 | 4,418.5 | 248.5 | 6,922.0 | 14 | srflx/srflx → relay/srflx × 2 | – |

## [macos-kqueue-packed](macos-kqueue-packed.json)

kqueue, all six delivery modes. Final paths across 8 attempts included 8 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 2/2 | 162.6 | 163.9 | 165.0 | 177.5 | 365.6 | 0 | host/host → host/prflx × 2 | – |
| chromium 161.0.8219.4 | pace | 2/2 | 150.9 | 395.5 | 396.8 | 174.1 | 592.3 | 0 | host/host → host/prflx × 2 | – |
| firefox 162.0.1 | browser | 2/2 | 86.5 | 89.0 | 89.5 | 4.0 | 117.0 | 0 | host/host → host/host × 2 | – |
| firefox 162.0.1 | pace | 2/2 | 150.5 | 153.0 | 154.0 | 53.5 | 224.5 | 0 | host/host → host/host × 2 | – |

## [macos-kqueue](macos-kqueue.json)

kqueue, all six delivery modes. Final paths across 20 attempts included 20 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 5/5 | 160.2 | 161.3 | 161.6 | 180.0 | 354.8 | 0 | host/host → host/prflx × 5 | – |
| chromium 161.0.8219.4 | pace | 5/5 | 159.6 | 332.5 | 333.2 | 201.7 | 549.5 | 0 | host/host → host/prflx × 5 | – |
| firefox 162.0.1 | browser | 5/5 | 1,008.0 | 1,010.0 | 1,010.0 | 2.0 | 1,028.0 | 0 | host/host → host/host × 5 | – |
| firefox 162.0.1 | pace | 5/5 | 78.0 | 79.0 | 80.0 | 53.0 | 150.0 | 0 | host/host → host/host × 5 | – |

## [macos-linux-epoll-firefox](macos-linux-epoll-firefox.json)

epoll, all six delivery modes. Final paths across 2 attempts included 2 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| firefox 162.0.1 | browser | 1/1 | 1,514.0 | 1,525.0 | 1,530.0 | 46.0 | 1,607.0 | 0 | host/prflx → host/prflx × 1 | – |
| firefox 162.0.1 | pace | 1/1 | 1,565.0 | 1,611.0 | 1,612.0 | 60.0 | 1,743.0 | 0 | host/prflx → host/prflx × 1 | – |

## [macos-linux-epoll](macos-linux-epoll.json)

epoll, all six delivery modes. Final paths across 4 attempts included 2 direct and 0 relayed successes. 2 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 1/1 | 1,656.7 | 1,660.7 | 1,662.4 | 164.1 | 1,854.4 | 0 | host/prflx → host/prflx × 1 | – |
| chromium 161.0.8219.4 | pace | 1/1 | 1,667.9 | 2,076.8 | 2,077.8 | 216.3 | 2,318.6 | 0 | host/prflx → host/prflx × 1 | – |
| firefox 162.0.1 | browser | 0/1 | – | – | – | – | – | – | – | ice × 1 |
| firefox 162.0.1 | pace | 0/1 | – | – | – | – | – | – | – | ice × 1 |

## [macos-linux-io_uring-firefox](macos-linux-io_uring-firefox.json)

io_uring, all six delivery modes. Final paths across 2 attempts included 2 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| firefox 162.0.1 | browser | 1/1 | 1,592.0 | 1,594.0 | 1,595.0 | 41.0 | 1,656.0 | 0 | host/prflx → host/prflx × 1 | – |
| firefox 162.0.1 | pace | 1/1 | 1,565.0 | 1,607.0 | 1,608.0 | 56.0 | 1,728.0 | 0 | host/prflx → host/prflx × 1 | – |

## [macos-linux-io_uring](macos-linux-io_uring.json)

io_uring, all six delivery modes. Final paths across 4 attempts included 2 direct and 0 relayed successes. 2 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 1/1 | 1,662.2 | 1,665.9 | 1,666.9 | 169.2 | 1,866.0 | 0 | host/prflx → host/prflx × 1 | – |
| chromium 161.0.8219.4 | pace | 1/1 | 1,665.2 | 2,078.2 | 2,079.9 | 212.2 | 2,324.5 | 0 | host/prflx → host/prflx × 1 | – |
| firefox 162.0.1 | browser | 0/1 | – | – | – | – | – | – | – | ice × 1 |
| firefox 162.0.1 | pace | 0/1 | – | – | – | – | – | – | – | ice × 1 |
