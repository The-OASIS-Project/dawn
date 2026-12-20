# CLAUDE.md

Guidance for Claude Code when working in this repository.

## Project Overview

D.A.W.N. (part of The OASIS Project) is a voice-controlled AI assistant daemon written in C/C++. Integrates Whisper ASR (CUDA), Piper TTS (ONNX), cloud + local LLMs (OpenAI/Claude/Ollama/llama.cpp), MQTT command/control, DAP2 satellites (RPi + ESP32), vision, extended thinking, a scheduler, and a plan-executor DSL for multi-step tool orchestration. Primary target: Jetson with CUDA. Also supports x86_64 server mode.

Before changing threads, locks, module boundaries or startup order, read `ARCHITECTURE.md` (layering rules,
lock ordering, threading model). It also has the subsystem breakdowns, data flow and module dependencies.

## ⚠️ THE PRIME DIRECTIVE: WE ALWAYS DO IT RIGHT. WE DON'T DO STOP-GAPS. ⚠️

**This rule outranks convenience, speed, and scope. It governs every other rule in this file.**

- **Do it right. Don't be lazy.** Every fix is the real fix, designed properly and phased properly.
  There is no "quick fix now, real fix later." Never propose a stop-gap, a band-aid, a workaround
  dressed up as a fix, or a degrade-instead-of-fix path as the plan. If the proper fix is large,
  **phase the proper fix**: every phase must be a piece of the final design, not something to rip
  out later.
- **DAWN is a public project.** Judge correctness against **every user's** accounts, configs,
  platforms, and hardware — never only the developer's. "It works on my setup" or "my account isn't
  affected" is not an argument. Other people run this.
- **Verify, don't assume.** Check claims against the code and against authoritative vendor
  documentation or live behavior, and reproduce a bug before calling it fixed. If you haven't
  verified something, say so plainly.
- **The smallest, most elegant solution is the best solution.** *"Perfection is achieved, not
  when there is nothing more to add, but when there is nothing left to take away."*
  (Antoine de Saint-Exupéry). The right fix is the least code that fully closes the real
  problem as asked. Before calling work done, take things away: every piece must earn its place
  against that problem, not against what reviews turned up along the way. A finding against code
  you added is a reason to question the addition, not to add more. Adjacent problems you find get
  listed for the developer, not folded in. Least code is still the real fix, never a band-aid at
  the symptom.
- **Real, reachable, practical.** Fix what a real user, or a real attacker against a real install,
  can hit today. Drop what needs a stack of unlikely conditions — don't fix it, and don't log it in
  TODO either: a theoretical TODO row is debt that never closes and buries the real items. Reachable
  includes anything an outsider can cause through content DAWN reads (email, web, SMS, documents),
  and any silent, irreversible outcome (data loss, a wrong action) even when rare. Justify each fix
  or drop in one sentence: who triggers it, and how, on a default install.
- **Count the conditions.** A finding is theoretical when it needs two or more unlikely things to
  line up: outside text that reaches the model *and* steers it *and* the model then misleading the
  user *and* the user approving without looking; two clients racing inside a few milliseconds; input
  no client sends. Drop it, with no TODO row, however serious its end state sounds. "Rare but
  irreversible" covers one likely trigger with a bad outcome, not a chain of unlikely ones. Cheap
  fixes for theoretical findings aren't built either: each is code to review, test and carry.
