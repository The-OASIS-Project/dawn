#!/usr/bin/env python3
"""Benchmark every llama-server preset on one llama.cpp build.

Phase "main", per preset: start llama-server with the preset's model_configs.conf
settings (context raised to at least MIN_CTX so DAWN's ~29K-token prompt fits)
and its vision projector, then run
  - bench_prompt_sizes.py        cold / warm / warm+append / generation, 2K-30K
  - test_llama_performance.sh    the historical ~66-token speed figures
  - test_llm_quality_native.py   the tool-calling smoke suite, once at temperature 0
                                 and RUNS_07 times at 0.7
  - a red/blue image check       vision presets only

Phase "quality": the main phase without the speed tests (re-score after the
suite changes).

Phase "ladder", per preset: load at each context tier up to the model's native
maximum, fill ~90% of it in one cold request, then generate 64 tokens at that
depth. A tier that fails to load, runs the machine short of memory, or exceeds
LADDER_TIMEOUT_S stops the ladder for that preset.

The systemd llama-server must be stopped first (this binds 127.0.0.1:8080).
Results go to llm_testing/results/sweeps/<timestamp>/, one directory per preset
plus summary.json, rewritten after every preset so a partial sweep is usable.

Usage: sweep_presets.py [--phase main|quality|ladder|all] [--only J,J2,...] [--out DIR]
"""
import argparse
import base64
import json
import os
import shlex
import signal
import struct
import subprocess
import sys
import threading
import time
import urllib.request
import zlib
from datetime import datetime

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
INSTALL_SH = os.path.join(REPO, "services", "llama-server", "install.sh")
MODELS = "/var/lib/llama-cpp/models"
SERVER_BIN = "/usr/local/bin/llama-server"
URL = "http://127.0.0.1:8080"

MIN_CTX = 65536
RUNS_07 = 3
LADDER_TIERS = [65536, 131072, 262144, 524288, 1048576]
LADDER_FILL = 0.9
LADDER_TIMEOUT_S = 2 * 3600
MEM_FLOOR_KB = 2_500_000  # kill the server below this MemAvailable

# Same environment as the systemd unit and llama-server.conf.
SERVER_ENV = {
    "LD_LIBRARY_PATH": "/usr/local/lib:/usr/local/cuda/lib64:/usr/lib/aarch64-linux-gnu/tegra",
    "CUDA_VISIBLE_DEVICES": "0",
    "GGML_CUDA_NO_VMM": "1",
    "GGML_CUDA_FORCE_MMQ": "1",
}

# Models not (yet) in install.sh. Key -> (model, mmproj, extra server flags)
EXTRA_PRESETS = {
    "Q4": ("Qwen4-35B-A3B/Qwen4-35B-A3B-UD-Q4_K_XL-00001-of-00002.gguf",
           "Qwen4-35B-A3B/mmproj-Qwen4-35B-A3B-unsloth-f16.gguf", ""),
    "Q4MTP": ("Qwen4-35B-A3B/Qwen4-35B-A3B-UD-Q4_K_XL-00001-of-00002.gguf",
              "Qwen4-35B-A3B/mmproj-Qwen4-35B-A3B-unsloth-f16.gguf",
              "--spec-type draft-mtp --spec-draft-n-max 2"),
}
# Preset B is a thinking model; the suite's 150-token cap cannot score it.
SKIP = {"B"}


def log(msg):
    print(f"[{datetime.now():%H:%M:%S}] {msg}", flush=True)


def bash(script):
    return subprocess.run(["bash", "-c", script], capture_output=True, text=True,
                          check=True).stdout


def install_presets():
    """(key, model, mmproj) for every install.sh preset, in menu order."""
    out = bash(f'''source <(sed -n '/^define_presets() {{/,/^}}/p' {shlex.quote(INSTALL_SH)})
define_presets
for p in $ALL_PRESETS; do m=PRESET_${{p}}_MODEL; x=PRESET_${{p}}_MMPROJ
  echo "$p|${{!m}}|${{!x}}"; done''')
    return [tuple(line.split("|")) for line in out.strip().splitlines()]


