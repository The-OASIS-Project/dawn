#!/usr/bin/env python3
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.
#
# By contributing to this project, you agree to license your contributions
# under the GPLv3 (or any later version) or any future licenses chosen by
# the project author(s).
#
# A scratch DAWN instance for capturing the LLM quality suite's requests from a
# production config, without touching production's database, data or secrets:
# its own of each, WebUI on loopback only, MQTT and the modem off.  What it can
# still reach is listed in SCRATCH.md (Home Assistant, once given a token).  The
# database holds only the scratch admin, the fictional quality-fixture user and
# the captured conversations, so it can be shared to reproduce a capture.
#
# Usage: scripts/quality_scratch_instance.py <prod dawn.toml> <scratch dir>
#   Writes <scratch dir>/dawn.toml (the prod config with the changes below),
#   secrets.toml (a template: fill in only what the capture needs), data/,
#   and SCRATCH.md (every change, and the steps to run and capture).

import argparse
import os
import re
import sys

REPO = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

# (section, key) -> (new value as TOML, why).  {scratch} and {repo} are filled in.
# Paths: the data goes to the scratch directory; the repo-relative paths become
# absolute so the daemon can run from the scratch directory (where it reads its
# own secrets.toml: ./secrets.toml comes first).  [mcp] dev_mode stays as
# production has it: config validation refuses a tls_verify=false server without it.
CHANGES = {
    ("paths", "data_dir"): ('"{scratch}/data"', "scratch database and data, never /var/lib/dawn"),
    ("paths", "music_dir"): ('"{scratch}/music"', "no scan of the real library"),
    ("stat", "db_path"): ('"{scratch}/data/stat.db"', "scratch STAT database"),
    ("ota", "release_dir"): ('"{scratch}/data/ota"', "scratch OTA releases"),
    ("code_projects", "source_root"): ('"{scratch}/data/source"', "scratch code projects"),
    ("code_projects", "allowed_local_roots"): ("[]", "no real source trees"),
    ("debug", "record_path"): ('"{scratch}/data/record"', "recordings stay in the scratch dir"),
    ("asr", "models_path"): ('"{repo}/models/whisper.cpp"', "absolute: runs from the scratch dir"),
    ("tts", "models_path"): ('"{repo}/models"', "absolute: runs from the scratch dir"),
    ("webui", "www_path"): ('"{repo}/www"', "absolute: runs from the scratch dir"),
    ("webui", "ssl_cert_path"): ('"{repo}/ssl/dawn-chain.crt"', "absolute: runs from the scratch dir"),
    ("webui", "ssl_key_path"): ('"{repo}/ssl/dawn.key"', "absolute: runs from the scratch dir"),
    ("webui", "aurora_path"): ('""', "not needed for capture"),
    ("webui", "allowed_origins"): ('""', "localhost only"),
    ("webui", "bind_address"): ('"127.0.0.1"', "loopback only: nothing off this machine reaches it"),
    ("shutdown", "passphrase"): ('"scratch-placeholder"', "production's passphrase stays out of a "
                                                         "shareable file"),
    ("sfx", "sound_path"): ('"{repo}/sound_assets/"', "absolute: runs from the scratch dir"),
    ("llm.local", "endpoint"): ('"http://127.0.0.1:8080"', "this machine's llama-server"),
    ("mqtt", "enabled"): ("false", "no commands reach real devices (also removes the tools "
                                   "that need MQTT; see Fidelity)"),
    ("phone", "pcm_port"): ('""', "never open a modem's serial port"),
    ("localization", "location"): ('"Springfield, Oregon"', "the fixture user's fictional location, "
                                                          "not the owner's, in a shareable file"),
}

SECRETS_TEMPLATE = """# Scratch secrets: only what the capture needs.  Never copy production's whole
# secrets.toml here: this directory is meant to be shareable.
#
# A tool DAWN advertises only when its integration is configured, and the captured
# request carries exactly the tools advertised.  Fill a key below only if the
# tool should be in the capture (see SCRATCH.md, Fidelity).

[secrets]
# claude_api_key = ""       # memory extraction after each capture conversation
# tavily_api_key = ""       # search / url_fetch use Tavily in the prod config

[secrets.home_assistant]
# token = ""                # the home_assistant tool (the Reachy door/lights cases need it)
"""


