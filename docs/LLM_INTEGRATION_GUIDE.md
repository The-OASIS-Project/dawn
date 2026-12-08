# DAWN LLM Integration Guide

## Overview

DAWN supports **four cloud providers** (OpenAI, Claude, Gemini, and OpenRouter — one key, hundreds of models from many vendors) and **local LLM** (llama.cpp or Ollama) for voice command processing. All configuration is done at runtime via `dawn.toml` — no recompilation needed to switch providers or models.

Local inference is production-ready for voice. The current figures come from one sweep of
every preset on 2026-12-07: llama.cpp v1.1.1 (b12977), Jetson AGX Orin 64GB at MAXN, every
preset at 64K context or more (`llm_testing/scripts/sweep_presets.py`).

**Local production model:** Qwen3.6-35B-A3B-Q4_K_M (MoE, ~3B active), llama-server Preset J
- **A turn at DAWN's real prompt size:** 0.86 s to the first token. A real turn is a cached
  30K-token prefix plus about 500 new tokens.
- **Generation:** 42.4 tok/s at 2K of context, 29.1 tok/s at 30K, the fastest of the presets.
- **A cache miss** at 30K costs about 32 s.
- **Native tool-calling smoke suite:** 110/122 at temperature 0 (115-119 at 0.7), with vision.

DAWN's prompt is about 29K tokens (median 29,302 over 1,163 production requests), so a
local model needs at least 64K of context.

On a smaller board, **Qwen3.5 4B** (Preset A2, vision) starts a turn in 0.65 s and holds
26.5 tok/s at 30K. It has not yet been measured on a 16GB Orin. The dense Qwen3 4B
(Preset A) slows to 13.9 tok/s at that context. Gemma 3 (formerly Presets A3 and C) was
removed: its chat template has no tool support.

Several models score a perfect 122 on the smoke suite: Gemma 4 26B-A4B (G), Gemma 4 31B (D),
Qwen3.6 27B (I) and Qwen3.8 27B (K). Of those, only G is fast enough for voice. The final pick
between J and G is made with `llm_testing/quality` on a real captured prompt.

> **Note on older figures in this document.** Sections below dated to the
> original 31-configuration campaign quote a **105-point** suite on an Orin
> **16GB**; current numbers use the 122-point native tool-calling suite on an AGX
> Orin **64GB**. The two are not directly comparable — a percentage move between eras can be
> the suite changing rather than the model. `services/llama-server/README.md`
> is the authoritative, current table.

---

## Quick Start

### Option 1: Cloud LLM — Recommended for Quality

**Best for:** Highest accuracy, fastest response, extended thinking support

1. Add your API key to `secrets.toml`:
```toml
openai_api_key = "sk-proj-..."
# Or for other providers:
# claude_api_key = "sk-ant-..."
# gemini_api_key = "AIza..."
```

2. Set provider and model in `dawn.toml`:
```toml
[llm]
type = "cloud"

[llm.cloud]
provider = "openai"    # "openai", "claude", "gemini", or "openrouter"

# Model lists for quick switching via WebUI or voice command
openai_models = ["gpt-6-luna", "gpt-6.1-terra", "gpt-6.2-sol", "gpt-6.2-astra"]
claude_models = ["claude-haiku-5-5", "claude-sonnet-5-5", "claude-opus-5-5", "claude-fable-5-2"]
gemini_models = ["gemini-4-hydrogen", "gemini-4-carbon", "gemini-4-argon"]
```

3. Run DAWN — it uses the model at the provider's `*_default_model_idx` (the first one when unset).

**Switch providers at runtime** via WebUI settings or voice command ("Switch to Claude").

---

### Option 2: Local LLM — Privacy / Offline

**Best for:** Offline capability, privacy, no API costs, responsive streaming

1. Start llama-server:
```bash
sudo systemctl start llama-server
```

2. Configure in `dawn.toml`:
```toml
[llm]
type = "local"

[llm.local]
endpoint = "http://127.0.0.1:8080"
provider = "auto"    # Auto-detects llama.cpp vs Ollama
# model = ""         # Optional — server may auto-select
```

