"""Brings the camera agent in the image up to the station's: the station's own build, byte for byte.

Fetches the station repository at a commit, runs ITS tools/build_agent.py (zig pinned in its
tools/agent-requirements.txt: the same bytes on Windows and Linux), puts the result at
uhyliant/package/uhagent/overlay/usr/bin/uhagent and pins the commit and the md5 in openipc.lock (AGENT_COMMIT,
AGENT_MD5). Drone check 2.1.24: buildroot's own build of the same source was another program (54 KB, not the station's
150 KB), so the station wrote its build onto the flash overlay after every update.

    python3 tools/sync_agent.py                    the station's main
    python3 tools/sync_agent.py <commit>           a commit (a full or short sha) or a branch of the station repository
    python3 tools/sync_agent.py --check [--install]   CI: build at AGENT_COMMIT again, compare with the binary and the md5
                                                      (--install: pip-install the station's pinned zig first)
"""

from __future__ import annotations

import hashlib
import json
import re
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LOCK = ROOT / "openipc.lock"
TARGET = ROOT / "uhyliant/package/uhagent/overlay/usr/bin/uhagent"
BUILT = Path("src/app/agent/uhagent-armv7")  # inside the station's tree


def lock_value(text: str, name: str) -> str:
    found = re.search(rf"^{name}=(\S+)$", text, re.M)
    if not found:
        raise SystemExit(f"{name} is not in openipc.lock")
    return found.group(1)


def pin(text: str, commit: str, md5: str) -> str:
    """The lock text with AGENT_COMMIT set to the full commit and AGENT_MD5 to the binary's md5."""
    if not re.fullmatch(r"[0-9a-f]{40}", commit):
        raise ValueError("a full 40-digit commit is needed")
    if not re.fullmatch(r"[0-9a-f]{32}", md5):
        raise ValueError("an md5 is needed")
    lock_value(text, "AGENT_COMMIT")
    text = re.sub(r"^AGENT_COMMIT=\S+$", f"AGENT_COMMIT={commit}", text, flags=re.M)
    if re.search(r"^AGENT_MD5=", text, re.M):
        return re.sub(r"^AGENT_MD5=\S*$", f"AGENT_MD5={md5}", text, flags=re.M)
    return re.sub(r"^(AGENT_COMMIT=\S+)$", rf"\1\nAGENT_MD5={md5}", text, flags=re.M)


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
        return json.load(answer)["sha"]


def station_build(repo: str, commit: str, install: bool = False) -> bytes:
    """The station's tools/build_agent.py run in the station's tree at ``commit``; the built ARM agent."""
    with tempfile.TemporaryDirectory() as tmp:
        tree = Path(tmp)

        def git(*args):
            subprocess.run(["git", "-C", str(tree), *args], check=True)

        git("init", "-q")
        git("fetch", "-q", "--depth", "1", f"https://github.com/{repo}.git", commit)
        git("checkout", "-q", "FETCH_HEAD")
        if install:
            subprocess.run(
                [sys.executable, "-m", "pip", "install", "-q", "-r", str(tree / "tools/agent-requirements.txt")],
                check=True,
            )
        subprocess.run([sys.executable, "tools/build_agent.py"], cwd=tree, check=True)
        return (tree / BUILT).read_bytes()


def main(argv: list[str]) -> int:
    text = LOCK.read_text()
    repo = lock_value(text, "STATION_REPO")
    if "--check" in argv:
        commit, md5 = lock_value(text, "AGENT_COMMIT"), lock_value(text, "AGENT_MD5")
        built = station_build(repo, commit, install="--install" in argv)
        have = TARGET.read_bytes()
        errors = []
        if built != have:
            errors.append(f"the image's agent is not the station's build at {commit} (run tools/sync_agent.py)")
        if hashlib.md5(have).hexdigest() != md5:
            errors.append("AGENT_MD5 in openipc.lock is not the image's agent's md5")
        for error in errors:
            print(f"ERROR: {error}", file=sys.stderr)
        if not errors:
            print(f"agent = the station's build at {commit} (md5 {md5}, {len(have)} bytes)")
        return 1 if errors else 0
    refs = [a for a in argv if not a.startswith("--")]
    commit = resolve(repo, refs[0] if refs else "main")
    binary = station_build(repo, commit, install="--install" in argv)
    TARGET.parent.mkdir(parents=True, exist_ok=True)
    TARGET.write_bytes(binary)
    md5 = hashlib.md5(binary).hexdigest()
    LOCK.write_text(pin(text, commit, md5))
    print(f"agent pinned at {commit} ({len(binary)} bytes, md5 {md5})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