- **A burden is a bug (WWFD).** DAWN should feel like FRIDAY: usable, versatile, faster than doing it
  yourself. Security is a key feature, but a safeguard that makes a feature a pain to use has failed:
  nobody, the developer included, will use it, and an unused feature protects no one. Weigh usability
  and security together; neither wins by default. In practice:
  - **The common path is one natural reply.** "Allow it", "yes", "send it" does the thing. A guard
    that adds a round-trip, a dead end or a retry to the common case needs a different design.
  - **Judge guards together, not one by one.** Before adding a guard or accepting a reviewer's, walk
    the whole interaction with every guard in place: what the user says, what the model will
    actually call, in what order. Each guard can be reasonable alone and the stack unusable.
  - **A refused or failed call leaves nothing behind** that blocks the user's next step.
  - **Guard the effect, not the step before it.** Block where something is allowed, sent or changed,
    not a preview or a read that allows nothing.
  - **Push back on review findings** whose fix makes the common path worse; list them instead.
  - **A guard for a rare case never costs a real one.** Before keeping a fix for an obscure bug or
    attack, check every real input it touches. If it would refuse, rewrite or slow something a real
    user does (an emoji's joiner or a direction mark in a title, `<!--` in an honest description,
    a non-breaking space), take it out. One that changes nothing a real user does can stay.
- **When a real tradeoff exists,** lay the options out honestly, say what each one actually fixes,
  and recommend the proper one even when it's more work. Never quietly pick the easy option, and
  never pick the heavy one just to look thorough.

## Critical Rules — Always Follow