def model_config(model_file):
    out = bash(f'''cd {shlex.quote(HERE)} && source ./get_model_config.sh {shlex.quote(model_file)} >/dev/null
echo "$GPU_LAYERS|$CONTEXT|$BATCH|$UBATCH|$THREADS|$TEMP|$TOP_P|$TOP_K|$REPEAT_PENALTY|$EXTRA_FLAGS"''')
    keys = ["gpu_layers", "context", "batch", "ubatch", "threads", "temp", "top_p", "top_k",
            "repeat", "extra"]
    return dict(zip(keys, out.strip().split("|")))


def native_ctx(model_path):
    sys.path.insert(0, os.path.expanduser("~/code/llama.cpp/gguf-py"))
    from gguf import GGUFReader
    r = GGUFReader(model_path)
    arch = bytes(r.fields["general.architecture"].parts[-1]).decode()
    return int(r.fields[f"{arch}.context_length"].parts[-1][0])


def mem_available_kb():
    with open("/proc/meminfo") as f:
        for line in f:
            if line.startswith("MemAvailable:"):
                return int(line.split()[1])
    return 0


class Server:
    """A llama-server child process with a memory watchdog."""

    def __init__(self, model, mmproj, cfg, ctx, extra, logpath):
        cmd = [SERVER_BIN, "-m", os.path.join(MODELS, model),
               "--gpu-layers", cfg["gpu_layers"], "-c", str(ctx),
               "-b", cfg["batch"], "-ub", cfg["ubatch"], "-t", cfg["threads"],
               "-ctk", "q8_0", "-ctv", "q8_0",
               "--temp", cfg["temp"], "--top-p", cfg["top_p"], "--top-k", cfg["top_k"],
               "--repeat-penalty", cfg["repeat"], "--jinja",
               "--host", "127.0.0.1", "--port", "8080", "--parallel", "1", "--metrics"]
        cmd += shlex.split(cfg["extra"]) + shlex.split(extra)
        if mmproj:
            cmd += ["--mmproj", os.path.join(MODELS, mmproj)]
        self.cmd = cmd
        self.min_mem_kb = mem_available_kb()
        self.oom = False
        self._log = open(logpath, "w")
        self._log.write(" ".join(shlex.quote(c) for c in cmd) + "\n\n")
        self._log.flush()
        self.proc = subprocess.Popen(cmd, stdout=self._log, stderr=subprocess.STDOUT,
                                     env={**os.environ, **SERVER_ENV})
        self._stop = threading.Event()
        threading.Thread(target=self._watch, daemon=True).start()

    def _watch(self):
        while not self._stop.is_set() and self.proc.poll() is None:
            avail = mem_available_kb()
            self.min_mem_kb = min(self.min_mem_kb, avail)
            if avail < MEM_FLOOR_KB:
                self.oom = True
                self.proc.send_signal(signal.SIGKILL)
                return
            time.sleep(1)

    def wait_ready(self, timeout=1200):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if self.proc.poll() is not None or self.oom:
                return False
            try:
                with urllib.request.urlopen(URL + "/health", timeout=2) as r:
                    if r.status == 200:
                        return True
            except Exception:
                pass
            time.sleep(2)
        return False

    def stop(self):
        self._stop.set()
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(60)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self._log.close()
        time.sleep(3)  # let the port and unified memory go before the next load