3. Run DAWN — it connects to the local server.

**Performance** (Preset J, AGX Orin 64GB MAXN, llama.cpp v1.1.1):
- A turn at DAWN's ~29K-token prompt, from the cache: 0.86 s to the first token
- Generation: 29.1 tok/s at 30K of context (42.4 at 2K)
- A cache miss at 30K: ~32 s
- Cost: free

---

## Cloud Providers

### OpenAI

| Setting | Value |
|---------|-------|
| API Key | `secrets.toml`: `openai_api_key = "sk-proj-..."` |
| Endpoint | Default: `https://api.openai.com/v1` (configurable) |
| Models | gpt-6-luna, gpt-6.1-terra, gpt-6.2-sol, gpt-6.2-astra |
| Vision | Supported (enabled by default for cloud) |
| Tools | Native function calling |
| Thinking | Supported via `reasoning_effort` parameter (o-series and GPT-5) |

### Claude (Anthropic)

| Setting | Value |
|---------|-------|
| API Key | `secrets.toml`: `claude_api_key = "sk-ant-..."` |
| Endpoint | Default: `https://api.anthropic.com/v1` |
| Models | claude-haiku-5-5, claude-sonnet-5-5, claude-opus-5-5, claude-fable-5-2 |
| Vision | Supported |
| Tools | Native function calling |
| Thinking | Adaptive thinking sized by `output_config.effort` on current models; `budget_tokens` on models that take only budget thinking (`models.toml` `[thinking.anthropic]`) |

### Gemini (Google)

| Setting | Value |
|---------|-------|
| API Key | `secrets.toml`: `gemini_api_key = "AIza..."` |
| Endpoint | OpenAI-compatible endpoint (auto-configured) |
| Models | gemini-4-hydrogen, gemini-4-carbon, gemini-4-argon |
| Vision | Supported |
| Tools | Native function calling |
| Thinking | Supported via `reasoning_effort`, which Google maps to `thinking_level` (3.x) or `thinking_budget` (2.5); DAWN sends low/medium/high and never turns it off |

### OpenRouter (Provider)

