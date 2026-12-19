"""Compare the configured binary to the fixed site harness on the same two origins."""
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import run

baseline, paced = sys.argv[1:]
data = dict(sha256={Path(f).name: hashlib.sha256(Path(f).read_bytes()).hexdigest()
                    for f in (baseline, paced, run.LOAD)}, trials=[])
for pair in range(6):
    with ExitStack() as stack:
        origins = []
        for _ in range(2):
            port = run.port()
            stack.enter_context(run.server([baseline, "origin", port, "1", "-", "0", run.BODY], port))
            origins.append(f"http://127.0.0.1:{port}")
        path = Path(stack.enter_context(tempfile.TemporaryDirectory())) / "pace.toml"
        order = ["site", "paced"] if pair % 2 == 0 else ["paced", "site"]
        for name in order:
            listen = run.port()
            if name == "site":
                command = [baseline, "site", listen, "1", ",".join(origins), "0", run.BODY]
            else:
                path.write_text(f'''listen = "127.0.0.1:{listen}"
max_requests_per_connection = 10000000
[[site]]
hosts = ["localhost"]
[[site.proxy]]
prefix = "/"
strip_prefix = true
upstreams = {json.dumps(origins)}
''')
                command = [paced, "run", "-c", path]
            with run.server(command, listen):
                result = json.loads(subprocess.check_output(
                    [run.LOAD, listen, "32", "5000", "200", run.BODY], timeout=60))
                if not result["validated"] or result["completed_requests"] != 160000:
                    raise RuntimeError(result)
                print(name, result["requests_per_second"], flush=True)
                data["trials"].append(dict(pair=pair + 1, frontend=name, **result))
Path("standalone.json").write_text(json.dumps(data, indent=2) + "\n")