def vision_check():
    w = h = 64
    raw = b"".join(b"\x00" + b"".join((b"\xff\x00\x00" if x < 32 else b"\x00\x00\xff")
                                      for x in range(w)) for _ in range(h))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)

    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))
    body = {"messages": [{"role": "user", "content": [
        {"type": "text", "text": "What two colors are in this image, left then right? One line."},
        {"type": "image_url",
         "image_url": {"url": "data:image/png;base64," + base64.b64encode(png).decode()}}]}],
        "max_tokens": 40, "temperature": 0}
    req = urllib.request.Request(URL + "/v1/chat/completions", json.dumps(body).encode(),
                                 {"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=300) as r:
        answer = json.load(r)["choices"][0]["message"]["content"]
    low = answer.lower()
    return {"answer": answer,
            "pass": "red" in low and "blue" in low and low.find("red") < low.find("blue")}


def run_quality(outdir, temperature, tag):
    d = os.path.join(outdir, f"quality_{tag}")
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "stdout.txt"), "w") as f:
        subprocess.run([sys.executable, os.path.join(HERE, "test_llm_quality_native.py"),
                        "--temperature", str(temperature)], cwd=d, stdout=f,
                       stderr=subprocess.STDOUT, check=False)
    files = sorted(x for x in os.listdir(d) if x.startswith("quality_native_"))
    if not files:
        return None
    with open(os.path.join(d, files[-1])) as f:
        res = json.load(f)
    leaks = sum(1 for t in res["tests"] if "<think>" in str(t.get("content", "")))
    return {"suite": "native", "points": res["total_points"], "max": res["max_points"],
            "pct": round(res["percentage"], 1), "think_leaks": leaks}


def run_main(key, model, mmproj, extra, outdir, speed=True, ctx=None):
    cfg = model_config(os.path.basename(model))
    ctx = ctx or max(int(cfg["context"]), MIN_CTX)
    res = {"preset": key, "model": model, "mmproj": mmproj or None, "ctx": ctx,
           "configured_ctx": int(cfg["context"]), "config": cfg, "extra_flags": extra}
    srv = Server(model, mmproj, cfg, ctx, extra, os.path.join(outdir, "server.log"))
    res["cmd"] = srv.cmd
    t0 = time.time()
    try:
        if not srv.wait_ready():
            res["error"] = "out of memory" if srv.oom else "server failed to start"
            return res
        res["load_s"] = round(time.time() - t0, 1)
        with urllib.request.urlopen(URL + "/props") as r:
            res["build_info"] = json.load(r).get("build_info")

        if speed:
            log(f"{key}: prompt-size benchmark")
            sys.path.insert(0, HERE)
            import bench_prompt_sizes
            res["speed"] = bench_prompt_sizes.run(URL, key)

            log(f"{key}: 66-token speed test")
            out = subprocess.run([os.path.join(HERE, "test_llama_performance.sh")],
                                 capture_output=True, text=True, check=False).stdout
            with open(os.path.join(outdir, "speed_66tok.txt"), "w") as f:
                f.write(out)
            tps = [float(x.split()[-1]) for x in out.splitlines() if x.startswith("Tokens/sec:")]
            ttft = [float(x.split()[1]) for x in out.splitlines() if x.startswith("TTFT:")]
            res["speed_66tok"] = {"tok_s": tps, "ttft_ms": ttft}

        log(f"{key}: quality t=0")
        res["quality_t0"] = run_quality(outdir, 0.0, "t0")
        res["quality_t07"] = []
        for i in range(RUNS_07):
            log(f"{key}: quality t=0.7 run {i + 1}/{RUNS_07}")
            res["quality_t07"].append(run_quality(outdir, 0.7, f"t07_{i + 1}"))

        if mmproj:
            log(f"{key}: vision check")
            try:
                res["vision"] = vision_check()
            except Exception as e:  # report, don't abort the preset
                res["vision"] = {"error": str(e), "pass": False}
    except Exception as e:
        res["error"] = f"{type(e).__name__}: {e}"
    finally:
        res["min_mem_available_gb"] = round(srv.min_mem_kb / 1048576, 1)
        res["oom_killed"] = srv.oom
        if srv.oom and "error" not in res:
            # Steps after the kill fail quietly (empty output), so say why here.
            res["error"] = "out of memory: watchdog killed the server mid-run"
        srv.stop()
    return res


