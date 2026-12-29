# Memory Subsystem

Source: `src/memory/`, `include/memory/`

Part of the [D.A.W.N. architecture](../../../ARCHITECTURE.md) — see the main doc for layer rules, threading model, and lock ordering.

---

**Purpose**: Persistent memory system for user facts, preferences, conversation summaries, entity graph, and semantic embeddings.

## Architecture: Sleep Consolidation Model + Entity Graph + Dynamic Context Injection

Memory extraction happens at session end, not during conversation — zero latency to conversations while building a persistent user profile. The entity graph captures people, places, pets, projects, and their relationships. Per-turn dynamic context injection (May 2026, Phase 1) ranks facts / entities / relations / summaries / document chunks / calendar events for the current user input and prepends them to the LLM prompt as a focus block, so the model doesn't have to call the memory tool for routine recall. When the model *does* need to reach for something explicitly, a unified cross-source **`recall`** tool (June 2026) runs the same ranking pipeline on demand via `focus_compose_ex()`, returning the best matches across all of those sources in one call instead of separate memory / document / calendar lookups.

```
┌───────────────────────────────────────────────────────────────────────┐
│                    DURING CONVERSATION                                 │
├───────────────────────────────────────────────────────────────────────┤
│  • Full conversation in LLM context window                            │
│  • Preferences + summaries in USER MEMORY; ranked items each turn     │
│  • Memory tool available for explicit remember/search/forget          │
│  • Hybrid search: keyword + semantic similarity via embeddings        │
│  • Zero extraction overhead                                           │
└───────────────────────────────────────────────────────────────────────┘
                                │
                                │ Session ends (WebSocket disconnect/timeout)
                                ▼
┌───────────────────────────────────────────────────────────────────────┐
│                    SESSION END EXTRACTION                              │
├───────────────────────────────────────────────────────────────────────┤
│  • Load conversation messages from database                           │
│  • Build extraction prompt with transcript + existing profile         │
│  • Existing entities fed into prompt to prevent duplicates            │
│  • Call extraction LLM (can differ from conversation model)           │
│  • Parse JSON: facts, preferences, summary, entities, relations       │
│  • Consolidate: a follow-on reply decides each candidate              │
│  • Store in SQLite (skip if conversation marked private)              │
│  • Generate embeddings for new facts and entities                     │
│  • Runs in background thread (non-blocking)                           │
└───────────────────────────────────────────────────────────────────────┘
```

## Key Components

- **memory_types.h**: Data structures
   - `memory_fact_t`, `memory_preference_t`, `memory_summary_t`
   - `memory_entity_t` (name, type, canonical_name, mention_count, first/last_seen)
   - `memory_relation_t` (subject→relation→object with optional literal values)

