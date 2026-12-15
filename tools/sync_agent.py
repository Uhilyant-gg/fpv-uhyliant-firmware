"""Brings the camera agent in the image up to the station's: copies src/agent/uhagent.c of the station repository at a
commit into uhyliant/package/uhagent/src/ and pins that commit in openipc.lock (AGENT_COMMIT). CI compares the two
(build.yml: «Agent source matches the station's pinned commit»), so the image can never carry another agent than the
one the pin names.

    python3 tools/sync_agent.py            the station's main
    python3 tools/sync_agent.py <commit>   a commit (a full or short sha) or a branch of the station repository
"""

from __future__ import annotations

import re
import subprocess
import sys
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LOCK = ROOT / "openipc.lock"
TARGET = ROOT / "uhyliant/package/uhagent/src/uhagent.c"


def lock_value(text: str, name: str) -> str:
    found = re.search(rf"^{name}=(\S+)$", text, re.M)
    if not found:
        raise SystemExit(f"{name} is not in openipc.lock")
    return found.group(1)


def pin(text: str, commit: str) -> str:
    """The lock text with AGENT_COMMIT set to the full commit."""
    if not re.fullmatch(r"[0-9a-f]{40}", commit):
        raise ValueError("a full 40-digit commit is needed")
    lock_value(text, "AGENT_COMMIT")
    return re.sub(r"^AGENT_COMMIT=\S+$", f"AGENT_COMMIT={commit}", text, flags=re.M)


def resolve(repo: str, ref: str) -> str:
    if re.fullmatch(r"[0-9a-f]{40}", ref):
        return ref
    out = subprocess.run(
        ["git", "ls-remote", f"https://github.com/{repo}.git", ref], capture_output=True, text=True, check=True
    ).stdout.split()
    if out:
        return out[0]
    # a short sha: ask GitHub
    url = f"https://api.github.com/repos/{repo}/commits/{ref}"
    with urllib.request.urlopen(url, timeout=30) as answer:  # noqa: S310 (fixed https host)
        import json

        return json.load(answer)["sha"]


def main(argv: list[str]) -> int:
    text = LOCK.read_text()
    repo = lock_value(text, "STATION_REPO")
    commit = resolve(repo, argv[0] if argv else "main")
    url = f"https://raw.githubusercontent.com/{repo}/{commit}/src/agent/uhagent.c"
    with urllib.request.urlopen(url, timeout=60) as answer:  # noqa: S310
        source = answer.read()
    TARGET.write_bytes(source)
    LOCK.write_text(pin(text, commit))
    print(f"agent pinned at {commit} ({len(source)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