def ladder_request(n_tokens):
    sys.path.insert(0, HERE)
    import bench_prompt_sizes as b
    text = b.filler(URL, int(n_tokens), seed=7)
    body = {"messages": [{"role": "system", "content": "You are FRIDAY. Context follows.\n" + text},
                         {"role": "user", "content": "Write a status report."}],
            "max_tokens": 64, "temperature": 0.0, "ignore_eos": True, "cache_prompt": False}
    req = urllib.request.Request(URL + "/v1/chat/completions", json.dumps(body).encode(),
                                 {"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=LADDER_TIMEOUT_S) as r:
        t = json.load(r)["timings"]
    return {"prompt_n": t["prompt_n"], "prompt_ms": round(t["prompt_ms"]),
            "pp_tps": round(t["prompt_per_second"], 1),
            "gen_tps_at_depth": round(t["predicted_per_second"], 1)}


def run_ladder(key, model, mmproj, extra, outdir):
    cfg = model_config(os.path.basename(model))
    native = native_ctx(os.path.join(MODELS, model))
    tiers = []
    for tier in [t for t in LADDER_TIERS if t <= native]:
        log(f"{key}: ladder {tier // 1024}K")
        row = {"ctx": tier}
        srv = Server(model, mmproj, cfg, tier, extra,
                     os.path.join(outdir, f"server_ladder_{tier // 1024}k.log"))
        try:
            if not srv.wait_ready():
                row["error"] = "out of memory" if srv.oom else "failed to load"
            else:
                row.update(ladder_request(tier * LADDER_FILL))
        except Exception as e:
            row["error"] = "out of memory" if srv.oom else f"{type(e).__name__}: {e}"
        finally:
            row["min_mem_available_gb"] = round(srv.min_mem_kb / 1048576, 1)
            srv.stop()
        tiers.append(row)
        log(f"{key}: {row}")
        if "error" in row:
            break
    return {"preset": key, "model": model, "native_ctx": native, "tiers": tiers}


def save(summary, out):
    tmp = os.path.join(out, "summary.json.tmp")
    with open(tmp, "w") as f:
        json.dump(summary, f, indent=2)
    os.replace(tmp, os.path.join(out, "summary.json"))


def main():
    ap = argparse.ArgumentParser(description="Benchmark every llama-server preset")
    ap.add_argument("--phase", choices=["main", "quality", "ladder", "all"], default="all")
    ap.add_argument("--only", help="comma-separated preset keys")
    ap.add_argument("--out", help="results directory (reuse one to add to a sweep)")
    ap.add_argument("--ctx", type=int, help="main/quality: this context instead of the "
                    "preset's (e.g. 65536 for a preset whose own doesn't fit in memory)")
    args = ap.parse_args()

    try:
        urllib.request.urlopen(URL + "/health", timeout=2)
        sys.exit("A server is already listening on 8080: sudo systemctl stop llama-server")
    except SystemExit:
        raise
    except Exception:
        pass

    presets = [(k, m, x, "") for k, m, x in install_presets() if k not in SKIP]
    presets += [(k, m, x, e) for k, (m, x, e) in EXTRA_PRESETS.items()]
    if args.only:
        want = args.only.split(",")
        presets = [p for p in presets if p[0] in want]

    out = args.out or os.path.join(REPO, "llm_testing", "results", "sweeps",
                                   datetime.now().strftime("%Y%m%d_%H%M%S"))
    os.makedirs(out, exist_ok=True)
    path = os.path.join(out, "summary.json")
    summary = json.load(open(path)) if os.path.exists(path) else {}
    for phase in ("main", "quality", "ladder"):
        summary.setdefault(phase, {})
    log(f"results: {out}")

    for phase in (["main", "ladder"] if args.phase == "all" else [args.phase]):
        for key, model, mmproj, extra in presets:
            if not os.path.exists(os.path.join(MODELS, model)):
                summary[phase][key] = {"preset": key, "model": model, "error": "model file missing"}
                save(summary, out)
                continue
            d = os.path.join(out, key, phase)
            os.makedirs(d, exist_ok=True)
            log(f"=== {phase} {key}: {model}")
            if phase == "ladder":
                summary[phase][key] = run_ladder(key, model, mmproj, extra, d)
            else:
                summary[phase][key] = run_main(key, model, mmproj, extra, d,
                                               speed=phase == "main", ctx=args.ctx)
            save(summary, out)
    log("done")


if __name__ == "__main__":
    main()
