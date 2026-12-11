# Llama.cpp Server as a Systemd Service

This package provides a clean, production-ready setup for running llama-server as a systemd service with **optimal DAWN settings**.

## Model Options

All figures were measured on a **Jetson AGX Orin 64GB at MAXN (60W)**, the only board tested so far.
Run `sudo nvpmodel -m 0 && sudo jetson_clocks` before benchmarking.
At 30W, expect about a third of these speeds.

### Recommended Configurations

| Use Case | Model | Preset | A turn at DAWN's prompt | Generation at 30K | Vision |
|----------|-------|--------|-------------------------|-------------------|--------|
| **Home (64GB Orin)** | Qwen3.6 35B-A3B MoE | J | 0.86 s | 29.1 tok/s | Yes |
| **Small boards (16GB)** | Qwen3.5 4B | A2 | 0.65 s | 26.5 tok/s | Yes |

"A turn" means DAWN's real prompt shape: a cached 30K-token prefix plus about 500 new tokens. That shape is
explained under [Latency](#latency-dawns-real-prompt).

**About the A2 row:** it was measured on the 64GB board. It has not yet been run on a 16GB Orin, and that
run decides the small-board pick. The previous small-board pick (Gemma 3 4B, Preset A3) was removed.
Gemma 3's chat template has no tools section, so the model never sees DAWN's tools: it acts out a
request and invents the result.

### Full results: llama.cpp v1.1.1 (b12977), 2026-12-07

One sweep with `llm_testing/scripts/sweep_presets.py`: one build, one board and one suite, so the rows
compare with each other. Every preset ran at 64K context or more, because DAWN's prompt doesn't fit in
the 16K and 32K some presets used to ship with.

The columns:
- **Turn @30K:** time to first token for a cached 30K prefix plus 500 new tokens. This is what a real
  DAWN turn costs.
- **Cold @30K:** the same prompt with nothing cached. This is what a cache miss costs, for example the
  first turn after the server restarts.
- **Gen:** generation speed at 2K and at 30K of context. Generation slows as the context fills.
- **Smoke:** `test_llm_quality_native.py`, 122 points of native tool calling. "t0" is one run at
  temperature 0; "t0.7" is three runs at 0.7.
  - It checks that a model calls DAWN's tools correctly, and nothing more.
  - Four presets score a perfect 122, so it no longer separates the top models.
  - The pick between finalists is made with `llm_testing/quality` and `llm_testing/memory_eval`, on a
    real captured prompt. The latest results are in
    [LLM_QUALITY_SUITE_DESIGN.md](../../docs/LLM_QUALITY_SUITE_DESIGN.md#local-finalists-2026-12-10).

| Preset | Model | Size | Vision | Turn @30K | Cold @30K | Gen @2K / @30K | Smoke t0 | Smoke t0.7 |
|---|---|---|---|---|---|---|---|---|
| **J** | **Qwen3.6 35B-A3B MoE** | 20.1 GB | Yes | **0.86 s** | 31.8 s | **42.4 / 29.1** | 110 | 115, 116, 119 |
| J2 | Qwen3.6 35B-A3B MoE (unsloth UD-Q4_K_XL) | 22.4 GB | Yes | 0.89 s | 31.5 s | 38.8 / 27.3 | 116 | 119, 114, 119 |
| F | Qwen3.5 35B-A3B MoE | 19.9 GB | Yes | 0.88 s | 31.8 s | 39.6 / 27.8 | 116 | 122, 119, 122 |
| G | Gemma 4 26B-A4B MoE | 15.9 GB | Yes | 1.76 s | 53.6 s | 37.3 / 28.3 | **122** | 122, 122, 120 |
| H | Qwen3-Coder-Next 80B-A3B MoE | 42.2 GB | No | 1.06 s | 40.9 s | 40.3 / 26.4 | 119 | 116, 121, 119 |
| A2 | Qwen3.5 4B | 2.9 GB | Yes | **0.65 s** | 24.4 s | 34.7 / 26.5 | 113 | 113, 113, 113 |
| A | Qwen3 4B Instruct 2507 | 2.5 GB | No | 0.87 s | 31.4 s | 34.7 / 13.9 | 121 | 120, 120, 122 |
| K | Qwen3.8 27B (unsloth UD) | 16.5 GB | Yes | 2.89 s | 118.6 s | 8.6 / 7.0 | **122** | 116, 122, 116 |
| I | Qwen3.6 27B | 17.5 GB | Yes | 3.00 s | 126.8 s | 7.8 / 6.5 | **122** | 115, 122, 115 |
| E | Qwen3.5 27B | 15.9 GB | Yes | 3.03 s | 125.6 s | 7.8 / 6.5 | 119 | 122, 122, 119 |
| D | Gemma 4 31B | 18.2 GB | Yes | 7.33 s | 239.8 s | 6.4 / 5.3 | **122** | 122, 122, 122 |
| *Qwen4* | *Qwen4 35B-A3B (unsloth UD-Q4_K_XL)* | *35.2 GB* | *Yes* | *1.05 s* | *39.9 s* | *29.6 / 21.6* | *118* | *121, 110, 118* |
| *Qwen4 + MTP* | *the same, with multi-token prediction* | *35.2 GB* | *Yes* | *1.09 s* | *41.9 s* | *36.1 / 30.0* | *118* | *122, 111, 118* |

Qwen4 (in italics) is not a preset yet. Its 35.2 GB includes an 11.5 GB n-gram table in the second
file. Preset B (Qwen3 4B Thinking) wasn't swept.

Other results:
- **Vision:** every vision preset passed the vision check.
- **Thinking leaks:** none, in any reply.
- **H:** it ran at its configured 256K context and left 2.3 GB free on this board. The board already had
  16-18 GB in use by other processes, and an earlier measurement found 13 GB free, so the margin depends
  on what else is running.

What the sweep shows:
- **The MoE models are the only large models fit for voice.** At 30K of context, the dense 27-31B models
  take 3-7 s to start a turn and generate at 5-7 tok/s.
- **J generates fastest of the presets,** and its turn time is a tie with F and J2 for the
  fastest. The unsloth quant (J2) gains nothing on this board.
- **G is close behind J on generation at 30K, but slower to start a turn.** It processes prompts more
  slowly as the context grows: 888 tok/s at 2K, but 561 tok/s at 30K.
- **A dense 4B model falls behind at DAWN's prompt size.** A generates at 13.9 tok/s at 30K, less than
  half of J. A2's hybrid attention holds 26.5 tok/s.
- **MTP speeds Qwen4's generation up by about 39%,** but its prompt processing is slower than J's. As a
  result it starts a turn later than J.
- **Quality at temperature 0.7 varies by up to 11 points from run to run** (Qwen4: 110-121). A gap of a
  few points between models is noise.

### Latency: DAWN's real prompt

The prompt DAWN sends was measured from Preset J's production log: 1,163 requests, October to December
2026.

| | Tokens |
|---|---|
| Median full prompt | **29,302** |
| 25th / 90th / 95th percentile | 29,238 / 29,904 / 35,817 |
| Largest | 53,235 |
| New tokens per request (median) | **88** |

Almost all of that is a fixed base of about 29.2K tokens: the system prompt and the tool definitions.
94% of requests reused most of their prompt from the cache. In production, prompt processing took a
median of 462 ms (90th percentile 2.2 s), and generation ran at a median of 26 tok/s.

Two consequences:
1. **The cache decides the latency.** A turn that reuses the cache (Turn @30K above) costs under a
   second on J. A miss costs about 32 s. DAWN's append-only conversation requests
   (`src/core/session_prefix.c`) exist to keep that prefix cached.
2. **Measure at the real size.** The old latency figures came from a 66-token probe and a 1,145-token
   suite, and those sizes rank models differently. G is 25% slower than J to start a turn at 2K, and
   twice as slow at 30K.

An older analysis (September 2026, b10626) found a median prompt of 2,360 tokens and a 3.8 s median
first-token time. DAWN's base prompt has grown about 12 times since then, and those numbers no longer
apply.

`llm_testing/scripts/bench_prompt_sizes.py` measures any running server at 2K, 8K, 16K and 30K.

### Context ladder

Prompt processing and generation with the context filled to each size. Each tier runs until the model's
native maximum or until memory runs out (the sweep stops the server below 2.5 GB free).

| Preset | 64K | 128K | 256K | 512K |
|---|---|---|---|---|
| J | 861 tok/s, 21.9 gen | 716, 14.6 | 531, 8.8 | — (256K max) |
| J2 | 865, 20.9 | 722, 14.1 | 535, 8.7 | — |
| A2 | 1,099, 21.2 | 878, 15.0 | 633, 9.6 | — |
| G | 379, 22.7 | 230, 16.1 | 126, 10.2 | — |
| A | 652, 8.5 | 385, 4.8 | 212, 2.5 | — |
| D | 88, 4.5 | 54, 3.3 | timed out after 2 h | — |
| Qwen4 | 729, 17.0 | 700, 11.7 | 639, 7.4 | 547, 4.2 (1M: out of memory) |

- **J's 128K is the right size.** It holds DAWN's largest recorded prompt (53K) with room to spare, and
  at a full 128K it still generates at 14.6 tok/s.
- **Qwen4 loses the least speed as context grows** (639 tok/s at 256K, 547 at 512K). It is the only
  model here that reaches 512K on this board.

### Qwen 3.8 Status (August 2026) — Preset K, benchmarked

The Qwen3.8 open-weight release has exactly two models: **Qwen3.8-27B** (dense,
vision, Apache 2.0, 262144 native context) and **Qwen3.8-2.4T-A95B** (2.4T total
/ 95B active — does not fit on this hardware, and not an open licence).

**There is no Qwen 3.8 model in the 35B-A3B MoE class.** Qwen 3.8 therefore does
*not* offer a successor to Preset J, which remains the production recommendation.
Preset K competes with Preset I (Qwen 3.6 27B) only, and since it is the same
weight class with the same hybrid linear/full-attention layout, expect roughly
the same ~7 tok/s — a WebUI-tier quality comparison, not a speed upgrade.

**Benchmarked 2026-08-27** on llama.cpp b10626, using the **unsloth Dynamic
(UD) Q4_K_M** quant — `unsloth/Qwen3.8-27B-GGUF`, 16.5 GB:

| | Qwen 3.6 27B (Preset I) | Qwen 3.8 27B (Preset K) | Qwen 3.6 35B-A3B (Preset J) |
|---|---|---|---|
| Quality | 92.2% (b8667) | **93.1%** (108/116, 1 run) | 91.4–94.0% (2 runs) |
| Speed | 7.47 tok/s | **8.28 tok/s** | 37.11 tok/s |
| Tier | WebUI | WebUI | **voice + WebUI** |

**Verdict: no production impact.** Qwen 3.8 27B edges out its predecessor
Qwen 3.6 27B on both axes (+0.9 points, +19% speed), but the quality delta is
inside this suite's ±3-point run-to-run variance, so only the speed gain is
solid. Against Preset J it is 4.5x slower; on quality the two overlap inside the
suite's ±3-point variance (K 93.1% from one run vs J 91.4-94.0% from two), so
no quality claim either way is supportable without more runs. With no
Qwen 3.8 model in the 35B-A3B MoE class, the 3.8 generation offers DAWN
nothing for the voice path — **Preset J remains the recommendation**.

Caveat on the I-vs-K comparison: Preset I's 92.2% was measured on b8667 and is
not reproducible on b10626 without `REASONING_MODE=off`, so that column is
cross-build. Re-run Preset I on b10626 for a clean generational comparison.

The harness prints "❌ NOT RECOMMENDED" for Preset K — that is purely its
25 tok/s voice-viability gate, not a failure. Preset I trips the same gate.

`general.architecture` is **`qwen35`** — Qwen 3.8 reuses the Qwen 3.5
implementation, which is why a llama.cpp tree containing no "qwen38" string
loads it fine. Vision verified working with `mmproj-F16.gguf`. The GGUF also
carries MTP/NextN tensors that llama.cpp ignores on this arch (`unused tensor
blk.64.nextn.*` warnings, ~260 MB of dead weight — harmless).

Configuration notes captured from the official model card and template source:

- **Non-thinking (what DAWN uses):** temp 0.7, top_p 0.80, top_k 20, min_p 0.0,
  repetition_penalty 1.0, **presence_penalty 1.5**.
- **Thinking:** temp 1.0, top_p 0.95, top_k 20, presence_penalty 0.0.
- `presence_penalty` is a **new knob for this repo** — Preset K is the first
  preset to set it. See `PRESENCE_PENALTY` in the config reference below.
- **Thinking is ON by default**, the same trap that scored Qwen 3.6 35B-A3B at
  18%. The template reads `enable_thinking is undefined or enable_thinking is
  true`; the way to turn it off is `REASONING_MODE=off` →
  `--reasoning off`. Qwen 3.8 additionally supports `reasoning_effort`
  (`xhigh` default / `medium` / `low`) if a graded dial is wanted.
- **KV cache is cheap**: only 16 of 64 layers carry one — 64 KB/token at f16,
  ~34 KB/token at the `q8_0` cache type this service uses. At Q4_K_M the
  resident set is ~19.8 GB at 32K, ~23 GB at 128K, ~27.5 GB at 262K.
- **Filename change**: bartowski dropped the `Qwen_` prefix this generation.

Preset K ships at `CONTEXT_SIZE=65536`, which is what the v1.1.1 sweep ran (DAWN's
~29K-token prompt doesn't fit the 32K it first shipped with). Native context is 262144.

Preset K sets `MMPROJ` (`mmproj-Qwen3.8-27B-f16.gguf`) different from
`MMPROJ_FILE` (`mmproj-F16.gguf`): unsloth ships a generic projector name that
would collide with other models in the shared models directory, so the
installer renames it after download.

### llama.cpp v1.1.1 upgrade (2026-12-07)

The tables at the top of this file are from the tagged **v1.1.1 (b12977, `1579b0254`)**. Nothing in the
presets had to change for it.

The speed gain over b10626 was measured the same day, on b12991, a build a few commits newer than the
tag. The test sent the same requests to Preset J, cold cache, on each build:
- prompt processing: **+32-39%**
- generation: **+12-18%**
- cold time to first token: **24-28% shorter**

The tool-calling suite and a vision check showed no regression.

### llama.cpp b10626 upgrade (2026-08-25)

Rebuilt from b8667 → **b10626**. Preset J regression gate re-run on 2026-08-27:

| | b8667 | b10626 |
|---|---|---|
| Speed | 32.07 tok/s | **37.0-37.2 tok/s** (+16%) |
| Quality | 94.8% (110/116) | 94.0% (109/116), 91.4% (106/116) |
| TTFT *(66-token prompt)* | 201 / 241 / 301 ms | 252 / 287 / 308 ms |

Speed is the only clear win. Quality is flat within noise — the suite shows ±3
points run-to-run at temp 0.7 (94.8 / 94.0 / 91.4 across three runs), so do not
read a 1–2 point move as a regression in either direction.

**TTFT did not improve.** `test_llama_performance.sh` sends ~66-token prompts;
on that like-for-like basis b10626 is flat to marginally *worse* than b8667
(201/241/301 → 252/287/308 ms). Real-world TTFT is a different and much larger
number — see the next section.

**Three behaviour changes this upgrade introduced:**

1. `--chat-template-kwargs {"enable_thinking":false}` is **deprecated** in
   favour of `--reasoning on|off|auto`. It still works but warns.
2. Its env var was **renamed** `LLAMA_CHAT_TEMPLATE_KWARGS` →
   `LLAMA_ARG_CHAT_TEMPLATE_KWARGS`. The generated config used the old name, so
   the line was read by nobody and thinking came back ON silently. This is why
   presets now emit `REASONING_MODE` instead.
3. `--reasoning-format` now defaults to `auto` (extracts thoughts) and `--jinja`
   defaults to enabled. **Preset I is affected**: it needed no thinking-disable
   on b8667 and does on b10626, otherwise `content` returns empty. Its recorded
   92.2% is not reproducible on b10626 without `REASONING_MODE=off`.

**Benchmark pitfall found the same day.** `test_single_model.sh` calls
`killall llama-server`, which cannot touch the systemd service (that runs as
user `llama`). The bench's own server then failed to bind port 8080, exited,
and every probe was answered by the *service* — silently benchmarking Qwen 3.6
**27B** with thinking on and reporting it as the 35B-A3B MoE (7.48 tok/s,
19.8%). The harness now refuses to run if the port is held, if its own server
dies during startup, or if `/v1/models` reports a model other than the one
requested. **Always `sudo systemctl stop llama-server` before benchmarking.**

### Gemma 4 Status (December 2026)

On v1.1.1, with `REASONING_MODE=off`, both Gemma 4 presets work for DAWN:
- **Vision:** D and G both passed the vision check, with no crash on CUDA. Vision crashed in April
  (llama.cpp issue #21402).
- **Tool calling:** both scored 122/122 on the native smoke suite at temperature 0, with no loops and
  no thinking leaks. Tool calls looped in April (issue #21375). The smoke suite makes one call per
  question, so longer multi-step tool chains are left to `llm_testing/quality`.

Gemma 4 26B-A4B (Preset G) is a finalist alongside J:
- **Better:** it tops the smoke suite.
- **Equal:** it generates at the same speed as J at 30K of context (28.3 tok/s against J's 29.1).
- **Worse:** it takes twice as long to start a turn at DAWN's prompt size (1.76 s against 0.86 s),
  and its prompt processing falls off with context.

Gemma 4 31B (D) is too slow for voice: 7.3 s to start a turn at 30K, and 5.3 tok/s.

Gemma **3** was removed (presets A3 and C). Its chat template has no tools section, so DAWN's tools
never reach the model.

### Hardware: Jetson AGX Orin 64GB Developer Kit

| Spec | Value |
|------|-------|
| GPU | Ampere (SM 8.7), 2048 CUDA cores, 1.3 GHz (MAXN) |
| Memory | 64 GB unified LPDDR5, ~204 GB/s bandwidth |
| CPU | 12-core Arm Cortex-A78AE, 2.2 GHz (MAXN) |
| Power modes | MAXN (60W), 30W, 15W |
| CUDA compute | 8.7 |

---

## Quick Start

The installer auto-detects your hardware and recommends a preset. Just run:

```bash
sudo ./install.sh
```

Or install a specific preset non-interactively:

```bash
# AGX Orin 64GB: Qwen 3.6 35B-A3B MoE (recommended: 0.86 s to start a turn, vision)
sudo ./install.sh -P J

# Small hardware: Qwen3.5 4B (vision; not yet measured on a 16GB board)
sudo ./install.sh -P A2
```

The installer will download model files automatically if they're missing (requires `hf` CLI).

### Manual Download (if needed)

```bash
# Preset J: Qwen 3.6 35B-A3B MoE (recommended)
hf download bartowski/Qwen_Qwen3.6-35B-A3B-GGUF \
  Qwen_Qwen3.6-35B-A3B-Q4_K_M.gguf \
  --local-dir /var/lib/llama-cpp/models/

hf download bartowski/Qwen_Qwen3.6-35B-A3B-GGUF \
  mmproj-Qwen_Qwen3.6-35B-A3B-f16.gguf \
  --local-dir /var/lib/llama-cpp/models/

# Preset F: Qwen 3.5 35B-A3B MoE (stable alt)
hf download bartowski/Qwen_Qwen3.5-35B-A3B-GGUF \
  Qwen_Qwen3.5-35B-A3B-Q4_K_M.gguf \
  --local-dir /var/lib/llama-cpp/models/

hf download bartowski/Qwen_Qwen3.5-35B-A3B-GGUF \
  mmproj-Qwen_Qwen3.5-35B-A3B-f16.gguf \
  --local-dir /var/lib/llama-cpp/models/

# Preset A: Qwen3 4B Instruct
hf download unsloth/Qwen3-4B-Instruct-2507-GGUF \
  Qwen3-4B-Instruct-2507-Q4_K_M.gguf \
  --local-dir /var/lib/llama-cpp/models/

# Preset K: Qwen 3.8 27B (requires llama.cpp b10419+ to load this GGUF)
# Note: no "Qwen_" filename prefix this generation.
hf download bartowski/Qwen3.8-27B-GGUF \
  Qwen3.8-27B-Q4_K_M.gguf \
  --local-dir /var/lib/llama-cpp/models/

hf download bartowski/Qwen3.8-27B-GGUF \
  mmproj-Qwen3.8-27B-f16.gguf \
  --local-dir /var/lib/llama-cpp/models/
```

### Qwen 3.5 27B Vision (AGX Orin 64GB)

```bash
# Download model and vision projector
hf download bartowski/Qwen_Qwen3.5-27B-GGUF \
  Qwen_Qwen3.5-27B-Q4_K_M.gguf \
  --local-dir /var/lib/llama-cpp/models/

hf download bartowski/Qwen_Qwen3.5-27B-GGUF \
  mmproj-Qwen_Qwen3.5-27B-f16.gguf \
  --local-dir /var/lib/llama-cpp/models/

# Install service
sudo ./install.sh -m /var/lib/llama-cpp/models/Qwen_Qwen3.5-27B-Q4_K_M.gguf \
  --mmproj /var/lib/llama-cpp/models/mmproj-Qwen_Qwen3.5-27B-f16.gguf
```

### Extended Thinking Mode

```bash
# Download thinking model
huggingface-cli download unsloth/Qwen3-4B-Thinking-2507-GGUF \
  Qwen3-4B-Thinking-2507-Q4_K_M.gguf \
  --local-dir /var/lib/llama-cpp/models/

# Copy thinking template
sudo cp qwen3_official.jinja /var/lib/llama-cpp/templates/

# Edit config before install (or after, see Switching Modes)
nano llama-server.conf
# Uncomment Thinking MODEL line, comment Instruct MODEL line
# Set REASONING_FORMAT=deepseek

# Install service
sudo ./install.sh
```

---

## Switching Between Instruct and Thinking Modes

Edit `/usr/local/etc/llama-cpp/llama-server.conf`:

### For Instruct Mode (default):
```bash
MODEL="/var/lib/llama-cpp/models/Qwen3-4B-Instruct-2507-Q4_K_M.gguf"
TEMPLATE="/var/lib/llama-cpp/templates/qwen3_chatml.jinja"
REASONING_FORMAT=none
```

### For Thinking Mode:
```bash
MODEL="/var/lib/llama-cpp/models/Qwen3-4B-Thinking-2507-Q4_K_M.gguf"
TEMPLATE="/var/lib/llama-cpp/templates/qwen3_official.jinja"
REASONING_FORMAT=deepseek
MMPROJ=
```

### For Qwen 3.6 35B-A3B Vision MoE (AGX Orin 64GB, ⭐ recommended):
```bash
MODEL="/var/lib/llama-cpp/models/Qwen_Qwen3.6-35B-A3B-Q4_K_M.gguf"
TEMPLATE=
REASONING_FORMAT=deepseek
REASONING_MODE=off
MMPROJ="/var/lib/llama-cpp/models/mmproj-Qwen_Qwen3.6-35B-A3B-f16.gguf"
CONTEXT_SIZE=131072
```

Qwen 3.6 ships with thinking ON by default; `REASONING_MODE=off` (which becomes
`--reasoning off`) is required to disable it. Without it, generation is siphoned
into `reasoning_content`, `content` comes back **empty**, and the FRIDAY suite
scores ~20% at completely normal speed.

### For Qwen 3.5 35B-A3B Vision MoE (AGX Orin 64GB, stable alt):
```bash
MODEL="/var/lib/llama-cpp/models/Qwen_Qwen3.5-35B-A3B-Q4_K_M.gguf"
TEMPLATE=
REASONING_FORMAT=deepseek
REASONING_MODE=off
MMPROJ="/var/lib/llama-cpp/models/mmproj-Qwen_Qwen3.5-35B-A3B-f16.gguf"
CONTEXT_SIZE=131072
```

### For Gemma 4 26B-A4B Vision MoE (AGX Orin 64GB):
```bash
MODEL="/var/lib/llama-cpp/models/google_gemma-4-26B-A4B-it-Q4_K_M.gguf"
TEMPLATE=
REASONING_FORMAT=deepseek
MMPROJ="/var/lib/llama-cpp/models/mmproj-google_gemma-4-26B-A4B-it-f16.gguf"
CONTEXT_SIZE=65536
TEMPERATURE=1.0
TOP_P=0.95
TOP_K=64
REPEAT_PENALTY=1.0
```

### For Qwen 3.8 27B Vision dense (AGX Orin 64GB; this GGUF needs llama.cpp b10419+):
```bash
MODEL="/var/lib/llama-cpp/models/Qwen3.8-27B-Q4_K_M.gguf"
TEMPLATE=
REASONING_FORMAT=deepseek
REASONING_MODE=off
MMPROJ="/var/lib/llama-cpp/models/mmproj-Qwen3.8-27B-f16.gguf"
CONTEXT_SIZE=65536
REPEAT_PENALTY=1.0
PRESENCE_PENALTY=1.5
```

`PRESENCE_PENALTY=1.5` is Qwen's documented non-thinking recommendation; leave
the key out entirely for any model that does not ask for it.

### For Qwen 3.5 27B Vision dense (AGX Orin 64GB):
```bash
MODEL="/var/lib/llama-cpp/models/Qwen_Qwen3.5-27B-Q4_K_M.gguf"
TEMPLATE=
REASONING_FORMAT=deepseek
MMPROJ="/var/lib/llama-cpp/models/mmproj-Qwen_Qwen3.5-27B-f16.gguf"
CONTEXT_SIZE=65536
```

### For Gemma 4 31B Vision (AGX Orin 64GB):
```bash
MODEL="/var/lib/llama-cpp/models/google_gemma-4-31B-it-Q4_K_M.gguf"
TEMPLATE=
REASONING_FORMAT=deepseek
MMPROJ="/var/lib/llama-cpp/models/mmproj-google_gemma-4-31B-it-f16.gguf"
CONTEXT_SIZE=65536
TEMPERATURE=1.0
TOP_P=0.95
TOP_K=64
REPEAT_PENALTY=1.0
```

Then restart:
```bash
sudo systemctl restart llama-server
```

### DAWN Configuration

When using Thinking mode, also update `dawn.toml`:
```toml
[llm.thinking]
mode = "enabled"
reasoning_effort = "medium"
budget_medium = 5000   # token budget for the effort chosen above
```

---

## Configuration Reference

### llama-server.conf Options

| Variable | Default | Description |
|----------|---------|-------------|
| `MODEL` | Qwen3-4B-Instruct | Path to GGUF model file |
| `TEMPLATE` | qwen3_chatml.jinja | Chat template file |
| `REASONING_FORMAT` | none | `none` for Instruct, `deepseek` for Thinking models |
| `MMPROJ` | *(empty)* | Path to multimodal projector GGUF (vision models only) |
| `CONTEXT_SIZE` | 65536 | Context window size. DAWN's prompt is about 29K tokens, so use at least 65536 (131072 for Presets F and J) |
| `BATCH_SIZE` | 768 | **Critical for quality** - do not reduce |
| `UNBATCH_SIZE` | 768 | Should match BATCH_SIZE |
| `GPU_LAYERS` | 99 | Layers to offload to GPU |
| `PORT` | 8080 | Server listen port |
| `HOST` | 127.0.0.1 | Server bind address |
| `REASONING_MODE` | *(unset)* | Optional. `on`/`off`/`auto` → `--reasoning`. Set `off` for any model whose template defaults thinking ON, or `content` comes back empty. Needs llama.cpp **b8287+** (where `--reasoning` was added) |
| `PRESENCE_PENALTY` | *(unset)* | Optional. Passed only when set, so omitting it keeps llama.cpp's 0.0 default. Qwen 3.8 wants `1.5` in non-thinking mode |

### Critical Parameters (affect quality)

After testing **31+ configurations**, these settings achieve best performance:

- **Batch Size:** 768 (84.8% quality vs 18% at 256)
- **Context:** at least 65536 (DAWN's prompt is about 29K tokens)
- **GPU Layers:** 99 (full offload)

**Do NOT reduce batch size** - quality drops dramatically.

---

## Prerequisites

- llama.cpp compiled and installed (`/usr/local/bin/llama-server`)
- Linux system with systemd
- CUDA drivers (for GPU acceleration)
- Root privileges for installation

---

## Installation

### Automatic Installation

```bash
chmod +x install.sh
sudo ./install.sh
```

The script will:
1. Create `llama` user and group
2. Set up directory structure
3. Install config, service, and logrotate files
4. Enable and start the service

### Manual Installation

1. Create the service user:
   ```bash
   sudo useradd --system --no-create-home --shell /usr/sbin/nologin llama
   sudo usermod -a -G video,render llama
   ```

2. Create directory structure:
   ```bash
   sudo mkdir -p /var/lib/llama-cpp/{models,templates,run}
   sudo mkdir -p /usr/local/etc/llama-cpp
   sudo mkdir -p /var/log/llama-cpp
   ```

3. Copy model and template files:
   ```bash
   sudo cp /path/to/model.gguf /var/lib/llama-cpp/models/
   sudo cp qwen3_chatml.jinja /var/lib/llama-cpp/templates/
   sudo cp qwen3_official.jinja /var/lib/llama-cpp/templates/  # Optional
   ```

4. Install config and service:
   ```bash
   sudo cp llama-server.conf /usr/local/etc/llama-cpp/
   sudo cp llama-server.service /etc/systemd/system/
   sudo cp llama-server /etc/logrotate.d/
   ```

5. Set permissions:
   ```bash
   sudo chown -R llama:llama /var/lib/llama-cpp /var/log/llama-cpp
   sudo chmod -R 755 /var/lib/llama-cpp /var/log/llama-cpp
   ```

6. Configure library path:
   ```bash
   sudo sh -c 'echo "/usr/local/lib" > /etc/ld.so.conf.d/llama-cpp.conf'
   sudo ldconfig
   ```

7. Enable and start:
   ```bash
   sudo systemctl daemon-reload
   sudo systemctl enable llama-server
   sudo systemctl start llama-server
   ```

---

## Service Management

```bash
# Status
sudo systemctl status llama-server

# Logs
sudo tail -f /var/log/llama-cpp/server.log
sudo tail -f /var/log/llama-cpp/error.log
sudo journalctl -u llama-server -f

# Restart (after config changes)
sudo systemctl restart llama-server

# Stop
sudo systemctl stop llama-server
```

---

## Testing

### Health Check
```bash
curl http://127.0.0.1:8080/health
```

### Quality Test
```bash
cd ../../llm_testing/scripts
python3 test_llm_quality_native.py     # tool-calling smoke test against :8080
```
It scores native tool calling out of 122. Every preset scores 110 or more at
temperature 0; see the [full results](#full-results-llamacpp-v111-b12977-2026-12-07).
To measure speed at DAWN's real prompt sizes, use `bench_prompt_sizes.py` in the same
directory.

---

## Troubleshooting

### Out of Memory

```
cudaMalloc failed: out of memory
```

**Solution:** Reboot to clear GPU memory fragmentation (Jetson-specific):
```bash
sudo reboot
```

### Low Quality (<70%)

Verify critical settings:
```bash
grep -E "BATCH_SIZE|CONTEXT_SIZE|MODEL" /usr/local/etc/llama-cpp/llama-server.conf
```

Should show:
- `BATCH_SIZE=768`
- `CONTEXT_SIZE` of at least `65536`
- Model ending in `Q4_K_M.gguf`

### Thinking Not Working

1. Check reasoning format:
   ```bash
   grep REASONING_FORMAT /usr/local/etc/llama-cpp/llama-server.conf
   # Should be: REASONING_FORMAT=deepseek
   ```

2. Check model is Thinking variant:
   ```bash
   grep MODEL /usr/local/etc/llama-cpp/llama-server.conf
   # Should contain "Thinking"
   ```

3. Check DAWN config (`dawn.toml`):
   ```toml
   [llm.thinking]
   mode = "enabled"
   ```

### GPU Access Issues

```bash
# Add llama user to GPU groups
sudo usermod -a -G video,render llama

# Verify GPU access
sudo -u llama ls -la /dev/nvidia*

# Check for CUDA errors
sudo journalctl -u llama-server | grep -i cuda
```

### Server Won't Start

```bash
# Port in use?
netstat -tulpn | grep 8080

# Model exists?
ls -lh /var/lib/llama-cpp/models/*.gguf

# Detailed logs
sudo journalctl -u llama-server -n 100
```

---

## Files

| File | Installed Location | Purpose |
|------|-------------------|---------|
| `llama-server.conf` | `/usr/local/etc/llama-cpp/` | Server configuration |
| `llama-server.service` | `/etc/systemd/system/` | Systemd service unit |
| `llama-server` | `/etc/logrotate.d/` | Log rotation config |
| `qwen3_chatml.jinja` | `/var/lib/llama-cpp/templates/` | Instruct chat template |
| `qwen3_official.jinja` | `/var/lib/llama-cpp/templates/` | Thinking chat template |

---

## Performance Comparison

### Local vs cloud

The comparison with Claude models used the retired `<command>` suite, so it was removed. It will be
redone with `llm_testing/quality`, which replays a real captured DAWN prompt through any provider.

### Power Mode Impact (Qwen3-4B baseline)

| Power Mode | GPU Clock | EMC Clock | tok/s | Relative |
|------------|-----------|-----------|-------|----------|
| MAXN (60W) | 1.3 GHz | 3.2 GHz | 35.5 | 1.0x |
| 30W | 612 MHz | 2.1 GHz | 10.4 | 0.29x |

**Always use MAXN for inference workloads:**
```bash
sudo nvpmodel -m 0 && sudo jetson_clocks
```

See `../../docs/LLM_INTEGRATION_GUIDE.md` for complete integration details.