def rewrite(text: str, changes: dict):
    """Apply @p changes ((section, key) -> value) to TOML @p text line by line,
    keeping comments and order.  A key a section lacks is added at its end.
    Returns (new text, the (section, key) pairs applied)."""
    out, section, done = [], None, set()
    lines = text.split("\n")
    i = 0

    def flush_missing(sec):
        for (s, k), v in changes.items():
            if s == sec and (s, k) not in done:
                out.append(f"{k} = {v}")
                done.add((s, k))

    while i < len(lines):
        line = lines[i]
        head = re.match(r"^\s*\[\[?([^\]]+)\]\]?\s*(#.*)?$", line)
        if head:
            if section is not None and not line.lstrip().startswith("[["):
                flush_missing(section)
            section = head.group(1).strip()
            out.append(line)
            i += 1
            continue
        kv = re.match(r"^(\s*)([A-Za-z0-9_]+)\s*=\s*(.*)$", line)
        if kv and (section, kv.group(2)) in changes:
            key = kv.group(2)
            value = kv.group(3)
            # A multi-line array: skip to its closing bracket.
            if value.startswith("[") and value.count("[") > value.count("]"):
                depth = value.count("[") - value.count("]")
                while depth > 0 and i + 1 < len(lines):
                    i += 1
                    depth += lines[i].count("[") - lines[i].count("]")
            out.append(f"{kv.group(1)}{key} = {changes[(section, key)]}")
            done.add((section, key))
            i += 1
            continue
        out.append(line)
        i += 1
    if section is not None:
        flush_missing(section)
    return "\n".join(out), done


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("prod_toml")
    ap.add_argument("scratch_dir")
    args = ap.parse_args()

    scratch = os.path.abspath(args.scratch_dir)
    if os.path.exists(os.path.join(scratch, "dawn.toml")):
        sys.exit(f"{scratch}/dawn.toml exists: use a new directory")
    os.makedirs(os.path.join(scratch, "data"), mode=0o700, exist_ok=True)
    os.makedirs(os.path.join(scratch, "music"), exist_ok=True)
    # The embedding model is read from ./models/embeddings (no setting names it).
    os.symlink(os.path.join(REPO, "models"), os.path.join(scratch, "models"))

    with open(args.prod_toml) as f:
        prod = f.read()
    filled = {k: v.format(scratch=scratch, repo=REPO) for k, (v, _why) in CHANGES.items()}
    sections = set(re.findall(r"^\s*\[([^\]\[]+)\]\s*$", prod, re.M))
    changes = {k: v for k, v in filled.items() if k[0] in sections}
    text, done = rewrite(prod, changes)
    header = (f"# Scratch capture instance generated from {os.path.basename(args.prod_toml)} by "
              f"scripts/quality_scratch_instance.py.\n# Every change is listed in SCRATCH.md.\n\n")
    with open(os.path.join(scratch, "dawn.toml"), "w") as f:
        f.write(header + text)
    secrets = os.path.join(scratch, "secrets.toml")
    fd = os.open(secrets, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(SECRETS_TEMPLATE)

    for name, body in (("run.sh", RUN_SH), ("admin.sh", ADMIN_SH)):
        path = os.path.join(scratch, name)
        with open(path, "w") as f:
            f.write(body.format(scratch=scratch, repo=REPO))
        os.chmod(path, 0o755)

    rows = "\n".join(f"| `[{s}] {k}` | `{filled[(s, k)]}` | {CHANGES[(s, k)][1]} |"
                     for (s, k) in sorted(done))
    skipped = sorted(k for k in CHANGES if k not in done)
    with open(os.path.join(scratch, "SCRATCH.md"), "w") as f:
        f.write(SCRATCH_MD.format(prod=os.path.abspath(args.prod_toml), scratch=scratch,
                                  repo=REPO, rows=rows,
                                  skipped=", ".join(f"[{s}] {k}" for s, k in skipped) or "none"))
    print(f"Scratch instance in {scratch}: read {scratch}/SCRATCH.md next.")


# The daemon's admin socket has a fixed name, so dawn-admin talks to whichever
# DAWN runs on this host: both scripts refuse unless the only one is this
# instance (its working directory is this directory).
GUARD = """# Sets SCRATCH_PID (empty: not running).  Called directly, never inside $(...):
# an exit there would leave only the subshell.
only_this_instance() {{
   local pid
   SCRATCH_PID=""
   for pid in $(pgrep -x dawn || true); do
      if [ "$(readlink /proc/$pid/cwd 2>/dev/null)" != "{scratch}" ]; then
         echo "Another DAWN (pid $pid) runs on this host: stop it first." >&2
         exit 1
      fi
      SCRATCH_PID=$pid
   done
}}
"""

RUN_SH = """#!/bin/bash
# Start the scratch daemon (no local audio) from its own directory.
set -euo pipefail
""" + GUARD + """only_this_instance
if [ -n "$SCRATCH_PID" ]; then
   echo "The scratch daemon is already running (pid $SCRATCH_PID)." >&2
   exit 1
fi
cd {scratch}
export LD_LIBRARY_PATH=/usr/local/lib
exec {repo}/build-debug/dawn --server --config {scratch}/dawn.toml
"""

ADMIN_SH = """#!/bin/bash
# dawn-admin against the scratch daemon only.  Example:
#   ./admin.sh user create scratch-admin --admin
set -euo pipefail
""" + GUARD + """only_this_instance
if [ -z "$SCRATCH_PID" ]; then
   echo "The scratch daemon isn't running: start it with run.sh." >&2
   exit 1
fi
exec {repo}/build-debug/dawn-admin "$@"
"""

SCRATCH_MD = """# Scratch capture instance

Generated from `{prod}`. The daemon runs with this directory as its working
directory, so it reads `./secrets.toml` here and keeps its database in `data/`.

## What changed from the production config

| Setting | Value | Why |
|---|---|---|
{rows}

Not in the production config, so not changed: {skipped}.

## Fidelity

The suite replays the captured request: the system prompt, every tool DAWN
advertised, the turn format. Tools come from the integrations this instance can
reach, so a capture differs from production where those differ:

- **MQTT is off**: tools that need it (phone, suit/STAT telemetry) aren't
  advertised.
- **Integrations without a key in `secrets.toml`** aren't advertised (Home
  Assistant needs its token; the Reachy door and lights cases need it).
  **With the token, this instance talks to the real Home Assistant** at the
  production config's URL. The capture conversations are greetings, and a replay
  never touches the daemon (it mocks every tool), but a model that decided to
  act on a greeting would act for real.
- **MCP servers** in the config are on the production machine's loopback; their
  tools appear only if those servers answer here.
- **OAuth accounts** (email, calendar) live in the production database, so this
  one has none.

Check a capture against production before trusting it: the production log puts
the full prompt at about 29,200 tokens (Preset J, Oct-Dec 2026). Count a
capture's with llama-server's `/apply-template` and `/tokenize` on its request.

## Run and capture

The daemon must be built from the same source as the suite (`make -C
{repo}/build-debug`): an older build ignores settings the production config has.
It needs the production config's Whisper model and the embedding model in
`{repo}/models` (`models/` here links to it): `{repo}/setup_models.sh
--whisper-model <[asr] model, without .en> --embeddings`. Without the embedding
model, memory search loses its semantic half and the capture's memory items differ.
Both scripts refuse while any other DAWN runs on this host: the admin socket's
name is fixed, so `dawn-admin` would reach whichever daemon is running.

```bash
# 1. Start the scratch daemon (no local audio).
{scratch}/run.sh

# 2. Once, in another shell: a throwaway admin (this database is shareable, so
#    never reuse a real password; it asks for the first-run setup token the
#    daemon printed on its stderr), then the non-admin `quality-fixture` user in
#    the WebUI's user admin (https://localhost:3000).
{scratch}/admin.sh user create scratch-admin --admin

# 3. Per local preset: load it in llama-server, then capture it (only while the
#    scratch daemon is the one DAWN on this host: the capture arms through
#    dawn-admin too).
QUALITY_MODELS="local:<preset model>" {repo}/scripts/quality_capture_all.sh {scratch}/captures
```

To share: `data/` (the database), `captures/`, `dawn.toml` and this file. Never
`secrets.toml`.
"""

if __name__ == "__main__":
    main()
