#!/usr/bin/env python3
"""Prompt-size speed benchmark for a running llama-server.

test_llama_performance.sh times ~66-token prompts. Real DAWN turns are far
bigger: on Preset J (Oct-Dec 2026, 1,163 requests) the full prompt had a
median of 29,302 tokens -- a ~29.2K system prompt + tool schemas, nearly
always served from the prompt cache (median 88 new tokens per request).
This measures, at several prompt sizes:

  cold    prompt processing with no cache reuse (unique leading nonce,
          cache_prompt=false): tok/s and TTFT -- what a cache miss costs
  warm    the identical prompt sent again: TTFT and tokens processed
  append  the cached prompt plus a new ~500-token user turn: the shape of a
          real DAWN turn, and the number that decides production TTFT
  gen     fixed-length generation (ignore_eos) at that context depth

Each figure is the median of RUNS runs. The filler text is low-entropy
synthetic prose, so the absolute tok/s will not match production traffic;
compare models and builds with each other, not with production logs.

Usage: bench_prompt_sizes.py LABEL OUT.json [--server URL]
"""
import argparse
import json
import random
import statistics
import time
import urllib.request
import uuid

RUNS = 3
PROMPT_TARGETS = [2000, 8000, 16000, 30000]
APPEND_TOKENS = 500
GEN_TOKENS = 256

WORDS = ("the system reports that workshop sensors armor power suit thermal reading "
         "calibration network satellite kitchen lights schedule meeting reminder "
         "weather forecast battery voltage nominal friday assistant status update "
         "memory retrieval document project oasis telemetry engine module").split()


def post(server, path, body):
    req = urllib.request.Request(server + path, data=json.dumps(body).encode(),
                                 headers={"Content-Type": "application/json"})
    t0 = time.perf_counter()
    with urllib.request.urlopen(req, timeout=1800) as r:
        data = json.load(r)
    return data, (time.perf_counter() - t0) * 1000.0


def chat(server, system, user, max_tokens, cache, ignore_eos=False):
    body = {"messages": [{"role": "system", "content": system},
                         {"role": "user", "content": user}],
            "max_tokens": max_tokens, "temperature": 0.0, "stream": False,
            "cache_prompt": cache, "ignore_eos": ignore_eos}
    return post(server, "/v1/chat/completions", body)


def filler(server, n_tokens, seed):
    """Synthetic prose of about n_tokens tokens in this model's tokenizer."""
    rng = random.Random(seed)
    sample = " ".join(rng.choice(WORDS) for _ in range(2000))
    d, _ = post(server, "/tokenize", {"content": sample})
    per_word = len(d["tokens"]) / 2000
    rng = random.Random(seed)
    return " ".join(rng.choice(WORDS) for _ in range(int(n_tokens / per_word)))


def chat_turns(server, messages, max_tokens):
    body = {"messages": messages, "max_tokens": max_tokens, "temperature": 0.0,
            "stream": False, "cache_prompt": True}
    return post(server, "/v1/chat/completions", body)


def bench_size(server, target):
    base = filler(server, target, seed=target)
    new_turn = filler(server, APPEND_TOKENS, seed=target + 1)
    question = "Summarize the context in one sentence."
    cold, warm, append, gen = [], [], [], []
    for _ in range(RUNS):
        system = f"[{uuid.uuid4().hex}] You are FRIDAY. Context follows.\n{base}"
        d, wall = chat(server, system, question, 1, cache=False)
        t = d["timings"]
        cold.append({"n": t["prompt_n"], "ms": t["prompt_ms"], "tps": t["prompt_per_second"],
                     "wall_ms": wall})
        chat(server, system, question, 1, cache=True)  # prime the cache
        d, wall = chat(server, system, question, 1, cache=True)
        t = d["timings"]
        warm.append({"n": t["prompt_n"], "ms": t["prompt_ms"], "wall_ms": wall})
        turns = [{"role": "system", "content": system},
                 {"role": "user", "content": question},
                 {"role": "assistant", "content": "Understood."},
                 {"role": "user", "content": "New notes follow.\n" + new_turn}]
        d, wall = chat_turns(server, turns, 1)
        t = d["timings"]
        append.append({"n": t["prompt_n"], "ms": t["prompt_ms"], "wall_ms": wall})
        d, wall = chat(server, system, "Write a long, detailed status report.", GEN_TOKENS,
                       cache=True, ignore_eos=True)
        t = d["timings"]
        gen.append({"n": t["predicted_n"], "ms": t["predicted_ms"],
                    "tps": t["predicted_per_second"]})

    def med(xs, k):
        return statistics.median(x[k] for x in xs)

    return {"target": target, "prompt_tokens": cold[0]["n"],
            "cold_pp_tps": med(cold, "tps"), "cold_ttft_ms": med(cold, "ms"),
            "warm_ttft_ms": med(warm, "ms"), "warm_processed_n": med(warm, "n"),
            "append_ttft_ms": med(append, "ms"), "append_processed_n": med(append, "n"),
            "gen_tps": med(gen, "tps"),
            "raw": {"cold": cold, "warm": warm, "append": append, "gen": gen}}


def run(server, label):
    post(server, "/completion", {"prompt": "hi", "n_predict": 1})  # warm-up
    with urllib.request.urlopen(server + "/props") as r:
        props = json.load(r)
    res = {"label": label, "build_info": props.get("build_info"),
           "model": props.get("model_path"), "runs": RUNS, "gen_tokens": GEN_TOKENS,
           "sizes": []}
    for target in PROMPT_TARGETS:
        r = bench_size(server, target)
        res["sizes"].append(r)
        print(f"{label} prompt={r['prompt_tokens']:>6} cold_pp={r['cold_pp_tps']:7.1f} tok/s "
              f"cold_ttft={r['cold_ttft_ms']:8.1f}ms warm_ttft={r['warm_ttft_ms']:7.1f}ms "
              f"append_ttft={r['append_ttft_ms']:7.1f}ms (processed {r['append_processed_n']}) "
              f"gen={r['gen_tps']:5.1f} tok/s", flush=True)
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("label")
    ap.add_argument("out")
    ap.add_argument("--server", default="http://127.0.0.1:8080")
    args = ap.parse_args()
    with open(args.out, "w") as f:
        json.dump(run(args.server, args.label), f, indent=2)


if __name__ == "__main__":
    main()