[OpenRouter](https://openrouter.ai) is a single API that fronts models from
many vendors. It's a **first-class `provider` value** (not a mode): set
`provider = "openrouter"` and the main chat routes through OpenRouter with one
key. Its model list uses `vendor/model` IDs.

| Setting | Value |
|---------|-------|
| API Key | `secrets.toml`: `openrouter_api_key = "sk-or-..."` (get one at [openrouter.ai/keys](https://openrouter.ai/keys)) |
| Enable | `dawn.toml`: `[llm.cloud] provider = "openrouter"` |
| Endpoint | `https://openrouter.ai/api/v1` (fixed) |
| Models | `vendor/model` IDs, e.g. `anthropic/claude-haiku-5.5`, `openai/gpt-6-luna`, `google/gemini-4-hydrogen` |
| Vision / Tools / Thinking | Depend on the selected upstream model |

```toml
[llm.cloud]
provider = "openrouter"
# Curated shortlist shown in the WebUI/voice model switcher (vendor/model IDs):
openrouter_models = ["anthropic/claude-haiku-5.5", "openai/gpt-6-luna", "google/gemini-4-hydrogen"]
openrouter_default_model_idx = 0
```

> The background tasks (memory-extraction, compaction, silent-observe, scheduler)
> each follow their OWN provider setting — they do **not** inherit the main
> provider. To run one through OpenRouter, set that task's provider to
> `"openrouter"` and put a `vendor/model` slug in its normal model field
> (`compact_model`, `[llm.silent_observe] model`, `memory.extraction_model`);
> empty = the main OpenRouter default.
>
> *(A legacy `use_openrouter = true` config is auto-migrated to
> `provider = "openrouter"` at load and rewritten on the next settings save.)*

### Model Lists and Runtime Switching

Each provider has a configurable model list. The model at `*_default_model_idx` (the first when unset) is the default; users can switch via the WebUI settings panel or by voice ("Use GPT-5" / "Switch to Claude Opus").

```toml
[llm.cloud]
provider = "openai"

# Each list's *_default_model_idx entry is the default when switching to that provider
openai_models = ["gpt-6-luna", "gpt-6.1-terra", "gpt-6.2-sol", "gpt-6.2-astra"]
openai_default_model_idx = 0

claude_models = ["claude-haiku-5-5", "claude-sonnet-5-5", "claude-opus-5-5", "claude-fable-5-2"]
claude_default_model_idx = 0

gemini_models = ["gemini-4-hydrogen", "gemini-4-carbon", "gemini-4-argon"]
gemini_default_model_idx = 0

# Custom endpoint (empty = use provider's default URL)
# endpoint = ""
```

---

## Local LLM Setup (llama.cpp)

### Prerequisites

```bash
# Install llama.cpp (if not already installed)
git clone https://github.com/ggerganov/llama.cpp
cd llama.cpp
make GGML_CUDA=1

# Download optimal model
mkdir -p /var/lib/llama-cpp/models
cd /var/lib/llama-cpp/models
wget https://huggingface.co/Qwen/Qwen3-4B-Instruct-GGUF/resolve/main/Qwen3-4B-Instruct-2507-Q4_K_M.gguf
```

### Service Installation

The `services/llama-server/` directory contains systemd service files for automatic startup:

```bash
cd services/llama-server
sudo ./install.sh
```

This installs:
- `/usr/local/bin/llama-server` — Binary
- `/usr/local/etc/llama-cpp/llama-server.conf` — Configuration (optimized settings)
- `/etc/systemd/system/llama-server.service` — Systemd unit
- `/etc/logrotate.d/llama-server` — Log rotation

### Manual Start (for testing)

```bash
/usr/local/bin/llama-server \
    -m /var/lib/llama-cpp/models/Qwen3-4B-Instruct-2507-Q4_K_M.gguf \
    --gpu-layers 99 \
    -c 1024 \
    -b 768 \
    -ub 768 \
    -t 4 \
    --temp 0.7 \
    --top-p 0.9 \
    --top-k 40 \
    --repeat-penalty 1.1 \
    --flash-attn \
    --host 127.0.0.1 \
    --port 8080
```

### Local Provider Auto-Detection

DAWN auto-detects whether the local endpoint is llama.cpp or Ollama by probing the server:

```toml
[llm.local]
endpoint = "http://127.0.0.1:8080"    # llama.cpp default
# endpoint = "http://127.0.0.1:11434"  # Ollama default
provider = "auto"    # "auto", "ollama", "llama_cpp", or "generic"
model = ""           # Optional — server may auto-select
vision_enabled = false  # Enable for vision models (LLaVA, Qwen-VL)
```

Detection is cached with a 5-minute TTL (mutex-protected) to avoid repeated probes.

---

## Extended Thinking / Reasoning Mode

DAWN supports extended thinking across all providers — the LLM "thinks through" complex queries before responding. Thinking content is captured and shown in the WebUI debug panel.

### Configuration

```toml
[llm.thinking]
mode = "disabled"           # "disabled" or "enabled"
reasoning_effort = "medium" # "low", "medium", "high"

# Token budgets for each effort level
budget_low = 1024
budget_medium = 8192
budget_high = 16384
# NOTE: Budgets are clamped to 50% of model context size
```

### Provider-Specific Behavior

| Provider | Mechanism | Notes |
|----------|-----------|-------|
| OpenAI (o-series, GPT-5) | `reasoning_effort` parameter | Maps directly to low/medium/high |
| Claude | `output_config.effort` (adaptive) or `budget_tokens` | Adaptive where `models.toml` lists it; otherwise the token budget for the selected effort level |
| Gemini (2.5+) | `reasoning_effort` parameter | Google maps it to `thinking_level` (3.x) or `thinking_budget` (2.5). DAWN sends at least `low`, never off: 3.x can't turn thinking off, and Flash-Lite's own default (`minimal`) cuts tool loops short |
| Local (llama.cpp) | `budget_tokens` parameter | Works with models that support thinking (Qwen3, DeepSeek-R1) |

### Streaming with Thinking

When thinking is enabled, streaming responses include both thinking and text chunks. The WebUI shows thinking content in a collapsible debug section. Thinking blocks include a cryptographic signature for Claude (required for multi-turn conversations).

---

## Rate Limiting

DAWN includes a process-wide sliding window rate limiter to prevent 429 errors from cloud APIs.

```toml
[llm]
rate_limit_enabled = true   # Enable/disable rate limiting
rate_limit_rpm = 40         # Max cloud API requests per minute
```

- Gates all cloud call paths: chat completion, per-session config, and tool loop
- Uses interrupt-aware blocking — cancelled requests release their slot
- Local LLM calls bypass the rate limiter entirely
- Configurable via WebUI settings panel

---

## Tool Calling

DAWN uses native LLM tool calling (function calling) for all providers.

```toml
[llm.tools]
enabled = true              # native tool/function calling on (true) or off (false)
local_enabled = []          # Tools for local voice (empty = none; leave out for all non-dangerous)
remote_enabled = []         # Tools for WebUI/remote (empty = none; leave out for all non-dangerous)
```

Tools execute in parallel when the LLM requests multiple independent actions. Each tool has a safety classification that determines whether it can run without confirmation.

See **[TOOL_DEVELOPMENT_GUIDE.md](TOOL_DEVELOPMENT_GUIDE.md)** for writing new tools.

---

## Optimal Local LLM Settings (Tested)

### Qwen3-4B Q4 Parameters

After testing **31+ configurations**, these settings achieve optimal quality:

| Parameter | Value | Why |
|-----------|-------|-----|
| **Model** | Qwen3-4B-Instruct-2507-Q4_K_M.gguf | Best speed/quality balance |
| **Batch Size** | 768 | **CRITICAL:** 81.9% quality (vs 18% at 256) |
| **Context** | 1024 | **CRITICAL:** Required for quality (56% at 512) |
| **GPU Layers** | 99 | Offload everything to GPU |
| Temperature | 0.7 | No effect on quality (tested 0.5-1.0) |
| Top-K | 40 | No effect on quality (tested 20-100) |
| Top-P | 0.9 | No effect on quality (tested 0.8-0.95) |
| Repeat Penalty | 1.1 | No effect on quality (tested 1.0-1.3) |

**Key Finding:** After testing 19 parameters, **only batch size and context size matter**. All sampling parameters (temperature, top-k, top-p, repeat penalty) have **zero effect** on quality.

### Model Comparison: current (AGX Orin 64GB MAXN, llama.cpp v1.1.1)

"Turn" is the time to first token for a cached 30K-token prefix plus 500 new tokens, the
shape of a real DAWN turn. "Smoke" is the native tool-calling suite at temperature 0.

| Model | Preset | Turn @30K | Gen @30K | Smoke | Vision | Role |
|-------|--------|-----------|----------|-------|--------|------|
| **Qwen3.6 35B-A3B (MoE)** | J | **0.86 s** | **29.1 tok/s** | 110/122 | Yes | **Production** (64GB) |
| Qwen3.6 35B-A3B (MoE, unsloth UD) | J2 | 0.89 s | 27.3 tok/s | 116/122 | Yes | No gain over J |
| Qwen3.5 35B-A3B (MoE) | F | 0.88 s | 27.8 tok/s | 116/122 | Yes | Stable alt |
| Gemma 4 26B-A4B (MoE) | G | 1.76 s | 28.3 tok/s | 122/122 | Yes | Finalist |
| Qwen3-Coder-Next | H | 1.06 s | 26.4 tok/s | 119/122 | No | Coding, 256K ctx |
| Qwen3.5 4B | A2 | 0.65 s | 26.5 tok/s | 113/122 | Yes | Small hardware |
| Qwen3 4B Instruct | A | 0.87 s | 13.9 tok/s | 121/122 | No | Small, no vision |
| Qwen3.8 27B (dense) | K | 2.89 s | 7.0 tok/s | 122/122 | Yes | WebUI tier |
| Qwen3.6 27B (dense) | I | 3.00 s | 6.5 tok/s | 122/122 | Yes | WebUI tier |
| Qwen3.5 27B (dense) | E | 3.03 s | 6.5 tok/s | 119/122 | Yes | WebUI tier |
| Gemma 4 31B (dense) | D | 7.33 s | 5.3 tok/s | 122/122 | Yes | WebUI only |

Anything under ~25 tok/s is WebUI-only: too slow to keep up with streaming TTS for voice.
Quality at temperature 0.7 varies by several points from run to run, so a small gap between
models is noise. See `services/llama-server/README.md` for the full tables and the context
ladder.

The comparison with Claude models used the retired `<command>` suite and was removed. It will
be redone with `llm_testing/quality`, which replays a captured DAWN prompt through any
provider.

### Model Comparison — historical (Orin 16GB, 105-point suite)

Kept for provenance. Different hardware *and* a different suite, so these do
not line up with the table above.

| Model | Quality | TTFT | Speed | Recommendation |
|-------|---------|------|-------|----------------|
| **Qwen3-4B Q4** | **81.9%** | 116-138ms | 13.5 tok/s | Production *(at the time)* |
| Qwen2.5-7B Q4 | **85.7%** | 181-218ms | 9.8 tok/s | Quality-focused option |
| Llama-3.2-3B | **71.4%** | 92-108ms | 18.0 tok/s | Speed-focused option |
| Phi-3-mini | 41.9% | ? | ? | Poor instruction following |
| Qwen3-4B Q6 | 36.2% | ? | ? | Template issues (`<think>` loops) |

---

## Performance Comparison

| Metric | Cloud | Local (Qwen3.6 35B-A3B, Preset J) |
|--------|-------|-----------------------------------|
| **First token, typical turn** | provider-dependent | 0.86 s from the cache (~32 s on a miss) |
| **Generation** | provider-dependent | 29.1 tok/s at DAWN's prompt size |
| **Offline?** | No | Yes |
| **Privacy** | Data sent to API | Fully local |
| **Cost** | ~$0.01-0.02 each | Free |
| **Thinking** | All providers | llama.cpp (Qwen3, DeepSeek-R1) |

---

## Complete Configuration Reference

All LLM settings in `dawn.toml`:

```toml
[llm]
type = "cloud"                  # "cloud" or "local"
max_tokens = 16384              # Reply ceiling; a streamed reply that reasons gets more by effort
compact_soft_threshold = 0.60   # Async background compaction trigger
compact_hard_threshold = 0.85   # Blocking compaction trigger (safety net)
compact_use_session = true      # Use session's LLM for compaction
compact_provider = ""           # Dedicated compaction provider (claude/openai/gemini/openrouter/local)
compact_model = ""              # Dedicated compaction model (e.g., claude-haiku-5-5)
rate_limit_enabled = true       # Throttle cloud API calls
rate_limit_rpm = 40             # Max requests per minute

[llm.cloud]
provider = "openai"             # "openai", "claude", "gemini", or "openrouter"
endpoint = ""                   # Custom endpoint (empty = provider default)
vision_enabled = true           # Cloud models support vision by default

openai_models = ["gpt-6-luna", "gpt-6.1-terra", "gpt-6.2-sol", "gpt-6.2-astra"]
openai_default_model_idx = 0
claude_models = ["claude-haiku-5-5", "claude-sonnet-5-5", "claude-opus-5-5", "claude-fable-5-2"]
claude_default_model_idx = 0
gemini_models = ["gemini-4-hydrogen", "gemini-4-carbon", "gemini-4-argon"]
gemini_default_model_idx = 0

[llm.local]
endpoint = "http://127.0.0.1:8080"
model = ""
provider = "auto"               # "auto", "ollama", "llama_cpp", "generic"
vision_enabled = false

[llm.tools]
enabled = true              # native tool/function calling on (true) or off (false)

[llm.thinking]
mode = "disabled"               # "disabled" or "enabled"
reasoning_effort = "medium"     # "low", "medium", "high"
budget_low = 1024
budget_medium = 8192
budget_high = 16384
```

API keys go in `secrets.toml` (separate file, mode 0600):
```toml
openai_api_key = "sk-proj-..."
claude_api_key = "sk-ant-..."
gemini_api_key = "AIza..."
```

Environment variable overrides are available for all settings. Pattern: `DAWN_<SECTION>_<KEY>` (e.g., `DAWN_LLM_TYPE`, `DAWN_LLM_CLOUD_PROVIDER`). API keys use: `OPENAI_API_KEY`, `ANTHROPIC_API_KEY`, `GEMINI_API_KEY`, `OPENROUTER_API_KEY`.

---

## Troubleshooting

### Local LLM Issues

**Problem:** Low quality (<70%)
- **Check:** Batch size must be 768+
- **Check:** Context size must be 1024+
- **Fix:** Update `llama-server.conf` with optimal settings

**Problem:** Out of memory errors
```
cudaMalloc failed: out of memory
```
- **Cause:** Memory fragmentation (Jetson specific)
- **Fix 1:** Reboot to clear fragmentation
- **Fix 2:** Reduce batch size to 512 (quality drops to ~28%)

**Problem:** Server won't start
- **Check:** Port 8080 not already in use: `netstat -tulpn | grep 8080`
- **Check:** Model file exists: `ls -lh /var/lib/llama-cpp/models/*.gguf`
- **Check:** Logs: `journalctl -u llama-server -f`

### Cloud LLM Issues

**Problem:** API errors (401 Unauthorized)
- **Fix:** Check API key in `secrets.toml` matches the active provider

**Problem:** Rate limiting (429 Too Many Requests)
- **Fix:** DAWN has a built-in rate limiter (`rate_limit_rpm`, default 40). Lower the value if still hitting limits, or check if multiple DAWN instances share the same API key.

**Problem:** Unknown cloud provider error
- **Fix:** `provider` must be `"openai"`, `"claude"`, `"gemini"` or `"openrouter"` (case-sensitive)

---

## Testing & Validation

### Quality Test

To choose a chat model (cloud or local) or compare prompt wording, use the LLM quality suite: it replays
DAWN's own captured requests against each model, checks what the model did and said, and reports
quality, time to first token and cost under a decision rule fixed in advance. See
`llm_testing/quality/README.md`. A local model is captured as `local:<model>`, for example:

```bash
QUALITY_MODELS="local:/var/lib/llama-cpp/models/<model>.gguf" \
  scripts/quality_capture_all.sh llm_testing/quality/captures
python3 -m llm_testing.quality run --captures llm_testing/quality/captures/capture-XXXX \
  --runs 3 --workers 1 --out local.json
```

Run a local model with `--workers 1`: requests in parallel on one llama.cpp slot evict each other's
cached prompt, so time to first token would measure that, not the model.

`llm_testing/scripts/test_llm_quality.py` scores the `<command>` text format DAWN no longer uses, so
its scores don't apply to current DAWN. The llama-server speed scripts still run it as a fixed
prompt for timing.

### Speed Test

```bash
cd llm_testing/scripts
./test_single_model.sh Qwen3-4B-Instruct-2507-Q4_K_M.gguf
```

### Test Results Archive

Complete testing methodology and results:
- **Location:** `llm_testing/results/`
- **Config search:** 7 batch sizes tested, found batch 1024→768 breakthrough
- **Fine-tuning:** 19 parameters tested, only batch/context matter

---

## References

- **llama.cpp:** https://github.com/ggerganov/llama.cpp
- **Qwen3-4B Model:** https://huggingface.co/Qwen/Qwen3-4B-Instruct-GGUF
- **OpenAI API:** https://platform.openai.com/docs/api-reference
- **Claude API:** https://docs.anthropic.com/en/docs
- **Gemini API:** https://ai.google.dev/docs
- **Tool Development:** [TOOL_DEVELOPMENT_GUIDE.md](TOOL_DEVELOPMENT_GUIDE.md)
- **Test Scripts:** `llm_testing/scripts/`
- **Service Files:** `services/llama-server/`
