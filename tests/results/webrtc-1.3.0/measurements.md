# WebRTC browser measurements

Times are medians in ms over successful attempts, measured by the browser. ICE, DTLS, DCEP and total transfer times start at the click and include signaling. Restart measures just the interval between the restart request and PACE confirming the new path. All transfers finish after signaling closes. Retransmits sum PACE SCTP DATA retransmissions across successful attempts.

Pairs list the PACE and browser candidates in that order. An arrow marks a restart. Outcomes use the final path. A relay at either end counts as relayed. Failure stages indicate the first incomplete check. See the [test conditions](README.md) before comparing runs.

## [macos-kqueue](macos-kqueue.json)

kqueue, all six delivery modes. Final paths across 20 attempts included 20 direct and 0 relayed successes. 0 failed.

| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |
|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|
| chromium 161.0.8219.4 | browser | 5/5 | 160.2 | 161.3 | 161.6 | 180.0 | 354.8 | 0 | host/host → host/prflx × 5 | – |
| chromium 161.0.8219.4 | pace | 5/5 | 159.6 | 332.5 | 333.2 | 201.7 | 549.5 | 0 | host/host → host/prflx × 5 | – |
| firefox 162.0.1 | browser | 5/5 | 1,008.0 | 1,010.0 | 1,010.0 | 2.0 | 1,028.0 | 0 | host/host → host/host × 5 | – |
| firefox 162.0.1 | pace | 5/5 | 78.0 | 79.0 | 80.0 | 53.0 | 150.0 | 0 | host/host → host/host × 5 | – |
