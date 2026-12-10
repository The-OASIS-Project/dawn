# DAWN Dependencies

This document tracks all third-party dependencies used by the DAWN project.

## WebUI (JavaScript)

| Library | Version | License | Source | Description |
|---------|---------|---------|--------|-------------|
| marked.js | 15.0.12 | MIT | [GitHub](https://github.com/markedjs/marked) | Markdown parser |
| DOMPurify | 3.3.1 | Apache 2.0 / MPL 2.0 | [GitHub](https://github.com/cure53/DOMPurify) | XSS sanitizer |
| Chart.js | 4.4.1 | MIT | [GitHub](https://github.com/chartjs/Chart.js) | Charts in the visual-render tool (loaded into a sandboxed iframe) |
| qrcode-generator | 2.0.4 | MIT | [GitHub](https://github.com/kazuhikoarase/qrcode-generator) | QR code generation for satellite pairing in the admin UI |

**Local copies**: `www/js/vendor/` (`marked.min.js`, `purify.min.js`, `chart.umd.js`, `qrcode-generator-v2.0.4.js`)

## WebUI (Fonts)

| Font | License | Source | Files |
|------|---------|--------|-------|
| IBM Plex Mono | SIL OFL 1.1 | [GitHub](https://github.com/IBM/plex) | `IBMPlexMono-Regular.woff2`, `IBMPlexMono-Medium.woff2` |
| Source Sans 3 | SIL OFL 1.1 | [GitHub](https://github.com/adobe-fonts/source-sans) | `SourceSans3-Regular.woff2`, `SourceSans3-Medium.woff2` |

**Local copies**: `www/fonts/`

## C/C++ Libraries

### Core Dependencies (Required)

| Library | License | Purpose |
|---------|---------|---------|
| json-c | MIT | JSON parsing |
| libcurl | MIT/X | HTTP client for API calls |
| OpenSSL | Apache 2.0 | Cryptography, TLS |
| libmosquitto | EPL/EDL | MQTT client |
| libwebsockets | MIT | WebSocket server for WebUI |
| pthread | LGPL | Threading |
| MuPDF | AGPL-3.0 (dual-licensed AGPL/commercial) | PDF text extraction for document upload; decoding album covers for their thumbnails (`src/audio/music_art_thumb.c`) |
| libzip | BSD-3-Clause | DOCX ZIP archive reading |
| libsodium | ISC | Encrypted credential/token storage (crypto_secretbox) |
| libical | LGPL 2.1 / MPL 2.0 | iCalendar parsing, RRULE expansion, timezone handling |
| libjpeg (libjpeg-turbo) | IJG / BSD-3-Clause / Zlib | Writing album art thumbnails (`src/audio/music_art_thumb.c`). Already a MuPDF dependency; linked directly for this. Install: `sudo apt install libjpeg-dev`. Without it (or MuPDF) thumbnails are off and full covers are served. |
| GMime 3 (≥ 3.2) | LGPL 2.1 | Reading email: MIME parts, transfer encodings, charsets, address and RFC 2047/2231 header decoding (`src/tools/email_mime.c`, the only file that uses it). Required when the email tool is built (`DAWN_ENABLE_EMAIL_TOOL`, on by default). Brings `gobject-2.0`/`gio-2.0` and makes GLib a direct dependency. Install: `sudo apt install libgmime-3.0-dev` (runtime `libgmime-3.0-0`). It parses mail from any sender, so watch it for security updates. |
| libxml2 | MIT | XML parsing (CalDAV PROPFIND/REPORT responses) |
| freetype2 | FreeType (BSD-like) | MuPDF font rendering dependency |
| harfbuzz | MIT | MuPDF text shaping dependency |
| libmujs-dev, libgumbo-dev, libopenjp2-7-dev, libjbig2dec0-dev | Various (MIT/LGPL/BSD) | MuPDF static link dependencies |
| libstemmer (Snowball) | BSD-3-Clause | Porter2 stemming for BM25 keyword indexing (`src/memory/memory_stem.c`). Install: `sudo apt install libstemmer-dev`. |
| libgit2 (≥ 1.6) | GPLv2-with-linking-exception (GPL-compatible) | In-process git client for the coding-harness code-projects feature. The CMake *option* `DAWN_ENABLE_CODE_PROJECTS` defaults OFF, but the **default/full/debug presets enable it**, so it's a hard build dep for those builds; the installer therefore builds libgit2 **by default** (set `INSTALL_LIBGIT2=false ./scripts/install.sh` to skip for the local/server/ci presets). **Jammy apt ships 1.1 — too old**; built from source with the OpenSSL HTTPS backend (SSH off) — see `install_libgit2` in `scripts/lib/libs.sh`. |
| SQLite3 | Public domain | All persistent state: `auth.db` (users, conversations, memory, scheduler, tool results), the music DB |
| libuuid (util-linux) | BSD-3-Clause | Plex client identifier generation |
| ncurses | X11/MIT-style | Terminal UI (`--tui`; optional, disabled when not found) |
| Abseil | Apache 2.0 | Required by WebRTC Audio Processing (AEC3) when that is built |
| mosquitto | EPL/EDL | MQTT broker (runtime dependency) |

### Audio Processing

| Library | License | Purpose |
|---------|---------|---------|
| PulseAudio | LGPL 2.1+ | Audio capture/playback |
| ALSA (libasound) | LGPL 2.1+ | Audio capture/playback (selected at runtime alongside PulseAudio) |
| libsndfile | LGPL 2.1+ | Linked by the daemon build (required to link; no DAWN source currently calls it) |
| libmpg123 | LGPL 2.1 | MP3 decoding for music playback (`DAWN_ENABLE_MP3`, on by default; optional) |
| libvorbis / libvorbisfile | BSD-3-Clause | Ogg Vorbis decoding for music playback (`DAWN_ENABLE_OGG`, on by default; optional) |
| FLAC | BSD-3-Clause | FLAC audio decoding |
| Opus | BSD-3-Clause | Audio codec for WebUI streaming |
| libsamplerate | BSD-2-Clause | Sample rate conversion |
| WebRTC Audio Processing | BSD-3-Clause | AEC3 echo cancellation (optional) |

### Speech Recognition (ASR)

| Library | Version | License | Purpose |
|---------|---------|---------|---------|
| whisper.cpp | - | MIT | Default ASR engine (CUDA on Jetson); git submodule |
| Vosk | - | Apache 2.0 | Legacy streaming ASR, optional (`-DENABLE_VOSK=ON`, off by default) |
| Kaldi | - | Apache 2.0 | Vosk dependency (only with Vosk) |

### Text-to-Speech (TTS)

| Library | License | Purpose |
|---------|---------|---------|
| Piper | MIT | Neural TTS engine (its C++ core is vendored in `third_party/piper`, see below) |
| ONNX Runtime | MIT | ML inference for Piper, and also the Silero VAD and the local (`onnx`) embedding provider |
| piper-phonemize | MIT | Text-to-phoneme conversion |
| spdlog / fmt | MIT | Logging libraries Piper links against |
| espeak-ng | GPL 3.0 | Phonemizer backend |

### Vendored in the repository (`third_party/`)

Carried as source, not linked from the system. Versions, upstream links and the changes DAWN
made are in [third_party/README.md](third_party/README.md).

| Library | License | Purpose |
|---------|---------|---------|
| nlohmann/json 3.11.2 | MIT | JSON in Piper's voice config (`json.hpp`) |
| tomlc99 | MIT | Parsing `dawn.toml`, `secrets.toml` and `models.toml`; also the satellite's config |
| tinyexpr | Zlib | The calculator tool's expression evaluator |
| utf8-cpp | Boost Software License 1.0 | UTF-8 handling in Piper |
| Piper (C++ core) | MIT | Text-to-audio over ONNX Runtime |
| Vosk API header | Apache 2.0 | Builds with Vosk only |
| Unity 2.6.3 | MIT | Unit-test framework |

### CUDA (Jetson Only)

| Library | License | Purpose |
|---------|---------|---------|
| cuBLAS | NVIDIA EULA | Matrix operations |
| cuSPARSE | NVIDIA EULA | Sparse matrix operations |
| cuSOLVER | NVIDIA EULA | Linear algebra |
| cuRAND | NVIDIA EULA | Random number generation |

### ESP32 Satellite Firmware (Tier 2, vendored)

Arduino-ecosystem libraries (WebSockets, ArduinoJson, Adafruit GFX/ST7789/NeoPixel) are listed in
`dawn_satellite_arduino/README.md`. The OTA device-apply path adds one **vendored** dependency:

| Library | License | Purpose |
|---------|---------|---------|
| TweetNaCl | Public domain | Ed25519 signature verification of the OTA manifest on the ESP32 (`crypto_sign_ed25519_tweet_open`; bundles SHA-512). Dropped into `dawn_satellite_arduino/tweetnacl.{c,h}` unmodified from upstream (<https://tweetnacl.cr.yp.to/>). Verify-only; the sketch supplies the `randombytes()` stub. Chosen over mbedTLS because Ed25519 isn't enabled in the stock arduino-esp32 mbedTLS config. |

## Build Tools

| Tool | Version | Purpose |
|------|---------|---------|
| CMake | 3.21+ (3.28+ for ONNX Runtime build) | Build system |
| Meson | 0.63+ | WebRTC AEC build |
| GCC/G++ | 11+ | C/C++ compiler |
| pkg-config | - | Library discovery |
| arduino-cli | 1.5+ | ESP32 Tier-2 satellite firmware build (`dawn_satellite_arduino/build-esp32.sh`, local + CI) |

## Optional Commercial APIs

| Service | Purpose | Selection | Notes |
|---------|---------|-----------|-------|
| OpenAI | Cloud LLM | `[llm.cloud] provider = "openai"` | Sign up at openai.com |
| Anthropic Claude | Cloud LLM | `[llm.cloud] provider = "claude"` | Sign up at anthropic.com |
| Google Gemini | Cloud LLM | `[llm.cloud] provider = "gemini"` | Sign up at ai.google.dev |
| **OpenRouter** | First-class cloud provider fronting hundreds of models from many vendors through one key | `[llm.cloud] provider = "openrouter"` | Sign up at openrouter.ai. Key in `secrets.toml` under `openrouter_api_key` (or `OPENROUTER_API_KEY` env). No new build deps (reuses the existing OpenAI and Claude request/SSE paths). |
| **Tavily** | LLM-optimized web search + URL extract (opt-in alternative to local SearXNG + FlareSolverr) | `[search] engine = "tavily"` and/or `[url_fetcher] fallback = "tavily"` | Sign up at tavily.com — free tier 1000 calls/month. Key in `secrets.toml` under `tavily_api_key` (or `TAVILY_API_KEY` env). No new build deps (uses existing libcurl + json-c). |
| **Charles Schwab** | Live stock quotes + read-only portfolio (the `stocks` tool) | Set `[secrets.schwab]` `client_id`/`client_secret`, then `dawn-admin schwab auth` | Requires a Schwab developer app (developer.schwab.com) with the Market Data + Accounts/Trading products and a registered HTTPS loopback callback. OAuth 2.0; tokens stored encrypted. Refresh token expires every 7 days (re-run `dawn-admin schwab auth`). No new build deps (reuses `oauth_client` + libcurl + json-c). See [SCHWAB_SETUP.md](docs/SCHWAB_SETUP.md). |
| **YouTube Data / Analytics / Reporting APIs** | The `youtube` tool: your channel's analytics (read-only OAuth) and public channel data | Enable the three APIs in Google Cloud, reuse `[secrets.google]`, then `dawn-admin youtube auth`; optional `youtube_api_key` for public lookups | Read-only scopes only (`youtube.readonly`, `yt-analytics.readonly`, `yt-analytics-monetary.readonly`). Data API quota 10,000 units/day per project. No new build deps (reuses `oauth_client` + libcurl + json-c). See [YOUTUBE_SETUP.md](docs/YOUTUBE_SETUP.md). |

### Security note on API keys via environment variables

All API key environment variables (`OPENAI_API_KEY`, `ANTHROPIC_API_KEY`, `GEMINI_API_KEY`, `TAVILY_API_KEY`, etc.) are subject to standard process-environment risks: they appear in `/proc/$PID/environ` (owner-readable on Linux), can be captured by core dumps, and may leak through diagnostic tooling. For production deployments, prefer `secrets.toml` with `chmod 600` over env-var configuration. DAWN's log redaction (`ENV_SECRET` macro) prevents the key value from appearing in INFO logs but cannot prevent leakage through the kernel or third-party tooling.

## Model Files (Not Libraries)

These are model files required at runtime, not source dependencies:

- `models/whisper.cpp/` - Whisper ASR models (`ggml-<size>.bin`; `[asr] model`, default `base`)
- `models/*.onnx` - Piper TTS voice models (each with its `.onnx.json` and licence file)
- `models/silero_vad_16k_op15.onnx` - Silero voice-activity detection
- `models/embeddings/` - local embedding model + `vocab.txt` for memory and document search (default `bge-small-en-v1.5-int8.onnx`; not needed with the `ollama` or `openai` embedding provider)
- `models/vosk-model/` - Vosk English model (only with `-DENABLE_VOSK=ON`)

## License Compatibility

All dependencies are compatible with GPLv3:
- MIT, BSD, Apache 2.0 - Permissive, GPL-compatible
- LGPL (incl. GMime, libical) - Compatible when dynamically linked; `src/audio/pulse_stream.c`, adapted from libpulse, is used under the GPLv3+ (LGPL-2.1 §3)
- EPL (Mosquitto) - Compatible via explicit dual-license (EDL)
- espeak-ng GPL 3.0 - Same license as project
- AGPL-3.0 (MuPDF) — Compatible, project is GPLv3
- ISC (libsodium) — Permissive, GPL-compatible
- Public domain (SQLite) — No restrictions

The Apache 2.0 licence text that the Mem0 attribution (below, and `NOTICE`) refers to is in `LICENSES/Apache-2.0.txt`.

## Updating Dependencies

### WebUI Libraries
```bash
# marked.js
curl -sL "https://cdn.jsdelivr.net/npm/marked@latest/marked.min.js" -o www/js/vendor/marked.min.js

# DOMPurify
curl -sL "https://cdn.jsdelivr.net/npm/dompurify@latest/dist/purify.min.js" -o www/js/vendor/purify.min.js
```

### System Libraries
System libraries should be updated through the package manager (apt on Ubuntu/Debian).

See `GETTING_STARTED.md` for full installation instructions.

## Architectural Influences

Listed for attribution because portions of DAWN's design or code (algorithms, prompt text, scoring formulas, an adapted source file) come from them; see `NOTICE`.

| Project | License | Source | Adapted into |
|---------|---------|--------|--------------|
| [PulseAudio](https://gitlab.freedesktop.org/pulseaudio/pulseaudio) `src/pulse/simple.c` | LGPL 2.1+ (used under GPLv3+) | © 2004-2009 Lennart Poettering, © 2006-2007 Pierre Ossman for Cendio AB | `src/audio/pulse_stream.c`: the PulseAudio backend's blocking stream, adapted from `pa_simple` so a stream on a named device stays on it (`PA_STREAM_DONT_MOVE`). See `NOTICE`. |
| [mem0ai/mem0](https://github.com/mem0ai/mem0) | Apache 2.0 | © 2023 Taranjeet Singh | Memory subsystem: BM25 sigmoid normalization (`memory_bm25_*`), extraction prompt specificity rules (`MEMORY_EXTRACTION_PROMPT_TEMPLATE`), additive scoring composition pattern. Per-file `Adapted from mem0ai/mem0` comments mark the borrowing point of use. See `NOTICE` for the full attribution, summary of changes (including deliberate non-adoptions: no-echo rule and spread-attenuated entity boost), and rationale for deviations. See [atlas/dawn/memory/MEM0_ARCHITECTURAL_PARITY.md](https://github.com/The-OASIS-Project/atlas/blob/main/dawn/memory/MEM0_ARCHITECTURAL_PARITY.md) for the planning context (sealed historical reference for the closed program, archived 2026-05-17). |
