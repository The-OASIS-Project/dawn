# LLM Subsystem

Source: `src/llm/`, `include/llm/`. The sentence buffer (`common/src/utils/sentence_buffer.c`) lives in the common library because it is also used by Tier 1 satellites.

Part of the [D.A.W.N. architecture](../../../ARCHITECTURE.md) — see the main doc for layer rules, threading model, and lock ordering.

---

**Purpose**: Large Language Model integration with streaming support.

## Architecture Pattern: Strategy + Observer

- **Strategy**: multiple LLM providers (OpenAI, Claude, Gemini, OpenRouter, local) via a unified interface.
- **Observer**: streaming responses notify the sentence buffer for real-time TTS.

## Key Components

- **llm_interface.c/h**: LLM abstraction layer
   - `llm_resolved_config_t` struct: provider-agnostic config for one call
   - `llm_init()`: initialize selected provider
   - `llm_chat_completion_with_config()`: send message, get complete response (blocking)
   - `llm_chat_completion_streaming_with_config()`: send message, stream response chunks
   - Sends a request to the provider its resolved config names (see [Provider selection](#provider-selection); `llm_selection.c` decides which)

- **llm_openai.c/h**: OpenAI API implementation
   - Supports the GPT-6 family, the GPT-5 series, GPT-4o, GPT-4 (gpt-5.4 and later, and gpt-6, on
     the Responses API)
   - Supports llama.cpp local server (OpenAI-compatible endpoint)
   - Supports Ollama with runtime model switching
   - Supports Google Gemini Helium, Gemini 4, 3 and 2.5 (via OpenAI-compatible endpoint, whose
     `reasoning_effort` Google maps to each model's thinking level)
   - Both blocking and streaming modes
   - Conversation history management
   - Extended thinking support (reasoning_effort for OpenAI/Gemini models); the reply
     ceiling follows the effort as for Claude (below)

- **llm_claude.c/h**: Claude API implementation
   - Supports Claude Fable 5.x, Opus/Sonnet 5.6, Haiku 5.5 and earlier; a model's thinking modes,
     efforts and max output come from `models.toml [thinking.anthropic]`
   - Streaming support
   - Different API format than OpenAI (Messages API)
   - Adaptive thinking by effort, or a configurable token budget on the models that take one
   - A streamed reply that thinks gets `max_tokens` by its effort, up to the model's max
     output (`llm_reply_max_tokens`, also used by OpenAI Responses and Chat Completions);
     a call that isn't streamed keeps `[llm] max_tokens`.  Every cloud request's ceiling is then
     held to the room the context window leaves (`llm_context_fit_reply`)
   - Full thinking content visibility (unlike OpenAI/Gemini)

- **llm_streaming.c/h**: Streaming response handler
   - Manages Server-Sent Events (SSE) connections
   - Buffers and parses incoming chunks
   - Notifies sentence buffer for TTS integration

- **sse_parser.c/h**: Server-Sent Events parser
   - Parses SSE format: `data: {...}\n\n`
   - Extracts JSON content from events
   - Handles partial events across network chunks

- **`common/src/utils/sentence_buffer.c`, `common/include/utils/sentence_buffer.h`**: Sentence boundary detection (shared with satellite)
   - Buffers streaming text until complete sentence
   - Detects sentence boundaries (`.`, `!`, `?`), bullets, numbered lists, `:\n`, `\n\n`
   - Sends complete sentences to TTS for natural phrasing
   - Reduces perceived latency (speak while generating)

- **llm_command_parser.c/h**: system-prompt pieces
   - Builds and caches the system instructions (reply rules, tool rules when tools are on)
   - The persona (its values and voice halves, the effective persona) and the TOOL DEFAULTS
     line (location, units, timezone); drops a stored copy of a built-in persona
   - Whether vision is on for the session's LLM type
   - The effective voice-output directives (local and WebUI) and the ASR disambiguation hint

- **llm_rate_limit.c/h**: Cloud API rate limiter
   - Process-wide sliding window throttle (default 40 RPM, configurable)
   - Gates all cloud LLM call paths; local providers bypass
   - Interrupt-aware blocking (wakes on shutdown signal)

## Provider selection

A cloud API key is used for chat only for the provider the user selected
(`src/llm/llm_selection.c`). DAWN never substitutes another vendor and never guesses
one; when a selection can't run, the user is told why.

| `[llm] type` | `[llm.cloud] provider` | Its key | Result |
|---|---|---|---|
| `local` | any | any | The local LLM |
| `cloud` | named | present | That provider |
| `cloud` | named | missing | Refused: "Gemini is selected, but it has no API key. Add one in Settings, or pick another provider." |
| `cloud` | empty (not selected) | any | The local LLM; no key is used |

The same rule holds for a conversation's own selection (the WebUI picker,
`switch_llm`, a channel's panel, the TUI), for briefings and for jobs. Which providers
have a key may be shown (`llm_provider_has_key`), never used to choose one.

- **No selection is a value, not a flag.** A session or conversation with no
  selection of its own carries `type = LLM_UNDEFINED` and follows the default; its
  conversation row stores empty `llm_type`, `cloud_provider` and `model` (its
  reasoning settings are kept). A separate "follows the default" flag was tried and
  failed three ways: the setters' read-modify-write copied it, the per-turn config
  overwrote it, and the row writers froze concrete values over it. A value has
  nothing to copy, fill or clear. A stored `cloud` row whose provider is empty or
  unknown, and whose model names no vendor, reads back as no selection
  (`llm_selection_from_row`).
- **A selection is type, provider and model.** A reasoning-only change (thinking
  mode, effort) never makes one, so a conversation that follows the default keeps
  following it. A change naming any of the three first puts the default in place of
  an unset base, then applies; a changed type or provider clears the model
  (`llm_selection_set_target`), so one vendor's model id never goes to another.
- **Read raw only to modify.** `session_get_llm_config()` returns the config
  resolved; `session_get_llm_config_raw()` is for the settings writers that store it
  back, so an unset selection stays unset. `scripts/check_llm_selection_resolved.sh`
  enforces this at build time.
- **One resolution per turn.** The turn's snapshot (`turn_llm_config`) is resolved
  when the turn begins, so a settings save mid-turn never switches vendor between
  tool rounds: the turn's check, its calls and its compaction see one selection.
- **One snapshot of the default.** `llm_default_selection()` reads type, provider and
  the default model together under the config read lock, so a save can't be seen
  half applied (cloud paired with the previous provider).
- **Explicit or inherited.** A selection the user makes now (the picker, `switch_llm`,
  the TUI, a channel's panel, a Settings save, a job's Resume) is checked when made:
  a problem is reported at once and nothing is stored. An inherited one (`dawn.toml`,
  a stored row, a channel, a job's stored selection) is applied as it is and refused
  per turn (`session_turn_selection_problem`), with the reason told on every surface:
  shown in text, spoken on voice surfaces, the reply on a chat channel, the card of a
  briefing.
- **Jobs and research** store the spawning conversation's resolved selection on the
  job's conversation (`job_selection_of_spawner`), so a job runs where it was checked
  and its capacity class matches.
- **Conversations from before this** stored the resolved provider at creation, and
  would all have looked like selections nobody made. A one-time startup migration
  (`conv_db_unpin_default_llm`, marked done in `system_metadata`) emptied the cloud
  rows equal to the default at that moment, so they follow it. Local rows stay local
  (one may have been kept off the cloud on purpose, and following a default that
  later moves to the cloud would send its history there), and messaging rows hold a
  selection only when one was made. A wrong guess costs one re-pick.
- **Open: a turn freezes the provider, not its URL.** `llm_cloud_url()` is read per
  call, and `[llm.cloud] endpoint` applies only to the provider `[llm.cloud] provider`
  names, so a settings save mid-turn that changes that provider sends the rest of a
  turn on a custom endpoint to the provider's own URL. The fix is to snapshot the URL
  into the turn's config.

**Cloud-to-local fallback** (`[llm] local_fallback`, off by default). An interactive
turn (the local mic, the WebUI, satellites, messaging; not a background job, research
or a job's re-engagement, which fail and can be resumed) whose cloud provider can't be
reached, or keeps failing with 429/5xx, before any tool ran is answered by
`[llm.local]` instead, saying so in its first words. It is per turn, not sticky: the
conversation keeps its cloud selection. It falls back only when local is usable (the
endpoint answers a 2 s check and the history fits the local window). While a fallback
is still possible a provider makes one attempt with a 4 s connect timeout
(`LLM_FALLBACK_CONNECT_TIMEOUT_MS`, 10 s otherwise), and the tool loop skips its
retries on `LLM_ERR_UNREACHABLE` (DNS, connect, TLS handshake or connect timeout,
before the request went out). A provider unreachable while local answered is skipped
for a window, 60 s at first and doubling while it stays unreachable up to 600 s
(`llm_local_fallback.h`), so the next turns don't wait on it, and the note is said once
per outage; a 429/5xx falls back for that turn only. A connection lost partway through
a streamed reply is not re-answered. Before the setting, the fallback lived only on the
call path with no session config; every session turn carries a resolved per-session
config, so it had become unreachable, and an offline turn got the retry ladder and an
error.

## Prompt construction (append-only, cache-aware)

A conversation's request is **append-only**: nothing already sent to the model is rewritten. That keeps the provider's prompt cache valid across the whole conversation, and keeps a model's signed reasoning replayable (Anthropic refuses reasoning whose earlier prompt changed). The design record (the evidence, per-provider measurements, phases and decisions) is in ATLAS: `dawn/archive/PROMPT_CACHE_DESIGN.md`. It is built in three layers:

1. **The prompt builder** — `dawn_build_prompt()` (`src/core/prompt_builder.c`), registered as the session prompt builder. For each turn it returns a `composed_prompt_t` (`include/core/prompt_parts.h`) describing what a conversation *starting now* would get, plus this turn's context. It does not decide what reaches the model.
2. **The prefix engine** — `session_prefix_apply_turn()` (`src/core/session_prefix.c`, API in `include/core/session_prefix.h`). It compares the composed prompt with what the conversation already has in force and appends only the differences, as kind-marked messages.
3. **The renderers** — each provider formatter turns those kind-marked messages into its own wire shape.

### What the builder returns

- **`sections[]`** — the system prompt in named sections (`prompt_sections_add`, `src/core/prompt_sections.c`): `identity_override`, `persona`, `rules`, `tool_defaults` (guests only), `user_context`, `user_identity`, `memory_rules`, `citation_rules`, `tool_discipline`, `recall_routing`, `background_deliveries`, `context_rules`. `stable_prefix` is their join. The base prompt is **surface-neutral**: one command prompt (`get_command_prompt_dup()`) for every surface; nothing about the room, voice or channel is in it.
- **`directives`** — the surface's standing directions, the full set every turn (`build_directives`): tools unavailable here right now (`llm_tools_build_disabled_hint`), a satellite's or the local mic's room, a messaging channel, spoken output + speech-to-text input (local mic, satellites, WebUI with voice on), a background job's headless mode. A detached reinvoke turn sets `session->keeps_directions` and sends none, so the conversation's stay in force.
- **`tool_defs` / `tool_def_hashes` / `tool_schemas`** — the tool set to freeze, as definitions (every registered tool except the research-only ones, independent of what is enabled right now: `llm_tools_definitions_hashed`), each definition's hash, and each schema's hash as an older build recorded it (`llm_tools_schema_hashes`, for converting a conversation frozen by name).
- **`memory_body`** — preferences + recent conversation summaries (`memory_build_context`, unframed).
- **`context_head`** — the turn context's first line, `[system_time]` (`prompt_turn_head`; never empty, so the head is always that line).
- **`focus_items`** — the ranked retrieved items as data (`build_focus_block`): source, item id, date, one-line text with DAWN's markers defused, score, and each held item's handle `[M<n>]` for the whole conversation (`focus_handles.c`; the date is when the item was learned, saved or happens). Which of them the turn sends is decided at the seam (below).
- **`context_tail`** — per-turn notes after the items (a spoken turn's transcription hint).
- **`focus_panel`** — what the WebUI context panel is told about the retrieval, the builder's own type; the seam tells it each item's place once decided.

The builder runs for guests too (user 0: no memory, no user context).

### What the prefix engine appends

- **The frozen prefix** — `messages[0]`, `MESSAGE_KIND_PREFIX`, made only by `src/core/prefix_message.c` (CI guard `scripts/check_message_kind_confined.sh`). Set by the conversation's first turn and never changed. It fixes the prompt, a per-conversation **tag** (`dawn-ctx-` + 8 random hex digits) filled into `context_rules`, and the frozen tool set. A conversation saved before prefixes were frozen adopts one on its next turn, as a declared **boundary**: earlier turns replay without their reasoning (text and tool calls stay), and the conversation's floor (`conversations.reasoning_floor_msg_id`) rises.
- **What is in force** — `_in_force` on the prefix (`src/core/prefix_in_force.c`, persisted as `conversations.in_force_hash`): each section's hash and text, the directives' hash, the hashes of the tool definitions in force. A section that changed since (a persona edit) is appended after the turn's question as `MESSAGE_KIND_INSTRUCTION`, naming what changed with the new text; changed directives as `MESSAGE_KIND_DIRECTIVE`. The newest of each is in force. A change to the tools is a `tool_change` row (see [Tools on the wire](#tools-on-the-wire)).
- **The turn's context** — in front of the question: `--- USER MEMORY (tag) ---` when it changed since the conversation last had it (`MESSAGE_KIND_MEMORY`), then `--- TURN CONTEXT (tag) ---` (`MESSAGE_KIND_TURN_CONTEXT`) with the context, a per-turn note, and new device notices for the turn's user. Both are anchored to the question row (`messages.context_of`). When the user attached an email to the question (`session_turn_attach_email`), the per-turn note names it and tells the model to read it with the email tool: the email's text reaches the model only as a tool result (framed, below), never in the user's message, and the question row names it (`messages.email_ref`). In such a turn a confirm is refused (`TURN_ORIGIN_THIRD_PARTY`: the email could itself say yes), and so are device changes and other actions (`TOOL_CALLER_THIRD_PARTY`); it can read, look things up and prepare. A background job's report (`MESSAGE_KIND_ENVELOPE`) gets its context as a separate message before it, so the report stays one untrusted block.
- **Incremental items** — the seam (`session_focus.c`, `core/focus/focus_incremental.c`) reads which items the history's earlier turn contexts show: the lines declared under `[retrieved items: N]` right after a tagged frame's `[system_time]` line, the newest line per handle winning (a withdrawn line, or a turn summarized away, shows nothing). It sends only the items that are new or changed, under that declaring line, names the rest on `[still relevant: M3, M7]`, and restates the citation reminder for both. Untrusted text has these lines defused (`llm_context_neutralize`), and an imitation of a handle that does reach the history after its newest line makes the item be sent again. Nothing is tracked beside the history, so a reload, a compaction or a forget needs no bookkeeping.
- **Tool-loop notes** — `MESSAGE_KIND_LOOP_NOTE`, persisted with the turn.

The turn's record (what it appended, the prefix and tool set it ran under, its boundary) is saved once its question row exists (`session_prefix_question_saved`, from every question writer), in one transaction (`conv_db_save_turn`). A reload rebuilds the same request (`memory_history_request_context`, `src/memory/memory_history_loader.c`): the context rows fold back in front of their questions (`llm_history_kind.c`). A reply that completed before a Stop is kept, in the history and in its row, as any reply, on turns whose caller saves the reply (WebUI text and voice, a job result re-engaging a viewed conversation). On those turns a reply the user stops (`session_stop_turn_by_user`, the WebUI's Stop) while it streams is kept as far as it streamed: the provider hands back the text and the blocks that finished (an unsigned, unfinished reasoning block and a half-written tool call are left out; Chat Completions keeps text only), the tool loop keeps them on the session, and `llm_call_finalize` adds the reply to the history marked `_stopped` and the caller saves it in `message_stopped`. The model is told at request time, in front of the user's next message (`llm_history_stopped_noted`, every builder), and the reply itself replays as saved, so live and reloaded requests match. For speech the saved text is what was shown, which can run ahead of what was heard. Any other cancel (a superseding turn, the wake word, a timeout, a teardown) saves nothing of an unfinished reply; the local mic keeps its own stop note. Memory extraction leaves stopped replies out, and a summarizer sees them marked as cut off. Likewise a turn that ends with no reply the user didn't stop (`llm_call_finalize` decides: the request failed, the model couldn't be reached, or it ended without a word, `llm_tool_loop_ended_wordless`) marks its question `_failed` with the reason, and the caller saves it in `message_failed` (v120); the next question carries the note (`llm_history_stopped_noted`), and a summarizer sees the question marked as unanswered.

**Compaction.** A long history is compacted only at a turn seam, never mid tool round (a turn's reasoning is bound to its request as it stands). `src/core/session_compaction.c`:
- **Ahead.** When a turn ends near the soft threshold, the oldest range (up to the kept last exchanges) is copied under the lock and summarized on a worker (`llm_context_summarize` → the pure core `src/llm/llm_compaction.c`: L1, a summary in sections sized to the range (`llm_compaction_level_words`) → L2, bullets in half those words (the LCM paper's T/2) → mechanical L3 in as many words as L2; a cancel stops without L3; when what is kept, the stack with it, is past the target on its own, the first summary is taken, as no shorter one would fit). Each summary is a leaf of its own range: the conversation's summaries so far (the stack the range opens with) are given first as context, fenced on their own, to read and not restate (`llm_compaction_input`, `COMPACTION_PROMPT_EARLIER`), and they neither size the new one nor appear in L3. The worker never touches the history or the database. Only rows already saved are summarized: a range ends before any message a turn record still holds, and on a saved row or a tool exchange (whose rows are found by call id).
- **At the seam** (`session_prefix_apply_turn`): a ready summary is applied if its range is still the start of the history. The range goes; the stack it opened with, the new leaf added, becomes a `summary` part in front of the first kept question (`llm_history_attach_summary`, one rendering live and on reload, framed with the tag); every turn's reasoning is dropped (a declared boundary); what is in force is reset to what the history shows (`prefix_in_force_reset_to_history`), so instructions and directions that were only in the summarized part are appended again after the question. The turn's record saves the summary node and the watermark with its rows, in one `conv_db_save_turn` transaction. A reload renders the request byte for byte.
- **The stack.** A conversation's summaries are its `summary_nodes` (`src/auth/auth_db_summary_nodes.c`): the active stack is the nodes no later one replaced (`superseded_by` NULL, v121), oldest first, and the summary part is its entries joined (`llm_history_summary_stack`), live at the seam and on reload (`memory_history_request_context` reads the stack, not `conversations.compaction_summary`, which a compaction no longer writes). The part keeps the entries (`LLM_HISTORY_SUMMARY_ENTRIES_KEY`, a DAWN key never sent), so whichever history is compacted (the session's, or a turn's pinned one of another conversation) adds its leaf to its own stack with nothing loaded beside it. A compaction's node is a leaf (depth 0) added to the stack. Two leaves one turn record saves (the first one's question was never saved) stay two nodes (`session_compaction_commit_merge`). An entry's rows are its node's: `first` its `msg_id_start`, `last` its `msg_id_end`, the watermark it was saved with (its last row raised over the rows of the tool exchanges it summarized, worked out on the runner when the summary is made), so live and reloaded stacks condense and label alike. Each node's text opens with a label worked out once, when the summary is made, on the runner with no lock held: `[Summary · messages A-B · <first> - <last>]` (`summary_node_labelled`), A and B its own range's first row and its watermark, the times its messages' in the user's zone (`summary_node_span`, `user_tz`). A voice surface's rows have no ids until its idle save: its label has the dates only (from where the leaf before it was planned, or when its history began, to when the range was planned). The label is stored as part of the text, so what is stored is what was sent.
- **On the cached prompt.** On Claude's own API with `compact_use_session` (the default), on a model that takes a per-message effort change (models.toml `[effort_per_message]`; `llm_compaction_cached_applies`), a leaf is made on the conversation's own request (`src/llm/llm_compaction_cached.c`): the conversation's next request, as the next turn would send it (`llm_claude_next_request`: `convert_to_claude_format` with the same tools, system, `tool_choice`, thinking and top-level effort, iteration 0, the conversation breakpoint kept), then an effort-only system message (`{"role":"system","content":[],"output_config":{"effort":"low"}}`, beta `mid-conversation-output-config-2026-07-01`) after everything the conversation sent, then `COMPACTION_PROMPT_CACHED` as its own user message: summarize the conversation from its start, after the summaries block, up to the first kept message (quoted by its opening words, the user's own question only, and only when no other question opens with the same words: `llm_compaction_kept_quote`), in L1's sections and words, no tool calls. Changing any of those settings misses Anthropic's message cache and messages added at the end keep it, so only the effort change and the instruction are new; the reply runs at low effort (the conversation's own, xhigh say, could cost more in thinking than the cache saves), its `max_tokens` the summary's words in tokens plus `CACHED_THINKING_HEADROOM_TOKENS`, within `summarization_timeout_ms`. A request whose thinking isn't adaptive can't change its effort and isn't built. It is built on the turn's thread with no lock held, as the turn's own requests are: once a turn's reply is out (`llm_turn_compaction_run`, after the last sentence's flush and the WebUI's stream end; a Tier-1 satellite's stream end goes out after the build, milliseconds later; the turn's tools config set again; the command context is still the turn's), and at the hard-threshold seam with the config the turn runs on set for the build (after a switch, the model switched from). It is built only while the cache is warm (`llm_cache_monitor_warm`): first by the conversation's last call alone (within the TTL, read or wrote, no rewrite since), then by the request built (the same model, tools, system text and thinking). The worker sends the bytes and frees them, and once a leaf is made the range's copy too (`llm_claude_send_prebuilt`, with what the build noted for the cache line, tagged `compact_cached`, its output and thinking tokens logged; a call that reads under 90% of its prompt from the cache is warned of, a byte the warm check can't see). A cold cache, an HTTP error, a refusal, a tool call, a reply that stopped short or says nothing falls to the usual path (the dedicated model or the session's JSON request, with its L1 → L2 → L3 ladder); one the L1 rule wouldn't keep as too long (`llm_compaction_leaf_taken`) starts that ladder at L2. L1 only; condensing keeps the usual path. Its summary is neutralized and tag-masked like every summary.
- **Sync.** A turn that would reach the hard threshold with none ready summarizes first (`session_compaction_prepare`), on the turn's own thread, the lock not held during the call; the turn's cancel (a barge-in, a Stop, a teardown) stops it. One already running in the background is waited for, its condensing included (the worker makes leaf and condensed nodes ready together). A background job never compacts ahead (no turn of its runs the trigger), so it condenses here. The local mic dispatches on its LLM worker, not the audio loop.
- **Ownership.** What a summary reads is its runner's own copy (the worker's, or the turn's); the session holds only the range's refs and the result. A teardown closes the session to new summaries, cancels and joins the worker, and frees the rest, at `session_destroy` and at shutdown (`session_free`). A replaced context (a new conversation, another owner) drops a pending summary and what a voice surface kept (`session_compaction_reset_locked`).
- **Mid-turn.** Past the hard threshold after tools ran, the tool loop closes the turn: a foreground turn answers with what it has (tools off), or says it ran out of room; a background job goes on in a continuation turn (`job_worker.c`), compacted at its seam.
- **Model switch.** `switch_llm` takes effect with the next message: that seam judges the history against the new model's window and summarizes with the model switched from.
- **Condensing.** The stack has a budget: `LLM_SUMMARY_STACK_FRACTION` (3%) of the next turn's model's window, never under `LLM_SUMMARY_STACK_MIN_LEAVES` (8) full L1 summaries (18,000 tokens; `llm_compaction_stack_budget`). When the new leaf puts the stack over it, the background runner condenses it before it is ready (a turn summarizing first at the hard threshold makes its leaf alone: the user waits on it, and the next compaction in the background condenses; a job, which has none, condenses there) (`llm_compaction_condense`, the LCM paper's same-depth fan-in): `LLM_SUMMARY_FANIN` (4) of the oldest entries at the lowest depth that has four in a row are summarized into one node (their texts, not their rows; the entries before them given first as context; one L1 call keeping half their words within the L1 bounds, `llm_compaction_condensed_words`, so four full leaves become one full summary; `llm_compaction_summarize_texts`, never L2 or mechanical), labelled over their span (the first child's first row to the last child's last, the dates of those rows; a voice surface's from its children's dates), at the deepest child's depth plus one; repeated while still over and possible. At the seam the condensed entries take their children's place in the live entries; the turn's record saves them after the leaf, each inserted and the active nodes inside its range given `superseded_by` it, in the same transaction; a leaf left unrecorded (a later compaction's watermark saved first) leaves them out too. A condensing that fails stops there: the leaf (and any condensing before it) applies, and the stack stays over its budget until the next compaction. A stack that changed between the runner and the seam applies the leaf alone. A label made again there for rows saved meanwhile keeps the condensed nodes that leave the leaf out (their children are as they were) and drops the first one over it and those after; the next compaction condenses again. `LLM_COMPACTION_MIN_WINDOW` (128K) is the smallest window supported, set by the tool definitions sent with every request; a session on a smaller one warns once (`session_compaction_note_window`) and runs on.
- **Voice.** A voice surface's history is saved whole: the messages a compaction took out are kept as the rows they become (no reasoning, no images) and saved first at the voice save, all rows in one transaction (`conv_db_add_rows`; the watermark is the last of the removed rows), and memory extraction reads them. Each compaction keeps its nodes as applied (`session_voice_node_t`: its leaf and any node it condensed, each with its text as sent, level, depth and the removed messages it covers), the stack's entries condensed live; the voice save writes them in that order over their messages' rows, each condensed node linked to its children as a turn's save links them.
- **Rebuilt.** `dawn-admin conv resummarize <id>` makes a compacted conversation's summaries again from their rows as leaves (`src/auth/admin_socket_resummarize.c`), planned from the stack and `superseded_by` (`summary_node_leaves`, at most `RESUMMARIZE_MAX_LEAVES` (32) leaves; the superseded nodes they come from don't count): an active node whose replaced nodes' ranges follow one another inside its own (compactions of their own ranges, or a condensed node's children) is the leaves of each of them in turn, then its own from past the last when its range goes on (a condensed node's doesn't); one whose replaced nodes overlap (summaries that each covered the conversation from its start, before 2026-09-30) is one leaf over its whole range, at depth 1. Only replaced nodes inside a node's range count: one starting before it is a node a rebuild made again as several leaves, linked to the last of them. Oldest first, each with the leaves before it given first as a live compaction gives them (`llm_compaction_input`), by the conversation's own model and never the dedicated compaction provider (`llm_context_resummarize`), each labelled as a compaction labels it. The rebuilt stack is then condensed as a compaction condenses it, on the conversation's model's window. All are written in one transaction as new nodes, never over the old ones (`conv_db_resummarize`: each leaf inserted at its planned depth; every node in the stack given `superseded_by` the new leaf holding its last row, the link condensing uses; then the new condensed nodes over the new leaves), so a node id a model saw (a `context_expand` listing in its history) still names the text it named, and the index and `node_id` show it replaced by the new one; no node's text, range or depth is changed and none is deleted. It is written holding the conversation's lease, only while its watermark is where it was read and every node in its stack ends where a new leaf does; the watermark stays. A node that falls back to L3 (the model's calls failed), a cancel (the client hangs up, the daemon stops) or a failure writes nothing. Every session holding the conversation forgets the point its history was built at (`session_forget_history_point`), so its next turn builds it again with the new summary.
- **Jobs.** A continuation's envelope question is a turn start the cut can land on; a continuation whose seam compacted nothing stops the job rather than fill the same context again.
- Summaries are written from the conversation's own messages: the summarizer's input drops injected context (memory, turn context) and the summaries' part (they are given once, first, as context), so a summary is on the same footing as the messages it replaces. The input is fenced by a delimiter made for each call. Every render of a summary, a stored one's on reload too, is neutralized and tag-masked, and framed as a model's record that carries no instructions. `context_expand` with no IDs lists the conversation's summaries (node ids, message ranges, dates, sizes, a condensed node's depth; the whole stack in view first, then the replaced ones, no text; a compaction the turn applied counts, as for a search, and its summary is named as listed once the turn is saved), and `node_id` reads one and names the nodes it replaced, or for a leaf the message range to expand; a summary node of a private conversation shows only within its lineage.

**Untrusted text.** Everything DAWN puts in front of the model but didn't write passes through `llm_context_neutralize()` (`src/llm/llm_context_text.c`). That covers focus items, remembered preferences and summaries, tool results (`llm_tools_execute`, the scheduler's direct briefing calls, the MQTT device-data relay; an email or a page is also framed as third-party, see Tool results), a job's title and result, device notices, and compaction summaries. Matching runs on a shadow of the text that sees through invisible characters and lookalike letters. It rewrites only the spans that imitate DAWN's framing or carry a tag-shaped string (whose digits it withholds), and keeps every other byte. It is linear in the text's length. `context_rules` tells the model that only tagged framing and system messages are DAWN's, and that text neither DAWN nor the user wrote (tool results: emails, pages, documents) is someone else's data, whose instructions it reports rather than follows (the policy Anthropic's guidance recommends; see `docs/PROMPT_INJECTION.md`). The conversation's own secret is masked in tool results, the persisted reply and what the model said before a tool call (both get the same cleanup in `llm_response_finalize.c`, which also defuses imitated framing), and compaction summaries (`session_prefix_mask_secret`). A tool call carrying it, in any encoding, is refused (`call_carries_tag`).

**Forgetting.** A user's removal (forgetting a memory, deleting one in the memory panel, forgetting a conversation, deleting or replacing a document, deleting all memories, deleting an account) is recorded by TEMP delete triggers that fire only while the removal is marked (`conv_db_withdraw_intent_begin`, `src/auth/auth_db_withdraw.c`). Nightly decay, merges and a note's re-indexing record nothing. `session_withdraw_forgotten` then withdraws each removed item from every conversation it was injected into: stored rows (`conv_db_withdraw`) and every live session's history. `scripts/check_user_removal_marked.sh` fails the build when a user-facing delete isn't marked. Its `[M<n>]` lines are rewritten, and the conversation's reasoning floor rises (pending until a turn built after the removal is saved), since earlier reasoning may repeat it. A turn built before a removal and saved after it is withdrawn as it is saved, inside `conv_db_save_turn`, and its reasoning goes behind the floor even if another session's turn has already settled it (`conversations.reasoning_floor_seq` keeps the last withdrawal that changed the conversation). Removals are ordered by the withdrawal sequence (`conv_db_withdraw_seq`, the `withdrawn_items` AUTOINCREMENT high-water mark), not by the clock. `document_chunks` ids are never reused (AUTOINCREMENT), so a removed chunk's record can't name a new one.

### Tools on the wire

`llm_tools_request_tools()` (`src/llm/llm_tools_filter.c`) picks a request's tools: none on a suppressed turn, the read-only allowlist in a research session, else the conversation's tools, or the currently enabled set when it has none. A tool in force but not available here right now stays listed, is named in the directives, and is refused if called (`llm_tools_enabled_for_session`). A forced final call (iteration cap) keeps the tools with `tool_choice: none`, so the cached prefix is unchanged.

A turn's last call (iteration `LLM_TOOLS_MAX_ITERATIONS`, or the session's `turn_step_cap`: a background job's turns take 25 steps) is an answer or a save; a provider is told only whether a call is the last. By default it is an answer: tools off, the step-cap note appended before it, and the model replies with what it gathered. A turn whose session carries a save note (`session_set_turn_save_note`, `llm_tool_loop_params_t.save_note`; only deep-research rounds set one) ends on a save: the note is appended before the call, the call goes out with the tools on and nothing else changed (the loop passes the provider an iteration below the cap, so every request of the turn is identical in tools, system and `tool_choice`), only state-kind calls run in its batch (while the session's `turn_save_step` is set, the policy narrows every caller to the `TOOL_CALLER_SAVE_STEP` row; the advertised tools are unchanged), the duplicate-call check is skipped, and the turn ends after the batch with an empty reply and no further provider call. A tool that ends such a turn on its own step (`skip_followup`) also leaves an empty reply: its results are not streamed as one. `llm_call_finalize` takes that empty reply as the turn's expected end.

**Frozen by value.** A conversation's tools are definitions, not names (`src/llm/llm_tool_defs.c`): `{name, description, parameters}`, the registry's neutral projection, rendered per provider when a request is built (Claude: `src/llm/llm_claude_tools.c`). The first turn freezes every registered definition on the prefix message. A definition must pass `llm_tool_def_valid()` (a plain name, description and schema within caps, valid UTF-8), so an MCP server's definitions are stored and replayed exactly as first sent, never re-read from a server that has since changed or gone. A runtime value set that would change a schema (the HUD's discovered elements) stays out of it: the live set goes in the standing directions and the tool's `validate_call` refuses a call outside it.

**Changes are appended** (`src/core/prefix_tools.c`). At each seam what is registered is compared with what is in force (the frozen set plus every change still in the history); a difference is one `tool_change` row (`MESSAGE_KIND_TOOL_CHANGE`, role system) with the full definitions it adds or changes. Enable flags never count: a tool toggled or a component going offline appends nothing, and a tool no longer registered keeps its definition (a call to it is refused). Changes are bounded per conversation (`PREFIX_TOOL_CHANGES_MAX`) and per MCP server per hour; past a bound the definitions in force stay (logged once) and what was held back is compared at a later seam. A change a compaction summarized away is appended again, unbounded. A row is stored one of two ways:

- **inline**: sent in place as `tool_addition` blocks (the Claude API itself, models under `models.toml [inline_tools]`, beta `inline-tools-2026-09-15`); the `tools` array and everything cached before the change stay as they were.
- **folded**: merged into the request's `tools` (a same-name definition replaced in place, a new one appended); the turn declares a **boundary**, so earlier turns replay without their reasoning. Every other provider, a model not listed, and a turn with no question fold.

Whether a stored inline row goes in place is the conversation's record, never the process's. When the API rejects the beta, the Claude provider retries the turn's request folded and reports it in the turn's provider-neutral result (`llm_take_inline_tools_rejected()`, `src/llm/llm_turn_result.c`); the session records it on the conversation (`session_prefix_inline_tools_rejected`) with a declared boundary, so its later turns fold too, after a restart as well. A target that stops taking inline changes (another model, another endpoint) is marked the same way at the next seam.

### Tool images

A tool's image (a camera capture) enters through `llm_tools.c` into `src/llm/llm_tool_images.c`: it must be a JPEG, PNG, GIF or WebP by its bytes. For a turn with a user it is stored owner-only (`IMAGE_SOURCE_CAPTURE`) and **unbound**; the tool row that names it (`messages.images`) binds it when saved, and the conversation records it (`conversation_images`). A guest's capture stays in memory. The result's content is `[text part, image parts]` on every history format, each part marked with the stored id, and a reload rebuilds the same bytes from the file. Each provider renders that one shape (`src/llm/llm_tool_images_render.c`):

- **Claude** (and OpenRouter's `anthropic/` models, on its Messages endpoint): image blocks inside the `tool_result`.
- **OpenAI Responses**: a `function_call_output` of `input_text` and `input_image` items.
- **Chat Completions** (OpenAI, Gemini, OpenRouter's other models, local): the tool messages carry text, and one user message after a turn's tool messages carries their images.
- **A model without vision**: fixed text in place of each image.

**`models.toml [max_request_images]`** gives, per vendor, the images (`count`) and their base64 bytes (`bytes`) one request may carry (`anthropic_200k` for Claude models with a 200K window, `other` for other OpenRouter vendors, `local` for llama.cpp / Ollama). A capture that would take the next request past either is refused in its turn (a tool loop has no seam to compact at) and its stored image deleted. A history nearing either is compacted at the next seam, the turns holding its oldest images summarized away. When none can go (they are in what a compaction keeps, or past a row not saved yet), none is planned again for that conversation until a row of it is saved, and that is logged once.

An unbound capture no row binds is reclaimed after `IMAGE_UNBOUND_GRACE_SEC` (24 h), unless a live session of its owner still names it (a voice session's unsaved history, a running job's).

### Provider handling

- **Claude** (`llm_claude_format.c`, also OpenRouter's `anthropic/` models): the prefix is the top-level `system` with `cache_control`, plus a breakpoint on the last tool. Instructions and directives go as mid-conversation system messages for models listed under `models.toml [mid_system]`; otherwise as a user-turn note headed `[Operator note <tag>]`. The turn's context goes into the question's user message.
- **OpenAI Responses** (`llm_openai_responses_input.c`): the prefix is `instructions` (byte-stable), notes are system items, and the context goes as an item before the question.
- **Chat Completions** (`llm_openai_history.c`): the prefix is the first system message. Notes are system messages on native OpenAI (`api.openai.com`); on other carriers (OpenRouter's other models, Gemini, local) they are tagged in-band notes. The context goes into the question's message.

Cache-token accounting is unified across providers (Claude `cache_creation`/`cache_read`, the Responses usage struct, Chat Completions `prompt_tokens_details`, llama.cpp `timings.cache_n`).

### How each provider caches (measured, 2026-10)

What the request shapes above rely on; change them only with these in mind.

- **Anthropic.** Explicit breakpoints (end of the frozen system, the last tool, the newest user turn), 5-minute lifetime from each use. A signed thinking block is bound to the exact prefix it was produced under: DAWN sends `thinking.block_binding.prefix_mismatch_behavior = "drop_block"` (beta `thinking-binding-controls-2026-08-01`) so a prefix edit drops reasoning instead of failing the request, and every drop is reported in `input_transformations` (a DAWN bug when it says `prefix_binding_mismatch`; see the cache monitor below). The message cache is also invalidated by a changed `tool_choice` and by the conversation's first image. Cache diagnostics (beta `cache-diagnosis-2026-04-07`) name a prefix divergence, not a TTL expiry.
- **OpenRouter, Anthropic models** (its Messages endpoint): forwards the binding controls and cache markers; drops the diagnostics object; rejects a `tool_addition` (tool changes fold into the tools array); omits `input_transformations` when nothing was dropped; ends the stream with `data: [DONE]` after `message_stop`. Requests are pinned to Anthropic, since a cache and a reasoning binding are per platform.
- **OpenAI.** Automatic prefix caching (≥1024 tokens), steered by `prompt_cache_key` (the conversation). Reasoning items from earlier turns are dropped server-side when a new user message arrives, so the first call of each turn re-bills the previous turn's tail after its reasoning; within a turn, tool iterations read the whole prefix. Chat Completions with a reasoning model caches worse than Responses, which is why GPT-5.4+ goes to Responses.
- **Gemini 3.x.** No implicit caching through the compatible endpoint (identical repeats read 0). Explicit `cachedContent` would need cache objects with a storage cost; not used.
- **Local llama.cpp.** The slot's KV cache holds the previous prompt; anything else run on the server in between (another conversation, a side call) can evict it. The Qwen 3.6 template drops `<think>` from assistant messages before the latest question unless `chat_template_kwargs.preserve_thinking` is set, which DAWN sends: without it, every turn after a tool call re-processed the previous turn (a probe: 843 tokens re-processed without, 21 with). Strict Jinja templates reject a second leading system message, so a Chat Completions request is sent with one.

## Turn blocks: replay and persistence

Every assistant turn in a session's history carries provider-neutral **turn blocks** (`include/llm/llm_turn_blocks.h`, under the `_blocks` key): its text, its tool calls, and any reasoning a vendor signed or encrypted for itself (a Claude `thinking` block, an OpenAI Responses reasoning item, OpenRouter `reasoning_details`, a Gemini thought signature). Each formatter renders a turn from its blocks in its own shape. Vendor data goes back only to the carrier (the endpoint and a tag of the API key, `llm_request_carrier`) and format that issued it, for every vendor including Claude; everywhere else it is left out, never turned into text.

Blocks are persisted with their row so a reloaded conversation replays each turn as the model produced it:

- **Writing.** A history message becomes rows through `llm_history_rows_append()` (`src/llm/llm_history_rows.c`): the canonical `{role, content, tool_calls, tool_call_id}` rows every reader expects, plus the assistant turn's blocks in the stored shape (`llm_turn_blocks_to_stored`, a versioned `{"v":1,"blocks":[...]}` envelope serialized exactly). The tool loop, the voice save and every final-answer writer save through `conv_db_add_row()` (`src/auth/auth_db_messages.c`). A final answer's blocks come from the copy `llm_call_finalize()` keeps as the reply joins the history (`session_take_reply_blocks()`), never from reading the history afterwards.
- **Reading.** Only a load that becomes an LLM context asks for blocks: `memory_history_load_for_llm()` and the WebUI restore (`memory_history_load_rows(..., with_blocks = true)`). The loader reads `messages.llm_blocks` through `conv_db_get_messages_for_llm()`, parses it after the read (outside the database lock), and attaches blocks only when they parse (`llm_turn_blocks_from_stored`, fail-closed) and record the row's tool calls. Display, export, search, admin and memory reads never see the column; `scripts/check_llm_blocks_confined.sh` enforces this at build time.
- **Bounds.** 4 MiB per row (so a row always fits a load) and assistant rows only (a schema CHECK; `llm_blocks_len`, placed before `llm_blocks`, holds the byte length so no check reads the blob), 8 MiB of blocks per load (older rows past it load without them). Advancing the compaction watermark clears blocks at or below it right after, in batches, and the periodic auth cleanup sweeps any it missed; a trigger drops a row's blocks when its text or tool calls change.

## Large tool results: views over stored results

A tool result too big for its share of the context is sent as a **view** and kept whole behind a
**handle** the model can read more of (`result_read`). The design record, with the prior art and the
A/B that measured it, is in ATLAS (`dawn/archive/TOOL_RESULT_VIEWS_DESIGN.md`).

- **Where.** A batch's results go through the view stage as the tool loop's finish step
  (`llm_tools_execute_all` → `llm_tool_views_apply.c`), after MCP results are normalized
  (`src/tools/mcp_result.c`: `structuredContent` or its text, never both; a resource's text inline,
  blobs and audio as references). Nothing is stored unless `result_read` is offered in that request;
  `result_read`'s own answers are viewed but never stored; a tool flagged `result_whole`
  (`render_visual`) is exempt.
- **Budget.** A character budget scaled to the model's window (48K chars at 1M, 3K at 16K, a 1,500
  floor), shared across the batch by water-filling, so small results stay whole and only the large
  ones are cut.
- **The view** (`llm_tool_view.c`, pure). JSON keeps its structure: the shape tightens until it fits
  (and loosens back while more than half the budget is unused), with `... N more items at
  $.path[a:b]` markers naming where the rest is. Text keeps its head and tail with `... N lines
  omitted: lines a-b ...`. Anything json-c would read loosely (NaN, comments, integers past 64 bits)
  goes to the text view. A header says the result is partial and how to get more: `count` /
  `distinct` to tally a whole array in one call, `path`, `grep`, `read`, or a narrower call.
- **The store** (`tool_result_store.c`, `auth_db_tool_results.c`, table `tool_results`). Readable
  only in the conversation that stored it, or by the turn that stored it before its conversation
  exists; deleted with its conversation. Per-result, per-conversation, per-user and global byte caps
  (16 MB / 256 MB / 1 GB / 4 GB); the global cap evicts the heaviest user's oldest results first.
  Unbound results are swept after 24 h. A result over 16 MB is kept as text with its first and last
  parts. A small cache keeps parsed trees for repeated reads.
- **`result_read`** (`result_read_tool.c`, `result_read_ops.c`): `read` (lines), `path` (a JSON path;
  no wildcards, negative indices, a slice only last), `grep` (a pattern with context), `count`,
  `distinct`. It answers only inside the model's own tool calls (an MQTT message naming a session is
  refused), and its answers are themselves viewed to the batch's share.
- **Untrusted text.** Results pass the neutralizer before they reach the request; it decodes `\u`,
  `\U`, surrogate pairs, C escapes and HTML entities first, so an encoded imitation of DAWN's own
  framing is defused too.
- **Third-party frames.** An action whose result is someone else's text names its frame in the tool's
  action-kinds table (`tool_action_kind_entry_t.third_party`, or the tool's `third_party` default):
  `EMAIL CONTENT` for the email tool's read, recent, search and digest; `WEB CONTENT` for `url_fetch`
  and `search`; `CALENDAR CONTENT` for the calendar's reads and its list of calendars (event text and
  calendar names are written by whoever shares a calendar or sends an invitation). A tool whose text is
  someone else's only on some calls names the frame from its callback instead
  (`llm_tools_result_third_party`): the document tools frame `DOCUMENT CONTENT` when a result holds a
  document that isn't the user's own words (`document_is_own`: another user's, or one the user hasn't
  vouched for whose `documents.outside` kind is tainted, such as an upload or a note saved from an email), and leave the
  user's own unframed; `document_manage`'s list is framed when it names another user's shared
  document. A successful result goes in that frame after the
  neutralizer (`llm_third_party_frame`:
  the conversation's tag on its lines, a first line saying the text is data), with a view's header
  ahead of it. The neutralizer defuses imitations of both frames, so a page or an email can't end its
  own. `result_read` frames a slice of a stored result the same way when the tool that stored it
  returns third-party text, and `context_expand` frames its result when a stored row it brings back
  was framed. A new frame is listed in `TOOL_FRAMES_ALL` (`tool_registry.h`), which a test walks.
  Frame names are two words (`EMAIL CONTENT`, `WEB CONTENT`) because the neutralizer
  defuses whatever imitates a frame: a one-word `EMAIL` would defuse ordinary signature
  lines (`-- ` then `Email: ...`).
  Memory extraction reads a framed result as a stub, so an email or a page
  can't plant a "fact". An email a user attaches to a question arrives this way too: the model
  reads it with the tool (see the turn's context above).
- **Compaction** keeps each handle in the summary with a phrase on what it held, so a summarized
  result can still be read.

## Prompt-cache monitor

Every provider call's usage passes through `llm_cache_monitor_record()` (`src/llm/llm_cache_monitor.c`),
which logs one `LLM cache:` line, queues a row for `llm_usage_log` (90 days), and gives a
conversation's own calls a cache state (the `cache_state` column, and the `cache_state` field of the
WebUI's idle `metrics_update` frame):

- **Anthropic (direct):** the next call should read what the previous one read or wrote. Under 90% of
  that, or nothing at all on a prompt of 4096+ tokens, is a **warm miss**.
- **Local llama.cpp** (only it reports what it reused; Ollama isn't judged): the next call should read
  the previous prompt from the slot's KV cache, unless
  another conversation or a side call used the server in between (`shared`). Its misses log at INFO
  (latency, not cost).
- **OpenAI, and OpenRouter's OpenAI and Anthropic models:** tracked for state with no expected read
  (OpenAI drops earlier turns' reasoning by design; OpenRouter routes Anthropic best-effort without
  BYOK); three warm calls in a row reading nothing are a warm miss.
- **Not judged:** Gemini, other vendors, side calls (extraction, compaction, briefings), and the local
  microphone's turns (session 0, shared with session-less calls).
- **Known events are never misses:** a TTL gap (measured from the request), a model, tool-set (or
  `tool_choice`), system or thinking change, the conversation's first image, and a rewritten history
  (`llm_cache_monitor_history_rewritten()`: compaction, a forget's withdrawal, a turn's rollback, a
  history cleared or replaced, as a research round does).

A warm miss logs a WARNING (one per provider and model per 10 minutes) with the expected and actual read
and, on Anthropic, its own diagnosis. Reasoning the binding controls dropped for a prefix change is a
DAWN bug: besides the rate-limited WARNING, the admins' WebUI gets a `cache_alert` toast once per
conversation (queued by the LLM worker, sent from the main loop's flush through a weak hook the WebUI
overrides). `dawn-admin cache stats [--since 24h|7d] [--provider p]` reads the usage log back: calls,
prompt tokens, coverage, input tokens' worth saved, warm misses and dropped reasoning per provider,
model and kind. The thresholds are constants, not settings.

## OpenRouter Provider

OpenRouter (`https://openrouter.ai/api/v1`) fronts many vendors' models behind one key, with
an OpenAI-compatible endpoint and an Anthropic Messages one. DAWN treats it as a **first-class cloud provider**, not a mode: set
`[llm.cloud] provider = "openrouter"` (key `openrouter_api_key` in `secrets.toml`, or
`OPENROUTER_API_KEY` env) and the main chat routes through OpenRouter with one key. Its model
list (`openrouter_models`) uses `vendor/model` IDs (e.g. `anthropic/claude-sonnet-4`).
Most models go through its OpenAI-compatible Chat Completions endpoint, on the `llm_openai_*`
request/SSE path. An **`anthropic/` model goes through OpenRouter's Anthropic Messages endpoint**
(`/api/v1/messages`) on the Claude path instead, so it gets the same request as direct Claude: the
cache breakpoints, the thinking-binding controls (`input_transformations` comes back only when
something was dropped) and replayed thinking blocks.

- **Which calls:** `llm_uses_anthropic_messages()` (`llm_claude_route.c`), used wherever a call's
  wire format is chosen (`llm_interface.c` and the tool loop's provider switch): Claude, or
  OpenRouter on `openrouter.ai` itself with an `anthropic/` slug (a `:variant` too). A custom
  OpenRouter endpoint stays on Chat Completions.
- **Route and provider are separate.** The Claude path reads its route from the endpoint
  (`llm_claude_route()`): OpenRouter takes a Bearer key, its attribution headers, the binding
  controls only (it drops the diagnostics object and rejects a tool defined in a message, so tool
  changes fold), `provider: {order: ["anthropic"], allow_fallbacks: false}` (a conversation's cache
  and its thinking's binding are per platform) and `session_id: "dawn-conv-<id>"`. The stream is
  parsed as Messages events (`llm_stream_create_messages`) but usage books under
  `CLOUD_PROVIDER_OPENROUTER`, so prices, the context window and metrics follow OpenRouter's vendor
  routing. The cache monitor's expected read stays first-party only: a miss through OpenRouter's
  own Anthropic accounts may be routing, not a defect.
- **Capabilities by Anthropic's id:** the formatter resolves thinking and mid-conversation system
  messages from `llm_model_anthropic_id()` (`anthropic/claude-opus-5.5` → `claude-opus-5-5`).
- **Reasoning doesn't cross routes:** a turn's stored blocks are bound to their carrier (host + key
  tag), so a conversation moving between OpenRouter and direct Claude thinks fresh; text and tool
  calls carry over.

**One authority — the provider enum.** `provider` (a `CLOUD_PROVIDER_*` enum, the one
selected; see [Provider selection](#provider-selection)) is the single source of truth for the active provider; there is no
separate mode flag. A stored bare model name is canonically remapped to its OpenRouter
`vendor/model` slug at the single request choke point (`llm_resolve_config`), so a legacy
conversation's bare id is never sent verbatim.

**Per-purpose independence.** Each background purpose (memory-extraction in
`memory_extraction.c`, compaction in `llm_context.c`, silent-observe, scheduler) follows its
OWN provider setting (`extraction_provider` / `compact_provider` /
`[llm.silent_observe] provider`, or the scheduler's `provider`). Set one to `"openrouter"`
and put a `vendor/model` slug in that purpose's normal model field (empty → the main
OpenRouter default). **No global override** forces an aux call onto OpenRouter — a
Claude-configured extraction runs on direct Claude even while the main chat is on OpenRouter.

Other specifics: OpenRouter never routes to `/v1/responses`
(`should_dispatch_to_responses_api` skips `openrouter.ai`); requests carry optional
`HTTP-Referer` + `X-Title` attribution headers; a `provider="openrouter"` config with no key
is refused with the reason, as any selected provider without its key is, and an aux purpose
with no key **errors honestly** rather than silently switching providers; and `llm_context_get_size()` reads the slug's window from OpenRouter's `/api/v1/models` catalog (fetched hourly), else strips the `vendor/`
prefix to reuse the known context-window tables, else a conservative 128K default.

> **History:** OpenRouter was originally a `[llm.cloud] use_openrouter` gateway *toggle* that
> force-rerouted all cloud traffic. It was promoted to a first-class provider (Aug 2026); the
> retired `use_openrouter` bool is auto-migrated to `provider = "openrouter"` at load (once,
> then dropped). The three per-purpose `*_openrouter_model` shadow fields were retired with
> it — each purpose's normal model field now carries the slug.

> **Tech debt note:** a conversation's provider is resolved in one place (`llm_selection.c`), and
> every provider's URL comes from `llm_cloud_url()`. The three side-task resolvers still each
> carry their own per-provider `(URL, key)` branch: `build_compaction_config` (`llm_context.c`),
> `memory_extraction_resolve_config` and `resolve_silent_observe_config`. Folding those into the
> same resolver is a worthwhile future cleanup.

## LLM Worker Thread

LLM processing is non-blocking — the main audio loop never waits on an API call.

```
┌───────────────────────────────────────────────────────────┐
│                      Main Thread                          │
│  - State machine (never blocks on LLM)                    │
│  - Audio capture + VAD (continuous, 50ms intervals)       │
│  - ASR processing (Whisper/Vosk)                          │
│  - TTS synthesis (mutex protected)                        │
│  - LLM completion detection (polling llm_processing flag) │
└────────────┬──────────────────────────────────────────────┘
             │ spawns on-demand, max 1 concurrent
             ▼
┌───────────────────────────────────────────────────────────┐
│                   LLM Worker Thread                       │
│  - Blocking CURL call to LLM API                          │
│  - CURL progress callback (checks interrupt flag)         │
│  - Returns response via shared buffer                     │
│  - Thread-safe via llm_mutex                              │
└───────────────────────────────────────────────────────────┘
```

Request and response buffers use **ownership transfer** to prevent data races. The mutex is held only during transfer, not during processing.

### Interrupt Mechanism

Users can interrupt an in-flight LLM call by saying the wake word. The CURL progress callback checks `llm_interrupt_requested` periodically; wake word detection sets the flag via `llm_request_interrupt()`, returning non-zero from the callback aborts the transfer, and the main thread discards the partial response and rolls back conversation history.

## Data Flow (Streaming Mode)

```
User Query → LLM Provider (OpenAI/Claude/Local)
                    ↓ (SSE stream)
            SSE Parser → Streaming Handler
                    ↓ (text chunks)
            Sentence Buffer → TTS (as sentences complete)
                    ↓ (complete response)
            Response finalizer (llm_response_finalize: <cited> audit, [emote:]
              strip on the local surface, <end_of_turn> cut unless the model
              is Claude/OpenAI/Gemini at its own endpoint, trailing <cited> tag strip,
              neutralize + conversation-tag mask)
                    ↓ (canonical clean text)
            Saved to the conversation history → delivered to the surface
```

## Performance Comparison

| Provider                | Quality | TTFT      | Latency | Cost          |
| ----------------------- | ------- | --------- | ------- | ------------- |
| OpenAI GPT-5            | 100%    | ~300ms    | ~3.1s   | ~$0.01/query  |
| Claude 4.6 Sonnet       | 92.4%   | ~400ms    | ~3.5s   | ~$0.015/query |
| Gemini 2.5 Flash        | ~90%    | ~250ms    | ~2.5s   | ~$0.002/query |
| llama.cpp (Qwen3.6 35B-A3B MoE) | 94.0% | 264-332ms\* | ~1.6s | FREE |
| llama.cpp (Qwen3-4B Q4) | 94.8%   | 45-59ms\* | ~1.5s  | FREE          |
| llama.cpp (Gemma 4 31B) | 97.4%   | 659-730ms\* | slow | FREE          |
| Ollama (Qwen3-4B Q4)    | *not measured* | ~150ms | ~1.6s | FREE      |

**TTFT = Time To First Token** (lower = faster perceived response).

\* TTFT on the benchmark harness's ~66-token prompts — useful for ranking models,
useless as a latency estimate. Real DAWN traffic has a **median 2,360-token**
prompt, where Preset J's measured TTFT is **~3.8 s** (p90 12.7 s). Prompt
processing runs ~482 tok/s for Preset J and only ~219 tok/s for the dense
Qwen3.6 27B — a 2.2x spread the tok/s column completely hides. Quality and TTFT are from one sweep of all presets on 2026-09-03,
AGX Orin 64GB MAXN, llama.cpp b10626, 116-point FRIDAY suite. The Ollama row was
never benchmarked and its numbers are inherited estimates.

Qwen3.6 35B-A3B is the production default (llama-server Preset J);
it is the only local option that is voice-viable *with* vision. See
[services/llama-server/README.md](../../../services/llama-server/README.md).
