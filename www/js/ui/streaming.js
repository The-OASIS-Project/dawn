/**
 * DAWN Streaming Module
 * Handles LLM streaming responses (ChatGPT-style real-time text)
 *
 * Usage:
 *   DawnStreaming.handleStart(payload)     // Handle stream_start message
 *   DawnStreaming.handleDelta(payload)     // Handle stream_delta message
 *   DawnStreaming.handleEnd(payload)       // Handle stream_end message
 *   DawnStreaming.finalize()               // Force finalize current stream
 *   DawnStreaming.setCallbacks({ onStateChange, onSaveMessage })
 */
(function (global) {
   'use strict';

   // Callbacks
   let callbacks = {
      onStateChange: null, // (state, detail) => void - notify state changes
      onSaveMessage: null, // (role, text) => void - save message to history
   };

   /**
    * Header label for the live thinking block — the assistant's name (via
    * DawnFormat.assistantName()), matching the reload path in transcript.js. No
    * provider vocabulary to keep in sync any more.
    */
   function providerDisplayLabel(provider) {
      // Label by the assistant's name (e.g. "Friday"), never the model/provider —
      // provider is mutable infrastructure the user shouldn't see. `provider` is
      // accepted for call-site compatibility but ignored.
      void provider;
      return DawnFormat.assistantName();
   }

   // =============================================================================
   // Stream Start
   // =============================================================================

   /**
    * Handle stream_start: Create new assistant entry for streaming
    * @param {Object} payload - Stream start payload with stream_id
    */
   /**
    * True if this stream belongs to a conversation OTHER than the one currently
    * being viewed — a background turn whose tokens must NOT render into the active
    * view. A stream with no conversation_id, or when the view isn't yet bound to a
    * conversation, is treated as the active stream (render normally).
    * @param {Object} payload
    */
   function isBackgroundStream(payload) {
      const streamConv = payload && payload.conversation_id;
      // No conversation id (fresh chat's first turn before the row exists, or a
      // non-WebUI client) → render in place.
      if (!streamConv) return false;
      const activeConv =
         typeof DawnHistory !== 'undefined' && DawnHistory.getActiveConversationId
            ? DawnHistory.getActiveConversationId()
            : null;
      // View not bound to a conversation (e.g. a fresh "New Chat" pane): a frame
      // that carries a real conversation id can only be a background turn — never
      // render it here.
      if (!activeConv) return true;
      // Purely conversation-based: a frame is background iff it belongs to a
      // conversation other than the one on screen — independent of any
      // (possibly stale) local streamingState. Compare as strings — conversation
      // ids are DB rowids that can exceed 2^53.
      return String(streamConv) !== String(activeConv);
   }

   /**
    * Clear streaming state WITHOUT persisting it. Used when the user switches
    * away from a streaming conversation (the partial belongs to that conversation
    * and will be re-established via stream_resume on switch-back or persisted by
    * the server once server-side persistence lands). Distinct from
    * finalizeStream(), which SAVES the content — calling that here would leak the
    * partial into the newly-active conversation.
    */
   function resetStreamingStateSilently() {
      if (DawnState.streamingState.entryElement) {
         DawnState.streamingState.entryElement.classList.remove('streaming');
      }
      DawnState.streamingState.active = false;
      DawnState.streamingState.streamId = null;
      DawnState.streamingState.conversationId = null;
      DawnState.streamingState.entryElement = null;
      DawnState.streamingState.textElement = null;
      DawnState.streamingState.content = '';
      DawnState.streamingState.preVisualContent = '';
      DawnState.streamingState.pendingRender = false;
      DawnState.streamingState.willPersist = false;
      // Drop any stale thinking + reasoning state (it belonged to the conversation
      // we left — otherwise the next conversation's finalizeStream would prepend
      // this turn's pre-visual text / attach its reasoning to the wrong message).
      if (DawnState.thinkingState) {
         DawnState.thinkingState.active = false;
      }
      clearReasoningState();
      if (typeof DawnVisualization !== 'undefined' && DawnVisualization.stopHesitation) {
         DawnVisualization.stopHesitation();
      }
      // Reset the status pill for the conversation we're switching to — it isn't
      // generating from this view's perspective.  If the conversation we land on
      // has an in-flight turn, handleStreamResume re-raises the pill to "speaking".
      if (callbacks.onStateChange) {
         callbacks.onStateChange('idle', '');
      }
   }

   function markGenerating(convId, generating) {
      if (typeof DawnHistory !== 'undefined' && DawnHistory.setConversationGenerating) {
         DawnHistory.setConversationGenerating(convId, generating);
      }
   }

   function handleStreamStart(payload) {
      console.log('Stream start:', payload);

      // A turn for a conversation the user isn't viewing: show a sidebar
      // indicator and do NOT open a bubble in the active transcript.
      if (isBackgroundStream(payload)) {
         markGenerating(payload.conversation_id, true);
         return;
      }

      // Seal the previous tool-loop iteration's pill group before this iteration's text opens.
      // Tools arrive AFTER their iteration's tool_iteration seal and BEFORE the next iteration's
      // stream_start, so closing here splits groups per iteration — matching the reload
      // per-message split (living tool pills). This mirrors the Aurora client's grouping.
      // The former KNOWN LIMIT (a text-less/tool-only iteration emits no stream_start, so its
      // tools merged into the prior group) is now covered by the daemon's per-iteration `iter`
      // marker on tool_step: handleToolStep seals on iter change too, so this stream_start seal
      // and the iter seal are complementary (both idempotent — closeGroup on a null group is a
      // no-op). An older daemon that omits `iter` falls back to this seal alone (limit persists).
      if (typeof DawnToolPills !== 'undefined') DawnToolPills.closeGroup();

      // Update status to show responding
      if (callbacks.onStateChange) {
         callbacks.onStateChange('speaking', 'Responding');
      }

      // Cancel any existing stream
      if (DawnState.streamingState.active) {
         console.warn('Stream start received while already streaming');
         finalizeStream();
      }

      // Remove placeholder if present
      const transcript = DawnElements.transcript;
      if (transcript) {
         const placeholder = transcript.querySelector('.transcript-placeholder');
         if (placeholder) {
            placeholder.remove();
         }

         // Create new streaming entry
         const entry = document.createElement('div');
         entry.className = 'transcript-entry assistant streaming';
         entry.setAttribute('aria-live', 'polite'); // Screen readers announce updates
         entry.setAttribute('aria-atomic', 'false'); // Only announce new content
         entry.innerHTML = `
        <div class="role">assistant</div>
        <div class="text"></div>
      `;
         transcript.appendChild(entry);

         // Update streaming state
         DawnState.streamingState.active = true;
         DawnState.streamingState.streamId = payload.stream_id;
         // Phase-0 (server-authoritative persistence §6a): remember which conversation
         // this stream belongs to so finalize can record (conv, streamId) → bubble for
         // the message_appended adopt-map.
         DawnState.streamingState.conversationId = payload.conversation_id;
         DawnState.streamingState.entryElement = entry;
         DawnState.streamingState.textElement = entry.querySelector('.text');
         DawnState.streamingState.content = '';
         // Phase 1 (server-authoritative §6 step 2): default to client-saving; the
         // final stream_end sets this true if the server promised to persist the turn.
         DawnState.streamingState.willPersist = false;

         // Reset thinking tokens for new stream (will be populated by reasoning_summary if applicable)
         DawnState.metricsState.last_thinking_tokens = 0;

         transcript.scrollTop = transcript.scrollHeight;
      }

      // Start hesitation ring animation for token timing visualization
      if (typeof DawnVisualization !== 'undefined') {
         DawnVisualization.startHesitation();
      }
   }

   // =============================================================================
   // Stream Delta
   // =============================================================================

   /**
    * Handle stream_delta: Append text to current streaming entry
    * Uses debounced markdown rendering (max 10Hz) to avoid heavyweight parsing per token
    * @param {Object} payload - Stream delta payload with stream_id and delta
    */
   function handleStreamDelta(payload) {
      // Background conversation's token — keep the sidebar indicator live, but do
      // not render into the active view. The text accumulates server-side in the
      // replay ring and is replayed on switch-back (stream_resume).
      if (isBackgroundStream(payload)) {
         markGenerating(payload.conversation_id, true);
         return;
      }

      // Ignore deltas for different stream IDs
      if (
         !DawnState.streamingState.active ||
         payload.stream_id !== DawnState.streamingState.streamId
      ) {
         console.warn(
            'Ignoring stale stream delta:',
            payload.stream_id,
            'expected:',
            DawnState.streamingState.streamId
         );
         return;
      }

      // Track token timing for hesitation ring
      if (typeof DawnVisualization !== 'undefined') {
         DawnVisualization.onTokenEvent();
      }

      // Emit token event for decoupled visualization modules
      if (typeof DawnEvents !== 'undefined') {
         DawnEvents.emit('token', { timestamp: performance.now() });
      }

      // Append delta to content
      DawnState.streamingState.content += payload.delta;

      // Render with markdown formatting for better readability during streaming
      // Debounced to avoid heavy parsing on every token
      const nowMs = performance.now();
      if (
         nowMs - DawnState.streamingState.lastRenderMs >=
         DawnState.streamingState.renderDebounceMs
      ) {
         renderStreamingContent();
         DawnState.streamingState.lastRenderMs = nowMs;
         DawnState.streamingState.pendingRender = false;
      } else if (!DawnState.streamingState.pendingRender) {
         // Schedule a render for when debounce period ends
         DawnState.streamingState.pendingRender = true;
         const delay =
            DawnState.streamingState.renderDebounceMs -
            (nowMs - DawnState.streamingState.lastRenderMs);
         setTimeout(() => {
            if (DawnState.streamingState.active && DawnState.streamingState.pendingRender) {
               renderStreamingContent();
               DawnState.streamingState.lastRenderMs = performance.now();
               DawnState.streamingState.pendingRender = false;
               if (DawnElements.transcript) {
                  DawnElements.transcript.scrollTop = DawnElements.transcript.scrollHeight;
               }
            }
         }, delay);
      }

      if (DawnElements.transcript) {
         DawnElements.transcript.scrollTop = DawnElements.transcript.scrollHeight;
      }
   }

   /**
    * Render streaming content with markdown formatting
    */
   function renderStreamingContent() {
      if (!DawnState.streamingState.textElement) return;

      // Strip self-inserted <thinking> tags before rendering.
      // Claude sometimes emits <thinking>...</thinking> in its text even when
      // extended thinking is disabled — these are chain-of-thought, not output.
      const cleanText = DawnState.streamingState.content.replace(
         /<thinking>[\s\S]*?<\/thinking>\s*/g,
         ''
      );

      // Apply markdown formatting (visuals are siblings of .text, not children,
      // so innerHTML overwrite does not affect them)
      DawnState.streamingState.textElement.innerHTML = DawnFormat.markdown(cleanText);
   }

   // =============================================================================
   // Stream End
   // =============================================================================

   /**
    * Handle stream_end: Finalize streaming entry
    * @param {Object} payload - Stream end payload with stream_id
    */
   function handleStreamEnd(payload) {
      console.log('Stream end:', payload);

      // Background conversation's turn: keep the sidebar indicator lit across
      // tool-loop iteration boundaries (each iteration re-issues stream_start/end);
      // clear it only when the whole turn is actually done.
      if (isBackgroundStream(payload)) {
         if (payload.reason !== 'tool_iteration') {
            markGenerating(payload.conversation_id, false);
            // Turn finished while you were viewing elsewhere — leave a steady "done"
            // mark on its sidebar row (cleared when you view it) so it isn't silent.
            if (typeof DawnHistory !== 'undefined' && DawnHistory.setConversationUnread) {
               DawnHistory.setConversationUnread(payload.conversation_id, true);
            }
         }
         return;
      }

      // Ignore end for different stream IDs
      if (payload.stream_id !== DawnState.streamingState.streamId) {
         console.warn(
            'Ignoring stale stream end:',
            payload.stream_id,
            'expected:',
            DawnState.streamingState.streamId
         );
         return;
      }

      // Tool-loop iteration boundary (server reason; must match webui_text_processing.c):
      // seal the current bubble so this iteration's tool entries render after its text and
      // the next iteration opens a fresh bubble — but DON'T go idle or save (the turn
      // continues; the daemon persists intermediate tool-turn text, and only the final
      // stream_end saves the visible answer).
      if (payload.reason === 'tool_iteration') {
         finalizeStreamBubble();
         return;
      }

      // Phase 1 (server-authoritative §6 step 2): if the server promised to persist
      // this turn, stand down from the client-save in finalizeStream — the server
      // wrote the row and fans it back as message_appended, which the adopt-map
      // reconciles onto this same bubble.
      DawnState.streamingState.willPersist = !!payload.will_persist;

      finalizeStream();
   }

   /**
    * Handle stream_resume: sent by the server when the client switches TO a
    * conversation that has an in-flight turn. Rebuilds the streaming bubble from
    * the partial text accumulated server-side and resumes live rendering, so
    * subsequent (now-foreground) deltas append seamlessly.
    * @param {Object} payload - { conversation_id, stream_id, partial, truncated }
    */
   function handleStreamResume(payload) {
      if (!payload || typeof payload.partial !== 'string') return;

      // Only resume into the conversation actually being viewed.
      const activeConv =
         typeof DawnHistory !== 'undefined' && DawnHistory.getActiveConversationId
            ? DawnHistory.getActiveConversationId()
            : null;
      if (activeConv && String(payload.conversation_id) !== String(activeConv)) return;

      // Clear the sidebar indicator for the now-foreground conversation.
      markGenerating(payload.conversation_id, false);

      // Discard any prior streaming state WITHOUT saving (its bubble belonged to
      // the old view; saving it here would persist it into this conversation).
      resetStreamingStateSilently();

      const transcript = DawnElements.transcript;
      if (!transcript) return;
      const placeholder = transcript.querySelector('.transcript-placeholder');
      if (placeholder) placeholder.remove();

      const entry = document.createElement('div');
      entry.className = 'transcript-entry assistant streaming';
      entry.setAttribute('aria-live', 'polite');
      entry.setAttribute('aria-atomic', 'false');
      entry.innerHTML = `
        <div class="role">assistant</div>
        <div class="text"></div>
      `;
      transcript.appendChild(entry);

      DawnState.streamingState.active = true;
      DawnState.streamingState.streamId = payload.stream_id;
      // Phase-0 adopt-map (§6a): a resumed viewer streamed this reply too, so it
      // must record (conv, streamId) at finalize to adopt the fanned message_appended
      // instead of double-rendering. Without this the resumed viewer re-renders.
      DawnState.streamingState.conversationId = payload.conversation_id;
      DawnState.streamingState.entryElement = entry;
      DawnState.streamingState.textElement = entry.querySelector('.text');
      DawnState.streamingState.content = payload.partial;
      DawnState.streamingState.lastRenderMs = 0;
      DawnState.streamingState.pendingRender = false;
      renderStreamingContent();
      transcript.scrollTop = transcript.scrollHeight;

      if (callbacks.onStateChange) {
         callbacks.onStateChange('speaking', 'Responding');
      }
   }

   /**
    * Lightweight finalize for an iteration-boundary bubble: render its final content and
    * mark the stream inactive so the next iteration's stream_start opens a new bubble.
    * Unlike finalizeStream() it does NOT transition to idle or save to the conversation.
    */
   function finalizeStreamBubble() {
      if (!DawnState.streamingState.active) {
         return;
      }

      if (DawnState.streamingState.textElement && DawnState.streamingState.content) {
         var finalContent = DawnState.streamingState.content.replace(
            /<thinking>[\s\S]*?<\/thinking>\s*/g,
            ''
         );
         DawnState.streamingState.textElement.innerHTML = DawnFormat.markdown(finalContent);
         DawnFormat.addCopyButtons(DawnState.streamingState.textElement);
         DawnState.streamingState.textElement.setAttribute('data-raw-text', finalContent);
      }

      if (DawnState.streamingState.entryElement) {
         DawnState.streamingState.entryElement.classList.remove('streaming');
      }

      // Reset so the next iteration's stream_start creates a fresh bubble. Matches the
      // fields handleStreamStart re-initializes, plus preVisualContent so intermediate
      // content never leaks into the final saved message.
      DawnState.streamingState.active = false;
      DawnState.streamingState.entryElement = null;
      DawnState.streamingState.textElement = null;
      DawnState.streamingState.content = '';
      DawnState.streamingState.preVisualContent = '';

      // E3: clear this iteration's finalized reasoning so it doesn't leak into the final
      // answer's save. The intermediate iteration's reasoning is persisted server-side on
      // its own tool_calls row, so nothing is lost by clearing here.
      clearReasoningState();
   }

   /**
    * Clear the finalized-reasoning state so a tool-calling iteration's reasoning (which is
    * persisted server-side on its tool_calls row) is NOT also saved by the browser on the
    * final answer. Called at every iteration boundary: by finalizeStreamBubble for an
    * iteration that streamed text, AND on tool-call arrival for a reasoning-only iteration
    * that never opened a text bubble (so finalizeStreamBubble doesn't run).
    */
   function clearReasoningState() {
      DawnState.streamingState.reasoningTokens = 0;
      DawnState.thinkingState.finalizedContent = '';
      DawnState.thinkingState.finalizedDuration = '0';
      DawnState.thinkingState.finalizedProvider = null;
   }

   /* Phase-0 cross-viewer adopt-map (server-authoritative persistence §6a): a small
    * ring of recently-finalized assistant bubbles awaiting their DB message_id.  The
    * ORIGIN viewer streamed the reply and rendered the bubble; the post-persist
    * `message_appended` (carrying the same stream_id) lets it ADOPT the message_id
    * onto that bubble instead of re-rendering.  Deliberately survives finalizeStream's
    * state reset — the correlating frame arrives AFTER finalize. */
   var finalizedRing = [];
   var FINALIZED_RING_MAX = 12;

   function recordFinalized(conv, streamId, el) {
      if (conv == null || !streamId || !el) return;
      // stream_id counts per session, so remember which session this tab was when it
      // streamed the reply: another session's stream N on this conversation isn't ours.
      finalizedRing.push({
         conv: String(conv),
         streamId: streamId,
         sessionId: DawnState.authState.sessionId,
         el: el,
         messageId: null,
      });
      if (finalizedRing.length > FINALIZED_RING_MAX) finalizedRing.shift();
   }

   /**
    * Handle a `message_appended` fan-out frame (server-authoritative persistence §6a).
    *   ORIGIN: (conv, stream_id) matches a finalized bubble still awaiting an id, and
    *           the row's session_id (when sent) is the session that bubble streamed on →
    *           adopt message_id onto it, do NOT re-render (already on screen).
    *   NON-ORIGIN, active view → render the pushed reply inline (+ reasoning panel),
    *           tagged with its message_id.  Dedup: a bubble already carrying that
    *           message_id is never re-rendered (covers stream / appended / reload).
    *   NON-ACTIVE → mark the conversation unread (existing behavior).
    */
   async function handleMessageAppended(payload) {
      if (!payload) return;
      var conv = payload.conversation_id;
      var msgId = payload.message_id;
      var streamId = payload.stream_id;

      // 1. Origin adopt — my own already-streamed bubble.
      if (streamId) {
         for (var i = 0; i < finalizedRing.length; i++) {
            var e = finalizedRing[i];
            if (
               e.messageId == null &&
               e.streamId === streamId &&
               String(e.conv) === String(conv) &&
               (payload.session_id === undefined ||
                  e.sessionId === undefined ||
                  e.sessionId === payload.session_id)
            ) {
               e.messageId = msgId;
               if (e.el && msgId != null) {
                  e.el.setAttribute('data-message-id', String(msgId));
               }
               if (payload.stopped && typeof DawnTranscript !== 'undefined') {
                  DawnTranscript.markStopped(e.el, payload.text);
               }
               if (window.DawnConversationChip) {
                  DawnConversationChip.attach(e.el, payload.conversation_refs);
               }
               return;
            }
         }
      }

      var activeConv =
         typeof DawnHistory !== 'undefined' && DawnHistory.getActiveConversationId
            ? DawnHistory.getActiveConversationId()
            : null;
      var isActive = activeConv != null && String(conv) === String(activeConv);

      if (!isActive) {
         if (typeof DawnHistory !== 'undefined' && DawnHistory.setConversationUnread) {
            DawnHistory.setConversationUnread(conv, true);
         }
         return;
      }

      // 2. Dedup — never re-render a message_id already on screen.
      var transcript = DawnElements.transcript;
      if (
         msgId != null &&
         transcript &&
         transcript.querySelector('[data-message-id="' + String(msgId) + '"]')
      ) {
         return;
      }

      // Tool activity renders as living tool pills (from the tool_step frame), NEVER as a
      // message_appended debug entry. The server does not fan message_appended for role:'tool'
      // rows, but guard anyway so a tool-content row can't double-render alongside its pill.
      var maText = typeof payload.text === 'string' ? payload.text : '';
      if (
         payload.role === 'tool' ||
         maText.startsWith('[Tool Call:') ||
         maText.startsWith('[Tool Result:')
      ) {
         return;
      }

      // Bystander final-group seal: a viewer watching ANOTHER session's turn never receives that
      // turn's stream_start/finalizeStream (3c: narration isn't fanned live), so the iter marker
      // seals BETWEEN iterations but nothing seals the LAST tool group. The turn's final answer
      // landing as message_appended is that seal — it renders below the (now-closed) group, and
      // closeGroup is idempotent (no-op for the origin, which returned at the adopt path above, and
      // when no group is open, e.g. a plain user turn).
      if (typeof DawnToolPills !== 'undefined') DawnToolPills.closeGroup();

      // 3. Non-origin inline render (+ reasoning panel), stamped with message_id.
      if (typeof DawnTranscript === 'undefined' || !DawnTranscript.addEntry) return;
      var reasoningObj = null;
      if (payload.reasoning) {
         try {
            reasoningObj = JSON.parse(payload.reasoning);
         } catch (err) {
            reasoningObj = null;
         }
      }
      await DawnTranscript.addEntry(
         payload.role || 'assistant',
         payload.text || '',
         reasoningObj,
         msgId,
         payload.email_ref
      );
      if (payload.stopped && transcript) {
         DawnTranscript.markStopped(
            transcript.querySelector('.transcript-entry[data-message-id="' + String(msgId) + '"]')
         );
      }
      if (window.DawnConversationChip) {
         DawnConversationChip.attachToRow(msgId, payload.conversation_refs);
      }
   }

   /**
    * Handle a `tool_step` fan-out frame (server-authoritative persistence §Phase-3 +
    * §living-tool-pills): a LIVE, EPHEMERAL tool_call / tool_result step.
    *
    * We advertise `tool_step_origin` (websocket.js), so the server includes THIS connection in
    * its fan — this reaches us for our OWN turn AND for a turn another browser is driving. Either
    * way we render it as a living tool pill (DawnToolPills). No double-render on our own turn: the
    * origin's redundant role:'tool' transcript frame is NOT rendered (dawn.js keeps only its
    * reasoning-discard side effect). We keep ONLY the active-conversation check here.
    *
    * Not persisted and not message-id-stamped: on reload the transcript rebuilds tool activity
    * from the messages table (history.js -> DawnToolPills.renderReloadGroup, same tool_call_id
    * pairing), so the live pills are simply replaced by the reloaded ones.
    *
    * @param {Object} payload - { conversation_id, stream_id, kind, payload:"<opaque JSON>" }
    */
   function handleToolStep(payload) {
      if (!payload) return;
      var conv = payload.conversation_id;
      var kind = payload.kind;

      // Active-conversation routing: only render into the conversation on screen. A step for
      // a non-active conversation is dropped (the final message_appended marks it unread;
      // switching to it reloads the tool rows from the messages table).
      var activeConv =
         typeof DawnHistory !== 'undefined' && DawnHistory.getActiveConversationId
            ? DawnHistory.getActiveConversationId()
            : null;
      if (activeConv == null || String(conv) !== String(activeConv)) return;

      if (typeof DawnToolPills === 'undefined') return;

      // Belt-and-suspenders size bound on the opaque payload (the daemon already caps event
      // payloads; this guards against a future cap regression handing JSON.parse a huge string).
      if (typeof payload.payload === 'string' && payload.payload.length > 65536) return;

      // Parse the opaque, untrusted payload defensively (§8.7); never trust-parse for logic,
      // only to extract display fields. DawnToolPills renders via textContent (escaped).
      var obj = null;
      try {
         obj = JSON.parse(payload.payload || '{}');
      } catch (e) {
         return;
      }
      if (!obj || typeof obj !== 'object') return;
      var tool = typeof obj.tool === 'string' ? obj.tool : 'tool';
      // tool_call_id lives INSIDE the opaque payload (same key load_conversation emits on
      // tool_calls/role:tool rows) — the correlation that pairs a result to its call's pill.
      var id = typeof obj.tool_call_id === 'string' ? obj.tool_call_id : '';
      // Per-iteration grouping marker: seals the pill group at a tool-loop iteration boundary
      // even when that iteration streamed no text (so no stream_start seal fired) — closing the
      // known-limit merge documented at handleStreamStart. Absent (older daemon) -> undefined ->
      // DawnToolPills falls back to the stream_start seal alone.
      var iter = typeof obj.iter === 'number' ? obj.iter : undefined;

      if (kind === 'tool_call') {
         var argsStr = '';
         if (obj.args && typeof obj.args === 'object') {
            try {
               argsStr = JSON.stringify(obj.args, null, 2);
            } catch (e) {
               argsStr = '';
            }
         } else if (typeof obj.args === 'string') {
            argsStr = obj.args; // redacted marker
         }
         DawnToolPills.toolCall(id, tool, argsStr, iter);
      } else if (kind === 'tool_result') {
         var result = typeof obj.result === 'string' ? obj.result : '';
         // Red-only failure signal: strict === true (a confirmed failure). Absent/false → neutral,
         // so a red is never inferred from result content — only from the daemon's explicit flag.
         var isError = obj.error === true;
         DawnToolPills.toolResult(id, result, isError);
      }
      // Scroll-to-follow is handled inside DawnToolPills.
   }

   /**
    * Finalize the current streaming entry
    */
   function finalizeStream() {
      if (!DawnState.streamingState.active) {
         return;
      }

      // Seal any still-open tool-pill group at turn end (usually already closed by the final
      // answer's stream_start; this covers a turn that ends right after tools).
      if (typeof DawnToolPills !== 'undefined') DawnToolPills.closeGroup();

      // Update status back to idle
      if (callbacks.onStateChange) {
         callbacks.onStateChange('idle', null);
      }

      // Stop hesitation ring animation
      if (typeof DawnVisualization !== 'undefined') {
         DawnVisualization.stopHesitation();
      }

      // Clean up any stale visual progress placeholders (tool failed before completing)
      if (DawnState.streamingState.entryElement) {
         var staleCards =
            DawnState.streamingState.entryElement.querySelectorAll('.dawn-visual-progress');
         staleCards.forEach(function (card) {
            var titleEl = card.querySelector('.dawn-visual-progress-title');
            if (titleEl) titleEl.textContent = 'Visual generation failed';
            if (card._progressTimer) {
               clearInterval(card._progressTimer);
               card._progressTimer = null;
            }
         });
      }

      // Final render to ensure all content is displayed (in case debounce was pending)
      if (DawnState.streamingState.textElement && DawnState.streamingState.content) {
         // Strip self-inserted <thinking> tags from final render
         var finalContent = DawnState.streamingState.content.replace(
            /<thinking>[\s\S]*?<\/thinking>\s*/g,
            ''
         );
         DawnState.streamingState.textElement.innerHTML = DawnFormat.markdown(finalContent);

         // Add copy buttons to code blocks and message copy button
         DawnFormat.addCopyButtons(DawnState.streamingState.textElement);
         DawnState.streamingState.textElement.setAttribute('data-raw-text', finalContent);
         DawnFormat.addMessageCopyButton(DawnState.streamingState.textElement);
      }

      // Remove streaming class
      if (DawnState.streamingState.entryElement) {
         DawnState.streamingState.entryElement.classList.remove('streaming');
      }

      /* Drain pending visuals and interleave with text content for history save.
       * Order: pre-visual text + visual tags + post-visual text.
       * This ensures replay renders visuals inline, not at the end. */
      var visualContent = '';
      if (callbacks.getPendingVisuals) {
         var visuals = callbacks.getPendingVisuals();
         if (visuals && visuals.length > 0) {
            visualContent = '\n' + visuals.join('\n') + '\n';
         }
      }

      var fullContent =
         (DawnState.streamingState.preVisualContent || '') +
         visualContent +
         DawnState.streamingState.content;
      /* Strip self-inserted <thinking> tags from save content */
      fullContent = fullContent.replace(/<thinking>[\s\S]*?<\/thinking>\s*/g, '');
      // Server-authoritative (SERVER_AUTHORITATIVE Phase 2c): the client-save of the assistant
      // reply is RETIRED — the server is the sole writer, and the fanned-out message_appended
      // adopts its message_id onto this already-streamed bubble (recordFinalized below).
      // `fullContent` is still assembled above: it drains getPendingVisuals() (so a visual
      // can't leak into the next turn) and gates recordFinalized.  The finalized-thinking
      // reset used to live inside the deleted save block — run it unconditionally now, else
      // stale thinking state leaks into the next turn.
      DawnState.thinkingState.finalizedContent = '';
      DawnState.thinkingState.finalizedDuration = '0';
      DawnState.thinkingState.finalizedProvider = null;

      // Phase-0 adopt-map: record (conv, streamId) → bubble BEFORE the reset nulls
      // them, so the post-persist message_appended can adopt onto this bubble.  Only
      // when content was actually saved — an empty-reply turn produces no
      // message_appended, so recording it would leave a stale null-id ring entry that
      // a later same-numbered stream from another session could false-adopt.
      if (fullContent) {
         recordFinalized(
            DawnState.streamingState.conversationId,
            DawnState.streamingState.streamId,
            DawnState.streamingState.entryElement
         );
      }

      // Reset state
      DawnState.streamingState.active = false;
      DawnState.streamingState.streamId = null;
      DawnState.streamingState.conversationId = null;
      DawnState.streamingState.entryElement = null;
      DawnState.streamingState.textElement = null;
      DawnState.streamingState.content = '';
      DawnState.streamingState.preVisualContent = '';
      DawnState.streamingState.pendingRender = false;
      DawnState.streamingState.reasoningTokens = 0;
      DawnState.streamingState.willPersist = false;
   }

   /**
    * Set callbacks
    * @param {Object} cbs - Callback functions
    */
   function setCallbacks(cbs) {
      if (cbs.onStateChange) callbacks.onStateChange = cbs.onStateChange;
      if (cbs.onSaveMessage) callbacks.onSaveMessage = cbs.onSaveMessage;
      if (cbs.getPendingVisuals) callbacks.getPendingVisuals = cbs.getPendingVisuals;
   }

   // =============================================================================
   // Thinking Block Handlers (Extended Reasoning)
   // =============================================================================

   /**
    * Handle thinking_start: Create collapsible thinking block
    * @param {Object} payload - { stream_id, provider }
    */
   function handleThinkingStart(payload) {
      console.log('Thinking start:', payload);

      // Thinking for a conversation the user isn't viewing: sidebar indicator
      // only, never render into the active transcript.
      if (isBackgroundStream(payload)) {
         markGenerating(payload.conversation_id, true);
         return;
      }

      // Cancel any existing thinking block
      if (DawnState.thinkingState.active) {
         console.warn('Thinking start received while already thinking');
         finalizeThinking(true);
      }

      const transcript = DawnElements.transcript;
      if (!transcript) return;

      // Remove placeholder if present
      const placeholder = transcript.querySelector('.transcript-placeholder');
      if (placeholder) {
         placeholder.remove();
      }

      // Create thinking block entry
      const entry = document.createElement('div');
      entry.className = 'thinking-block collapsed';
      entry.setAttribute('role', 'region');
      entry.setAttribute('aria-label', 'AI thinking process');

      const providerLabel = providerDisplayLabel(payload.provider);

      entry.innerHTML = `
      <div class="thinking-header" role="button" tabindex="0" aria-expanded="false">
        <span class="thinking-icon" aria-hidden="true">💭</span>
        <span class="thinking-label">${providerLabel} is thinking...</span>
        <span class="thinking-duration"></span>
        <span class="thinking-toggle" aria-hidden="true">▼</span>
      </div>
      <div class="thinking-content" aria-live="polite"></div>
    `;

      // Add click handler for toggle
      const header = entry.querySelector('.thinking-header');
      header.addEventListener('click', () => toggleThinking(entry));
      header.addEventListener('keydown', (e) => {
         if (e.key === 'Enter' || e.key === ' ') {
            e.preventDefault();
            toggleThinking(entry);
         }
      });

      // For multi-iteration tool calls (Responses API), the in-flight assistant
      // entry from the prior iteration's stream is in the transcript. Insert the
      // new thinking block before it so the visual order stays
      //   USER → thinking → (tool calls) → thinking → ASSISTANT.
      //
      // Anchor strictly to `.streaming` — querying any `.assistant` matches
      // prior-turn entries too, which would put the first thinking block of a
      // new turn ABOVE the just-typed user message.
      const streamingEntry = transcript.querySelector('.transcript-entry.assistant.streaming');
      if (streamingEntry) {
         transcript.insertBefore(entry, streamingEntry);
      } else {
         /* First thinking_start of a turn — stream hasn't begun yet, just append. */
         transcript.appendChild(entry);
      }

      // Update thinking state
      DawnState.thinkingState.active = true;
      DawnState.thinkingState.streamId = payload.stream_id;
      DawnState.thinkingState.provider = payload.provider;
      DawnState.thinkingState.entryElement = entry;
      DawnState.thinkingState.contentElement = entry.querySelector('.thinking-content');
      DawnState.thinkingState.content = '';
      DawnState.thinkingState.collapsed = true;
      DawnState.thinkingState.startTime = performance.now();

      transcript.scrollTop = transcript.scrollHeight;
   }

   /**
    * Handle thinking_delta: Append text to thinking block
    * @param {Object} payload - { stream_id, delta }
    */
   function handleThinkingDelta(payload) {
      // Background conversation's thinking — do not render into the active view.
      if (isBackgroundStream(payload)) {
         markGenerating(payload.conversation_id, true);
         return;
      }

      // Ignore deltas for inactive or mismatched streams
      if (!DawnState.thinkingState.active) {
         return;
      }

      // Append delta to content
      DawnState.thinkingState.content += payload.delta;

      // Debounced rendering (same pattern as stream_delta)
      const nowMs = performance.now();
      if (
         nowMs - DawnState.thinkingState.lastRenderMs >=
         DawnState.thinkingState.renderDebounceMs
      ) {
         renderThinkingContent();
         DawnState.thinkingState.lastRenderMs = nowMs;
         DawnState.thinkingState.pendingRender = false;
      } else if (!DawnState.thinkingState.pendingRender) {
         DawnState.thinkingState.pendingRender = true;
         const delay =
            DawnState.thinkingState.renderDebounceMs -
            (nowMs - DawnState.thinkingState.lastRenderMs);
         setTimeout(() => {
            if (DawnState.thinkingState.active && DawnState.thinkingState.pendingRender) {
               renderThinkingContent();
               DawnState.thinkingState.lastRenderMs = performance.now();
               DawnState.thinkingState.pendingRender = false;
            }
         }, delay);
      }
   }

   /**
    * Render thinking content to the element
    */
   function renderThinkingContent() {
      if (!DawnState.thinkingState.contentElement) return;

      // Render thinking as sanitized markdown (marked + DOMPurify), matching the finalized/
      // reload block and the message-body pipeline. Caller debounces this (100ms).
      DawnState.thinkingState.contentElement.innerHTML = DawnFormat.markdown(
         DawnState.thinkingState.content
      );

      // Auto-scroll transcript
      if (DawnElements.transcript) {
         DawnElements.transcript.scrollTop = DawnElements.transcript.scrollHeight;
      }
   }

   /**
    * Handle thinking_end: Finalize thinking block
    * @param {Object} payload - { stream_id, has_content }
    */
   function handleThinkingEnd(payload) {
      console.log('Thinking end:', payload);
      // Background conversation's thinking ended — nothing to finalize in view.
      if (isBackgroundStream(payload)) {
         return;
      }
      finalizeThinking(payload.has_content);
   }

   /**
    * Finalize the current thinking block
    * @param {boolean} hasContent - Whether thinking had content
    */
   function finalizeThinking(hasContent) {
      if (!DawnState.thinkingState.active) {
         return;
      }

      const entry = DawnState.thinkingState.entryElement;

      // Calculate duration for saving
      // No start seen (a tab that attached mid-reasoning), or a time that
      // rounds to 0.0: no time to show, as a reload shows none.
      let durationSec = null;
      if (DawnState.thinkingState.startTime) {
         const durationMs = performance.now() - DawnState.thinkingState.startTime;
         const shown = (durationMs / 1000).toFixed(1);
         durationSec = shown === '0.0' ? null : shown;
      }

      // Store finalized data for saving with the assistant message
      DawnState.thinkingState.finalizedDuration = durationSec;
      DawnState.thinkingState.finalizedProvider = DawnState.thinkingState.provider || 'unknown';
      DawnState.thinkingState.finalizedContent = DawnState.thinkingState.content;

      if (entry) {
         // Update label and duration
         const label = entry.querySelector('.thinking-label');
         const duration = entry.querySelector('.thinking-duration');

         if (label) {
            const providerLabel = providerDisplayLabel(DawnState.thinkingState.provider);
            // Use "reasoned" instead of "thought" when there's no summary text —
            // OpenAI Responses keeps an empty block alive for the token-count merge.
            const verb = hasContent
               ? 'thought'
               : DawnState.thinkingState.provider === 'openai'
                 ? 'reasoned'
                 : 'thinking';
            label.textContent = `${providerLabel} ${verb}`;
         }

         if (duration) {
            // Token count (if it arrives) is appended later by handleReasoningSummary.
            duration.textContent = formatThinkingStats(durationSec, 0);
         }

         // Add completed class for styling
         entry.classList.add('completed');

         // Final content render
         if (DawnState.thinkingState.contentElement && DawnState.thinkingState.content) {
            const escapedContent = DawnFormat.escapeHtml(DawnState.thinkingState.content);
            DawnState.thinkingState.contentElement.innerHTML = escapedContent.replace(
               /\n/g,
               '<br>'
            );
         }

         // Empty content handling. For OpenAI Responses, reasoning_summary is about
         // to fire with token counts — keep the block so the merge logic can attach
         // tokens, and replace the empty content area with a brief placeholder. For
         // other providers (Claude/local) an empty thinking-block is just noise, so
         // remove it as before.
         if (!hasContent && DawnState.thinkingState.content.trim() === '') {
            if (DawnState.thinkingState.provider === 'openai') {
               if (DawnState.thinkingState.contentElement) {
                  DawnState.thinkingState.contentElement.classList.add('no-summary');
                  DawnState.thinkingState.contentElement.innerHTML =
                     '<em>No reasoning summary emitted for this turn.</em>';
               }
            } else {
               entry.remove();
            }
         }
      }

      // Reset active state but preserve finalized content for saving
      DawnState.thinkingState.active = false;
      DawnState.thinkingState.streamId = null;
      DawnState.thinkingState.entryElement = null;
      DawnState.thinkingState.contentElement = null;
      DawnState.thinkingState.content = '';
      DawnState.thinkingState.pendingRender = false;
      DawnState.thinkingState.startTime = 0;
      // Note: provider, finalizedDuration, finalizedContent preserved for finalizeStream
   }

   /**
    * Toggle thinking block expanded/collapsed state
    * @param {HTMLElement} entry - The thinking block element
    */
   function toggleThinking(entry) {
      const isCollapsed = entry.classList.contains('collapsed');
      entry.classList.toggle('collapsed', !isCollapsed);

      const header = entry.querySelector('.thinking-header');

      if (header) {
         header.setAttribute('aria-expanded', isCollapsed ? 'true' : 'false');
      }
      // Note: Toggle icon rotation is handled by CSS transform, not textContent swap

      // Update state if this is the active thinking block
      if (DawnState.thinkingState.entryElement === entry) {
         DawnState.thinkingState.collapsed = !isCollapsed;
      }
   }

   // =============================================================================
   // Reasoning Summary (OpenAI o-series)
   // =============================================================================

   /**
    * Format a finalized thinking-block duration line with whichever stats are available.
    * @param {string|null} durationSec - "2.0" style duration (no unit), or null
    * @param {number} tokens - reasoning token count, 0 if unknown
    * @returns {string} text like "(2.0s, 43 tokens)" / "(2.0s)" / "(43 tokens)"
    */
   function formatThinkingStats(durationSec, tokens) {
      const parts = [];
      if (durationSec) parts.push(`${durationSec}s`);
      if (tokens > 0) parts.push(`${tokens.toLocaleString()} tokens`);
      return parts.length ? `(${parts.join(', ')})` : '';
   }

   /**
    * Handle reasoning_summary: token count for the most recent reasoning turn.
    *
    * Two cases:
    *   1. A thinking-block was just streamed (e.g. /v1/responses path that surfaces
    *      reasoning_summary_text deltas) — merge the token count into that block's
    *      duration line so the user sees both metrics without two side-by-side panels.
    *   2. No thinking-block exists (e.g. legacy chat-completions o-series, where the
    *      reasoning content is opaque) — fall back to a standalone reasoning-only
    *      block that surfaces the token count alongside an "(no content)" note.
    *
    * @param {Object} payload - { stream_id, reasoning_tokens }
    */
   function handleReasoningSummary(payload) {
      console.log('Reasoning summary:', payload);

      // Background conversation's reasoning summary — don't render it into the
      // active view, and (critically) don't clobber the active view's
      // streamingState.reasoningTokens with this background turn's count.
      if (isBackgroundStream(payload)) {
         markGenerating(payload.conversation_id, true);
         return;
      }

      const transcript = DawnElements.transcript;
      if (!transcript) return;

      const tokens = payload.reasoning_tokens || 0;
      if (tokens <= 0) return;

      // Store reasoning tokens for saving with the message regardless of UI path
      DawnState.streamingState.reasoningTokens = tokens;

      // Case 1: merge into the current turn's finalized thinking-block (Responses API).
      // Scope to blocks after the last .entry.user to avoid merging into a prior
      // turn's thinking panel when the provider changes mid-conversation.
      const lastUserEntry = Array.from(transcript.querySelectorAll('.transcript-entry.user')).pop();
      const candidates = transcript.querySelectorAll(
         '.thinking-block.completed:not(.reasoning-only)'
      );
      let target = null;
      for (let i = candidates.length - 1; i >= 0; i--) {
         if (
            !lastUserEntry ||
            candidates[i].compareDocumentPosition(lastUserEntry) & Node.DOCUMENT_POSITION_PRECEDING
         ) {
            target = candidates[i];
            break;
         }
      }
      if (target) {
         const durationEl = target.querySelector('.thinking-duration');
         if (durationEl) {
            const match = (durationEl.textContent || '').match(/(\d+(?:\.\d+)?)s/);
            const durationSec = match ? match[1] : null;
            durationEl.textContent = formatThinkingStats(durationSec, tokens);
         }
         return;
      }

      // Case 2: no thinking-block — opaque reasoning (no summary text to reveal), so this
      // is a static, non-interactive note: token count only, no expand affordance. Must stay
      // markup-identical to createReasoningBlock (transcript.js) so live and reload match.
      const entry = document.createElement('div');
      entry.className = 'thinking-block completed reasoning-only';
      entry.setAttribute('role', 'note');
      entry.setAttribute('aria-label', `${DawnFormat.assistantName()} reasoning summary`);

      const stats = DawnFormat.escapeHtml(formatThinkingStats(null, tokens));
      const safeLabel = DawnFormat.escapeHtml(`${DawnFormat.assistantName()} reasoned`);
      entry.innerHTML = `
      <div class="thinking-header static">
        <span class="thinking-icon" aria-hidden="true">🧠</span>
        <span class="thinking-label">${safeLabel}</span>
        <span class="thinking-duration">${stats}</span>
      </div>
    `;

      // Find the most recent assistant entry and insert before it
      const assistantEntries = transcript.querySelectorAll('.transcript-entry.assistant');
      if (assistantEntries.length > 0) {
         const lastAssistant = assistantEntries[assistantEntries.length - 1];
         transcript.insertBefore(entry, lastAssistant);
      } else {
         // Fallback: append if no assistant entry found
         transcript.appendChild(entry);
      }

      transcript.scrollTop = transcript.scrollHeight;
   }

   // =============================================================================
   // Export Module
   // =============================================================================

   global.DawnStreaming = {
      handleStart: handleStreamStart,
      handleDelta: handleStreamDelta,
      handleEnd: handleStreamEnd,
      handleResume: handleStreamResume,
      handleMessageAppended: handleMessageAppended,
      handleToolStep: handleToolStep,
      resetSilently: resetStreamingStateSilently,
      finalize: finalizeStream,
      setCallbacks: setCallbacks,
      // Thinking handlers
      handleThinkingStart: handleThinkingStart,
      handleThinkingDelta: handleThinkingDelta,
      handleThinkingEnd: handleThinkingEnd,
      finalizeThinking: finalizeThinking,
      // Reasoning summary (OpenAI o-series)
      handleReasoningSummary: handleReasoningSummary,
      // Clear finalized reasoning at an iteration boundary (E3, called on tool-call arrival)
      clearReasoningState: clearReasoningState,
   };
})(window);