- **NEVER delete files.** Tell the developer which files to delete. Files may hold secrets or unrecoverable data.
- **Commits need an explicit OK; never push.** Propose the `git add` and the message, then run `git add`/`git commit` only after the developer approves that specific commit (approval doesn't carry to the next one). **Never `git push`** — the developer pushes.
- **Merge strategy: merge commits (not rebase), since 2026-08-18.** PRs land as merge commits, which **preserve each branch commit's original SHA on `main`** — so a commit hash is a durable reference: cite hashes freely in TODO.md and design docs. `PR #N` is still richer (diff + all commits + review threads + CI) when the review context matters, so prefer it there, but it's a preference now, not a correctness rule. (This reverses the old rebase-era "cite PRs, not branch hashes" convention — branch SHAs no longer die at merge.)
- **Feedback before implementation.** When the developer asks a question, provide analysis, trade-offs, and a recommendation *first*. Wait for explicit confirmation ("go ahead", "do it", "yes") before coding.
- **Format before committing.** Every change must pass the format check. The pre-commit hook enforces it on the staged content (`./format_code.sh --staged --check`); CI runs the full-tree `--check`.
- **GPL header on every new `.c`/`.cpp`/`.h`.** Template at the bottom of this file.
- **Adding a `dawn.toml` setting? Read `docs/CONFIGURATION_GUIDE.md` first.** It touches up to nine files. A setting that `config_write_toml()` doesn't emit is **silently deleted from the user's `dawn.toml`** on their next WebUI settings save — clean build, green tests, no warning. Already shipped four times. `config_to_json()` (GET) + `config_write_toml()` (persist) + `webui_config.c` POST handler always move together, and new sections go in `tests/test_config_roundtrip.c`'s `required[]`.
- **Never commit anything under `docs/private/`** (gitignored): `TODO.md`, `DONE.md`, unshipped design docs and plans, and `competitors/` (one file per competing project). TODO.md is developer-maintained. It is the list of open work: keep it under 140,000 characters and write rows as its header says (an open item, not a log). When an item ships, delete its row: the pull request is the record of what shipped. DONE.md is a frozen archive of work shipped before 2026-11-27 (much of it before pull requests were used); read it, never add to it.
- **Keep internal planning language out of committed text.** Code comments, build-file comments, and commit messages must stand on their own for a future reader who has none of our working context. So: no references to anything under `docs/private/` or any other untracked doc (they're not in the repo — the pointer dangles), and no internal roadmap shorthand like "Phase A/B/C" of some rollout (meaningless outside the session that coined it). State the substance directly instead — *what* the code does or why, not *where it sits* in our plan. A dated commit hash or a tracked-doc path is fine; a TODO row number or phase label is not.
- **Design doc commit policy**: commit design docs only when they describe shipped or in-flight code (implementation matches the doc substantially). Docs for planned-but-unstarted work and working/scratch docs live in `docs/private/` — the developer uses them as a local unimplemented-work reminder. To commit one, move it to `docs/` first. New working docs start in `docs/private/`. When unsure, ask.
- **`UPGRADING.md` is for action, not news.** Add a dated entry at the **top** (newest-first) only when someone upgrading an existing install must do something, or will hit something they need to understand: a manual step (edit config, run a command, re-auth, re-check settings a bug may have dropped), a changed default they may rely on, a removed/renamed setting still in their `dawn.toml`, a new dependency to install, or a one-time cost they'd otherwise take for a fault (a long first start, a rescan). Bug fixes, new features, improved behavior and migrations that need nothing from the user get **no entry**: git history and the PR cover them. Test: if "What you need to do" would be "Nothing", don't write it. Plain language, for a human running the update. It IS tracked and committed (unlike TODO.md/DONE.md).

## Untrusted content (prompt injection)

Prompt injection is not solvable inside the model: no frame, filter or prompt holds against a
determined attacker (adaptive attacks beat >90% of published defenses), and small local models
follow injected text far more readily. Safety comes from what a steered turn can reach.

- **Check vendor guidance first** (Anthropic, OpenAI, Qwen) before designing anything that puts
  outside text in front of a model.
- **Outside text goes in tool results only**, never the system prompt or the user's message
  (Anthropic: Claude is trained to distrust instructions there). Label its source; frame and
  neutralize it.
- **Gate in code, not prompts:** hard-block only where outside text in the turn meets an effect
  that is silent or irreversible and no human sees a DAWN-rendered summary first. Elsewhere prefer
  visible + undoable over refusal.
- Details, sources and the decision rule: `docs/PROMPT_INJECTION.md`.

## Build & Test

```bash
# Build (creates build-debug/)
cmake --preset debug
make -C build-debug -j8

# Run
LD_LIBRARY_PATH=/usr/local/lib ./build-debug/dawn

# Format
./format_code.sh --changed       # fast: only uncommitted/staged files (use during dev)
./format_code.sh --check --changed  # verify only changed files (local pre-commit; run AFTER build)
./format_code.sh                 # fix all files
./format_code.sh --check         # full-tree scan (what CI runs; walks the whole repo, slow)
./format_code.sh --staged --check  # the staged (index) content — what the pre-commit hook checks

# CI test suite (plain `make` does NOT rebuild test binaries — build tests-ci first)
make -C build-debug tests-ci
ctest --test-dir build-debug -L ci

# Single unit test (standalone binaries in tests/)
make -C build-debug test_<name>
./build-debug/tests/test_<name>
```

- Dependencies and setup: see `DEPENDENCIES.md` and `GETTING_STARTED.md`.
- x86_64 server mode: see `docs/GETTING_STARTED_SERVER.md`.
- Git hooks: `./install-git-hooks.sh` (one-time) installs both:
  - **pre-commit** — `format_code.sh --staged --check`; when source/build files are staged (`src/ include/ common/ tests/ benchmarks/ cmake/`, `CMakeLists.txt`, `*.cmake`) it also builds `tests-ci benches` and runs `ctest -L ci`.
  - **pre-push** — builds `tests-ci` and runs the `ci` suite (prefers `build-ci/`, the WebUI-off build).
  - Optional `pre-commit.local.hook` / `pre-push.local.hook` (gitignored) run as local extensions; a worktree uses the main checkout's when it has none of its own.

## Code Standards

Full standards in `CODING_STYLE_GUIDE.md` (read it before writing a new module or auditing style). Critical gotchas that differ from typical C:

- **Return codes**: `SUCCESS` (0) and `FAILURE` (1). **Never use negative returns** (no `-1`, no negative errno). Use error codes > 1 for specific errors.
- **Naming**: `snake_case` functions/vars, `UPPER_CASE` constants, typedef with `_t` suffix.
- **Memory**: prefer static allocation; always null-check after malloc; `free(ptr); ptr = NULL;`.
- **Functions**: soft target < 50 lines, inputs first / outputs last, clarity over line counts.
- **Comments**: Doxygen for public APIs; explain "why" not "what".
- **Formatting**: 3-space indent, 100-char lines, K&R braces, right-aligned pointers (`int *ptr`). Enforced by `.clang-format`.

### GPL File Header (required on every new source/header file)

```c
/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * By contributing to this project, you agree to license your contributions
 * under the GPLv3 (or any later version) or any future licenses chosen by
 * the project author(s).
 *
 * [Brief description of file purpose]
 */
```

## Thread Safety (non-obvious)

- **ASR models** (Whisper/Vosk): read-only; create separate recognizers per thread.
- **TTS engine**: mutex-protected (`tts_mutex`).
- **LLM endpoint**: handles concurrent HTTP requests.
- **Conversation history**: needs mutex for multi-client writes.
- **Local provider detection**: cached with mutex, 5-minute TTL.

## File Size Discipline

- **1,500+ lines (C) / 1,000+ (JS)**: flag as getting large.
- **2,500+ lines**: recommend splitting before adding features.
- **New feature in a large file**: propose creating a separate module instead.
- **Refactoring large files**: never attempt a full rewrite. Incremental extraction only — one feature at a time, keep original working, test after each step.

## Patterns

### Tool registration (modular — preferred for new tools)

Tools are self-contained modules in `src/tools/` with metadata, config, and callbacks. Register via `src/tools/tools_init.c` in `tools_register_all()`. The registry provides O(1) name/device/alias lookup via FNV-1a hash tables. See `src/tools/memory_tool.c` or `src/tools/calendar_tool.c` for a clean template. A tool's callback is `char *cb(const char *action, char *value, int *should_respond)`: set `*should_respond` to 1 and return an allocated string to hand the result to the model, or leave it 0 and return NULL when the tool handled the request itself. MQTT commands reach the same callbacks through the registry; `mosquitto_comms.c` has none of its own.

### Logging

```c
OLOG_INFO("System initialized");
OLOG_WARNING("Battery voltage low: %.2fV", voltage);
OLOG_ERROR("I2C communication failed: %d", error);
```

The macros are `OLOG_*` (`common/include/logging.h`), not `LOG_*`, which collide with syslog's level constants.

## Configuration Files

- `dawn.toml` — runtime config (LLM provider, ASR/TTS, audio, network, WebUI, scheduler, MQTT). See file for all sections.
- `dawn.h` — compile-time defaults: `APPLICATION_NAME`, `AI_NAME`. Other defaults (MQTT broker, etc.) live in `src/config/config_defaults.c`.
- `include/prompts.h` — every prompt and directive DAWN sends a model (the default persona, the voice-output directives, the ASR hint, system-prompt sections, extraction, research, compaction, jobs, briefings, messaging hints), one string-literal macro each so `-Wformat` checks the templates. Tool descriptions stay in their tool modules.
- `secrets.toml` — API keys / OAuth credentials. **Gitignored.** Never commit.

**Adding or changing a setting** — follow `docs/CONFIGURATION_GUIDE.md`. Two mechanisms exist: *tool-owned*
config (`config_section` + `config_writer` in `tool_metadata_t`, written back automatically by the tool
registry — prefer this for anything tool-specific, it has no round-trip hazard) and *global* config
(`dawn_config_t` + `config_parser.c`, where you must wire the writer yourself). Verify with
`tests/test_config_roundtrip.c`, then by saving an unrelated settings panel and confirming your section is
still in `dawn.toml`.

## Satellite Development

- **Tier 1 (Raspberry Pi)** — full satellite binary in `dawn_satellite/`. Build: `cd dawn_satellite && mkdir build && cd build && cmake .. && make -j8`. See `docs/DAP2_SATELLITE.md`.
- **Tier 2 (ESP32)** — Arduino-based, streams raw PCM over WebSocket. See `docs/WEBSOCKET_PROTOCOL.md` for the binary wire protocol.

## Development Lifecycle

1. **Plan** (non-trivial only) — plan mode for features touching multiple subsystems. Explore agent to understand, Plan agent to design, architecture-reviewer / ui-design-architect on the plan before exiting.
2. **Implement** — task tracking for multi-step work. Build + format + unit tests after each logical chunk.
3. **Review** — run relevant review agents in parallel on the diff. Consolidate findings, triage (fix / skip / ask), apply fixes, re-verify. Reviewers report findings with a realistic trigger; we act only on what's reachable.
4. **Test** — developer tests manually and reports. Fix issues found; adjacent bugs may warrant their own mini cycle.
5. **Document** — update or create the atlas design doc (`~/code/The-OASIS-Project/atlas/dawn/`) for significant features. Memory-subsystem docs land under `atlas/dawn/memory/`; everything else flat under `atlas/dawn/archive/`. Have architecture-reviewer verify the doc against code.
6. **Update planning docs** — delete the item's row from `docs/private/TODO.md` and remove any `§N` detail section; the pull request is the record of what shipped, so its description says what changed and why. When only part shipped, rewrite the TODO row to what is left. Never append status notes to a TODO row; the rules are at the top of that file.
7. **Close out the working docs** — every plan or design doc under `docs/private/` that the work used gets one of three outcomes before the work is called done; none is left behind with a stale status line:
   - **Delete**: the code, its comments, a tracked doc or the PR already carry everything in it (most step-by-step plans). List the file for the developer to delete.
   - **Merge**: it holds a few things the code can't say (a decision and its reason, a measurement, a rejected alternative, an outside system's behavior) and the design has a home doc. Move those notes into that doc (atlas, a tracked doc, or the still-open parent design in `docs/private/`), then list the file for deletion.
   - **Move**: it is the design record of a feature with no home doc. Rewrite it to what was built (status line, sections that changed or never shipped, no phase shorthand) and move it to atlas.

   When only part shipped, the doc stays, with its status line rewritten to what shipped (PR) and what is open. The pull request's description names where the notes went.
8. **Commit** — always **format before building**, so the bytes you compiled and tested are the bytes you commit (formatting rewrites code; compiling first verifies a draft you then discard). The verify order is `./format_code.sh --changed` → build → test → `./format_code.sh --check --changed` (changed-scope verify — never bare `--check`, which walks the whole tree). Then provide a single `git add` command and a commit message, and wait for the developer's OK before running them. **The developer pushes.**

## Code Review Workflow

Trigger phrases: "code review", "review my changes", "run the agents", "run the big three", "run all four", "run all five", "run all six", "full review", "what do the agents think?". The `/review` skill (`.claude/skills/review/SKILL.md`) implements this workflow.

1. Capture diff via `git status` + `git diff`.
2. Launch review agents in **parallel**. Their source is [atlas `claude-agents/`](https://github.com/The-OASIS-Project/atlas/tree/main/claude-agents), installed as user-level agents in `~/.claude/agents/` (a fresh clone of this repo won't have them); the agent gateway reads them from atlas for coding agents.

   **Size the round to the change** (one round per commit, step 5):
   - **Full set** (architecture, security, correctness, efficiency, standards, plus UI when present): a new module or subsystem, a schema change, anything touching auth, memory writes, outside-text framing, tool-call policy or the config writer.
   - **Big three plus correctness**: everything else of substance.
   - **One targeted reviewer on the delta**: fix rounds, review-bot follow-ups, doc commits with code examples. Never a full set for polish.

   The sets by name:
   - **Big three** (code review / run the big three): `architecture-reviewer`, `embedded-efficiency-reviewer`, `security-auditor` — **plus `correctness-reviewer` in every set** (the general-logic lens; it also checks non-literal format strings such as prompt templates, which `-Wformat` can't).
   - **All four** (run all four): above + `ui-design-architect` (when UI changes present).
   - **All five / all six** (full review / run all five / run all six): above + `coding-standards-auditor` — mandatory for large refactors, new modules, or pre-release audits.

   **Brief for the real install, not the worst case.** Give each reviewer the change and the install
   it runs on, and ask for findings that each name a realistic trigger: who does what, on a default
   install, in one sentence. Ask them to leave out what needs several unlikely things at once (the
   prime directive's "count the conditions"). Never hand them leading threat-model questions
   ("could a steered model…?", "what if two tabs…?"): a reviewer asked whether something could
   happen will find a way it could.
3. Synthesize into one table with severity and action. Triage on **reachability**, not the label (see the prime directive; count a finding's conditions before weighing its severity): **fix** what's reachable in practice, any severity, with the least code; **drop** what isn't — no TODO row — and say so in one line. Pre-existing issues the same way: fixed because they're real and reachable, not because they were found. When two reviewers disagree on a behavior, settle it with a test or a live check, not by picking one.
4. Apply the fixes; re-verify format and tests.
5. **One full review round per commit.** Code written *after* the last agent pass gets **one targeted reviewer** on that delta before the PR, however small: no reviewer has seen it otherwise. The reconnect-state bug on the music branch, and an out-of-bounds read in a calendar fix-of-a-fix, both reached the PR this way and were caught only by the bots. Never re-run the full set for polish.

## Benchmark Methodology — `recall_reach` ≠ leader entailment

LoCoMo/LongMemEval/ConvoMem measure different things depending on flags. The bench prints a `LEADER-COMPARABLE: YES|NO` banner and tags `leader_comparable` in the results JSON. Honor it.

- **`recall_reach`** — top-K provenance overlap. Internal diagnostic. **NEVER** quote alongside ByteRover/MemMachine/Hindsight/Mem0 — they publish LLM-judge generation, not retrieval reach.
- **`recall_generation`** — generate-and-judge. **Leader-comparable IF the Mem0 protocol is matched.** Required flags: `--memory-pipeline --generator-provider openai --generator-model gpt-4o-mini --judge-provider openai --judge-model gpt-4o-mini --prompt-style mem0 --with-source --exclude-categories 5`.

When writing a number for an external audience (atlas, X post, paper, README), confirm `leader_comparable: true` in the run's results JSON or DON'T compare to leaders. See `benchmarks/README.md` for full methodology. Historical benchmark numbers live in [`atlas/dawn/memory/STATE.md`](https://github.com/The-OASIS-Project/atlas/tree/main/dawn/memory) — reference that file rather than re-listing numbers in TODO.md.

## Design Docs

- **Active planning**: `docs/private/TODO.md` (master, gitignored; read it before picking up, planning or closing out work), plus per-feature docs: shipped/in-flight in `docs/` (e.g., `PHONE_SMS_DESIGN.md`, `DEEP_RESEARCH_DESIGN.md`), unstarted in `docs/private/`. Worktrees don't have `docs/private/`; read it from the main checkout.
- **Shipped work**: the merged pull requests (`gh pr list --state merged --search …`, `git log --merges --grep …`). `docs/private/DONE.md` (gitignored) is a frozen archive of what shipped before 2026-11-27; nothing is added to it.
- **Archived designs**: [atlas/dawn](https://github.com/The-OASIS-Project/atlas/tree/main/dawn) — shipped-feature design docs kept for historical reference. Memory subsystem under [`memory/`](https://github.com/The-OASIS-Project/atlas/tree/main/dawn/memory) (system design, injection filter, cat-2 temporal, reranker investigation, LoCoMo cat-3 profiling). Everything else flat under [`archive/`](https://github.com/The-OASIS-Project/atlas/tree/main/dawn/archive) — RAG, user auth, plan executor, scheduler, image search, CalDAV, email, etc.

## License

GPLv3 or later. Every new source file includes the GPL header block (see Code Standards above).

### Third-party attribution

Portions of the memory subsystem are adapted from [mem0ai/mem0](https://github.com/mem0ai/mem0) (Apache 2.0, © 2023 Taranjeet Singh) — see `NOTICE` and `DEPENDENCIES.md` (Architectural Influences). When you port or adapt code from Mem0, add a `/* Adapted from mem0ai/mem0 (Apache-2.0). See NOTICE. */` comment block at the point of use describing what was changed. Apache 2.0 §4 requires preserving the copyright notice and stating significant modifications — the per-file comment plus the central NOTICE/DEPENDENCIES entries satisfy both.