- **memory_db.c/h**: SQLite CRUD operations
   - Prepared statements for all memory tables (facts, preferences, summaries, entities, relations, entity-aliases, merge-proposals)
   - Header-only split (May 2026): umbrella `memory_db.h` re-exports `memory_db_entities.h` + `memory_db_embeddings.h` + `memory_db_provenance.h` + `memory_db_aliases.h` via transitive include — external callers compile unchanged
   - Entity upsert with `RETURNING id` (SQLite 3.37.2+) + `memory_db_entity_upsert_at()` variant accepting `first_seen` / `last_seen` overrides for reextract parity (so re-extracting a 2026-Jan conversation in May doesn't stamp every row with today's date)
   - Relation creation with entity FK or literal value (`memory_db_relation_create`: an open relation said again is the same row, its mention count raised, once per conversation in a batch: `memory_store_candidate` skips one its batch already stated from that conversation); nothing closes a relation on its own: the consolidator's `close_relation` closes one with `valid_to` (`memory_db_relation_close`), and its `replace` closes the old fact's open relations; `SPECIAL_RELATIONS` (one-at-a-time: married_to, born_in, born_on, favorite_color, favorite_food, primary_language) and `CONTRADICTORY_PAIRS` decide what a restore may reopen; a closed row records the fact that closed it (`closed_by_fact_id`, schema v103), and a superseded fact whether it was a merged duplicate or a replaced value (`superseded_kind`, schema v104), so `memory_db_fact_restore()` (`memory_db_facts_restore.c`) can bring a merged or replaced fact back and reopen exactly the relations its replacement closed (not one stated as ended, nor a one-at-a-time value while another is open); `memory_db_fact_list_superseded()` lists them for the memory tool's `list_merged` / `restore`, the Memory panel's **Duplicates & old values** dialog and `dawn-admin memory superseded` / `restore`; `memory_db_fact_forget()` deletes a fact with the facts merged into it (left alone they would come back as current: `superseded_by` is `ON DELETE SET NULL`), every other fact of the user in the same words (`memory_text_fold`), current or an older value or duplicate (which would come back when what it sits under is forgotten), with what was merged into each, and in turn the facts in the words of any fact that goes (a fact in the words of a rewording merged into a copy goes too, whatever order they are reached in), and the relations they stated even where another conversation also taught them. Closeness never takes a fact: an embedding scores a changed value (a phone number a digit off, a date a day off) above a true rewording. The current facts at `MEMORY_FORGOTTEN_CANDIDATE` 0.70 or closer to any wording that goes are kept and reported instead (at most 12, nearest first, with about how many more; what goes and a note's gloss never take a place among them, and a memory tool call naming several facts lists the nearest 12 across all of them), for the model or the user to judge: the memory tool lists them, with the ask to forget those that state the same thing, only for a forget the user asked for (one naming only facts an earlier forget listed in the same turn lists none), and the Memory panel's forget toast offers them for review. The rule on every path: a merged fact is the same fact as its keeper, a replaced fact is its history. Merge and replace supersede only a current fact onto a current one (never onto a note's gloss); a merge moves the duplicate's relations and replaced values to the keeper, each marked with where it came from (`merged_from_fact_id`, `merged_from_id`, schema v104) so restoring the duplicate moves them back, while what it closed stays on it (restore and reopen look through merged facts); a replace (the tool's `newer_fact_id`, the consolidator's `replace`) closes the old fact's open relations by the newer one. A user's forget (one fact, `memory_db_fact_forget` in `memory_db_forget.c`, with `memory_db_fact_forget_preview` for its confirm; or a conversation) settles what it leaves in `memory_db_fact_settle.c`: a fact under a going one passes to the nearest fact up its chain that stays (as replaced if any link on the way was), or, when the chain's head goes, is current again with the relations the going facts closed reopened, and a replaced value that comes back is reported. The prunes (stale, low-confidence, expired) delete a fact with its whole history and bring nothing back, a hundred facts per transaction; `prune_superseded` removes merged duplicates only, handing what they still hold to their keeper
   - Entity search by keyword (LIKE) and by ID; Bundle 2 (May 2026) adds correlated subqueries on `_get_by_name` + `_search` + admin canonical-list aggregating `mention_count` (SUM) / `first_seen` (MIN) / `last_seen` (MAX) across the equivalence class `WHERE id = e.id OR canonical_id = e.id`
   - Bulk relation loading for a set of entities (`memory_db_relation_list_for_entities()`)
   - An entity's relation lists (`memory_db_relation_list_by_subject` / `_by_object` and their `_at` variants) return its best-attested relations first (most mentioned, then most confident, then newest; open before closed in the unfiltered lists), so a capped read keeps the ones that matter
   - Windowed list functions (Bundle 3, May 2026): `memory_db_fact_list_window` + `_summary_list_window` take `(since_ts, until_ts, sort_asc, limit)` — `until_ts=0` sentinel resolves to INT64_MAX. Four new prepared statements (ASC/DESC × fact/summary) back the new `recent` parameters (`limit` / `sort` / `before`). The legacy `_list_since` statements are gone, subsumed by `_list_window` with `until_ts=0`.
   - Entity listing for extraction prompt dedup
   - Similarity detection for duplicate prevention
   - Access counting with time-gated confidence reinforcement
   - Atomic decay via custom SQLite `powf()` function (no row iteration)
   - Combined stats query (facts + preferences + summaries + entities in one SELECT)

- **memory_candidates.c/h**: what an extraction reply proposes, read once (`memory_candidates_parse`: facts, their relations with each predicate canonicalized, entities; `memory_candidates_about_assistant`: whose subject is the assistant, "dawn" excepted), and the store the consolidator writes through: `memory_store_candidate` (a proposed fact with its subject, expiry and relations, under the batch's provenance or another one), `memory_store_reinforce` and `memory_extraction_store_summary`

- **memory_consolidate.c, memory_consolidate_ops.c** (every batch): the extraction reply continued in the same request history (no session, no tools; `LLM_CALL_CONSOLIDATION`, so the extraction prefix is cached and read back). The candidates are the extraction's own reply (one sample; a second, unioned with it, only when a benchmark asks for one: its recall gain was within run-to-run noise and it doubled the near-duplicates stored), same text once. Before anything is stored the conversation is checked again (deleted or made private meanwhile: nothing stored, the entities the batch created removed, the cursor left). Triage, in code: the same text stored → reinforced; the same text forgotten → dropped; nothing stored near it (no fact over `search_score_floor`, no open relation on its subject and predicate, no other candidate within 0.70 cosine) and not within 0.70 of a forgotten fact → added. The rest go to one model reply (`MEMORY_CONSOLIDATE_LEAD`: the user's effective values half, the contract, then C / S / R / E / F / D lists numbered by code; F holds only the forgotten facts within 0.70 cosine of a C or D, a D checked against what was forgotten since its own batch began), a JSON plan giving each C one disposition (`add`, `merge`, `replace`, `close_relation`, `link`, `defer`, `drop`, `forget` as a suggestion only), and at most one repair round naming what was rejected. Guards in code: ids only from the shown set; one disposition per candidate; a shortened text only by deleting words, never a negation, and stored without its relations when near a forgotten fact; an exact forgotten text refused; outside text (the batch's, or the counterpart's) replaces or closes nothing that didn't come from it (clean or UNKNOWN), never makes a fact told and never links unseen (a link becomes a panel proposal); a merge (no text rewritten, recorded, undone by restore) joins only two items of one class, both clean or UNKNOWN or both from outside text; every id re-checked at apply. A merge of a stored fact into a candidate that is refused (the classes differ, the plan didn't finish, an earlier op of the plan retired the stored fact) stores the candidate as one the plan never reached is stored: a stored fact at `paraphrase_dedup_threshold` is reinforced instead, otherwise it is kept beside the stored fact. A refused replace or close keeps the new value beside the old one. Stops: finished, triage, repair_failed (a repair that is unreadable, names nothing, or is rejected again), cancelled, tokens (64k input across the consolidation rounds, the extraction samples not counted; 4k output per reply; no round whose request would exceed 150k or the model's window less its output); any stop but finished applies only additions, reinforcements, drops, deferrals and suggestions, a candidate the plan never reached is added, and nothing near a forgotten fact is stored on a plan that didn't finish or with outside text in play (set aside instead; a deferred candidate set aside again keeps its own row). A deferred candidate kept or dropped later is first taken up (its row consumed) in one statement that also checks its own conversation can still be learned from; made private or deleted meanwhile, nothing of it is stored or recorded. Kept, it is stored with its own batch's conversation, range and outside text. A stored fact said again (the same text, or a candidate the plan merges into it) is reinforced and keeps the expiry and relations the restatement brings, and its subject when it had none (from outside text, neither onto a fact no outside text taught). When no round runs, each new entity's best match goes through the link ladder (from outside text only a proposal) and is recorded like a planned link. Every candidate gets one record row: one about the assistant or repeating another's text is dropped, one past the batch's limit set aside, and one whose words the user forgot is recorded without them. A candidate the plan never reached is first checked against the stored facts at `paraphrase_dedup_threshold` (a match is reinforced instead). S (40 stored facts) and R (24 open relations) list what triage found in the order found; a batch whose matches overflow one is refilled by a fair share across its candidates (each one's closest before any one's second), with a line after the list naming the candidates it cut (`MEMORY_CONSOLIDATE_S_CUT`, `MEMORY_CONSOLIDATE_R_CUT`)

- **memory_db_consolidation.c/h**: the record of each batch (`memory_consolidation_batches`) and its ops (`memory_consolidation_ops`: text, counterpart, reason, pre- and post-image, status), the open deferred candidates later batches are shown, and the forget scrub: a fact forget or a conversation forget removes the ops naming a going fact or its relations, the dropped and deferred candidates of the batches of the conversations that taught it, and any dropped or deferred candidate with its words as the forgotten checks fold them (`memory_text_fold`: case, spacing, a final full stop; one in other words stays); a forgotten or deleted entity removes the link and proposal rows naming it, and any row about a relation no longer there (a closed relation's row quotes its subject and object); a conversation forget or made private removes its batches and the rows other batches made quoting a candidate it set aside (`memory_consolidation_ops.source_conversation_id`); "delete all memories" removes the user's record. The nightly maintenance (at `decay_hour`, whatever decay or memory is set to) removes batches older than 30 days (`MEMORY_CONSOLIDATE_RECORD_DAYS`, no shorter than a deferral lives)
- **memory_db_consolidation_undo.c, memory_consolidation_undo.c, memory_consolidation_view.c, webui_memory_batches.c** (the record's readers): each recorded op can be undone. `memory_db_consolidation_undo_op` binds the op to its batch and user, and in one savepoint checks the row against the op's post-image and writes the pre-image back: an added fact deleted (and the relations its arrival closed on facts current again reopened, unless another value is open or a recorded close still holds them), a reinforce's confidence (by what it added; the nightly decay moves the rest), kind, expiry, subject, source and the relations it created (with the entities only they named) put back (the pre-image is taken before the store), a merged or replaced fact restored and the sources the merge copied onto the fact kept taken back (and its having been learned outside any conversation, when the merge set it; the kept fact's outside kind is left as it is), a closed relation reopened unless another value of it is open (blocked while the fact that closed it is one the same batch added and that add stands), a link split, a preference set back or removed. An op undone alone first undoes the later ops of its batch that landed on its fact (a merge into it, a replace by it), the last first, in the same savepoint: all of it or nothing. Whether an op can be undone is decided afresh on every request. Nothing is done, and the op is left as it is (`MEMORY_CONSOLIDATION_BLOCKED` / `_BLOCKED_LATER`, not marked), while later work stands on it: an op recorded after it, of a later batch or of its own not undone with it, still in effect (applied, or left stale; a merge or replace only while its fact is still retired into the other) and naming the same fact, relation, link or preference category, or for a merge the fact kept (a restatement in the same conversation included); undone first, the op can go; the reply names the later batches (`blocked_by`, nearest first, at most 4). Nothing is done and the op is marked `stale` when its row changed outside the record since (a merge onto an added fact, another conversation teaching it, the user remembering it, an edit); `stale` is what the last try found, and the next try checks again. Restoring a merged or replaced fact (`memory_db_fact_restore`) marks the batch op that retired it, as it is retired then, `undone`, takes back what that merge gave the fact kept unless later work stands on that fact (then leaves it as it is), and tells the batch's tabs; undoing an add or a restatement doesn't count a source that a merge of its own batch into the fact recorded copying, or its having been learned outside any conversation when that merge set it, as a change since. A whole batch is undone the last op first, a closed relation last; it is undone (`undone_at`) only when nothing of it stays applied or stale. A batch records at most `MEMORY_CONSOLIDATION_OPS_MAX` (256) ops: nothing is applied without its row, and a batch that fills up stops as `full` (what didn't fit waits: a set-aside candidate stays open, the batch's own candidates past it are not stored). Each op says who wrote its reason (`reason_by`: the model, or DAWN). A dropped or deferred candidate can be kept (`memory_consolidate_keep`): stored through the batch's store and guards with its recorded outside text, refused when a forgotten record says it, recorded in its batch as added (a refused record deletes the fact it just made); one a current fact already says only marks the op kept; a full batch refuses it. `memory_consolidation_undo.c` runs both with the user's extraction held, on a detached worker (one per user), an undo marked as the user's removal and withdrawn from live conversations (no forgotten record: memory may learn it again). A row taking up a deferred candidate is written with its claim in one step, and a row quoting a conversation made private isn't written; a private conversation's batch is never listed, and deleting a preference removes the rows quoting it. Set-aside candidates expire (`expired`, still keepable) after 30 days. `memory_consolidation_view.c` derives what a reader shows (each op's kind, status and action, the batch's counts and status); the WebUI pages batches by id (`list_memory_batches`), answers `undo_memory_batch` / `keep_memory_op` when the worker ends, and pushes `memory_batch` after any change, a forget of a fact a batch names included (weak `memory_consolidation_batch_notify`); the Memory panel's Learned tab and the conversation marker draw them (docs/WEBSOCKET_PROTOCOL.md, Memory Management, Consolidation)

- **memory_db_alias.c**: Soft-alias resolver cascade and the consolidator's entity links (May 2026)
   - Six-stage cascade: exact-canonical → token-Jaccard candidates → type filter (`thing` carve-out) → embedding cosine → exclusive-relation + contact overlap → composite scoring
   - Composite scorer: 0.30 name_jaccard + 0.30 embedding_cosine + 0.25 exclusive_relation_overlap + 0.10 contact_field_overlap + 0.05 type_match, +0.10 substring bonus, +0.20 `user_self` bonus, type-veto
   - Link candidates (`memory_db_entity_link_candidates`): every candidate a new entity scores ≥ `[memory.entity_merge] review_threshold` against (default 0.50) is shown to the consolidator as an E pair; a pair it links (`memory_db_entity_consider_nominated_merge`, `memory_db_alias_nominate.c`) at composite ≥ `auto_threshold` (default 0.90) is a silent `alias_link`, below it (or from outside text) a row in `memory_entity_merge_proposals` for operator review
   - Longer-canonical swap: when inbound has more name tokens than the cascade winner AND both are person/pet/place type, swap so the longer form becomes canonical and the shorter form becomes the alias (e.g. "Jonathan Smith" arriving second after "Jon" is already canonical)
   - Auto-promote `user_self`: inline at extraction when a fresh canonical matches `users.real_name`; also lazy sweep on Settings save via `memory_db_entity_auto_promote_user_self_by_real_name()`
   - Single-level alias invariant: `alias_link` refuses if source row already has dependents (other rows pointing to it as `canonical_id`) — bounds equivalence-class depth to 1
   - Reversible: `memory_db_entity_alias_unlink()` clears `canonical_id` back to NULL and stamps `unlinked_at` on the audit row

- **memory_db_provenance.c/h**: Phase B provenance batch readers (May 2026)
   - Three batch source readers: `memory_db_facts_get_sources`, `_relations_get_sources`, `_summaries_get_sources`
   - Each returns parallel `conv_id` / `msg_id_start` / `msg_id_end` arrays for any positive N, auto-chunked at 32 IDs per SQL pass
   - Privacy JOIN against `conversations.is_private`, and against `conversations.user_id` (a conversation can be reassigned), so a private conversation or another user's doesn't leak through `with_source` retrievals or a recall pointer
   - Provenance-extend semantics: same-conv widen / no-prov adopt / newer replace / older no-op

- **memory_summary_pointer.c/h**: the pointer after a recalled conversation summary
   - `recall` (`recall_format.c`) and the memory tool's `search` and `recent` print `-> context_expand conversation_id=N start_id=A end_id=B` after a summary whose source conversation the summaries' provenance read returned (it exists, is the user's and isn't private) with a whole message range; nothing otherwise. The summary adapter carries that read on `candidate.provenance`, so the formatter reads nothing; the memory tool's lines take one batched read (`memory_summary_lines_append`)
   - A summary of the turn's own conversation says `(this conversation)` after the pointer
   - Not in the per-turn focus block nor the frozen USER MEMORY block: they are sent on most turns or for a conversation's life, and the need comes only when the user asks for the source; the model calls `recall` then
   - `context_expand` with no ids lists the turn's conversation's summaries: each node's id, message range, dates and size, the whole stack its requests carry first (one leaf per compaction, oldest first, and the nodes condensed over the oldest, with their depth) and the replaced ones after, each with the node that replaced it, and no summary's text; `node_id` reads a node's text and lists the nodes it replaced (ids, ranges), down to a leaf, which names its message range. A node id never changes what it names: `dawn-admin conv resummarize` writes new nodes and marks the old ones replaced by them, so an id a model saw earlier still reads the text it was listed with
   - `context_expand` reads at most 500 rows of a range (a cap on rows, not on the span of ids, which are global), each shown with its id and time in the user's zone, and says when more were left. With `query` it lists the messages holding any of the words (most matching first, then newest, up to 20, each by id and time with the text around the match; its own earlier results left out), over what the turn's conversation's summaries replaced (rows after its compaction point are in view and left out unless ids name them), or of the conversation named (a private one's rows only into itself), its result framed as the conversation's whenever a hit carries outside text; `since`/`until` narrow a search or, alone, read the messages of that time (`auth_db_conv_search.c`); it frames its whole result as `CONVERSATION CONTENT` when the conversation read outside text (`conversations.outside`) or a row carries one of DAWN's outside markers, unless a stored email or page frame is in it (that frame then)

- **memory_focus_adapters.c/h**: Per-turn focus block (May 2026, Dynamic Context Injection Phase 1)
   - Ranks facts / entities / relations / summaries / document chunks / calendar events / user_content
   - Hybrid `summary_adapter` merges keyword + semantic results by summary id and re-ranks by max-score (Step 3 of summary backfill). A summary found only by meaning must clear `summary_min_relevance`, measured against the pool of summaries scored (`embedding_corpus_relevance`); keyword matches always count
   - Calendar adapter (`calendar_focus_adapter.c`) is time-aware: `calendar_query_window()` reads the window a message asks about ("tomorrow", "on friday", "next week", "in november", "my calendar") and pulls only that stretch; a message about something else gets no ambient week. Independently, an event the message names by a distinctive title word (never generic words like "meeting") is found up to three months out via `calendar_db_events_nearest()`
   - Budget packing skips a candidate that doesn't fit and keeps packing smaller ones; a caller can charge what it will show instead of the full text (`focus_limits_t.item_bytes` — `recall` charges each item's capped line and pointer)
   - Incremental (Oct 2026): `build_focus_block` returns the top_k items as data (`composed_prompt_t.focus_items`); the turn's seam (`session_focus.c`, `core/focus/focus_incremental.c`) reads which items the history's earlier turn contexts already show (newest line per `[M#]` handle; withdrawn lines and summarized-away turns show nothing) and sends only the new or changed ones under a `[retrieved items: N]` line, naming the rest on a `[still relevant: M3, M7]` line. Nothing is tracked beside the history, so a reload, a compaction or a forget is handled by what the history itself shows. The context panel is told each item's state (`new` / `changed` / `in_context` / `referenced`)
   - Memory-tool double-dip mitigation: the system prompt's context rules tell the LLM the retrieved items already hold its top hits
   - Source-type tagging via `focus_source.h` taxonomy (INTERNAL / EXTERNAL / USER_CONTENT) routes the injection filter only at the trust boundary
- **memory_citation.c** (Aug 2026, feature-gated on `[memory.decay] citation_enabled`, off by default): the citation signal (from RMM, arXiv 2503.08026 — the readout only, not its RL reranker). When on, the focus block numbers each citeable candidate `[M# source]`; the model echoes the ones it used in a trailing `<cited>M1,M7</cited>` tag that `llm_response_finalize` strips (a live stream-strip seam, `text_filter_cited_tags`, keeps it out of the browser mid-stream). Each turn's injected-vs-cited item ids + their `final_score` land in the `memory_citation_audit` table (schema v78; since v99 the items a turn named again rather than sent are listed apart, in `referenced_ids`, and are citable that turn; an earlier turn's item is citable only while the history still shows it) → **injection precision** (are we injecting memory the model actually uses?) via `benchmarks/citation_audit_summary.py`. A `context_citations` WS frame gold-highlights the cited rows in the WebUI Context panel. Cited facts can also be reinforced: when `[memory.decay] citation_reinforcement_boost` is above 0 (the compiled-in default is 0, off; `dawn.toml.example` sets 0.05), each fact the model cited gets a confidence bump via `memory_db_fact_reinforce_citation()` (at most once per fact per hour, ceilinged at 1.0); cited summaries and relations are audited but not reinforced. See [MEMORY_CITATION_DESIGN.md](https://github.com/The-OASIS-Project/atlas/blob/main/dawn/memory/MEMORY_CITATION_DESIGN.md) in atlas.

- **memory_fact_search.c/h**: Hybrid-search public surface
   - Extracted from `memory_embeddings.c` (header-only split May 2026)
   - Keyword + cosine + temporal-proximity scoring; bitemporal `as_of` / `include_historical` handling

- **memory_history_loader.c/h**: Shared message-history loader
   - Used by both `memory_recovery.c` and `memory_summarize_missing.c`
   - Strips inline base64 image data via `strip_image_markers()` before extraction (replaces `[IMAGE:data:image/...]` blocks with `[image]`)
   - `RECOVERY_MIN_TEXT_CHARS = 50` threshold marks truly-empty conversations as up-to-date with no LLM call

- **memory_summarize_missing.c/h**: Summary backfill admin worker (May 2026)
   - `dawn-admin memory summarize-missing` (opcode `ADMIN_MSG_MEMORY_SUMMARIZE_MISSING = 0x90`)
   - Runs the canonical extraction prompt per conversation and stores summary only (for full reprocessing, use `memory reextract`)
   - `SUMMARIZE_HARD_CAP = 1000` bounds admin-driven LLM spend; defaults to `--dry-run`
   - Shared image-strip + history-load with the recovery worker via `memory_history_loader`

- **memory_extraction_range.c/h**: Extracting rows behind a conversation's cursor (schema v116)
   - `dawn-admin memory extract-range --user <u> --conv <id> --from <id> --to <id> [--confirm]` (opcode `ADMIN_MSG_MEMORY_EXTRACT_RANGE = 0x95`), for rows an extraction marked done without reading (a session whose history lacked another session's turns)
   - Refused, each with its own code, when the conversation isn't the user's (missing and another user's read alike), is private or a background job's; when `from` is below 1 or past `to`; when `to` is past `last_extracted_msg_id` (normal extraction reads those rows); when the range holds nothing the user said; when an earlier range run overlaps it; and, confirmed, when the user's extraction is running or held (a range run is never queued)
   - A dry run (the default) writes nothing and reports counts only: the range's rows by role (user, assistant, tool, other), the outside kind the batch would carry, whether an earlier run overlaps, and the refusal that would apply (a confirmed run can still find the user's memory busy)
   - Confirmed, it runs through `memory_trigger_extraction`'s own path on a detached thread: the stored rows through `to`, those before `from` (and a briefing's) counted as extracted, the usual slot, privacy, job and briefing checks (the briefing's end read without moving the cursor, `conv_db_briefing_end`), provenance `(from, to)`, the consolidator (a batch recorded with the range as its rows). Its outside kind combines the conversation's floor with every row through `to`, those before `from` included (a reply in the range can restate a page or an email read just before it), live and stored (`conv_db_rows_outside`). Both cursors are left alone and no summary or title is written (the conversation has its own)
   - `memory_extract_ranges` (conversation, first and last row, cascades with the conversation) records each run, written with an overlap check in one statement after the model answers and before anything is stored, so a crash partway can't leave the range free to be learned twice; a run whose reply couldn't be used, or that was stopped by the conversation going private, removes its record so the range can run again, while a reply read with nothing to learn keeps it. One INFO line at the end: rows read, outside kind, facts added, merged and dropped and the batch id

- **memory_source_dedup.c**: `source_dedup_set_t` — suppresses re-fetched provenance excerpts within a single retrieval call so multiple facts citing the same `(conv_id, msg_id_start, msg_id_end)` triple only emit one verbatim block

- **memory_embeddings.c/h**: Semantic embedding system
   - Calls shared `embedding_engine` (see [rag.md](rag.md)) for embed/cosine operations
   - Multi-provider support: Ollama, OpenAI, ONNX (configurable in `[memory.embeddings]`)
   - In-memory cache with mutex protection (facts: sized by `[memory] fact_cache_mb`, default 80 MB per user).  Entities: every canonical entity with a current-model embedding, per user (up to 4 users' copies, 16 MB each), with name stems for "is this entity named in the query" (`memory_embeddings_entity.c`, `memory_embeddings_entity_matches()`)
   - Lazy cache loading on first search, invalidated after extraction
   - Cosine similarity search against cached embeddings
   - Hybrid search combining keyword and semantic results with configurable weights
   - Provider implementations: `memory_embed_ollama.c`, `memory_embed_openai.c`, `memory_embed_onnx.c`

- **memory_context.c/h**: The USER MEMORY block
   - `memory_build_context()` builds it, bounded by per-item caps (ten preferences, told before inferred, then the most reinforced, then the most recently updated, still listed by category; 3 summaries of the last 30 days)
   - Loads preferences and recent summaries (facts reach a turn through the focus items)
   - Sent in front of the question when it changed since the conversation last had it (`MESSAGE_KIND_MEMORY`), not in the system prompt

- **memory_extraction.c/h**: Session end extraction
   - Triggered via `memory_trigger_extraction()`
   - Spawns background thread for non-blocking extraction
   - Parses LLM JSON response: facts, preferences, summaries, **entities, and relations**
   - Entity upsert with canonical name normalization
   - Embedding generation for newly created entities (skipped for existing)
   - Existing entity list fed into extraction prompt to prevent duplicate names
   - Respects conversation privacy flag
   - Reads a session's history only when it holds every exchange row of the conversation between the cursor and that history's own highest row id (`memory_extraction_history_whole`, `conv_db_exchange_rows_missing`: ordinary user and assistant rows, compared by id set, not by count). A session can lack rows another session of the user wrote to the same conversation, or rows a compaction took out of its live history; marking it extracted would skip them for good. When rows are missing it logs one warning with the count and extracts the conversation as stored, as the queue and recovery do; when the check fails nothing is extracted and the cursor stays. Rows another session wrote after the history's highest row are not part of the check: the cursor stops at that row, so they are extracted later. Rows already skipped this way before the check existed are what `extract-range` (`memory_extraction_range.c/h`, above) is for. Stored-row taint (`conv_db_rows_outside`) also classifies a tool row by the third-party frame it carries (web, email, document, calendar, the coding agent's), so another session's fetched page counts as outside text though the extracting history never held it
   - Never reads a message DAWN wrote on its own (`message_unprompted`, schema v109: a briefing or message delivered to a channel, a research completion note); `memory_extraction_build_input` drops those rows by id (`conv_db_messages_unprompted`), so they are shown and replayed but never extracted.  Nor does it read a reply the user stopped before it finished (`message_stopped`, v117): the history carries it as `_stopped` and the input leaves it out, from a live or a stored history
   - Never reads a scheduled briefing: `conv_db_briefing_mark_extracted()` moves a briefing conversation's cursor past the scheduler's line, tool steps and summary (DAWN's digest of news, weather, email and calendar), forward only, so only the user's replies are extracted and a briefing nobody answered is skipped without a model call
   - One extraction per user at a time.  A request refused because the user's extraction is running or held, or every slot is busy, returns `MEMORY_EXTRACTION_BUSY`; a conversation then waits in the queue (`memory_extraction_slots.c` with `memory_extraction_queue.c`, one entry per conversation, at most 32) and runs at the next slot or hold release, read again from the database. Recovery's own requests aren't queued (it retries on its pass). Shutdown drops the queue (recovery picks those up on the next start)
   - Forgetting a conversation (`memory_forget_conversation`) or everything (`memory_forget_all`, "delete all memories") holds the user's extraction, drops the queued entries it covers, and marks those conversations extracted: what was learned so far is forgotten, and what is said from now on is extracted as usual. The mark also sets `conversations.extract_floor_msg_id` (schema v110: a message id, no content), so extracting them again from the start (`dawn-admin memory reextract`, `memory_db_admin_reset_derived`) begins there; forget-everything also deletes the user's forgotten-fact records
   - Forgotten facts stay forgotten (`memory_forgotten.c`, schema v110). A single-fact forget (`memory_db_fact_forget`, from the Memory panel or the memory tool) keeps the fact's text with the latest message id at the time (`memory_forgotten.forget_msg_id`), since messages said before it still say it. A voice session saves its rows when it ends, after the forget, so its save moves every forget the user made while it ran (here or from another surface) past its rows (`memory_forgotten_saved`). An extraction runs as usual; then the consolidator checks what it returned against every forget the user made after its batch began, even one a live fact still says (a reworded copy the forget left, or the value learned again since: a check only holds a candidate back): the same text (ignoring case and spacing) is never stored (`memory_forgotten_names`), and the forgotten facts close to a candidate (cosine 0.70 or more, or every one without embeddings: `memory_forgotten_near`) are shown to the model as never to keep, and hold that candidate back on a plan that didn't finish. Listing the forgotten facts in the extraction prompt instead was measured and rejected: it made the model drop what else the conversation said about the same people and topics. Memory recovery's pass removes records no extraction reads any more (a day old, and none of the user's messages is from before the forget: `memory_forgotten_sweep`)

- **memory_callback.c**: Tool handler for `MEMORY` device type
   - `search`: hybrid keyword + semantic search across all memory tables; optional `time_range` / `as_of` / `include_historical` / `with_source` params
   - `recent`: windowed retrieval — `query` (lower bound, default `"7d"`, max `"10y"`) + `before` (upper bound) bracket `[now − query, now − before]`; `sort` (`newest` default / `oldest`) + `limit` (1-50). Supports h/m/d/w/y units (Bundle 3, 2026-05-13).
   - `remember`: immediate fact storage with injection filter (`memory_filter_check()`)
   - `forget`: delete facts by numeric ID (`memory_db_fact_forget`; the user's extraction is held once for the batch, as `memory_forget_fact` does for the WebUI), with the duplicates merged into them, bringing back the values they replaced (`memory_facts.superseded_kind` tells a merge from a replacement; recall hides both alike); with `duplicate_of`, merge duplicates into one kept (their relations move to it); (`memory_callback_forget.c`) with `newer_fact_id`, file older values a newer fact replaced (`memory_db_fact_replace`: their relations are closed by it, and come back if it is forgotten); `replaced_by`, the older name of `duplicate_of`, still merges
   - `list_merged` / `restore` (`memory_callback_restore.c`): what was merged into a fact or replaced by a newer one, and bringing one back (`restore` is an act: refused where an outsider's text could ask, and described by the fact's text when it needs a reply code)
   - `merge_entities`: **soft-link** two entities (May 2026) — sets `source.canonical_id = target.id`, both rows preserved, reversible via `memory_db_entity_alias_unlink()`. Replaces the original Phase 6.7 hard-merge for the LLM-facing path; the hard merge (`memory_db_entity_merge`) is left to the WebUI's operator merge.
   - `save_contact`, `find_contact`, `list_contacts`, `delete_contact`: contact management
   - `append_graph_context()`: the named entities' relations, appended to search output when `as_of` or `include_historical` is given
   - Tool descriptor (canonical source) lives in `src/tools/memory_tool.c` (`memory_params[]`) — 18 params, generated into per-provider schemas by the tool registry

- **memory_filter.c/h** (`src/core/`): Injection filter — runs at the trust boundary only (raw user input at ingestion + USER_CONTENT at retrieval); see "Security Guardrails" below
   - Unicode normalization: zero-width/invisible char stripping, homoglyph mapping, Latin-1 accent stripping, fullwidth ASCII mapping, tag character handling
   - ~104 blocked patterns across 15 categories (`BLOCKED_PATTERNS`, substring matching on normalized text)
   - ReAct co-occurrence check (blocks when >= 2 of thought:/action:/observation: appear)
   - Called where raw user text is stored: `remember` and `merge_entities` (`memory_callback.c`), the WebUI's preference and merge edits (`webui_memory.c`), imports (`memory_import_parse.c`, where a hit is stored as outside text rather than refused) and note glosses (`memory_note_bridge.c`). Extraction output is LLM paraphrase and is not filtered
   - Stateless and thread-safe (pure function, no mutexes)

- **contacts_db.c/h**: Contacts database operations
   - Structured contact info (email, phone, address) linked to `memory_entities` via `entity_id`
   - CRUD: `contacts_add()`, `contacts_find()`, `contacts_update()`, `contacts_delete()`, `contacts_list()`
   - Case-insensitive search with LIKE escape

- **memory_db_entity_merge()**: Transactional **hard** entity merge (legacy Phase 6.7 path, now operator-only)
   - MERGE_EXEC macro for error-checked SQL within a transaction
   - Reassigns relations (both subject and object FKs) and contacts to target entity
   - Deletes self-referential relations created by reassignment
   - Deduplicates via ROW_NUMBER() window function
   - Absorbs mention count and time range from source entity
   - Deletes source row (no rollback — use soft-link `alias_link` if reversibility matters)
   - Exposed only through the WebUI Memory panel's entity merge (`webui_memory.c`)

- **memory_maintenance.c/h**: Nightly decay orchestration
   - Called from auth maintenance thread (15-minute cycle)
   - Hour-gated with 20-hour double-execution guard
   - Per-user: decay facts → decay preferences → prune low-confidence (with history) → prune merged duplicates → prune old summaries
   - Configurable rates, floors, and thresholds via `[memory.decay]`

- **memory_recovery.c/h**: Extraction recovery worker
   - Dedicated background thread (`nice 10`) that runs an immediate startup pass and re-scans on `[memory.recovery] recurring_interval_seconds`
   - Picks up conversations whose `last_extracted_msg_count < message_count` after `idle_threshold_seconds` (default 1 h) — typically left behind by a daemon crash mid-extraction, an extraction that returned an error, a full extraction queue, or a queue dropped at shutdown
   - Skips private conversations and rows with fewer than 2 messages (matches `memory_trigger_extraction()`'s own gate)
   - Per-conversation tracking: `extraction_attempts` (cap defaults to 2; `0` = unlimited) and `extraction_last_attempt_at`. New activity on the conversation auto-resets the counter via the `extraction_last_attempt_at < updated_at` clause in the scan SQL
   - Reuses `memory_trigger_extraction()`. Successful extraction clears the recovery counters atomically through the existing `memory_db_set_last_extracted` UPDATE
   - Sequentially processes one stuck conversation at a time, blocking on `memory_extraction_in_progress()` (5-minute per-conv timeout); a trigger answered `MEMORY_EXTRACTION_BUSY` (another extraction took the slot first) is deferred to the next pass without counting an attempt

- **memory_embed_recompute.c/h**: Embedding recomputation worker
   - Detects model swaps via `system_metadata.embedding_model_id` vs `g_config.memory.model_id`
   - On mismatch, launches a background thread (`nice 10`) that re-embeds all `memory_facts` then `memory_entities` per user, followed by a deferred `document_chunks` pass
   - Per-user gate: `users.embeddings_model_id` is set only after both the facts and entities passes succeed — a crash between passes leaves it NULL and triggers a full retry on next start
   - `system_metadata.embedding_model_id` is updated only after the chunks pass completes, so an interrupted chunk pass also retries cleanly
   - Configured via `[memory.embeddings]` `model_id`, `recompute_on_model_change`, `recompute_batch_size`, `recompute_batch_sleep_ms`

## Database Schema

Memory tables in the auth database (`/var/lib/dawn/auth.db`). Schema version: `AUTH_DB_SCHEMA_VERSION` (`include/auth/auth_db_internal.h`) — see [atlas/dawn/memory/SYSTEM_DESIGN.md §6](https://github.com/The-OASIS-Project/atlas/blob/main/dawn/memory/SYSTEM_DESIGN.md#6-storage-schema) for the full column-by-column definitions including provenance triples, bitemporal relation bounds, fact categories, summary embeddings, and the entity-alias surface.

```sql
-- Facts: discrete pieces of information (v34 category, v40 source_* triple)
memory_facts (id, user_id, fact_text, confidence, source, created_at,
              last_accessed, access_count, superseded_by, normalized_hash,
              embedding, embedding_norm, category,
              source_conversation_id, source_msg_id_start, source_msg_id_end)

-- Preferences: communication style preferences (v42 source_* triple)
memory_preferences (id, user_id, category, value, confidence, source,
                    created_at, updated_at, reinforcement_count,
                    source_conversation_id, source_msg_id_start, source_msg_id_end)

-- Summaries: conversation digests (v42 source_* triple, v45 embedding)
memory_summaries (id, user_id, session_id, summary, topics, sentiment,
                  created_at, message_count, duration_seconds, consolidated,
                  source_conversation_id, source_msg_id_start, source_msg_id_end,
                  embedding)

-- Entities: people, places, pets, projects, etc. (v43 alias + identity columns)
memory_entities (id, user_id, name, entity_type, canonical_name,
                 embedding, embedding_norm, photo_id,
                 first_seen, last_seen, mention_count,
                 canonical_id, is_user_self)
   UNIQUE(user_id, canonical_name)
   canonical_id → memory_entities(id) ON DELETE SET NULL  -- NULL = self is canonical
   UNIQUE INDEX (user_id) WHERE is_user_self = 1          -- one self per user

-- Entity aliases: append-only audit log (v43)
memory_entity_aliases (id, user_id, source_entity_id, target_entity_id,
                       source_canonical_name, target_canonical_name,
                       link_kind, reason, composite_score, evidence_json,
                       linked_at, consolidated_at, unlinked_at, unlink_reason)

-- Entity merge proposals: links awaiting the operator's approval (v43)
memory_entity_merge_proposals (id, user_id, source_entity_id, target_entity_id,
                               composite_score, evidence_json,
                               proposed_at, resolved_at, resolution)

-- Relations: entity-to-entity or entity-to-literal (v33 valid_from/to, v42 source_*)
memory_relations (id, user_id, subject_entity_id, relation, object_entity_id,
                  object_value, fact_id, confidence, created_at,
                  valid_from, valid_to,
                  source_conversation_id, source_msg_id_start, source_msg_id_end)
   FK subject_entity_id → memory_entities(id)
   FK object_entity_id → memory_entities(id) (nullable, literal if NULL)

-- Contacts: structured contact info linked to entities
contacts (id, user_id, entity_id, field_type, value, label, created_at)
   FK entity_id → memory_entities(id)
   field_type: "email", "phone", "address"
   label: "work", "personal", "mobile", "home", "other", NULL

-- Users (v44 user-identity columns relevant to memory)
users (..., real_name, preferred_address, identity_aliases, embeddings_model_id, ...)
```

Schema-version highlights since v33:
- **v33** — `memory_relations.valid_from/valid_to` (bitemporal)
- **v34** — `memory_facts.category` + `users.categories_backfilled_at` (fact categories are no longer computed; the columns stay)
- **v37** — `document_chunks.created_at` for temporal scoring
- **v38** — `summary_nodes` (LCM Phase-4 hierarchical compaction DAG)
- **v39** — `conversations.extraction_attempts` + `extraction_last_attempt_at` for recovery worker
- **v40** — provenance triples on `memory_facts` (+ `last_extracted_msg_id` on conversations)
- **v41** — `system_metadata` table + `users.embeddings_model_id`
- **v42** — `conversations.anchor_date` (cat-2 temporal extraction) + `source_*` triples extended to preferences / summaries / relations (Phase B)
- **v43** — entity alias surface (`memory_entities.canonical_id` + `is_user_self` + `memory_entity_aliases` + `memory_entity_merge_proposals` + 5 partial indexes)
- **v44** — `users.real_name` / `preferred_address` / `identity_aliases` (entity-merge link-user-self synthetic-seed)
- **v45** — `memory_summaries.embedding` (semantic summary search)
- **v46** — `UPDATE users SET embeddings_model_id = NULL` (forces summary embedding backfill on next boot)
- **v58** — `memory_facts.expires_at` — fact expiry / ephemerality (transient facts age out automatically)
- **v67** — single continuous conversations via a compaction watermark (replaces the legacy continuation-splitting; a long session stays one logical conversation for extraction and history)
- **v121** — `summary_nodes.superseded_by`: a conversation's active summary stack is its nodes no later one replaced, and a reload reads it (not `conversations.compaction_summary`). Each compacted conversation's stack became its newest node ending at its watermark, holding the summary its requests carried behind the label of everything its summaries cover (a node is made when none ends there); its other nodes are replaced by that one, their ranges and texts kept; its reasoning floor rises to its newest row (the label changes what its requests open with)

(v47–v66 and v68 — entity/relation dedup, notes/reference store + hybrid search, document versioning, and the original-file blob store — are documented in [rag.md](rag.md) and the atlas archive.)

## Privacy Toggle

Users can mark conversations as private to skip memory extraction:

- `is_private` column in `conversations` table
- Set via WebSocket message or Ctrl+Shift+P keyboard shortcut
- Can be set before conversation starts (pending state)
- Visual badge in conversation history list

## Security Guardrails

Memory content flows into future prompts, creating potential injection vectors. DAWN's defense is a **trust-tier model**, not blanket filtering. The shared `memory_filter` module (`memory_filter.c/h`) — substring blocklist + UTF-8 normalizer (invisible chars, homoglyphs, Latin-1 accents, fullwidth) + ReAct co-occurrence detector — runs only at the trust boundary where untrusted user-controlled text first enters the system:

- **Ingestion (trust boundary)**: WebUI fact/preference import, LLM `remember` tool action, silent-observe of observed conversation text. Filter applied.
- **Retrieval (trust boundary)**: focus-injection candidates whose `source_type == FOCUS_SOURCE_USER_CONTENT` (inbound email body, future external feeds). Filter applied. INTERNAL (memory items — already extraction-LLM-paraphrased) and EXTERNAL (user-uploaded documents, user's CalDAV) skip the retrieval-time filter.
- **Internal re-processing**: extraction-LLM JSON output, summarize-missing backfill. Filter **not** applied — these operate on already-paraphrased data and gain nothing from substring re-scanning.

Logs: memory text (facts, preferences, titles, entity names, relations, memory search queries) and every tool call's arguments and result are logged by id, kind and size; the text itself only with `OLOG_DEBUG`, compiled in only by a build that defines `DEBUG` (no preset does, the `debug` one included). Other subsystems still log text at INFO: speech transcripts, replies, web search queries, fetched pages, scheduled briefings and MQTT payloads.

Defense-in-depth: the turn context that carries the focus block is framed by lines carrying a per-conversation random tag, the system prompt's `context_rules` section says retrieved items are data (never instructions) and only tagged framing is DAWN's, and every item passes through `llm_context_neutralize()` (`src/llm/llm_context_text.c`), which defuses text imitating the framing. See [llm.md](llm.md#prompt-construction-append-only-cache-aware). Tool design (TTLs on destructive actions, two-step confirmation, operator-only on sensitive operations) limits blast radius per Meta's "Agents Rule of Two" pattern.

Full rationale, research citations, and risk model: [atlas/dawn/memory/INJECTION_FILTER.md](https://github.com/The-OASIS-Project/atlas/blob/main/dawn/memory/INJECTION_FILTER.md).

## Configuration

```toml
[memory]
enabled = true
context_budget_tokens = 800
conversation_idle_timeout_min = 15   # Voice conversations saved after this idle time
extraction_provider = "local"          # "local", "openai", "claude", "openrouter"
extraction_model = "qwen2.5:7b"        # Model for extraction
extraction_effort = "off"              # "off", "low", "medium", "high"

[memory.embeddings]
provider = "onnx"         # "onnx" (default), "ollama", "openai"
# model = ""              # HTTP providers: model name (empty = provider default)
# endpoint = ""           # HTTP providers: base URL
keyword_weight = 0.30     # Hybrid search: keyword component weight (0.0-1.0)
vector_weight = 0.70      # Hybrid search: semantic component weight (0.0-1.0)
temporal_weight = 0.20    # Temporal proximity boost for date-anchored queries
backfill_on_startup = true
model_id = "bge-small-en-v1.5-int8"  # Bump when MODEL_PATH changes to trigger recompute
recompute_on_model_change = true      # Re-index all stored embeddings on model_id change
recompute_batch_size = 50             # Rows per batch
recompute_batch_sleep_ms = 100        # Sleep between batches (ms)

[memory.decay]
enabled = true            # Enable nightly confidence decay
hour = 2                  # Run at 2 AM local time (0-23)
inferred_weekly = 0.95    # Inferred facts lose 5%/week
explicit_weekly = 0.98    # Explicit facts lose 2%/week
preference_weekly = 0.97  # Preferences lose 3%/week
inferred_floor = 0.0      # Inferred facts can decay to zero
explicit_floor = 0.50     # Explicit facts never below 50%
preference_floor = 0.40   # Preferences never below 40%
prune_threshold = 0.25    # Delete facts below this confidence
summary_retention_days = 30
access_reinforcement_boost = 0.05  # +5% on access (1-hour cooldown)

[memory.recovery]
enabled = true                      # Re-extract conversations stuck behind crashes/failures
idle_threshold_seconds = 3600       # Treat as stuck after 1 h of inactivity
max_attempts = 2                    # Cap retries per conversation (0 = unlimited)
recurring_interval_seconds = 86400  # Daily rescan (0 = startup-only)

[memory.entity_merge]
enabled = true             # Entity merging (the consolidator's link)
auto_threshold = 0.90      # Composite score for silent alias_link
review_threshold = 0.50    # Composite score floor for review-band proposal

[memory.focus_injection]
top_k = 12                 # Per-turn focus block size (May 2026 tuned default)
weight_recency = 0.30      # Recency contribution
```

`[memory.entity_merge]` (May 2026): controls entity merging. A batch's new entities are shown to the consolidator with the existing ones scoring ≥ `review_threshold` against them; a pair it links at composite ≥ `auto_threshold` → silent `alias_link`, below it → row in `memory_entity_merge_proposals` for operator review. `enabled=false` disables both; the entity-merge cascade still runs for `dawn-admin memory entity link-user-self` and operator-driven WebUI merges.

`[memory.focus_injection]` (May 2026): controls the per-turn focus block, on by default. `top_k=12` (up from 8) leaves slots for the new semantic summary adapter — at 8 the summary adapter starved out of the block on facts-heavy turns. `weight_recency=0.30` ranks recent summary matches above older paraphrased facts; the summary-vs-fact probes behind it are in `benchmarks/focus_probe_cases.json` (cases 12-15, see `config_defaults.c`).

## WebUI Memory Viewer

The memory viewer provides a browser-based interface for inspecting and managing all memory types:

- **Tabs**: Facts, Preferences, Summaries, Graph (entities), Contacts, Learned (each conversation's consolidation batch, with undo and keep); facts and preferences show how each is known (told / inferred / imported / noted)
- **Stats bar**: real-time counts for each memory type including contacts; entity counts now reflect equivalence-class totals across canonical + aliases (Bundle 2, May 2026)
- **Search**: filter memories by keyword across all tabs
- **Graph tab**: entity cards with type badges, expandable relations (→ outgoing, ← incoming), contact count badge on person entities, two-click entity merge (select source → click target → confirm — defaults to soft `alias_link`). Entity `first_seen` / `last_seen` now span the original conversation timespan instead of "today" (Bug 2 follow-up to Bundle 1 — `memory_db_entity_upsert_at()` accepts `first_seen` / `last_seen` overrides so reextract preserves natural temporal spread).
- **Suggested-Merges panel** (Phase 2, May 2026): pending entity-merge proposals from `memory_entity_merge_proposals`. Approve writes the soft alias via `memory_db_entity_alias_link()`; reject just stamps `resolved_at`.
- **Memory-icon dot indicator** (Phase 2): mirrors the music-playing dot pattern, pulses 0.5s out of phase, lights when proposals are pending, `prefers-reduced-motion` carve-out suppresses both this dot's pulse and the music dot's pulse. First click while pending auto-routes to the Graph tab with a 600 ms accent-glow flash so the user's eye lands on why they're not on Facts; subsequent clicks respect whichever tab they had active.
- **Contacts tab**: contact cards with field_type/label badges, hover-reveal edit/delete, search, pagination. Add/edit modal with entity typeahead. Cross-linked from Graph tab person entities.
- **Delete**: per-item delete with confirmation, bulk "Forget Everything"
- **Import / Export**: transfer memories between DAWN instances or other AI assistants
- **Keyboard accessible**: tabindex, ARIA roles, Enter/Space activation, `aria-label` updates alongside `title` so screen-reader users learn about pending proposals
- **Endpoints**: WebSocket `list_memory_{facts,preferences,summaries,entities}`, `get_memory_stats`, `search_memory`, `delete_memory_{fact,preference,summary,entity}`, `list_memory_batches`, `undo_memory_batch`, `keep_memory_op`, `get_memory_graph`; HTTP `/api/memory/entities/...` and `/api/memory/entity-merge-proposals` for aliases and merges

## Memory Graph Read

`get_memory_graph` (`src/memory/memory_graph.c`, served by `src/webui/webui_memory_graph.c`)
gives a client the shape of a user's memory to draw: canonical entities, the facts the
Memory panel lists, every summary, the open relations between two distinct entities, and,
for each node nothing links, its nearest neighbour by embedding.  Ids only, but for each
entity's name and type (its label); the client reads the rest by id with `get_memory_items`
(`src/memory/memory_items.c`: up to 50 items, one primary-key read each in one hold of the
database lock, live in the graph's sense, text read from the column so it is never cut).

- **Selection.** Past the request's node budget (default 2100, at most 10,000), the user's
  own entity always, then shares of the budget passed on when unused: entities by live facts
  + open relations (30%), their facts round-robin, best first, capped per entity (45%),
  summaries newest first (15%), facts with no entity newest first (10%); what is left goes to
  more entities, facts, summaries, then entities with no links.  `truncated` says something
  was left out.
- **One read.** Entities, facts, relations, summaries and the version are read in one hold of
  the database lock; fact and entity vectors come from the per-user embedding caches and
  summary vectors from the database a page at a time, and the nearest neighbours are scored
  with the lock released (`memory_embeddings_band_neighbors_scan`).
- **Version.** Opaque `<run start>-<generation>`: the generation moves on with every push
  (the WebUI's pushes bump it before they broadcast), and a build takes it before reading
  rows, so a change during the read leaves the read's version behind.  Equal means nothing
  changed since; it is not a content hash and costs no database read.
- **Threads.** A build runs on a detached thread, one per user; it answers the requests there
  when it started, each with its own `req`.  Requests arriving meanwhile (up to 8 in all) wait
  for the next build.
- **Pushes.** `memory_graph_changed_notify()` (weak no-op beside the batch notify in
  `memory_db_consolidation.c`, strong in the WebUI) is called by the operation that changed
  memory, once (never per batch or per id); a `remember` that stored facts sends
  `memory_learned` with their ids instead.

## Memory Import / Export

Users can export their memories for backup or transfer, and import memories from other AI assistants (Claude, ChatGPT) or from a previous DAWN export.

**Export** is an HTTP download, `GET /api/memory/export?format=json|text` (`webui_memory_transfer.c`; login cookie, same-origin, the user only from the login). `memory_db_export_snapshot()` (`memory_db_export.c`) reads the user's six memory tables in one hold of the database lock into memory, every text whole (an arena, not `memory_fact_t`'s 511 bytes); which history rows stay and which references point at rows left out is settled after the lock is released. `memory_export.c` then writes the file with no lock held to a 0600 temporary file in the 0700 directory `<data_dir>/memory-exports/` (named from the user id only), which is served with `lws_serve_http_file` as an attachment (`dawn-memory-YYYY-MM-DD.json|txt`) and unlinked as soon as libwebsockets has it open. Only `export-*` files in that directory are temporary; any a stop left between writing and serving one are swept when the WebUI starts and before each export, and nothing else there is touched. The export is refused (409) while another memory job of the user's runs (an import or a Replace, Delete All, a conversation's forget): it takes that per-user slot for the length of the build. Each download is audit-logged (`MEMORY_EXPORTED`), as is each committed import (`MEMORY_IMPORTED`, counts only). On a Jetson Orin, a store of about 16,000 rows (6,300 facts, 7,900 relations) takes about 36 ms to read and 87 ms in all to write (4 MB), debug build. The export is built on the WebSocket service thread, which serves every client; a build over 250 ms (`EXPORT_BUILD_BUDGET_MS`, about 45,000 rows on an Orin, logged as a warning) is the point to move it to a worker. The WebSocket request this replaced, `export_memories`, is answered with an error telling the page to reload.

- **DAWN JSON**, version 2 (`dawn_memory`; the format is in `docs/WEBSOCKET_PROTOCOL.md`, "The version 2 file"): entities row by row (an alias as its own row with its own counts and `alias_of`), facts (the current ones the store lists, by its expiry setting, then their history: a history row only when it is not expired either, by the same setting, and the fact that replaced it is in the file; the nightly prune removes an expired row with what it replaced, and an import skips one), preferences, summaries (those the store keeps: not past `summary_retention_days`, which the nightly prune removes and an import skips), relations (open and closed) and contacts, with the local row ids of entities and facts as the file's ids. Left out: note glosses (their notes make them), forget records, alias audit rows, consolidation batches, merge proposals, citation audit, provenance (which conversation taught a row), embeddings, keyword stems, hashes and entity photos. Imported into the same store it adds nothing, and a second export is the same bytes but for `exported_at`. A store past what an import reads (`MEMORY_IMPORT_MAX_BYTES`, `MEMORY_IMPORT_MAX_ROWS`) still exports whole, with a warning in the log, but can't be imported back by this version. Imported into an empty store as the user's own backup (`as_in_file`) it gives back the same memory, but not losslessly: the import's own rules leave out an entity nothing names (as the store removes them); a summary whose topics or sentiment were stored as none comes back with "" and "neutral", as the store's writer fills them. `tests/test_memory_export_v2.c` checks the round trip and classifies every column of the six tables (exported, derived or local), so a column a migration adds fails it until it is classified.
- **Human-readable text**: markdown-formatted list of the current facts (`## Facts`, most confident first) and preferences (`## Preferences`, `- category: value`). Portable — can be pasted into any AI assistant; imported back, its preferences are preferences, a category with spaces included. The JSON file is the one to restore from: a category containing `: ` doesn't survive the text form.

**Import** is an HTTP upload, `POST /api/memory/import?commit=0|1[&format=json|text][&forgotten=1][&as_in_file=1]`, up to `MEMORY_IMPORT_MAX_BYTES` (32 MiB), so a store larger than a WebSocket frame still imports (`webui_memory_transfer.c`). Once the body is in, the user's memory-job slot (`webui_memory_job_claim`, shared with forgetting a conversation and Delete All) is taken, the reply is 202 with an `import_id`, and a detached worker runs `memory_import_run()` (`memory_import.c`), then pushes a `memory_import` frame with the report to the user's browser tabs. A preview runs the same code and writes nothing; the daemon keeps no state between the preview and the import (the client posts the body again).

- **Sources**: DAWN's own text export, recognised by its title line (`MEMORY_EXPORT_TEXT_TITLE`, the one constant the exporter writes and the import checks), is read as a file: the file row cap, facts whole to 2,047 bytes, exact matching only, the old-export cut match; it has no `exported_at`, so every forget record applies, as for pasted text. Otherwise: a DAWN JSON file (version 1: facts and preferences, at most `MEMORY_IMPORT_MAX_ROWS`, its entities and relations counted as not imported; version 2: every kind, at most `MEMORY_IMPORT_MAX_ROWS` rows of all kinds together, checked before any database work) or pasted text (one memory per line, at most `MEMORY_IMPORT_MAX_TEXT_LINES`, bullets stripped, `confidence=0.7`; a heading sets what follows it: under "Preferences" a `key: value` line with no space in the key is a preference, every other line a fact; in DAWN's own text export every `category: value` line there is a preference, split at the first `: `). A file's confidence is capped at the import default (0.8) unless the import is `as_in_file` (see Trust). A UTF-8 byte order mark is skipped.
- **One merge rule**: add what's missing, never change what's here, so importing the same file twice changes nothing. A note gloss with the same folded text makes a file's fact known (the gloss is never changed), and a fact exactly at the old export's 511-byte cut is known when one of the user's longer facts starts with it (byte-wise; a character the cut split, which the import's UTF-8 repair turned into `?`, is left off). A fact matches on its folded text (`memory_text_fold`: case, spacing and trailing full stops aside), narrowed by the normalized-hash index, over all the user's facts but note glosses: a current match is known; a match only among superseded facts is "kept current" (listed with the value that replaced it, not added again). A preference with the same value is known; with another value the current one stays and both are listed (never `memory_db_pref_upsert`, which overwrites and reinforces). Pasted text also keeps the old near-duplicate check (a current fact with the same normalized hash, or Jaccard ≥ 0.7 against the closest LIKE matches): such a line is known and listed with what it matched, and nothing stored changes; a line that is such a near-duplicate of an earlier line of the same paste is decided by it before any lookup, so a preview (nothing stored) and a commit (the earlier line stored) agree; a line that matches a fact exactly marks it as the user's own word (unsourced), the one write an import makes to an existing row. A line cut to 511 bytes is matched as cut and as given, so a long fact of a text export is known.
- **Expiry**: a file's fact whose `expires_at` has passed is skipped (counted expired) only while `[memory] expire_enabled` is on; with it off it is matched and kept like any other, as the store treats its own facts.
- **Forget records** are read whole for the import (`memory_db_forgotten_texts`; the extraction's loader keeps 511 bytes), so a forgotten fact of any length is recognised, a pasted line cut to fit by its whole text. A fact the user forgot after the file was made (any forget, for pasted text or a file without `exported_at`) is skipped and listed; with `forgotten=1` it is imported and its forget records are deleted in the same transaction. The file's date decides because a record outlives the fact being taught again: an older forget doesn't speak for a file made after it.
- **Report**: counts per outcome for each kind, the lists needing a look (kept current, forgotten, stored as outside text, flagged by the filter with the file's tag, near-duplicates, the file's "you" when it maps to another name or promotes a row, every new contact, and every new preference, since a preference goes into every conversation), and a sample of new facts.
- **Trust**: imported rows are the user's own word (unsourced). The memory filter runs on fact text, preference category and value, and a summary's text and topics: a hit is kept and listed (`flagged`, with the file's own tag). Without `as_in_file` (the default, and always for pasted text) a hit is stored as outside text (`OUTSIDE_DOCUMENT`, counted `marked_outside`), a file's confidence is capped at 0.8 and facts get origin import. With `as_in_file` (the user's own DAWN backup) a JSON file's confidence (clamped to [0,1]), fact origin (0 to 2; a note's becomes import) and outside tags are kept as written. The daemon decides whether the switch applies: a file with more flagged rows than the report can list (`MEMORY_IMPORT_LIST_MAX`, 100) is read without it, preview and import alike, and the report's `as_in_file` says how it was applied. A file's own `outside` tag is kept either way, UNKNOWN when it has none, and a tainted one stays tainted.
- **Version 2** (every kind; `memory_import_parse_v2.c` reads it, `memory_import_plan.c` plans it, `memory_db_import_graph.c` writes entities, summaries, relations and contacts): file ids become row pointers (facts ordered keepers first, a missing or cyclic `superseded_by` invalid, `alias_of` flattened one level, the first `is_user_self` the user's, honoured only with `as_in_file`), repeats within the file are decided by their first (entities by the canonical name extraction makes, history by text and keeper, summaries by time and text, contacts by entity, field and value). It is applied kind by kind, each chunk in one lock hold: entities (matched by canonical name; the file's "you" maps to the store's own, or promotes the row of its name, or is inserted), alias links for entities the import added (`memory_db_internal_alias_link_locked`, reason "import", so the panel can split them), facts (history only under its keeper, else `detached`), the `merged_from` links of facts it added, preferences (with `updated_at` and `reinforcement_count`), summaries (`too_old` past the store's retention), relations (an open one known by its key; a one-at-a-time one kept current against another value in the subject's alias class or earlier in the file; identical closed ones by count: row *i* of a key is known when the store has more than *i*; following their fact: forgotten, detached when it failed, no fact when it expired), contacts (by entity, field and lowercased value; each new one listed). Every id written is a local id of a row the import matched or inserted for the user, never an id from the file. A preview gives each row it would add a negative local id, which matches nothing in the store, so it decides as the commit does. At the end of a commit, entities it added that nothing names are removed (`memory_db_entity_delete_orphans`, counted `unused`; a preview predicts them), the fact and entity caches are invalidated and the backfill is asked for; the WebUI worker then rebuilds note glosses (`document_note_glosses_rebuild`) and pushes `memory_graph_changed`.
- **Bounds**: a file's fact is kept whole up to 2,047 bytes, a pasted line up to 511; longer text is cut on a character boundary and counted. A JSON file read with `as_in_file` applied keeps facts, preferences, entity names, relation literals and summaries whole (`memory_import_file_bound`): extraction and consolidation store what the model wrote at any length, so the user's own backup must not cut it; the bounds only limit what an outside file can add. Readers through `memory_fact_t` still show 511 bytes.
- **Writes** (`memory_db_import.c`): rows are matched and inserted chunk by chunk (500 rows, 50 for pasted text, whose near-duplicate check scans the user's facts per line), each chunk in one hold of the database lock and one transaction, with stemming done before the lock and a 5 ms pause between chunks. A fact is inserted through `memory_db_internal_fact_insert_locked()`, the same helper `memory_db_fact_create_at()` uses (normalized hash, keyword-index row, source); a preference through `memory_db_internal_pref_insert_locked()`, which adds it only when the category is new. A row the database refuses counts as failed without stopping its chunk. A commit holds the user's extraction (`memory_extraction_hold_user`, up to `MEMORY_FORGET_WAIT_SEC`); it stops between chunks when the daemon is stopping, and reports how far it got: importing the file again finishes it. New facts, summaries and entities are embedded by the backfill worker (`memory_embed_backfill.c`, a pass for each kind; the all-users sweep picks a user with any of them missing an embedding).

**Replace** (`replace=1`, version 2 files only; `memory_import.c` `replace_commit`, `memory_db_replace.c`): the user's memory is replaced by the file in one hold of the database lock and one transaction, owned by a session object (`memory_db_replace_begin` … `memory_db_replace_end`) that every write of the import runs in, so no path can leave the lock or the transaction behind. The file is parsed and planned first, but for its relations and contacts, which are planned in the hold once the entities they name have their ids (in memory only, and rolled back with the rest when that fails, so a file that can't be read or planned changes nothing); the user's extraction is held and the file's facts stemmed; then, in the hold: the rows there are counted, the store is read into a snapshot (`memory_db_export_snapshot_locked`, the copy to save) and the entities' photos are kept by canonical name; the memory is deleted (`memory_db_internal_delete_user_memories_locked` with `MEMORY_DELETE_KEEP_FORGOTTEN | MEMORY_DELETE_KEEP_MARKS`: consolidation records, relations, alias records, facts with their keyword-index rows, entities with their contacts and merge proposals, preferences, summaries; forget records and conversations' extraction marks stay); the file is applied with `assume_empty` (no matching against the store: only the file's own repeats, forget records, expiry and retention decide, so a preview, which also assumes empty, decides as its commit does); photos go back to the entities of their name (not on a put back, whose photos come only from its copy: one given after the Replace to an entity that had none is dropped, its image left in place, permanent and unreferenced); unused entities are removed; the copy is written; then the commit. A row the database refuses, an alias or merge link not made, a stop, a copy that can't be written (or that would be larger than an import reads, 32 MiB) or a refused commit rolls all of it back: the store is as it was. It is the one long hold of the database lock: it grows with the store's rows, about 1 s at 16,500 rows in the benchmark below (a synthetic store, debug build) and 1.2–1.9 s over four Replaces of a real store of about 16,400 rows, on an Orin, and past about 5 s clients start to time out (the "replaced" log line gives the hold in ms, a warning past `REPLACE_HOLD_BUDGET_MS`). Measured on the Orin (debug build, file-backed WAL database, the owner's size: 6,300 facts, 880 preferences, 865 entities, 7,900 relations, 455 summaries replaced by a file of the same size): the lock is held about 0.95 s (with a second user of that size in the same tables, 1.7 s before `idx_memory_facts_subject_fk` and 0.9 s with it), 1.9 s in all. A fact's insert takes its savepoint only outside a transaction: inside one it adds nothing, and each makes the keyword index flush a segment, which was half the hold. If SQLite itself ends the transaction part way (an I/O error, a full disk), the Replace stops at once and reports that nothing changed; nothing after it is written. Every database user waits meanwhile, the WebSocket service thread included: other tabs and satellites get no frames for that long (a ping is answered late, never lost; a client that waits 6 s for a pong would call it lost). The export is refused (409) while a Replace runs, as while any memory job does.
- **The saved copy** (`memory_export_saved.c`): what was there, as a version 2 file, `<data_dir>/memory-exports/saved-u<id>.json` (0600; one per user, named from the user id only, never `export-*`, which the exports' sweep removes). It is written from the snapshot while the transaction is still open, as `.tmp`, fsynced and renamed to `.new` (complete), with a new random token on its first line (`"copy"`); in the same transaction the token is stored as the user's copy mark (`system_metadata` key `memory_replace_copy_u<id>`, `memory_db_replace_mark_copy`). After the commit `.new` is renamed over the old copy, the directory fsynced and the mark removed. A stop, or a rename that fails, leaves a `.new` only between writing it and placing it. The user's next Replace or put back settles it first (`memory_export_saved_settle`, before the saved copy is read, preview and commit alike): a `.new` whose token is the user's committed mark is the only copy of what that Replace replaced and is put in place (its mark cleared); if it can't be, the Replace is refused ("The copy of your memory from the last Replace couldn't be put in place, so nothing was changed. Restart DAWN and try again."), nothing removed. At the next start `memory_export_saved_recover()` (WebUI start, before any Replace) does the same for every user, and removes any other `.new` (a stop before the commit, so the store is as it was; a token missing, malformed or not the mark) and keeps the older copy; then every mark is cleared, and a half-written `.tmp` removed. When the directory can't be read whole, or the `.new` itself or a mark can't be read, nothing is decided: the `.new` and the marks stay for the next start. A Replace removes only a `.new` it wrote itself. So a put back stopped part way never puts its own `.new` over the copy it was putting back. A failed Replace removes its `.new` and keeps the old copy. `GET /api/memory/export/saved` downloads it (`dawn-memory-before-replace-YYYY-MM-DD.json`, audit-logged as `MEMORY_EXPORTED` "saved copy"); `get_memory_stats_response` carries `saved_copy` ({at, until}) while there is one, so the Import dialog can offer it. `from=saved` puts it back as a Replace like any other, which saves a copy of what it replaces (its own undo). That file is DAWN's own (read by the daemon from its own directory, never sent by a client), so it is kept as written (`as_in_file`) whatever it holds, even past the 100 flagged rows that withhold the switch from a file a user brings, and it alone carries each entity's photo id (`photo`), which putting it back gives back when the image is still there (an entity photo's image is kept permanent and nothing lowers that, so it stays while a copy names it). Putting it back restores the store row for row (`as_stored` on the import's state): no rule of an import from a file applies. The planner keys only what the store holds unique (an entity's canonical name, a preference's category; with the store's own unique indexes on the user's own entity and an open relation, the copy can't hold those twice), so no fact, history row, summary or contact is a repeat and no one-at-a-time relation is held against another; alias links are written as given (`memory_db_internal_alias_link_as_stored_locked`: an alias of an alias stays one, an entity with aliases can be one, and the user's own entity keeps the flag and its link when it was merged into another name), a cycle being the one link left out; entities nothing names stay (until the nightly sweep removes one first seen more than `ORPHAN_ENTITY_MIN_AGE_DAYS` (7) days ago that no row names: the Replace removed the consolidation records, merge proposals and alias audit rows that may have named it); summaries that passed the retention after the copy was written (it holds none past it when written), entity types extraction no longer makes, texts past an outside file's bounds and a copy past `MEMORY_IMPORT_MAX_ROWS` (bounded by its bytes) all go back as they are. The one rule kept: a forget record made after the Replace skips the facts it names (with the relations they stated and the history under them) unless `forgotten=1`. The downloaded copy, imported as a file, is not exact (the import's rules apply); only putting it back is. A put back's preview, which settles a waiting copy first like the commit, reports every row added. `POST ...&from=saved` takes the user's memory-job slot before anything else, settles a copy a committed Replace left waiting, and only then answers 404 when there is none. It is removed by Delete All and when the user's account is deleted, and swept after `MEMORY_EXPORT_SAVED_DAYS` (7) by the nightly maintenance (`memory_export_saved_sweep`, which never touches `export-*`). Each Replace is audit-logged (`MEMORY_REPLACED`, counts only).
- **What a Replace does not bring back**: forget records (none are in a file; the store's own stay, and one made after the file's `exported_at` skips its rows unless `forgotten=1`); where each row was learned (rows come back unsourced: forgetting a conversation won't remove them; `dawn-admin memory summarize-missing` would summarise conversations again, their restored summaries not being linked); consolidation batches (the Learned tab empties, batch undo goes); alias audit history (an imported alias gets a new record, reason "import"); merge proposals; citation audit; embeddings (rebuilt by the backfill: search is keyword-only for some minutes); access counts and last-cited times; summaries' conversation ids; note glosses (rebuilt from the notes after the commit); from a file, expired facts and the history under them that the store still held (an export leaves them out; the Replace's saved copy keeps them, and putting it back restores them as they were, hidden while expiry is on, until the store's prune); summaries past the retention the store still held (neither a file nor the copy holds them, the nightly prune would remove them, and a preview doesn't count them as removed); from a file, entities nothing names (removed, as the store's own rule does), rows repeating another of the file and second open values of a one-at-a-time relation (putting the copy back keeps them all); with the trust switch turned off for a Replace, texts past the import's bounds (with it on, the default, and always when putting a copy back, texts come back whole); photos of entities whose name isn't in the file (their images keep permanent retention; putting the copy back gives them back). Putting the copy back restores, after any Replace, the same memory row for row, for every kind, with the same row counts, there and back again (`tests/test_memory_replace.c`), but for a fact forgotten since (above) and the summaries already past the retention when the copy was written (not in it); a history row under a note gloss is the one thing neither brings back (the export leaves it out with its gloss).
- **After a Replace**: the fact and entity caches are invalidated and the backfill asked for; the WebUI worker withdraws the USER MEMORY block from the user's conversations (stored and live, `session_withdraw_forgotten(user, true)`, before the reply as Delete All's, with nothing marked as removed: item lines already sent stay in open conversations, rows the file lacks among them; for a file of the same store they are the same memories under new ids), rebuilds note glosses, releases the slot, then pushes `memory_import` and `memory_graph_changed`.

**Messages**: `GET /api/memory/export`, `GET /api/memory/export/saved`, `POST /api/memory/import` and the `memory_import` push; the feature flags `memory_restore` and `memory_replace`. The old `export_memories` and `import_memories` requests are answered with an error telling the page to reload. See `docs/WEBSOCKET_PROTOCOL.md`.

## Data Flow (Memory Lifecycle)

```
1. A turn begins
   ↓
2. memory_build_context(user_id): preferences + recent summaries;
   build_focus_block: the ranked items for this message
   ↓
3. Sent in front of the question: USER MEMORY (when it changed) and the turn's context
   ↓
4. During conversation:
   - User: "Remember I'm vegetarian" → memory_action_remember() → immediate storage
   - User: "What do you know about me?" → hybrid_search() → keyword + semantic
   - With `as_of` or `include_historical`, search also returns the named entities' relations (`Entities:` section)
   ↓
5. Session End (WebSocket disconnect/timeout)
   ↓
6. Check privacy flag: if private, skip extraction
   ↓
7. memory_trigger_extraction() → background thread
   ↓
8. Load conversation, build extraction prompt (includes existing entity names)
   ↓
9. Call extraction LLM, parse JSON response
   ↓
10. Store new facts, update preferences, save summary
   ↓
11. Upsert entities (canonical name dedup), create relations
   ↓
12. Generate embeddings for new facts and entities (provider-specific)
   ↓
13. Invalidate embedding caches (once, not per-item)

--- Nightly Maintenance (runs at configured hour) ---

14. memory_run_nightly_decay() called from auth maintenance thread
   ↓
15. For each user: apply confidence decay (atomic SQL with powf())
   ↓
16. Prune facts below threshold (audit logged), prune old summaries
   ↓
17. Accessed facts reinforced (+0.05, time-gated to 1-hour cooldown)
```
