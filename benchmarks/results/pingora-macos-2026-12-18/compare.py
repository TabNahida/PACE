"""Paired site control. The unmodified binary serves both origins throughout."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from contextlib import ExitStack
import run

base, candidate = sys.argv[1:]
report = dict(sha256={binary: hashlib.sha256(Path(binary).read_bytes()).hexdigest()
                      for binary in (base, candidate)}, trials=[])
for pair in range(4):
    with ExitStack() as stack:
        urls = []
        for _ in range(2):
            p = run.port()
            stack.enter_context(run.server([base, "origin", p, "1", "-", "0", run.BODY], p))
            urls.append(f"http://127.0.0.1:{p}")
        order = [base, candidate] if pair % 2 == 0 else [candidate, base]
        for binary in order:
            p = run.port()
            with run.server([binary, "site", p, "1", ",".join(urls), "0", run.BODY], p):
                trial = json.loads(subprocess.check_output(
                    [run.LOAD, p, "32", "2500", "200", run.BODY], timeout=60))
                if not trial["validated"] or trial["completed_requests"] != 80000:
                    raise RuntimeError(trial)
                print(binary, trial["requests_per_second"], flush=True)
                report["trials"].append(dict(pair=pair + 1, binary=binary, **trial))
Path("paired.json").write_text(json.dumps(report, indent=2) + "\n")
