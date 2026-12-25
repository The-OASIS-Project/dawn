/**
 * DAWN WebUI JavaScript
 * Phase 4: Voice input and audio playback
 */

(function () {
   'use strict';

   // =============================================================================
   // State (core state in js/core/state.js, websocket in js/core/websocket.js)
   // =============================================================================

   // UI state
   let visualizerCollapsed = false;
   let pendingIdleState = false; // Server sent "idle" but audio still playing
   let stopAwaitingIdle = false; // This tab pressed Stop; its turn's idle not yet seen
   // The conversation already restored for this connection. The server emits multiple
   // 'session' messages per (re)connect (reconnect + capability-update), and each would
   // otherwise re-issue a full load_conversation. Reset on disconnect (updateConnectionStatus).
   let restoredConvIdThisConnection = null;
   // Whether this connection has told the Import dialog it is (re)connected:
   // once per connection, not per 'session' message. Reset with the above.
   let importToldThisConnection = false;
   // Page-load-lifetime latch — NOT reset per socket (a HARD REFRESH is a fresh JS context where
   // this starts false again; a transient in-context socket reconnect keeps it true). A true
   // reconnect normally skips the reload because the transcript DOM is already current — but a
   // hard refresh WIPES the DOM while the server session often SURVIVES the brief drop
   // (reconnected:true), so the first restore after a page load must still full-load or the
   // transcript stays blank with the sidebar showing the conversation selected. Flips true once
   // the first restore issues that load.
   let transcriptRestoredSincePageLoad = false;
   // Last authenticated state the popover fan-out saw, so it can tell an actual
   // auth TRANSITION from the many unchanged-auth calls updateAuthVisibility()
   // makes (every get_config_response).  Only the transition warrants a refetch.
   let lastAuthFanOutState = false;
   let pendingThumbnailsForSave = []; // Thumbnails to attach when saving user message
   let pendingVisualsForSave = []; // <dawn-visual> content to attach to next assistant message
   let turnErrorToast = null; // The sticky toast of the last failed turn (one at a time)

   // Opus codec state
   let opusWorker = null;
   let opusReady = false;
   let pendingDecodes = [];
   let pendingOpusData = [];
   let pendingDecodePlayback = false;
   let segmentIsOpus = null; // Codec locked on first chunk of each audio segment

   // =============================================================================
   // WebSocket Callbacks (connection managed by DawnWS module)
   // =============================================================================
   function initWebSocketCallbacks() {
      DawnWS.setCallbacks({
         onStatus: updateConnectionStatus,
         onTextMessage: handleTextMessage,
         onBinaryMessage: handleBinaryMessage,
         getOpusReady: () => opusReady,
         getTtsEnabled: () => DawnTts.isEnabled(),
      });
   }

   // =============================================================================
   // Message Handling
   // =============================================================================

   // True if a payload carries a conversation_id that belongs to a conversation
   // OTHER than the one on screen — a background turn's frame that must not render
   // into the active view (mirrors streaming.js isBackgroundStream). Untagged
   // payloads (no conversation_id — global/control frames) are never foreign.
   function isForeignConvFrame(payload) {
      const c = payload && payload.conversation_id;
      if (!c) return false;
      const a =
         typeof DawnHistory !== 'undefined' && DawnHistory.getActiveConversationId
            ? DawnHistory.getActiveConversationId()
            : null;
      return String(c) !== String(a || '');
   }

   function handleTextMessage(data) {
      try {
         const msg = JSON.parse(data);
         console.log('Received:', msg);

         switch (msg.type) {
            case 'login_expiry':
               if (window.DawnLoginExpiry && msg.payload) {
                  DawnLoginExpiry.note(msg.payload.expires_at);
               }
               break;
            case 'pong':
               // Liveness heartbeat reply — route to the watchdog (seq-matched).
               if (DawnWS.handlePong) DawnWS.handlePong(msg.payload && msg.payload.seq);
               if (window.DawnLoginExpiry && msg.payload) {
                  DawnLoginExpiry.note(msg.payload.expires_at);
               }
               break;
            case 'state':
               // A background turn's state (thinking/speaking/idle for a conversation
               // not on screen) must not drive the pill. Untagged states (no
               // conversation_id — global: idle-at-rest, listening) always apply.
               if (msg.payload && msg.payload.state === 'idle' && window.DawnTurnWait) {
                  DawnTurnWait.handleIdle(msg.payload);
               }
               if (isForeignConvFrame(msg.payload)) break;
               // The stopped turn's own idle (tagged with its conversation; a
               // reconnect's isn't) closes a thinking block the Stop raced: the
               // model's first thinking frame landing after it.  Only after this
               // tab's Stop, so another idle never cuts a live block short.
               if (msg.payload.state === 'idle' && msg.payload.conversation_id) {
                  if (stopAwaitingIdle && DawnState.thinkingState.active) {
                     DawnStreaming.finalizeThinking(false);
                  }
                  stopAwaitingIdle = false;
               }
               updateState(msg.payload.state, msg.payload.detail, msg.payload.tools);
               break;
            case 'force_logout':
               // This browser's login ended (logout, revoke, password change,
               // expiry). The server closes the socket next (WS 4002).
               console.warn('Force logout received:', msg.payload && msg.payload.reason);
               endLogin((msg.payload && msg.payload.reason) || 'Signed out');
               break;
            case 'transcript':
               // Check for special LLM state update (sent with role '__llm_state__')
               if (msg.payload.role === '__llm_state__') {
                  try {
                     const stateMsg = JSON.parse(msg.payload.text);
                     if (stateMsg.type === 'llm_state_update' && stateMsg.payload) {
                        console.log('LLM state update received:', stateMsg.payload);
                        DawnSettings.updateLlmControls(stateMsg.payload);
                     }
                  } catch (e) {
                     console.error('Failed to parse LLM state update:', e);
                  }
               } else if (isForeignConvFrame(msg.payload)) {
                  // Live transcript frame (tool debug / inline visual / assistant /
                  // user echo) from a turn in a conversation NOT on screen — skip so
                  // a background turn's rows/visuals don't render into the active view.
                  // (The sidebar generating dot is already driven by stream/thinking.)
               } else if (msg.payload.role === 'tool') {
                  // Tool debug messages - display only, don't save to history.
                  // E3: a native tool call means the preceding iteration's reasoning is
                  // persisted server-side (on its tool_calls row), so discard the browser's
                  // copy — otherwise a reasoning-only iteration (which never opened a text
                  // bubble, so finalizeStreamBubble didn't run) leaks its reasoning into the
                  // final answer's save, producing a duplicate "AI thought" panel on reload.
                  if (
                     typeof DawnStreaming !== 'undefined' &&
                     typeof msg.payload.text === 'string' &&
                     msg.payload.text.startsWith('[Tool Call:')
                  ) {
                     DawnStreaming.clearReasoningState();
                  }
                  // Living tool pills: tool rendering now comes from the tool_step frame (we
                  // advertise tool_step_origin, so the server fans our own turn's steps to us).
                  // The role:'tool' transcript frame is kept ONLY for the reasoning-discard side
                  // effect above — NOT rendered here, or it would double the pill.
               } else if (msg.payload.role === 'visual') {
                  // Render visual inline. If a progress placeholder exists (from
                  // visual_progress_start), swap it in-place. Otherwise, split the
                  // streaming entry (text → diagram → more text).
                  if (typeof DawnVisualRender !== 'undefined') {
                     var extracted = DawnVisualRender.extractVisuals(msg.payload.text);
                     if (extracted.visuals.length > 0) {
                        var sEntry = DawnState.streamingState.entryElement;
                        if (sEntry) {
                           // Check for existing progress placeholder (in-place swap)
                           var placeholder = sEntry.querySelector('.dawn-visual-progress');
                           if (placeholder) {
                              // Placeholder already split the text — just replace it
                              extracted.visuals.forEach(function (v) {
                                 var frame = DawnVisualRender.createFrame(v.title, v.type, v.code);
                                 frame.classList.add('dawn-visual-entering');
                                 placeholder.parentNode.insertBefore(frame, placeholder);
                              });
                              // Clear interval timer and remove placeholder
                              if (placeholder._progressTimer) {
                                 clearInterval(placeholder._progressTimer);
                              }
                              placeholder.remove();
                           } else {
                              // No placeholder — run the full split logic (history replay etc.)
                              if (
                                 DawnState.streamingState.textElement &&
                                 DawnState.streamingState.content
                              ) {
                                 DawnState.streamingState.textElement.innerHTML =
                                    DawnFormat.markdown(DawnState.streamingState.content);
                              }

                              extracted.visuals.forEach(function (v) {
                                 var frame = DawnVisualRender.createFrame(v.title, v.type, v.code);
                                 sEntry.appendChild(frame);
                              });

                              var newTextEl = document.createElement('div');
                              newTextEl.className = 'text';
                              sEntry.appendChild(newTextEl);

                              DawnState.streamingState.preVisualContent =
                                 (DawnState.streamingState.preVisualContent || '') +
                                 DawnState.streamingState.content;
                              DawnState.streamingState.content = '';
                              DawnState.streamingState.textElement = newTextEl;
                           }
                        } else {
                           /* No active streaming entry: the visual arrived during a tool
                            * phase before the answer streamed (a diagram-only turn). Render
                            * it as its own assistant entry so it shows live — otherwise it
                            * would only appear on reload, since finalizeStream() drains
                            * pending visuals into the save payload, not the live view.
                            * Mirrors addNormalEntry's visual-segment entry structure. */
                           var vEntry = document.createElement('div');
                           vEntry.className = 'transcript-entry assistant';
                           vEntry.innerHTML =
                              '<div class="role">assistant</div><div class="text"></div>';
                           DawnElements.transcript.appendChild(vEntry);
                           DawnVisualRender.renderVisuals(vEntry, extracted.visuals);
                        }
                        DawnElements.transcript.scrollTop = DawnElements.transcript.scrollHeight;
                     }
                  }
                  // Stash for history persistence (appended to next assistant save)
                  pendingVisualsForSave.push(msg.payload.text);
               } else {
                  // For user messages with pending images, format with thumbnail markers
                  // This ensures images display immediately AND are saved to history
                  let displayContent = msg.payload.text;
                  if (msg.payload.role === 'user' && pendingThumbnailsForSave.length > 0) {
                     displayContent = DawnVision.formatMessageWithImages(
                        msg.payload.text,
                        pendingThumbnailsForSave
                     );
                     pendingThumbnailsForSave = []; // Clear after use
                  }

                  // Append pending visuals to assistant messages for history persistence
                  // On replay, extractVisuals() in addNormalEntry strips and re-renders them
                  // Append pending visuals to non-streamed assistant messages
                  // (Streamed messages are handled in streaming.js finalize)
                  if (msg.payload.role === 'assistant' && pendingVisualsForSave.length > 0) {
                     displayContent += '\n' + pendingVisualsForSave.join('\n');
                     pendingVisualsForSave = [];
                  }

                  if (!msg.payload.replay && window.DawnTurnWait) {
                     DawnTurnWait.handleUserEcho(msg.payload);
                  }
                  // Pass message_id (present on server-persisted echoes) so the bubble is
                  // stamped and a fanned-out message_appended for the same row dedups (§12c).
                  DawnTranscript.addEntry(
                     msg.payload.role,
                     displayContent,
                     null,
                     msg.payload.message_id
                  );
                  if (msg.payload.role === 'user') {
                     DawnTranscriptFailed.tagTurnQuestion(msg.payload.client_ref);
                  } else if (msg.payload.empty_reply) {
                     // Stands in for the turn's mark until turn_failed arrives.
                     DawnTranscriptFailed.tagTurnStandIn('assistant');
                  }

                  // Save to conversation history (auto-creates conversation on first message)
                  // Skip replay messages (history replay on reconnect, already in DB)
                  // Skip server_saved messages (server persisted to DB, client save would dupe)
                  if (!msg.payload.replay && !msg.payload.server_saved) {
                     DawnHistory.saveMessage(msg.payload.role, displayContent);
                  }
               }
               break;
            case 'error': {
               // Route on the explicit severity field. Fall back to the legacy
               // INFO_ code-prefix convention for servers that don't send it yet.
               const severity =
                  msg.payload.severity ||
                  (msg.payload.code && msg.payload.code.startsWith('INFO_') ? 'info' : 'error');
               if (severity === 'info' || severity === 'warning') {
                  console.log('Server notification:', msg.payload);
                  DawnToast.show(msg.payload.message, severity);
                  break;
               }
               if (msg.payload.code === 'UNKNOWN_TYPE') {
                  // A message for a feature this build lacks (ha_* without Home
                  // Assistant): nothing for the user to see.
                  console.warn('Server does not handle message type:', msg.payload.request_type);
                  break;
               }
               console.error('Server error:', msg.payload);
               // Handle max clients error - don't auto-reconnect
               if (msg.payload.code === 'MAX_CLIENTS') {
                  DawnWS.setMaxClientsReached(true);
                  DawnElements.connectionStatus.className = 'disconnected';
                  // Responsive message based on screen width
                  DawnElements.connectionStatus.textContent =
                     window.innerWidth > 500 ? 'Server Full - Click to Retry' : 'Full';
                  DawnElements.connectionStatus.title = 'Server at capacity - click to retry';
               } else if (msg.payload.code === 'UNAUTHORIZED') {
                  // Session expired or revoked - stop everything and redirect to login
                  DawnToast.show(msg.payload.message, 'error');
                  // Clear session data
                  DawnStore.remove(DawnStore.KEYS.SESSION_TOKEN);
                  sessionStorage.removeItem('dawn_active_conversation');
                  // Disconnect WebSocket immediately to prevent further processing
                  DawnWS.disconnect();
                  // Redirect after brief delay for toast visibility
                  setTimeout(() => {
                     window.location.href = '/login.html';
                  }, 1500);
               } else if (
                  ['FORBIDDEN', 'RATE_LIMITED', 'SERVICE_UNAVAILABLE'].includes(msg.payload.code)
               ) {
                  // Refusals of a settings-panel action (permission, too many
                  // link codes), or a login the server couldn't check just now
                  // (its database is down or busy; still logged in): a toast,
                  // where the user is looking, not the transcript behind the
                  // overlay.
                  DawnToast.show(msg.payload.message, 'error');
               } else if (msg.payload.code && msg.payload.code.startsWith('LLM_')) {
                  // LLM errors - show toast and add to transcript.  A failed turn's
                  // toast stays until dismissed (the only place the provider's own
                  // words show), and its entry until turn_failed marks the question.
                  const turnFailed =
                     msg.payload.code === 'LLM_ERROR' || msg.payload.code === 'LLM_TIMEOUT';
                  if (turnFailed) {
                     // One sticky failure toast at a time: the newest replaces the last.
                     if (turnErrorToast) turnErrorToast.dismiss();
                     turnErrorToast = DawnToast.show(msg.payload.message, 'error', 0);
                  } else {
                     DawnToast.show(msg.payload.message, 'error');
                  }
                  DawnTranscript.addEntry('system', `Error: ${msg.payload.message}`);
                  if (turnFailed) DawnTranscriptFailed.tagTurnStandIn('system');
               } else if (msg.payload.code === 'OTA_ERROR') {
                  // OTA push/rollout failures: surface in the admin panel (toast +
                  // re-enable the disabled Push/Roll Out buttons), not the chat
                  // transcript hidden behind the settings overlay.
                  DawnToast.show(msg.payload.message, 'error');
                  if (typeof DawnSatellites !== 'undefined') {
                     DawnSatellites.handleOtaError();
                  }
               } else {
                  DawnTranscript.addEntry('system', `Error: ${msg.payload.message}`);
               }
               break;
            }
            case 'session_superseded':
               // Another tab/device reconnected and took over this session. This is
               // the proxy-robust takeover signal — a reverse proxy strips the 4001
               // close code down to a generic 1006, so we can't rely on the code
               // alone. Mark superseded so the close that follows this frame backs
               // off (no auto-reconnect), and show the takeover state now. Reclaim
               // is a deliberate click on the connection status (forceReconnect).
               console.log('Session superseded by another connection (data frame)');
               DawnWS.markSuperseded();
               updateConnectionStatus('superseded', (msg.payload && msg.payload.reason) || null);
               break;
            case 'session':
               console.log('Session token received');
               DawnStore.set(DawnStore.KEYS.SESSION_TOKEN, msg.payload.token);
               // Server has processed our init/reconnect with capabilities
               DawnWS.setCapabilitiesSynced(true);
               // Reconnect music stream with fresh token (fixes stale-token failures)
               if (
                  typeof DawnMusicPlayback !== 'undefined' &&
                  DawnMusicPlayback.reconnectMusicStream
               ) {
                  DawnMusicPlayback.reconnectMusicStream();
               }
               // Auth state is now included in session response (avoids extra config fetch)
               if (window.DawnLoginExpiry) {
                  DawnLoginExpiry.note(msg.payload.expires_at);
               }
               if (msg.payload.authenticated !== undefined) {
                  DawnState.authState.authenticated = msg.payload.authenticated;
                  DawnState.authState.isAdmin = msg.payload.is_admin || false;
                  DawnState.authState.username = msg.payload.username || '';
                  // This connection's session: a message_appended naming another
                  // session is that session's reply, never this tab's bubble.
                  DawnState.authState.sessionId = msg.payload.session_id;
                  DawnSettings.updateAuthVisibility();
               }
               if (msg.payload.authenticated) DawnTime.setZone(msg.payload.timezone);
               // Start the liveness heartbeat now that the session is authed (a
               // ping before auth would draw UNAUTHORIZED). Re-armed on every
               // (re)connect; startHeartbeat() resets any prior state.
               if (msg.payload.authenticated && DawnWS.startHeartbeat) {
                  DawnWS.startHeartbeat();
               }
               // A private toggle waiting for its conversation lives on the server
               // connection: a reconnect lost it.
               if (
                  msg.payload.authenticated &&
                  typeof DawnSettingsLlm !== 'undefined' &&
                  DawnSettingsLlm.resendPendingPrivacy
               ) {
                  DawnSettingsLlm.resendPendingPrivacy();
               }
               // Claim session ownership for sibling tabs (steal-back guard): this
               // tab holds the token now, so a background sibling must not reconnect
               // and evict it.
               if (DawnWS.postSessionClaim) {
                  DawnWS.postSessionClaim();
               }
               // Re-assert session keepalive if this browser opted in. A FRESH
               // session (new token after restart/idle-expiry) starts with the DB
               // keepalive flag cleared, so re-send the gated enable to persist it
               // on the current session. Idempotent on a same-token reconnect (the
               // DB flag is already set). Mirrors the voice-always-on resume above.
               if (
                  msg.payload.authenticated &&
                  typeof DawnStore !== 'undefined' &&
                  DawnStore.getBool(DawnStore.KEYS.SESSION_KEEPALIVE, false)
               ) {
                  DawnWS.send({ type: 'session_keepalive_enable' });
               }
               /* Phase 2 entity-merge: prime the memory-icon dot with the
                * current pending-proposal count once the session is auth'd.
                * Without this the dot stays dark on page-refresh until the
                * next extraction creates a new proposal — even if there are
                * already pending rows from earlier sessions. */
               if (
                  msg.payload.authenticated &&
                  window.DawnMemoryAliases &&
                  typeof DawnMemoryAliases.requestProposalList === 'function'
               ) {
                  DawnMemoryAliases.requestProposalList();
               }
               // Request full config to populate LLM controls
               DawnSettings.requestConfig();
               // Rehydrate the phone banner / in-call panel if a call is live.
               // Done here (not on raw 'connected') so the reply lands on the
               // restored session rather than the throwaway reconnect session.
               if (typeof DawnPhone !== 'undefined') {
                  DawnPhone.handleReconnect();
               }
               // Rehydrate the background-jobs pills (per-conversation + global).
               if (typeof DawnJobsActivity !== 'undefined') {
                  DawnJobsActivity.handleReconnect();
               }
               // The jobs panel drops the request state that died with the
               // socket (in-flight actions, a half-loaded history page).
               if (typeof DawnJobs !== 'undefined') {
                  DawnJobs.handleReconnect();
               }
               // The Learned tab misses memory_batch frames sent while the socket
               // was down: its first page again.
               if (window.DawnMemoryBatches) {
                  DawnMemoryBatches.handleReconnect();
               }
               // A Forget sent from the review dialog may have lost its answer.
               if (window.DawnMemoryForgetReview) {
                  DawnMemoryForgetReview.handleReconnect();
               }
               // An open Import dialog asks for the saved copy's line again (a
               // Replace may have ended while the socket was down).
               if (msg.payload.authenticated && !importToldThisConnection) {
                  importToldThisConnection = true;
                  if (window.DawnMemoryImport) DawnMemoryImport.onReconnect();
               }
               // Recover conversation-list changes missed while the socket was
               // down (the list-changed frame is never replayed). Diffs into the
               // consent pill rather than reordering under the user; on first
               // connect it's the normal initial list load.
               if (typeof DawnHistory !== 'undefined' && DawnHistory.resyncListOnReconnect) {
                  DawnHistory.resyncListOnReconnect();
               }
               // Re-enable always-on if it was active before the connection
               // dropped. Deferred to here (not raw 'connected') for the same
               // reason as phone: always_on_enable must land on the restored
               // session, and this fires once per reconnect (flag-guarded).
               if (typeof DawnAlwaysOn !== 'undefined') {
                  DawnAlwaysOn.resumeAfterReconnectIfNeeded();
               }
               // Restore active conversation context. Four cases force a full render:
               //  - FRESH session (reconnected:false — restart/idle-expiry/evicted-to-fresh):
               //    backend has no LLM context → full load_conversation (also re-renders).
               //  - RECLAIM after takeover: another tab held the session and may have added
               //    turns behind this tab's back → full load_conversation to RE-RENDER the
               //    (possibly stale) transcript, even though the backend still has context.
               //  - HARD REFRESH while the server session survived (reconnected:true, but the
               //    DOM was wiped): the first restore since page load must full-load, else the
               //    transcript stays blank while the sidebar shows the conversation selected.
               //    Detected via the page-load latch, NOT `reconnected` (the server can't tell a
               //    DOM-preserving socket reconnect from a page reload — both survive as the same
               //    session). load_conversation also sets active_conversation_id server-side, so
               //    it subsumes the re-anchor below.
               //  - Normal TRUE reconnect (display already current): skip the reload, just
               //    lightweight re-anchor.
               // Feature-detect: an older backend omits `reconnected`, so absent === load
               // (prior always-restore behavior). consumeReclaiming() is a one-shot.
               const reclaiming = DawnWS.consumeReclaiming ? DawnWS.consumeReclaiming() : false;
               const savedConvId = DawnHistory.getActiveConversationId();
               if (
                  (msg.payload.reconnected !== true ||
                     reclaiming ||
                     !transcriptRestoredSincePageLoad) &&
                  savedConvId &&
                  DawnState.authState.authenticated &&
                  savedConvId !== restoredConvIdThisConnection
               ) {
                  // First 'session' of this connection for this conversation — restore once.
                  // Later duplicate 'session' messages (capability update) are skipped.
                  restoredConvIdThisConnection = savedConvId;
                  transcriptRestoredSincePageLoad = true;
                  console.log(
                     reclaiming
                        ? 'Reclaim after takeover — full reload:'
                        : 'Restoring active conversation:',
                     savedConvId
                  );
                  DawnWS.send({
                     type: 'load_conversation',
                     payload: { conversation_id: savedConvId },
                  });
               } else if (
                  msg.payload.reconnected === true &&
                  savedConvId &&
                  DawnState.authState.authenticated &&
                  savedConvId !== restoredConvIdThisConnection
               ) {
                  // True reconnect: the server session still holds LLM context, so we
                  // skip the history reload — but the reconnected connection is a NEW
                  // ws_connection with active_conversation_id=0, so we must lightweight
                  // re-anchor it (no replay). Without this a voice-first turn would
                  // persist to conv=0 (lost on reload / orphan tripwire); text turns
                  // self-heal by carrying conversation_id, voice turns don't.
                  restoredConvIdThisConnection = savedConvId;
                  console.log('Re-anchoring active conversation (no reload):', savedConvId);
                  DawnWS.send({
                     type: 'set_active_conversation',
                     payload: { conversation_id: savedConvId },
                  });
                  // Its memory markers, as a load would ask for them (batches
                  // recorded or changed while disconnected).
                  if (window.DawnMemoryMarker) {
                     DawnMemoryMarker.conversationLoaded(savedConvId);
                  }
               }
               break;
            case 'config':
               // Config payload may contain sensitive data - don't log full contents
               // What memory learned per batch: offered when the daemon has it.
               if (window.DawnMemoryBatches) {
                  DawnMemoryBatches.setEnabled(
                     Array.isArray(msg.payload.features) &&
                        msg.payload.features.includes('memory_batches')
                  );
               }
               // A complete memory export can replace the user's memory.
               if (window.DawnMemoryImportReplace) {
                  DawnMemoryImportReplace.setEnabled(
                     Array.isArray(msg.payload.features) &&
                        msg.payload.features.includes('memory_replace')
                  );
               }
               // A turn may wait for another on its conversation, and say so.
               if (window.DawnTurnWait) {
                  DawnTurnWait.setEnabled(
                     Array.isArray(msg.payload.features) &&
                        msg.payload.features.includes('turn_wait')
                  );
               }
               // Chips under a reply that links another conversation.
               if (window.DawnConversationChip) {
                  DawnConversationChip.setEnabled(
                     Array.isArray(msg.payload.features) &&
                        msg.payload.features.includes('conversation_refs')
                  );
               }
               if (msg.payload.audio_chunk_ms) {
                  DawnAudioCapture.setAudioChunkMs(msg.payload.audio_chunk_ms);
                  console.log('Audio chunk size set to:', msg.payload.audio_chunk_ms, 'ms');
               }
               // Music-stream server details (port + enabled) so the dedicated
               // socket targets the advertised port instead of assuming main+1.
               if (
                  typeof DawnMusicPlayback !== 'undefined' &&
                  DawnMusicPlayback.setServerConfig &&
                  (msg.payload.music_port !== undefined || msg.payload.music_enabled !== undefined)
               ) {
                  DawnMusicPlayback.setServerConfig(
                     msg.payload.music_port,
                     msg.payload.music_enabled
                  );
               }
               // Aurora subpath: reveal the nav link only when the server is
               // serving the Aurora SPA at /aurora/.
               if (msg.payload.aurora_enabled) {
                  const auroraBtn = document.getElementById('aurora-btn');
                  if (auroraBtn) auroraBtn.classList.remove('hidden');
               }
               break;
            case 'server_features':
               if (msg.payload.home_assistant) {
                  document.body.classList.add('feature-homeassistant');
               }
               break;
            case 'get_config_response':
               DawnSettings.handleGetConfigResponse(msg.payload);
               // Update vision limits from server (prefer config.vision, fall back to vision_limits)
               const visionCfg = msg.payload.config?.vision || msg.payload.vision_limits;
               if (visionCfg) {
                  DawnVision.updateLimits(visionCfg);
               }
               // Update document limits from server config
               if (msg.payload.config?.documents) {
                  const docs = msg.payload.config.documents;
                  if (docs.max_documents) DawnState.documentState.maxDocuments = docs.max_documents;
                  if (docs.max_file_size_kb)
                     DawnState.documentState.maxFileSize = docs.max_file_size_kb * 1024;
               }
               // Update vision button state based on model capabilities
               if (msg.payload.config) {
                  DawnVision.checkVisionSupport(msg.payload.config);
               }
               // Gate the Coding popover button on [code_projects].enabled (fires
               // at connect and after every settings save).
               if (typeof DawnCodeProjects !== 'undefined') {
                  DawnCodeProjects.setEnabled(msg.payload.config?.code_projects?.enabled === true);
               }
               // Set known context_max from current model (for gauge fallback)
               if (msg.payload.llm_runtime && msg.payload.llm_runtime.context_max) {
                  DawnHistory.setKnownContextMax(msg.payload.llm_runtime.context_max);
               }
               break;
            case 'set_config_response':
               DawnSettings.handleSetConfigResponse(msg.payload);
               break;
            case 'set_secrets_response':
               DawnSettings.handleSetSecretsResponse(msg.payload);
               break;
            case 'get_audio_devices_response':
               DawnSettings.handleGetAudioDevicesResponse(msg.payload);
               break;
            case 'list_models_response':
               DawnSettings.handleModelsListResponse(msg.payload);
               break;
            case 'list_interfaces_response':
               DawnSettings.handleInterfacesListResponse(msg.payload);
               break;
            case 'list_llm_models_response':
               DawnSettings.handleListLlmModelsResponse(msg.payload);
               break;
            case 'restart_response':
               DawnSettings.handleRestartResponse(msg.payload);
               break;
            case 'set_session_llm_response':
               DawnSettings.handleSetSessionLlmResponse(msg.payload);
               break;
            case 'ha_status_response':
               if (typeof DawnHomeAssistant !== 'undefined') {
                  DawnHomeAssistant.handleStatusResponse(msg.payload);
               }
               break;
            case 'phone_audio_config_response':
               if (typeof DawnPhoneAudio !== 'undefined') {
                  DawnPhoneAudio.handleConfigResponse(msg.payload);
               }
               break;
            case 'ha_test_connection_response':
               if (typeof DawnHomeAssistant !== 'undefined') {
                  DawnHomeAssistant.handleTestConnectionResponse(msg.payload);
               }
               break;
            case 'ha_entities_response':
               if (typeof DawnHomeAssistant !== 'undefined') {
                  DawnHomeAssistant.handleEntitiesResponse(msg.payload);
               }
               break;
            case 'system_prompt_response':
               DawnSettings.handleSystemPromptResponse(msg.payload);
               break;
            case 'get_tools_config_response':
               DawnTools.handleGetConfigResponse(msg.payload);
               break;
            case 'set_tools_config_response':
               DawnTools.handleSetConfigResponse(msg.payload);
               break;
            case 'context': {
               // A turn can end after this tab switched to another conversation.
               if (isForeignConvFrame(msg.payload)) break;
               // If a conversation was just loaded with saved context, set_session_llm
               // context messages arrive with stale "current" values (multiple can arrive
               // from cascading dropdown updates). Keep using the saved current until a
               // real LLM response provides fresh data.
               const guard = DawnHistory.getContextGuard();
               let ctxPayload = msg.payload;
               if (guard) {
                  ctxPayload = {
                     ...msg.payload,
                     current: guard.current,
                     usage: msg.payload.max ? (guard.current / msg.payload.max) * 100 : 0,
                  };
               }
               DawnContextGauge.updateDisplay(ctxPayload, DawnMetrics.updatePanel);
               // Track latest context_max so fallback values are model-accurate
               if (ctxPayload.max) {
                  DawnHistory.setKnownContextMax(ctxPayload.max);
               }
               // The server stores each turn's numbers on its conversation itself.
               break;
            }
            case 'context_compacted':
               // A turn can run on a conversation other than the one on screen.
               if (isForeignConvFrame(msg.payload)) break;
               DawnHistory.handleContextCompacted(msg.payload);
               break;
            case 'silent_observation':
               // Silent-observe events (atlas/dawn/memory/DYNAMIC_CONTEXT_INJECTION.md,
               // "Phase 0 — Silent-Acknowledge Primitive").  The DawnSilentObserve
               // module owns the badge/peek/warning chip surface.
               if (window.DawnSilentObserve) {
                  window.DawnSilentObserve.handleEvent(msg.payload);
               }
               break;
            case 'context_injection':
               // Phase 1g-ii.  Per-turn context-injection rendering.  Note the
               // wire format is FLAT at the root (user_id / conversation_id /
               // turn_id / items / filter_rejections all top-level) — NOT
               // wrapped under msg.payload like silent_observation.  See
               // src/webui/webui_server.c::webui_broadcast_context_injection.
               // A background turn's injection must not update the active view's
               // "Context for this turn" panel — conversation_id is at the root, so
               // gate on msg itself (not msg.payload).
               if (isForeignConvFrame(msg)) break;
               if (window.DawnContextInjection) {
                  window.DawnContextInjection.handleEvent(msg);
               }
               break;
            case 'get_metrics_response':
               DawnMetricsPanel.handleResponse(msg.payload);
               break;
            case 'stream_start':
               if (window.DawnTurnWait) DawnTurnWait.handleReplyStart(msg.payload);
               DawnStreaming.handleStart(msg.payload);
               break;
            case 'turn_waiting':
               if (window.DawnTurnWait) DawnTurnWait.handleWaiting(msg.payload);
               break;
            case 'turn_unsent':
               if (window.DawnTurnWait) DawnTurnWait.handleUnsent(msg.payload);
               break;
            case 'stop_other_reply_response':
               if (window.DawnTurnWait) DawnTurnWait.handleStopResponse(msg.payload);
               break;
            case 'stream_delta':
               DawnStreaming.handleDelta(msg.payload);
               break;
            case 'stream_end':
               DawnStreaming.handleEnd(msg.payload);
               // A turn in view that completed (a retry after a failed attempt
               // included) leaves no failure to keep up.  Another conversation's
               // turn (another client's, a job's) doesn't clear this one's.
               if (msg.payload && msg.payload.reason === 'complete' && turnErrorToast) {
                  const conv = msg.payload.conversation_id;
                  const active = DawnHistory.getActiveConversationId();
                  if (!conv || Number(conv) === Number(active)) {
                     turnErrorToast.dismiss();
                     turnErrorToast = null;
                  }
               }
               // LLM response complete — next context message will have fresh data
               DawnHistory.clearContextGuard();
               break;
            case 'stream_resume':
               // Server replay of an in-flight turn when switching to its conversation
               DawnStreaming.handleResume(msg.payload);
               break;
            // --- Phase-2 observe stream (durable steps + persisted answers) -----
            // The browser does NOT need these to render a turn: it has its own
            // live path (stream_start/delta/end) and loads history over
            // load_conversation. They exist for consumers that have neither — the
            // Phase-5 TUI tails them, and CP4's jobs panel will render them as
            // .agent-event rows. Claimed here rather than left to fall through,
            // because a long-running job emits dozens per turn and an unhandled
            // frame logs a line each time, burying everything else in the console.
            case 'conversation_event':
               if (typeof DawnAgentEvents !== 'undefined') {
                  DawnAgentEvents.handleConversationEvent(msg.payload);
               }
               break;
            case 'conversation_events':
               // Durable replay batch, sent in response to attach_conversation.
               if (typeof DawnAgentEvents !== 'undefined') {
                  DawnAgentEvents.handleConversationEvents(msg.payload);
               }
               break;
            case 'message_appended':
               // The sender's own copy of its question also ends its held bubble.
               if (window.DawnTurnWait && msg.payload && msg.payload.client_ref) {
                  DawnTurnWait.handleUserEcho(msg.payload);
               }
               // Phase-0 cross-viewer fan-out (server-authoritative persistence §6a):
               // a reply persisted for THIS conversation. The origin (which streamed
               // it) adopts the message_id onto its bubble; a second viewer of the
               // same conversation renders it inline; a non-active viewer marks unread.
               if (typeof DawnStreaming !== 'undefined' && DawnStreaming.handleMessageAppended) {
                  DawnStreaming.handleMessageAppended(msg.payload);
               }
               break;
            case 'turn_failed':
               // A question whose turn ended with no reply: marked under it.
               DawnTranscriptFailed.handleTurnFailed(msg.payload);
               break;
            case 'tool_step':
               // Ephemeral LIVE tool_call/tool_result (living tool pills). We advertise
               // tool_step_origin, so the server fans this for our OWN turn AND bystander turns;
               // either way it renders as a pill in the active conversation's transcript. No
               // double-render on our own turn — the redundant role:'tool' frame is not rendered.
               // Not persisted — reload rebuilds tool activity from the messages table.
               if (typeof DawnStreaming !== 'undefined' && DawnStreaming.handleToolStep) {
                  DawnStreaming.handleToolStep(msg.payload);
               }
               break;
            case 'thinking_start':
               DawnStreaming.handleThinkingStart(msg.payload);
               break;
            case 'thinking_delta':
               DawnStreaming.handleThinkingDelta(msg.payload);
               break;
            case 'thinking_end':
               DawnStreaming.handleThinkingEnd(msg.payload);
               break;
            case 'reasoning_summary':
               DawnStreaming.handleReasoningSummary(msg.payload);
               break;
            case 'visual_progress_start':
               if (isForeignConvFrame(msg.payload)) break; // background turn's visual — skip
               if (typeof DawnVisualRender !== 'undefined' && DawnVisualRender.showProgress) {
                  DawnVisualRender.showProgress(msg.payload);
               }
               break;
            case 'metrics_update':
               // A background turn's tok/s / TTFT must not update the footer of the
               // view you're on. payload carries conversation_id; untagged (conv 0)
               // idle/global metrics still apply.
               if (isForeignConvFrame(msg.payload)) break;
               DawnMetrics.handleUpdate(msg.payload);
               break;
            // User management responses
            case 'list_users_response':
               DawnUsers.handleListResponse(msg.payload);
               // Also handle for reassign modal in history panel
               DawnHistory.handleUsersListForReassign(msg.payload);
               // Also handle for settings config (default voice user dropdown)
               DawnSettings.handleUsersListResponse(msg.payload);
               break;
            case 'create_user_response':
               DawnUsers.handleCreateResponse(msg.payload);
               break;
            case 'delete_user_response':
               DawnUsers.handleDeleteResponse(msg.payload);
               break;
            case 'change_password_response':
               DawnUsers.handleChangePasswordResponse(msg.payload);
               break;
            case 'unlock_user_response':
               DawnUsers.handleUnlockResponse(msg.payload);
               break;
            // Satellite management responses
            case 'list_satellites_response':
               if (typeof DawnSatellites !== 'undefined')
                  DawnSatellites.handleListResponse(msg.payload);
               break;
            case 'update_satellite_response':
               if (typeof DawnSatellites !== 'undefined')
                  DawnSatellites.handleUpdateResponse(msg.payload);
               break;
            case 'delete_satellite_response':
               if (typeof DawnSatellites !== 'undefined')
                  DawnSatellites.handleDeleteResponse(msg.payload);
               break;
            case 'satellite_registration_key_response':
               if (typeof DawnSatellites !== 'undefined')
                  DawnSatellites.handleRegistrationKeyResponse(msg.payload);
               break;
            case 'ota_list_response':
               if (typeof DawnSatellites !== 'undefined')
                  DawnSatellites.handleOtaListResponse(msg.payload);
               break;
            case 'ota_push_response':
               if (typeof DawnSatellites !== 'undefined')
                  DawnSatellites.handleOtaPushResponse(msg.payload);
               break;
            case 'ota_push_all_response':
               if (typeof DawnSatellites !== 'undefined')
                  DawnSatellites.handleOtaPushAllResponse(msg.payload);
               break;
            case 'ota_rollout_status_response':
               if (typeof DawnSatellites !== 'undefined')
                  DawnSatellites.handleOtaRolloutStatusResponse(msg.payload);
               break;
            case 'ota_rollout_abort_response':
               if (typeof DawnSatellites !== 'undefined')
                  DawnSatellites.handleOtaRolloutAbortResponse(msg.payload);
               break;
            // Messaging channel management responses (user-scoped)
            case 'list_channels_response':
               if (typeof DawnMessaging !== 'undefined')
                  DawnMessaging.handleListResponse(msg.payload);
               break;
            case 'create_link_code_response':
               if (typeof DawnMessaging !== 'undefined')
                  DawnMessaging.handleCreateCodeResponse(msg.payload);
               break;
            case 'unlink_channel_response':
            case 'rename_channel_response':
            case 'reenable_channel_response':
               if (typeof DawnMessaging !== 'undefined')
                  DawnMessaging.handleMutationResponse(msg.payload);
               break;
            case 'set_channel_llm_response':
               if (typeof DawnMessaging !== 'undefined')
                  DawnMessaging.handleSetChannelLlmResponse(msg.payload);
               break;
            case 'verify_channel_response':
               if (typeof DawnMessaging !== 'undefined')
                  DawnMessaging.handleVerifyResponse(msg.payload);
               break;
            case 'messaging_channels_changed':
               if (typeof DawnMessaging !== 'undefined')
                  DawnMessaging.handleChannelsChanged(msg.payload);
               break;
            case 'resend_channel_code_response':
               if (typeof DawnMessaging !== 'undefined')
                  DawnMessaging.handleResendResponse(msg.payload);
               break;
            case 'timezone_changed':
               DawnTime.setZone(msg.payload && msg.payload.timezone);
               break;
            case 'get_my_settings_response':
               DawnMySettings.handleGetResponse(msg.payload);
               break;
            case 'set_my_settings_response':
               DawnMySettings.handleSetResponse(msg.payload);
               break;
            case 'list_my_sessions_response':
               DawnMySessions.handleListResponse(msg.payload);
               break;
            case 'revoke_session_response':
               DawnMySessions.handleRevokeResponse(msg.payload);
               break;
            case 'list_conversations_response':
               DawnHistory.handleListResponse(msg.payload);
               break;
            case 'new_conversation_response':
               DawnHistory.handleNewResponse(msg.payload);
               break;
            case 'clear_session_response':
               // No handler needed - just log success/failure
               if (!msg.payload.success) {
                  console.error('Failed to clear session:', msg.payload.error);
               }
               break;
            case 'load_conversation_response':
               DawnHistory.handleLoadResponse(msg.payload);
               break;
            case 'delete_conversation_response':
               DawnHistory.handleDeleteResponse(msg.payload);
               break;
            case 'rename_conversation_response':
               DawnHistory.handleRenameResponse(msg.payload);
               break;
            case 'search_conversations_response':
               DawnHistory.handleSearchResponse(msg.payload);
               break;
            case 'save_message_response':
               DawnHistory.handleSaveResponse(msg.payload);
               break;
            case 'continue_conversation_response':
               DawnHistory.handleContinueResponse(msg.payload);
               break;
            case 'set_private_response':
               DawnSettings.handleSetPrivateResponse(msg.payload);
               break;
            case 'forget_conversation_memories_response':
               DawnSettings.handleForgetConversationMemoriesResponse(msg.payload);
               break;
            case 'conversation_learned':
               DawnSettings.handleConversationLearned(msg.payload);
               break;
            case 'set_pinned_response':
               DawnHistory.handleSetPinnedResponse(msg.payload);
               break;
            case 'export_conversation_response':
               DawnHistory.handleExportResponse(msg.payload);
               break;
            case 'reassign_conversation_response':
               DawnHistory.handleReassignResponse(msg.payload);
               break;
            // Memory management responses
            case 'get_memory_stats_response':
               DawnMemory.handleStatsResponse(msg.payload);
               break;
            case 'list_memory_facts_response':
               DawnMemory.handleFactsResponse(msg.payload);
               break;
            case 'list_memory_preferences_response':
               DawnMemory.handlePreferencesResponse(msg.payload);
               break;
            case 'list_memory_summaries_response':
               DawnMemory.handleSummariesResponse(msg.payload);
               break;
            case 'list_memory_entities_response':
               DawnMemory.handleEntitiesResponse(msg.payload);
               break;
            case 'search_memory_response':
               DawnMemory.handleSearchResponse(msg.payload);
               break;
            case 'delete_memory_fact_response':
               DawnMemory.handleDeleteFactResponse(msg.payload);
               if (window.DawnMemoryBatches) DawnMemoryBatches.handleFactDeleted(msg.payload);
               break;
            case 'delete_memory_preference_response':
               DawnMemory.handleDeletePreferenceResponse(msg.payload);
               break;
            case 'delete_memory_summary_response':
               DawnMemory.handleDeleteSummaryResponse(msg.payload);
               break;
            case 'delete_memory_entity_response':
               DawnMemory.handleDeleteEntityResponse(msg.payload);
               break;
            case 'merge_memory_entities_response':
               DawnMemory.handleMergeEntityResponse(msg.payload);
               break;
            // Phase 1 entity-merge: alias + proposal responses
            case 'entity_aliases_response':
               DawnMemory.handleEntityAliasesResponse(msg.payload);
               break;
            case 'entity_merge_proposal_list_response':
               DawnMemory.handleEntityMergeProposalListResponse(msg.payload);
               break;
            case 'entity_link_response':
               DawnMemory.handleEntityLinkResponse(msg.payload);
               break;
            case 'entity_unlink_response':
               DawnMemory.handleEntityUnlinkResponse(msg.payload);
               break;
            case 'entity_proposal_resolve_response':
               DawnMemory.handleEntityProposalResolveResponse(msg.payload);
               break;
            case 'memory_proposals_changed':
               /* Server-pushed pending-proposal count.  Phase 2: lights up
                * the memory-icon dot when count > 0, clears when zero. */
               if (window.DawnMemoryAliases) {
                  DawnMemoryAliases.setProposalPendingCount(
                     msg.payload && typeof msg.payload.count === 'number' ? msg.payload.count : 0
                  );
               }
               break;
            case 'delete_all_memories_response':
               DawnMemory.handleDeleteAllResponse(msg.payload);
               break;
            case 'import_memories_response':
               DawnMemory.handleImportResponse(msg.payload);
               break;
            case 'memory_import':
               if (window.DawnMemoryImport) DawnMemoryImport.handleImportFrame(msg.payload);
               break;
            case 'get_memory_fact_source_response':
               DawnMemory.handleFactSourceResponse(msg.payload);
               break;
            case 'list_memory_superseded_response':
               if (window.DawnMemoryMerged) DawnMemoryMerged.handleListResponse(msg.payload);
               break;
            case 'restore_memory_fact_response':
               if (window.DawnMemoryMerged) DawnMemoryMerged.handleRestoreResponse(msg.payload);
               break;
            // What memory learned per batch (memory_batches.js, memory-marker.js)
            case 'list_memory_batches_response':
               if (window.DawnMemoryBatches) DawnMemoryBatches.handleListResponse(msg.payload);
               break;
            case 'undo_memory_batch_response':
               if (window.DawnMemoryBatches) DawnMemoryBatches.handleUndoResponse(msg.payload);
               break;
            case 'keep_memory_op_response':
               if (window.DawnMemoryBatches) DawnMemoryBatches.handleKeepResponse(msg.payload);
               break;
            case 'memory_batch':
               if (window.DawnMemoryBatches) DawnMemoryBatches.handleBatch(msg.payload);
               break;
            // Contacts management responses
            case 'contacts_list_response':
               if (typeof DawnContacts !== 'undefined')
                  DawnContacts.handleListResponse(msg.payload);
               break;
            case 'contacts_search_response':
               if (typeof DawnContacts !== 'undefined')
                  DawnContacts.handleSearchResponse(msg.payload);
               break;
            case 'contacts_add_response':
               if (typeof DawnContacts !== 'undefined') DawnContacts.handleAddResponse(msg.payload);
               break;
            case 'contacts_update_response':
               if (typeof DawnContacts !== 'undefined')
                  DawnContacts.handleUpdateResponse(msg.payload);
               break;
            case 'contacts_delete_response':
               if (typeof DawnContacts !== 'undefined')
                  DawnContacts.handleDeleteResponse(msg.payload);
               break;
            case 'contacts_search_entities_response':
               if (typeof DawnContacts !== 'undefined')
                  DawnContacts.handleSearchEntitiesResponse(msg.payload);
               break;
            case 'entity_set_photo_response':
               if (typeof DawnContacts !== 'undefined')
                  DawnContacts.handleSetPhotoResponse(msg.payload);
               break;
            case 'entity_ensure_response':
               if (typeof DawnContacts !== 'undefined')
                  DawnContacts.handleEnsureEntityResponse(msg.payload);
               break;
            // Document library (RAG) responses
            case 'doc_library_list_response':
               if (typeof DawnDocLibrary !== 'undefined')
                  DawnDocLibrary.handleListResponse(msg.payload);
               break;
            case 'doc_library_delete_response':
               if (typeof DawnDocLibrary !== 'undefined')
                  DawnDocLibrary.handleDeleteResponse(msg.payload);
               break;
            case 'doc_library_index_response':
               if (typeof DawnDocLibrary !== 'undefined')
                  DawnDocLibrary.handleIndexResponse(msg.payload);
               break;
            case 'doc_library_toggle_global_response':
               if (typeof DawnDocLibrary !== 'undefined')
                  DawnDocLibrary.handleToggleGlobalResponse(msg.payload);
               break;
            case 'set_document_own_response':
               if (typeof DawnDocLibrary !== 'undefined')
                  DawnDocLibrary.handleSetOwnResponse(msg.payload);
               break;
            case 'doc_library_note_save_response':
               if (typeof DawnDocLibrary !== 'undefined')
                  DawnDocLibrary.handleNoteSaveResponse(msg.payload);
               break;
            case 'doc_library_note_update_response':
               if (typeof DawnDocLibrary !== 'undefined')
                  DawnDocLibrary.handleNoteUpdateResponse(msg.payload);
               break;
            case 'doc_library_version_list_response':
               if (typeof DawnDocLibrary !== 'undefined')
                  DawnDocLibrary.handleVersionListResponse(msg.payload);
               break;
            case 'doc_library_version_restore_response':
               if (typeof DawnDocLibrary !== 'undefined')
                  DawnDocLibrary.handleVersionRestoreResponse(msg.payload);
               break;
            case 'doc_library_deleted_list_response':
               if (typeof DawnDocLibrary !== 'undefined')
                  DawnDocLibrary.handleDeletedListResponse(msg.payload);
               break;
            // Code projects (coding harness)
            case 'code_projects_list_response':
               if (typeof DawnCodeProjects !== 'undefined')
                  DawnCodeProjects.handleListResponse(msg.payload);
               break;
            case 'code_projects_import_response':
               if (typeof DawnCodeProjects !== 'undefined')
                  DawnCodeProjects.handleImportResponse(msg.payload);
               break;
            case 'code_projects_link_response':
               if (typeof DawnCodeProjects !== 'undefined')
                  DawnCodeProjects.handleLinkResponse(msg.payload);
               break;
            case 'code_projects_action_response':
               if (typeof DawnCodeProjects !== 'undefined')
                  DawnCodeProjects.handleActionResponse(msg.payload);
               break;
            case 'code_project_status_changed':
               if (typeof DawnCodeProjects !== 'undefined')
                  DawnCodeProjects.handleStatusChanged(msg.payload);
               break;
            case 'code_project_import_failed':
               if (typeof DawnCodeProjects !== 'undefined')
                  DawnCodeProjects.handleImportFailed(msg.payload);
               break;
            // Calendar account management
            case 'calendar_list_accounts_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleListAccountsResponse(msg.payload);
               break;
            case 'calendar_add_account_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleAddAccountResponse(msg.payload);
               break;
            case 'calendar_edit_account_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleEditAccountResponse(msg.payload);
               break;
            case 'calendar_remove_account_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleRemoveAccountResponse(msg.payload);
               break;
            case 'calendar_test_account_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleTestAccountResponse(msg.payload);
               break;
            case 'calendar_sync_account_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleSyncAccountResponse(msg.payload);
               break;
            case 'calendar_sync_done':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleSyncDone(msg.payload);
               break;
            case 'calendar_list_calendars_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleListCalendarsResponse(msg.payload);
               break;
            case 'calendar_toggle_calendar_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleToggleCalendarResponse(msg.payload);
               break;
            case 'calendar_toggle_read_only_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleToggleReadOnlyResponse(msg.payload);
               break;
            case 'calendar_set_enabled_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleSetEnabledResponse(msg.payload);
               break;
            // OAuth
            case 'oauth_get_auth_url_response':
               if (typeof DawnOAuth !== 'undefined') DawnOAuth.handleAuthUrlResponse(msg.payload);
               break;
            case 'oauth_exchange_code_response':
               if (typeof DawnOAuth !== 'undefined')
                  DawnOAuth.handleExchangeCodeResponse(msg.payload);
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleOAuthExchangeResponse(msg.payload);
               if (typeof DawnEmailAccounts !== 'undefined')
                  DawnEmailAccounts.handleOAuthExchangeResponse(msg.payload);
               break;
            case 'oauth_disconnect_response':
               if (typeof DawnCalendarAccounts !== 'undefined')
                  DawnCalendarAccounts.handleOAuthDisconnectResponse(msg.payload);
               if (
                  typeof DawnEmailAccounts !== 'undefined' &&
                  DawnEmailAccounts.handleOAuthDisconnectResponse
               )
                  DawnEmailAccounts.handleOAuthDisconnectResponse(msg.payload);
               break;
            case 'oauth_check_scopes_response':
               if (typeof DawnOAuth !== 'undefined')
                  DawnOAuth.handleCheckScopesResponse(msg.payload);
               break;
            // Email account management
            case 'email_list_accounts_response':
               if (typeof DawnEmailAccounts !== 'undefined')
                  DawnEmailAccounts.handleListAccountsResponse(msg.payload);
               break;
            case 'email_add_account_response':
               if (typeof DawnEmailAccounts !== 'undefined')
                  DawnEmailAccounts.handleAddAccountResponse(msg.payload);
               break;
            case 'email_update_account_response':
               if (typeof DawnEmailAccounts !== 'undefined')
                  DawnEmailAccounts.handleUpdateAccountResponse(msg.payload);
               break;
            case 'email_remove_account_response':
               if (typeof DawnEmailAccounts !== 'undefined')
                  DawnEmailAccounts.handleRemoveAccountResponse(msg.payload);
               break;
            case 'email_test_connection_response':
               if (typeof DawnEmailAccounts !== 'undefined')
                  DawnEmailAccounts.handleTestConnectionResponse(msg.payload);
               break;
            case 'email_set_read_only_response':
               if (typeof DawnEmailAccounts !== 'undefined')
                  DawnEmailAccounts.handleSetReadOnlyResponse(msg.payload);
               break;
            case 'email_set_enabled_response':
               if (typeof DawnEmailAccounts !== 'undefined')
                  DawnEmailAccounts.handleSetEnabledResponse(msg.payload);
               break;
            // Watches (SAGE proactive attention) management
            case 'watch_list_response':
               if (typeof DawnWatches !== 'undefined') DawnWatches.handleListResponse(msg.payload);
               break;
            case 'watch_add_response':
               if (typeof DawnWatches !== 'undefined') DawnWatches.handleAddResponse(msg.payload);
               break;
            case 'watch_update_response':
               if (typeof DawnWatches !== 'undefined')
                  DawnWatches.handleUpdateResponse(msg.payload);
               break;
            case 'watch_set_enabled_response':
               if (typeof DawnWatches !== 'undefined')
                  DawnWatches.handleSetEnabledResponse(msg.payload);
               break;
            case 'watch_remove_response':
               if (typeof DawnWatches !== 'undefined')
                  DawnWatches.handleRemoveResponse(msg.payload);
               break;
            case 'conversation_reset':
               // Tool triggered conversation reset - sync frontend
               console.log('Conversation reset by tool');
               // Start new chat (saves current conversation and clears transcript)
               DawnHistory.startNewChat();
               DawnToast.show('Conversation reset', 'info');
               break;
            // Music streaming messages
            case 'music_state':
            case 'music_position':
            case 'music_error':
            case 'music_search_response':
            case 'music_library_response':
            case 'music_queue_response':
               if (typeof DawnMusicPlayback !== 'undefined') {
                  DawnMusicPlayback.handleJsonMessage(msg);
               }
               break;
            case 'scheduler_notification':
               if (typeof DawnScheduler !== 'undefined') {
                  DawnScheduler.handleNotification(msg.payload);
               }
               break;
            case 'attention_alert': {
               // SAGE proactive-attention banner. Its own channel (not the
               // scheduler's) so it shows an ATTENTION badge and never chimes.
               const ap = msg.payload || {};
               if (typeof DawnToast !== 'undefined' && ap.summary) {
                  // 'alert' is accompanied by server-side voice (urgent → assertive,
                  // longer dwell); 'ambient' is a silent, non-interrupting banner
                  // (polite live-region — the a11y equivalent of not chiming).
                  const isAlert = ap.level !== 'ambient';
                  DawnToast.show(ap.summary, 'attention', isAlert ? 10000 : 6000, {
                     badge: 'ATTENTION',
                     assertive: isAlert,
                  });
               }
               break;
            }
            case 'job_notification': {
               // Background-job completion: a silent in-browser toast (no voice).
               const jp = msg.payload || {};
               if (!jp.text) break;
               // Leave a PERSISTENT trace first.  An 8s toast used to be the only
               // surface a completion ever got: the conversation pill is removed
               // when the job goes terminal, and the sidebar unread dot is set
               // only from conversation_messages_appended — i.e. only on the
               // reinvoke path.  A job completing through the plain notify path
               // appended no messages, so a missed toast meant the completion
               // vanished without trace. That is what "no one received the
               // results" looked like from the outside.
               if (jp.conv_id && typeof DawnHistory !== 'undefined') {
                  DawnHistory.setConversationUnread(jp.conv_id, true);
               }
               if (typeof DawnToast !== 'undefined') {
                  // Manual dismiss (0), not 8s: this is a rare, long-awaited
                  // event, and it is the only push the notify path produces.
                  DawnToast.show(jp.text, 'info', 0, { badge: 'JOB' });
               }
               break;
            }
            case 'job_update':
               // One job's lifecycle transition → upsert into the active set.
               if (typeof DawnJobsActivity !== 'undefined' && msg.payload) {
                  DawnJobsActivity.upsertJob(msg.payload.job);
               }
               // The changes viewer asks for the job's facts again on its status change.
               if (typeof DawnCodingViewer !== 'undefined' && msg.payload) {
                  DawnCodingViewer.onJobUpdate(msg.payload.job);
               }
               break;
            case 'jobs_snapshot':
               // Connect/reconnect rehydration of the complete active set.
               if (typeof DawnJobsActivity !== 'undefined' && msg.payload) {
                  if (msg.payload.success === false) {
                     DawnJobsActivity.snapshotFailed(msg.payload.error);
                  } else {
                     DawnJobsActivity.applySnapshot(msg.payload.jobs, msg.payload.truncated);
                  }
               }
               break;
            case 'jobs_invalidate':
               // A structural change (e.g. a cascade-deleted job) that the
               // job_update deltas don't cover — re-sync both the pill store and
               // the panel from the authoritative snapshot/history.
               if (typeof DawnJobsActivity !== 'undefined') {
                  DawnJobsActivity.refresh();
               }
               if (typeof DawnJobs !== 'undefined' && DawnJobs.refresh) {
                  DawnJobs.refresh();
               }
               break;
            case 'list_jobs_response':
               // A page of terminal jobs — the jobs panel's history feed (CP4).
               if (typeof DawnJobs !== 'undefined' && DawnJobs.handleHistoryPage) {
                  DawnJobs.handleHistoryPage(msg.payload);
               }
               break;
            case 'coding_pending_response':
               // What the user's coding jobs wait on (the card's requests).
               if (typeof DawnCodingEvents !== 'undefined') {
                  DawnCodingEvents.handlePending(msg.payload);
               }
               break;
            case 'coding_view_response':
               // A coding job's work for the changes viewer (to this tab only).
               if (typeof DawnCodingViewer !== 'undefined') {
                  DawnCodingViewer.handleResponse(msg.payload);
               }
               break;
            case 'coding_publish_preview_response':
            case 'coding_publish_response':
            case 'coding_close_response':
               // Publish and close from the changes viewer (to this tab only).
               if (typeof DawnCodingViewer !== 'undefined') {
                  DawnCodingViewer.handleActionResponse(msg.type, msg.payload);
               }
               break;
            case 'coding_grants_response':
               // The coding agent's standing approvals (the jobs panel's list).
               if (typeof DawnCodingGrants !== 'undefined') {
                  DawnCodingGrants.handleResponse(msg.payload);
               }
               break;
            case 'coding_reply_response':
               // The result of a click on a coding job's card.
               if (typeof DawnCodingEvents !== 'undefined') {
                  DawnCodingEvents.handleReplyResponse(msg.payload);
               }
               break;
            case 'job_action_response':
               // Result of a cancel/resume. Always sent, including on refusal,
               // so a panel can tell "refused" from "still working".
               if (typeof DawnJobs !== 'undefined' && DawnJobs.handleActionResult) {
                  DawnJobs.handleActionResult(msg.payload);
               } else if (msg.payload && !msg.payload.ok) {
                  console.warn('job_action refused:', msg.payload.message);
               }
               break;
            case 'phone_call_notification':
               if (typeof DawnPhone !== 'undefined') {
                  DawnPhone.handleNotification(msg.payload);
               }
               break;
            case 'scheduler_events_response':
               if (window.DawnSchedulerQueue) {
                  DawnSchedulerQueue.handleListResponse(msg.payload);
               }
               break;
            case 'scheduler_events_changed':
               if (window.DawnSchedulerQueue) {
                  DawnSchedulerQueue.refresh();
               }
               break;
            case 'calendar_list_my_calendars_response':
               if (typeof DawnCalendar !== 'undefined') {
                  DawnCalendar.handleCalendarsResponse(msg.payload);
               }
               break;
            case 'calendar_upcoming_events_response':
               if (typeof DawnCalendar !== 'undefined') {
                  DawnCalendar.handleEventsResponse(msg.payload);
               }
               break;
            case 'calendar_events_changed':
               if (typeof DawnCalendar !== 'undefined') {
                  DawnCalendar.onEventsChanged();
               }
               break;
            case 'config_changed':
               /* Another admin session saved config; re-pull so config-derived
                * panels (model lists, etc.) refresh instead of showing a stale
                * view.  Only admins receive this frame, but gate defensively.
                * requestConfig() no-ops if the socket is down. */
               if (DawnState.authState.isAdmin && typeof DawnSettingsConfig !== 'undefined') {
                  DawnSettingsConfig.requestConfig();
               }
               break;
            case 'cache_alert':
               /* A DAWN bug a person should report (reasoning dropped): stays until
                * dismissed.  Sent to admins only. */
               if (msg.payload && msg.payload.message) {
                  DawnToast.show(msg.payload.message, 'error', 0);
               }
               break;
            case 'memory_extraction_notice':
               if (msg.payload) {
                  showMemoryExtractionNotice(msg.payload.level, msg.payload.message);
               }
               break;
            case 'plan_progress':
               if (typeof DawnPlanOrchestrator !== 'undefined') {
                  DawnPlanOrchestrator.handlePlanProgress(msg.payload);
               }
               break;
            case 'conversation_renamed':
               DawnHistory.handleConversationRenamed(msg.payload);
               if (window.DawnMemoryBatches) {
                  DawnMemoryBatches.handleConversationRenamed(msg.payload);
               }
               break;
            case 'conversation_messages_appended':
               DawnHistory.handleConversationMessagesAppended(msg.payload);
               break;
            case 'conversation_list_changed':
               // A conversation was created/bumped from another interface (second
               // tab, messaging, voice, a background job). Surface it behind the
               // sidebar's consent pill instead of silently re-ordering the list.
               DawnHistory.handleConversationListChanged(msg.payload);
               break;
            case 'lock_conversation_llm_response':
               // Background ack for per-conversation LLM settings lock. Silent on
               // success; surface only genuine failures (success === false).
               if (msg.payload && msg.payload.success === false) {
                  console.warn(
                     'Failed to lock conversation LLM settings:',
                     msg.payload.error || 'unknown error'
                  );
               }
               break;
            case 'always_on_state':
            case 'wake_detected':
            case 'recording_end':
            case 'always_on_error':
               if (typeof DawnAlwaysOn !== 'undefined') {
                  DawnAlwaysOn.handleMessage(msg);
               }
               break;
            default:
               console.log('Unknown message type:', msg.type);
         }
      } catch (e) {
         console.error('Failed to parse message:', e, data);
      }
   }

   function handleBinaryMessage(data) {
      try {
         if (data.byteLength < 1) {
            console.warn('Empty binary message');
            return;
         }

         const bytes = new Uint8Array(data);
         const msgType = bytes[0];
         console.log('Binary message: type=0x' + msgType.toString(16) + ', len=' + bytes.length);

         switch (msgType) {
            case DawnConfig.WS_BIN_AUDIO_OUT:
               // TTS audio chunk - accumulate until segment end
               // Skip if TTS was disabled (race: server may still be sending)
               if (!DawnTts.isEnabled()) {
                  break;
               }
               if (bytes.length > 1) {
                  const payload = bytes.slice(1);
                  // Lock codec on first chunk of segment — prevents race where
                  // Opus loads mid-segment and we decode raw PCM as Opus
                  if (segmentIsOpus === null) {
                     segmentIsOpus = !!(opusReady && opusWorker);
                  }
                  // Store raw data (Opus or PCM) until segment end
                  // Bound array to prevent memory exhaustion on protocol errors
                  const MAX_PENDING_CHUNKS = 100;
                  if (pendingOpusData.length >= MAX_PENDING_CHUNKS) {
                     console.warn('Audio buffer overflow, dropping oldest chunk');
                     pendingOpusData.shift();
                  }
                  pendingOpusData.push(payload);
               }
               break;

            case DawnConfig.WS_BIN_AUDIO_SEGMENT_END:
               // End of TTS audio segment - decode and play accumulated data
               // Skip if TTS was disabled (also clear any pending data)
               if (!DawnTts.isEnabled()) {
                  pendingOpusData = [];
                  break;
               }
               if (pendingOpusData.length > 0) {
                  // Concatenate all pending data
                  const totalLen = pendingOpusData.reduce((sum, chunk) => sum + chunk.length, 0);
                  const combined = new Uint8Array(totalLen);
                  let offset = 0;
                  for (const chunk of pendingOpusData) {
                     combined.set(chunk, offset);
                     offset += chunk.length;
                  }
                  pendingOpusData = [];

                  // Server includes codec flag in segment end payload:
                  // payload[0] = 1 for Opus, 0 for PCM (or absent for legacy)
                  const payload = bytes.slice(1);
                  const serverSaysOpus = payload.length > 0 ? payload[0] === 1 : segmentIsOpus;

                  if (serverSaysOpus && opusReady && opusWorker) {
                     // Decode complete Opus stream via worker
                     pendingDecodePlayback = true;
                     opusWorker.postMessage({ type: 'decode', data: combined }, [combined.buffer]);
                  } else {
                     // Raw PCM: 16-bit signed, 48kHz, mono
                     DawnAudioPlayback.queueAudio(combined);
                     DawnAudioPlayback.play();
                  }
                  segmentIsOpus = null;
               }
               break;

            // Music audio is delivered only over the dedicated "dawn-music" socket
            // (port 3001); it is never carried on the main WS, so there is no music
            // case here. Any stray music-range byte (0x20-0x2F) falls through to the
            // default log below if ever seen.

            default:
               console.log('Unknown binary message type:', '0x' + msgType.toString(16));
         }
      } catch (e) {
         console.error('Error handling binary message:', e);
      }
   }

   /**
    * Show a transient notification banner for memory extraction events
    */
   function showMemoryExtractionNotice(level, message) {
      const existing = document.querySelector('.memory-notice');
      if (existing) existing.remove();
      const banner = document.createElement('div');
      banner.className = 'memory-notice memory-notice--' + (level || 'info');
      banner.textContent = message;
      document.body.appendChild(banner);
      setTimeout(() => {
         banner.classList.add('memory-notice--fade');
         setTimeout(() => banner.remove(), 500);
      }, 8000);
   }

   /**
    * Update action button visual state for PTT recording
    */
   function updateMicButton(recording) {
      DawnState.setIsRecording(recording);
      if (typeof DawnAlwaysOn !== 'undefined') {
         DawnAlwaysOn.resolveButtonState();
      }
   }

   /**
    * Send a text turn.  opts.fromVisual: the text is a rendered visual's prompt
    * (its bridge), not the person's: the frame says so, so the daemon lets no
    * confirm count in that turn, and the user's pending attachments and images
    * stay for their own next message.
    */
   function sendTextMessage(text, opts) {
      if (!DawnWS.isConnected()) {
         console.error('WebSocket not connected');
         return false;
      }
      const fromVisual = !!(opts && opts.fromVisual);

      // Attached documents go as their own field: the daemon defuses each body
      // (someone else's text) and builds the inlined form the transcript shows.
      const messageText = text;
      let attachments = null;
      let sentDocs = [];
      if (!fromVisual && typeof DawnDocuments !== 'undefined') {
         const docs = DawnDocuments.getAndClearDocuments();
         sentDocs = docs;
         if (docs.length > 0) {
            attachments = docs.map((d) => {
               const a = { filename: d.filename, size: d.size, content: d.content };
               // The stored original, so a reloaded chip can offer the real file.
               if (d.original_blob_id) a.blob_id = d.original_blob_id;
               return a;
            });
         }
      }

      // Fresh chat: create the conversation row FIRST (ordered before this text on
      // the wire) so the server tags this turn's frames with the real conversation
      // id, not 0 — otherwise a backgrounded turn can't be routed and its output
      // bleeds into whatever conversation is on screen.
      if (
         typeof DawnHistory !== 'undefined' &&
         DawnHistory.beginConversationBeforeSend &&
         !DawnHistory.getActiveConversationId()
      ) {
         DawnHistory.beginConversationBeforeSend(text);
      }

      const msg = {
         type: 'text',
         payload: { text: messageText },
      };
      if (fromVisual) {
         msg.payload.from_visual = true;
      }
      if (attachments) {
         msg.payload.attachments = attachments;
      }

      // Tell the server which conversation this message belongs to, so it tags
      // this turn's frames explicitly instead of inferring from the live view
      // (robust across reconnect/multi-tab). Null for a fresh chat — the
      // pre-create above establishes it by wire ordering instead.
      const activeConvId =
         typeof DawnHistory !== 'undefined' && DawnHistory.getActiveConversationId
            ? DawnHistory.getActiveConversationId()
            : null;
      if (activeConvId) {
         msg.payload.conversation_id = activeConvId;
      }

      // Attached images, by the ids /api/images gave them. The daemon reads the
      // stored files (no image bytes on the socket), builds the [IMAGE:<id>]
      // markers and persists the turn itself, then echoes server_saved=true so the
      // client skips its own save. An id the daemon can't use (gone, another
      // user's) fails the turn with an error frame; nothing is sent without it.
      const pendingImageIds = fromVisual ? [] : DawnVision.getPendingImageIds();
      // What a held turn gives back to the composer if it is stopped unsent.
      const clientRef = window.DawnTurnWait
         ? DawnTurnWait.noteSent({
              text: messageText,
              images: pendingImageIds.length > 0 ? DawnState.visionState.pendingImages.slice() : [],
              documents: attachments ? sentDocs : [],
              fromVisual: fromVisual,
           })
         : null;
      if (clientRef) {
         msg.payload.client_ref = clientRef;
      }
      if (pendingImageIds.length > 0) {
         msg.payload.image_ids = pendingImageIds;
         // Retained only for local display of the just-sent turn (no longer a save key).
         pendingThumbnailsForSave = pendingImageIds;
         DawnVision.clearImages(); // Clear after adding to message
      } else if (!fromVisual) {
         // A visual's prompt leaves the previews of the user's own send alone.
         pendingThumbnailsForSave = [];
      }

      DawnWS.send(msg);
      // Note: Server echoes user message back as transcript, so no local entry needed
      // State update also comes from server
      return true;
   }

   // =============================================================================
   // UI Updates
   // =============================================================================
   // =============================================================================
   // Login ended
   // =============================================================================
   let loginEnded = false;

   /**
    * This browser's login ended: forget the session, stop reconnecting, and go to
    * the login page. A logout this tab asked for (DawnWS.markSelfLogout) is
    * left to DawnUserBadge, which navigates once the server's reply (it clears
    * the cookie) is in; one from elsewhere (another tab's logout, a revoke, a
    * password change, expiry) says so briefly first.
    */
   function endLogin(reason) {
      if (loginEnded) return;
      loginEnded = true;
      const selfInitiated = DawnWS.isSelfLogout();
      DawnWS.markLoggedOut();
      DawnStore.remove(DawnStore.KEYS.SESSION_TOKEN);
      sessionStorage.removeItem('dawn_active_conversation');
      DawnWS.disconnect();
      if (selfInitiated) {
         return;
      }
      DawnToast.show(reason || 'Signed out', 'error');
      setTimeout(() => {
         window.location.href = '/login.html';
      }, 1500);
   }

   function updateConnectionStatus(status, reason) {
      // A new (re)connect: allow the next 'session' message to restore the active
      // conversation once (the duplicate-restore guard in the session handler).
      // 'stale' is a transient heartbeat-suspect state on a still-OPEN socket, not
      // a disconnect — it must NOT reset the reconnect/restore guard or drop live
      // generating dots.
      if (status !== 'connected' && status !== 'stale') {
         restoredConvIdThisConnection = null;
         importToldThisConnection = false;
         // Background turns are aborted server-side on disconnect — drop stale dots.
         if (typeof DawnHistory !== 'undefined' && DawnHistory.clearGenerating) {
            DawnHistory.clearGenerating();
         }
         // A calendar sync's completion can't arrive now: stop waiting on it.
         if (typeof DawnCalendarAccounts !== 'undefined') {
            DawnCalendarAccounts.clearPendingSyncs();
         }
         // A held turn's frames can't arrive now either.
         if (window.DawnTurnWait) DawnTurnWait.reset();
         // Nor a memory import's result.
         if (window.DawnMemoryImport) DawnMemoryImport.onDisconnect();
         // Nor a conversation a chip asked to open: forget it, so a later load
         // of that conversation isn't taken for it.
         if (window.DawnConversationChip) DawnConversationChip.reset();
      }
      DawnElements.connectionStatus.className = status;
      DawnElements.connectionStatus.title = ''; // Clear any previous tooltip
      if (status === 'connected') {
         DawnElements.connectionStatus.textContent = 'Connected';
         // Debug mode persists across refreshes; re-request the System Prompt block on
         // (re)connect so it reappears when debug is restored on.
         if (typeof DawnState !== 'undefined' && DawnState.getDebugMode()) {
            DawnWS.send({ type: 'get_system_prompt' });
         }
         if (typeof DawnSatellites !== 'undefined') {
            DawnSatellites.handleReconnect();
         }
         if (typeof DawnMessaging !== 'undefined') {
            DawnMessaging.handleReconnect();
         }
         if (typeof DawnAlwaysOn !== 'undefined') {
            DawnAlwaysOn.handleReconnect();
         }
         // NOTE: DawnPhone rehydration is requested from the 'session' handler,
         // not here — 'connected' fires before the reconnect handshake, so a
         // request sent now would be answered on the throwaway session that the
         // reconnect then destroys (the reply would be lost).
      } else if (status === 'connecting') {
         DawnElements.connectionStatus.textContent = 'Connecting...';
      } else if (status === 'stale') {
         // One heartbeat ping went unanswered — the link is suspect but the socket
         // is still OPEN and may still be delivering data, so DON'T say
         // "Reconnecting" (nothing is). Signal instability, keep the amber
         // 'connecting' style, and don't tear down phone/composer. A recovered
         // pong (or any inbound frame) re-emits 'connected'; a second miss forces
         // a real reconnect (→ 'disconnected').
         DawnElements.connectionStatus.className = 'connecting';
         DawnElements.connectionStatus.textContent = 'Unstable…';
         DawnElements.connectionStatus.title = reason || 'Connection unstable — checking…';
      } else if (status === 'logged_out') {
         DawnElements.connectionStatus.className = 'disconnected';
         DawnElements.connectionStatus.textContent = 'Signed out';
         endLogin(reason);
      } else {
         if (status === 'superseded') {
            // Another tab/device took over this session. Reuse the 'disconnected'
            // visual (not connected here), but tell the user how to reclaim — the
            // connection-status click handler forceReconnects (evicting the other).
            DawnElements.connectionStatus.className = 'disconnected';
            // Short label to fit the status pill (sized for "Connecting..."); the full
            // explanation lives in the tooltip.
            DawnElements.connectionStatus.textContent = 'Use DAWN here';
            DawnElements.connectionStatus.title =
               'This session is active in another tab or device. Click to make it active here.';
         } else {
            // Show disconnect reason if available (truncate for display)
            DawnElements.connectionStatus.textContent = reason
               ? 'Disconnected: ' + (reason.length > 30 ? reason.substring(0, 30) + '...' : reason)
               : 'Disconnected';
            // Reconnect is automatic + indefinite now; make both the auto-retry and
            // the click-to-retry-now affordance discoverable (cursor:pointer alone
            // isn't).
            DawnElements.connectionStatus.title =
               'Disconnected — retrying automatically. Click to retry now.';
         }
         // Tear down stale phone call UI — a persistent "On call" pill must not
         // outlive the connection that authenticates its state.
         if (typeof DawnPhone !== 'undefined') {
            DawnPhone.handleDisconnect();
         }
         // Reset the conversation-list in-flight latch: a drop mid-request would
         // otherwise wedge it true forever (the clearing response never arrives),
         // no-opping the refresh pill, infinite scroll, and reconnect re-sync.
         if (typeof DawnHistory !== 'undefined' && DawnHistory.handleDisconnect) {
            DawnHistory.handleDisconnect();
         }
         // Same for the Learned tab's and the markers' page requests.
         if (window.DawnMemoryBatches) {
            DawnMemoryBatches.handleDisconnect();
         }
         // Clear the composer working-indicator for the same reason: a socket drop
         // mid-tool-loop would otherwise leave a lit "Using Tools" reactor pinned to
         // the composer until a fresh state arrives on reconnect.
         updateComposerBusy('idle');
      }
   }

   function updateState(state, detail, tools) {
      const previousState = DawnState.getAppState();

      // If server sends "idle" but audio is still playing, defer the transition
      // This prevents the jarring "IDLE" status while TTS is still speaking
      if (state === 'idle' && DawnAudioPlayback.isPlaying()) {
         pendingIdleState = true;
         console.log('Server sent idle but audio still playing, deferring state change');
         // Keep showing "speaking" until audio finishes
         state = 'speaking';
         detail = null;
      } else if (state !== 'idle') {
         // Clear pending idle if we get a non-idle state
         pendingIdleState = false;
      }

      DawnState.setAppState(state);

      // Update status indicator
      DawnElements.statusDot.className = state;

      // Show state with optional detail (e.g., "THINKING · Fetching URL...")
      if (detail) {
         DawnElements.statusText.textContent = state.toUpperCase() + ' · ' + detail;
      } else {
         DawnElements.statusText.textContent = state.toUpperCase();
      }

      // Update tools tray (expanded visualizer)
      updateToolsTray(tools);

      // Sync mini status bar (when visualizer collapsed)
      if (DawnElements.miniStatusDot) {
         DawnElements.miniStatusDot.className = 'status-dot ' + state;
      }
      if (DawnElements.miniStatusText) {
         // For mini bar: show tool count or tool names depending on count
         const miniText = formatMiniStatusText(state, detail, tools);
         DawnElements.miniStatusText.innerHTML = miniText;
      }

      // Sync the bottom composer "working" indicator (always-visible arc reactor).
      updateComposerBusy(state, tools);

      // Update ring container - preserve fft-active class if present
      const hasFftActive = DawnElements.ringContainer.classList.contains('fft-active');
      DawnElements.ringContainer.classList.remove(previousState);
      DawnElements.ringContainer.classList.add(state);
      // Re-add fft-active if it was there (in case it got removed)
      if (hasFftActive) {
         DawnElements.ringContainer.classList.add('fft-active');
      }

      // Update unified action button state (cancel/send/mic/listen)
      if (typeof DawnAlwaysOn !== 'undefined') {
         DawnAlwaysOn.resolveButtonState();
      }

      // Emit state event for decoupled modules
      if (typeof DawnEvents !== 'undefined') {
         DawnEvents.emit('state', { state, previousState, detail, tools });
      }
   }

   /**
    * Show/hide the bottom composer "working" indicator (arc reactor) and set its
    * label. Mirrors the codebase busy set (thinking | processing | speaking); any
    * other state (idle/listening/recording/error) hides it. When tools are actively
    * executing the label becomes "Using Tools" (takes precedence over the generic
    * busy word). Shares updateState()'s single source of truth so it can't drift
    * from the top/mini status bars.
    * @param {string} state - Current app state string.
    * @param {Array} [tools] - Active tool descriptors ({name,...}); non-empty while
    *                          the tool loop is running.
    */
   function updateComposerBusy(state, tools) {
      const el = DawnElements.composerBusy;
      if (!el) return;

      const LABELS = { thinking: 'Thinking', processing: 'Working', speaking: 'Speaking' };
      let label = LABELS[state];
      // Tool execution is the more informative signal — surface it over "Working".
      if (label && tools && tools.length > 0) {
         label = 'Using Tools';
      }

      if (label) {
         const labelEl = DawnElements.composerBusyLabel;
         // Guard so aria-live doesn't re-announce on unrelated state churn.
         if (labelEl && labelEl.textContent !== label) {
            labelEl.textContent = label;
         }
         el.classList.add('is-visible');
         el.setAttribute('aria-hidden', 'false');
      } else {
         el.classList.remove('is-visible');
         el.setAttribute('aria-hidden', 'true');
      }
   }

   /**
    * Format mini status bar text with tools indicator
    */
   function formatMiniStatusText(state, detail, tools) {
      const stateUpper = state.toUpperCase();

      if (!tools || tools.length === 0) {
         // No tools - show detail if present
         return detail ? `${stateUpper} · ${DawnFormat.escapeHtml(detail)}` : stateUpper;
      }

      if (tools.length === 1) {
         // Single tool - show name (escaped to prevent XSS)
         return `${stateUpper} · ${DawnFormat.escapeHtml(tools[0].name)}`;
      }

      if (tools.length === 2) {
         // Two tools - show both names (escaped to prevent XSS)
         return `${stateUpper} · ${DawnFormat.escapeHtml(tools[0].name)}, ${DawnFormat.escapeHtml(tools[1].name)}`;
      }

      // 3+ tools - show animated progress dots with ARIA label for accessibility
      // Use CSS custom property for delay so prefers-reduced-motion can override
      const dots = tools
         .map((_, i) => `<span class="mini-tool-dot" style="--delay-index: ${i}"></span>`)
         .join('');
      const toolNames = tools.map((t) => t.name).join(', ');
      return `${stateUpper} <span class="mini-tool-dots" role="status" aria-label="${tools.length} tools running: ${DawnFormat.escapeHtml(toolNames)}">${dots}</span>`;
   }

   /**
    * Update the tools tray in expanded visualizer
    */
   function updateToolsTray(tools) {
      // Get or create tools tray container
      let tray = document.getElementById('tools-tray');
      if (!tray) {
         // Create tray after status text
         const status = document.getElementById('status');
         if (status) {
            tray = document.createElement('div');
            tray.id = 'tools-tray';
            tray.className = 'tools-tray';
            tray.setAttribute('role', 'status');
            tray.setAttribute('aria-live', 'polite');
            tray.setAttribute('aria-label', 'Active tools');
            status.appendChild(tray);
         }
      }

      if (!tray) return;

      // Clear if no tools
      if (!tools || tools.length === 0) {
         tray.innerHTML = '';
         tray.classList.remove('visible');
         return;
      }

      // Build pills for each tool (escaped to prevent XSS)
      // Use CSS custom property for delay so prefers-reduced-motion can override
      const pills = tools
         .map((tool, index) => {
            const statusClass = tool.status === 'complete' ? 'complete' : 'running';
            const icon = tool.status === 'complete' ? '✓' : '';
            const safeName = DawnFormat.escapeHtml(tool.name);
            return `<span class="tool-pill ${statusClass}" style="--delay-index: ${index}">
        ${safeName}${icon ? `<span class="tool-pill-icon" aria-hidden="true">${icon}</span>` : ''}
      </span>`;
         })
         .join('');

      tray.innerHTML = pills;
      tray.classList.add('visible');
   }

   // =============================================================================
   // Event Handlers
   // =============================================================================
   // Composer recall: ArrowUp/ArrowDown cycle the CURRENT conversation's user
   // turns, read live from the transcript DOM — the single client-side source of
   // truth (there is no in-memory message model).  Switching conversations
   // rebuilds that DOM, so recall always matches the conversation on screen; no
   // separate/persisted history is kept.  historyNavIndex === null means "not
   // navigating" (the composer holds the user's live draft); recallSnapshot is
   // the user-turn list captured at the start of a navigation session and held
   // stable while cycling.
   let recallSnapshot = [];
   let historyNavIndex = null;

   // Ordered (oldest→newest) user-turn texts of the current conversation, read
   // from the transcript DOM.  Uses the un-rendered `data-raw-text` source and
   // skips image-only / document-only turns (empty raw text).
   // ASSUMPTION: the full conversation is rendered in the DOM.  If transcript
   // rendering ever windows/virtualizes long conversations, recall would silently
   // miss the un-rendered older turns — revisit this reader if that lands.
   function getConversationUserMessages() {
      const transcript = DawnElements.transcript || document.getElementById('transcript');
      if (!transcript) return [];
      const out = [];
      transcript.querySelectorAll('.transcript-entry.user').forEach((entry) => {
         let combined = '';
         entry.querySelectorAll('.text').forEach((t) => {
            const raw = t.getAttribute('data-raw-text') || '';
            if (raw) combined += (combined ? '\n' : '') + raw;
         });
         combined = combined.trim();
         if (combined) out.push(combined);
      });
      return out;
   }

   // Auto-grow the composer to fit its content.  Height only — shared by the
   // input listener and history recall; callers handle text-override/focus/caret.
   function resizeComposer(el) {
      el.style.height = 'auto';
      el.style.height = Math.min(el.scrollHeight, 150) + 'px';
      // Only show scrollbar when content exceeds max height
      el.style.overflowY = el.scrollHeight > 150 ? 'auto' : 'hidden';
   }

   // Place a recalled entry into the composer: fill, resize, focus, caret-to-end,
   // and sync the voice-mode "Send" override.  Programmatic .value assignment does
   // NOT fire an 'input' event, so this never resets historyNavIndex itself.
   function setComposerValue(text) {
      const input = DawnElements.textInput;
      input.value = text;
      resizeComposer(input);
      input.focus();
      input.setSelectionRange(input.value.length, input.value.length);
      if (typeof DawnAlwaysOn !== 'undefined') {
         DawnAlwaysOn.setTextOverride(input.value.trim().length > 0);
      }
   }

   function handleSend() {
      const text = DawnElements.textInput.value.trim();
      if (text) {
         if (sendTextMessage(text)) {
            // Exit recall navigation; the sent turn re-enters the list via the
            // server's transcript echo, so the next ArrowUp re-snapshots it.
            historyNavIndex = null;
            DawnElements.textInput.value = '';
            DawnElements.textInput.style.height = 'auto';
            // Reset text override after sending
            if (typeof DawnAlwaysOn !== 'undefined') {
               DawnAlwaysOn.setTextOverride(false);
            }
         }
      }
   }

   function handleKeydown(event) {
      // Enter sends — but never mid-IME-composition (CJK etc.).
      if (event.key === 'Enter' && !event.shiftKey && !event.isComposing) {
         event.preventDefault();
         handleSend();
         return;
      }

      const plainKey =
         !event.shiftKey && !event.ctrlKey && !event.metaKey && !event.altKey && !event.isComposing;

      // ArrowUp walks OLDER through this conversation's user turns.  Navigation
      // begins only from an empty composer (so it never fights caret movement in
      // a live multi-line draft) and snapshots the turns at that moment; once
      // navigating, each ArrowUp steps further back through the snapshot.
      if (event.key === 'ArrowUp' && plainKey) {
         const input = DawnElements.textInput;
         if (historyNavIndex === null) {
            if (input.value === '') {
               recallSnapshot = getConversationUserMessages();
               if (recallSnapshot.length > 0) {
                  event.preventDefault();
                  historyNavIndex = recallSnapshot.length - 1;
                  setComposerValue(recallSnapshot[historyNavIndex]);
               }
            }
         } else if (historyNavIndex > 0) {
            event.preventDefault();
            historyNavIndex--;
            setComposerValue(recallSnapshot[historyNavIndex]);
         } else {
            // Already at the oldest — swallow so the caret doesn't jump.
            event.preventDefault();
         }
         return;
      }

      // ArrowDown walks NEWER while navigating; stepping past the newest clears
      // the composer and exits navigation.
      if (event.key === 'ArrowDown' && plainKey && historyNavIndex !== null) {
         event.preventDefault();
         if (historyNavIndex < recallSnapshot.length - 1) {
            historyNavIndex++;
            setComposerValue(recallSnapshot[historyNavIndex]);
         } else {
            historyNavIndex = null;
            recallSnapshot = [];
            const input = DawnElements.textInput;
            input.value = '';
            resizeComposer(input);
            if (typeof DawnAlwaysOn !== 'undefined') {
               DawnAlwaysOn.setTextOverride(false);
            }
         }
         return;
      }
   }

   function handleCancel() {
      console.log('Cancel button clicked - sending cancel');
      DawnWS.send({ type: 'cancel' });
      // A held message has nothing streaming here: the thinking on screen is
      // another turn's, live, so its idle mustn't close it.
      const heldStopped = window.DawnTurnWait ? DawnTurnWait.noteStop() : false;
      stopAwaitingIdle = !heldStopped;
      // Finalize any active stream immediately on the client side
      DawnStreaming.finalize();
   }

   // =============================================================================
   // Opus Worker Initialization
   // =============================================================================

   /**
    * Initialize the Opus Web Worker for audio encoding/decoding
    */
   function initOpusWorker() {
      try {
         opusWorker = new Worker('js/opus-worker.js');

         opusWorker.onmessage = function (e) {
            const msg = e.data;

            switch (msg.type) {
               case 'ready':
                  console.log('Opus worker: WASM loaded');
                  // Initialize encoder/decoder
                  opusWorker.postMessage({ type: 'init' });
                  break;

               case 'init_done':
                  if (msg.webcodecs) {
                     console.log('Opus worker: WebCodecs initialized successfully');
                     opusReady = true;
                     // If already connected, send capability update to enable Opus
                     if (DawnWS.isConnected()) {
                        console.log('Sending Opus capability update');
                        DawnWS.send({
                           type: 'capabilities_update',
                           payload: {
                              capabilities: { audio_codecs: ['opus', 'pcm'] },
                           },
                        });
                     }
                  } else {
                     console.log('Opus worker: WebCodecs not available, using PCM only');
                     opusReady = false;
                  }
                  break;

               case 'encoded':
                  // Send encoded Opus data to server
                  if (msg.data && msg.data.length > 0) {
                     sendOpusData(msg.data);
                  }
                  break;

               case 'decoded':
                  // Queue decoded PCM for playback
                  if (msg.data && msg.data.length > 0) {
                     queueDecodedAudio(msg.data);
                  }
                  break;

               case 'error':
                  console.error('Opus worker error:', msg.error);
                  break;
            }
         };

         opusWorker.onerror = function (e) {
            console.error('Opus worker failed:', e.message);
            opusWorker = null;
            opusReady = false;
         };
      } catch (e) {
         console.warn('Failed to create Opus worker:', e);
         opusWorker = null;
         opusReady = false;
      }

      // Cleanup worker on page unload to prevent memory leaks
      window.addEventListener('beforeunload', function () {
         if (opusWorker) {
            opusWorker.terminate();
            opusWorker = null;
         }
      });
   }

   /**
    * Send encoded Opus data to server
    */
   function sendOpusData(opusData) {
      if (!DawnWS.isConnected()) {
         return;
      }

      // Create message: [type byte][Opus data]
      const payload = new Uint8Array(1 + opusData.length);
      payload[0] = DawnConfig.WS_BIN_AUDIO_IN;
      payload.set(opusData, 1);

      DawnWS.sendBinary(payload.buffer);
   }

   /**
    * Queue decoded audio samples for playback
    */
   function queueDecodedAudio(pcmData) {
      // Skip queueing if TTS was disabled (race condition: server may still be sending)
      if (!DawnTts.isEnabled()) {
         return;
      }

      // Convert Int16 to Uint8 for existing playback pipeline
      const bytes = new Uint8Array(pcmData.buffer, pcmData.byteOffset, pcmData.byteLength);
      DawnAudioPlayback.queueAudio(bytes);

      // If we were waiting for decode to complete, trigger playback now
      if (pendingDecodePlayback) {
         pendingDecodePlayback = false;
         DawnAudioPlayback.play();
      }
   }

   // =============================================================================
   // Visualizer Collapse Toggle
   // =============================================================================
   function toggleVisualizerCollapse() {
      visualizerCollapsed = !visualizerCollapsed;

      if (visualizerCollapsed) {
         DawnElements.visualizer.classList.add('collapsed');
         DawnElements.visualizerMini.classList.remove('hidden');
         if (DawnElements.visualizerCollapseToggle) {
            DawnElements.visualizerCollapseToggle.setAttribute('aria-expanded', 'false');
         }
         if (DawnElements.visualizerMini) {
            DawnElements.visualizerMini.setAttribute('aria-expanded', 'false');
         }
      } else {
         DawnElements.visualizer.classList.remove('collapsed');
         DawnElements.visualizerMini.classList.add('hidden');
         if (DawnElements.visualizerCollapseToggle) {
            DawnElements.visualizerCollapseToggle.setAttribute('aria-expanded', 'true');
         }
         if (DawnElements.visualizerMini) {
            DawnElements.visualizerMini.setAttribute('aria-expanded', 'true');
         }
      }

      // Persist state
      localStorage.setItem('dawn_visualizer_collapsed', visualizerCollapsed ? 'true' : 'false');
   }

   // =============================================================================
   // LLM Controls Collapse Toggle
   // =============================================================================
   let llmControlsCollapsed = false;

   function updateLlmMiniSummary() {
      const modeEl = document.getElementById('llm-mini-mode');
      const modelEl = document.getElementById('llm-mini-model');
      if (!modeEl || !modelEl) return;
      const agent = typeof DawnCodingEvents !== 'undefined' ? DawnCodingEvents.agentMini() : null;
      if (agent) {
         [modeEl.textContent, modelEl.textContent] = agent; // a coding job's view
         return;
      }

      const typeSelect = document.getElementById('llm-type-select');
      const modelSelect = document.getElementById('llm-model-select');

      modeEl.textContent = typeSelect
         ? typeSelect.options[typeSelect.selectedIndex]?.text || 'Local'
         : 'Local';
      const model = modelSelect ? modelSelect.options[modelSelect.selectedIndex]?.text || '' : '';
      /* The reasoning setting too: a server adjustment stays visible collapsed. */
      const reasoning = typeof DawnReasoning !== 'undefined' ? DawnReasoning.summary() : '';
      modelEl.textContent = reasoning ? `${model} \u00b7 ${reasoning}` : model;
   }

   function toggleLlmControlsCollapse() {
      llmControlsCollapsed = !llmControlsCollapsed;
      const grid = document.getElementById('llm-controls-grid');
      const mini = document.getElementById('llm-controls-mini');
      if (!grid || !mini) return;

      const collapseToggle = document.getElementById('llm-controls-collapse');

      if (llmControlsCollapsed) {
         updateLlmMiniSummary();
         grid.classList.add('collapsed');
         mini.classList.remove('hidden');
         mini.setAttribute('aria-expanded', 'false');
         if (collapseToggle) collapseToggle.setAttribute('aria-expanded', 'false');
      } else {
         grid.classList.remove('collapsed');
         mini.classList.add('hidden');
         mini.setAttribute('aria-expanded', 'true');
         if (collapseToggle) collapseToggle.setAttribute('aria-expanded', 'true');
      }

      localStorage.setItem('dawn_llm_controls_collapsed', llmControlsCollapsed ? 'true' : 'false');
   }

   // =============================================================================
   // Color Theme - Moved to /js/ui/theme.js (DawnTheme module)
   // TTS Toggle - Moved to /js/ui/tts.js (DawnTts module)
   // =============================================================================

   // =============================================================================
   // Initialization
   // =============================================================================
   async function init() {
      // Initialize DOM element cache first
      DawnElements.init();

      // Initialize Opus worker first (before connect)
      initOpusWorker();

      // Initialize color theme (via DawnTheme module)
      DawnTheme.init();

      // Event listeners
      DawnElements.textInput.addEventListener('keydown', handleKeydown);

      // Auto-resize textarea as user types + smart text override
      DawnElements.textInput.addEventListener('input', function () {
         // Editing exits history navigation so further Arrow keys do caret nav,
         // not recall (programmatic recall uses .value and doesn't fire 'input').
         historyNavIndex = null;
         resizeComposer(this);

         // Smart typing override: when text present in voice mode, show "Send"
         if (typeof DawnAlwaysOn !== 'undefined') {
            DawnAlwaysOn.setTextOverride(this.value.trim().length > 0);
         }
      });

      // Unified action button: mode determines behavior
      if (DawnElements.actionBtn) {
         // Click handler — delegates based on mode + state
         DawnElements.actionBtn.addEventListener('click', function (e) {
            var appState = DawnState.getAppState ? DawnState.getAppState() : 'idle';
            var isCancelState =
               appState === 'processing' || appState === 'speaking' || appState === 'thinking';

            // Cancel takes priority
            if (isCancelState) {
               handleCancel();
               return;
            }

            var mode =
               typeof DawnAlwaysOn !== 'undefined' ? DawnAlwaysOn.getSelectedMode() : 'send';
            var hasTextOverride =
               typeof DawnAlwaysOn !== 'undefined' && DawnAlwaysOn.isTextOverrideActive();

            // Text override: send text regardless of mode
            if (hasTextOverride) {
               handleSend();
               DawnAlwaysOn.setTextOverride(false);
               return;
            }

            if (mode === 'send') {
               handleSend();
            } else if (mode === 'continuous') {
               DawnAlwaysOn.toggle();
            }
            // PTT mode: click is a no-op (mousedown/mouseup handles it)
         });

         // PTT: mousedown starts, mouseup/mouseleave stops
         DawnElements.actionBtn.addEventListener('mousedown', function (e) {
            var mode =
               typeof DawnAlwaysOn !== 'undefined' ? DawnAlwaysOn.getSelectedMode() : 'send';
            if (mode !== 'push-to-talk') return;

            // Suppress PTT during cancel state or text override
            var appState = DawnState.getAppState ? DawnState.getAppState() : 'idle';
            var isCancelState =
               appState === 'processing' || appState === 'speaking' || appState === 'thinking';
            if (isCancelState) return;
            if (typeof DawnAlwaysOn !== 'undefined' && DawnAlwaysOn.isTextOverrideActive()) return;

            e.preventDefault();
            if (!DawnState.getIsRecording() && DawnState.getAudioSupported()) {
               DawnAudioCapture.start();
            }
         });

         DawnElements.actionBtn.addEventListener('mouseup', function (e) {
            var mode =
               typeof DawnAlwaysOn !== 'undefined' ? DawnAlwaysOn.getSelectedMode() : 'send';
            if (mode !== 'push-to-talk') return;
            e.preventDefault();
            if (DawnState.getIsRecording()) {
               DawnAudioCapture.stop();
            }
         });

         DawnElements.actionBtn.addEventListener('mouseleave', function () {
            var mode =
               typeof DawnAlwaysOn !== 'undefined' ? DawnAlwaysOn.getSelectedMode() : 'send';
            if (mode !== 'push-to-talk') return;
            if (DawnState.getIsRecording()) {
               DawnAudioCapture.stop();
            }
         });

         // Touch events for mobile PTT
         DawnElements.actionBtn.addEventListener('touchstart', function (e) {
            var mode =
               typeof DawnAlwaysOn !== 'undefined' ? DawnAlwaysOn.getSelectedMode() : 'send';
            if (mode !== 'push-to-talk') return;

            var appState = DawnState.getAppState ? DawnState.getAppState() : 'idle';
            var isCancelState =
               appState === 'processing' || appState === 'speaking' || appState === 'thinking';
            if (isCancelState) return;
            if (typeof DawnAlwaysOn !== 'undefined' && DawnAlwaysOn.isTextOverrideActive()) return;

            e.preventDefault();
            if (!DawnState.getIsRecording() && DawnState.getAudioSupported()) {
               DawnAudioCapture.start();
            }
         });

         DawnElements.actionBtn.addEventListener('touchend', function (e) {
            var mode =
               typeof DawnAlwaysOn !== 'undefined' ? DawnAlwaysOn.getSelectedMode() : 'send';
            if (mode !== 'push-to-talk') return;
            e.preventDefault();
            if (DawnState.getIsRecording()) {
               DawnAudioCapture.stop();
            }
         });
      }

      // TTS toggle button (via DawnTts module)
      DawnTts.init();

      // Always-on voice mode
      if (typeof DawnAlwaysOn !== 'undefined') {
         DawnAlwaysOn.init();
      }

      // Debug mode toggle
      DawnElements.debugBtn.addEventListener('click', function () {
         DawnState.setDebugMode(!DawnState.getDebugMode());
         this.classList.toggle('active', DawnState.getDebugMode());
         // Toggle body class for CSS-based visibility control
         document.body.classList.toggle('debug-mode', DawnState.getDebugMode());
         console.log('Debug mode:', DawnState.getDebugMode() ? 'enabled' : 'disabled');

         // Request system prompt when debug is enabled
         if (DawnState.getDebugMode() && DawnWS.isConnected()) {
            DawnWS.send({ type: 'get_system_prompt' });
         }

         // Scroll to bottom to see newly visible entries
         DawnElements.transcript.scrollTop = DawnElements.transcript.scrollHeight;
      });

      // Restore persisted debug mode across hard refreshes. Tool-call/result entries are
      // already in the DOM, CSS-gated by body.debug-mode, so applying the class reveals
      // them; the system prompt is (re-)requested here and on (re)connect (see
      // updateConnectionStatus).
      if (DawnState.getDebugMode()) {
         DawnElements.debugBtn.classList.add('active');
         document.body.classList.add('debug-mode');
         if (DawnWS.isConnected()) {
            DawnWS.send({ type: 'get_system_prompt' });
         }
      }

      // Visualizer collapse/expand setup
      // Restore state from localStorage (mobile defaults to collapsed on first visit)
      const savedCollapsed = localStorage.getItem('dawn_visualizer_collapsed');
      const isMobile = window.innerWidth <= 600;

      if (savedCollapsed === 'true' || (savedCollapsed === null && isMobile)) {
         visualizerCollapsed = true;
         if (DawnElements.visualizer) {
            DawnElements.visualizer.classList.add('collapsed');
         }
         if (DawnElements.visualizerMini) {
            DawnElements.visualizerMini.classList.remove('hidden');
            DawnElements.visualizerMini.setAttribute('aria-expanded', 'false');
         }
         if (DawnElements.visualizerCollapseToggle) {
            DawnElements.visualizerCollapseToggle.setAttribute('aria-expanded', 'false');
         }
      }

      // Collapse toggle (in visualizer) - click and keyboard
      if (DawnElements.visualizerCollapseToggle) {
         DawnElements.visualizerCollapseToggle.addEventListener('click', toggleVisualizerCollapse);
         DawnElements.visualizerCollapseToggle.addEventListener('keydown', function (e) {
            if (e.key === 'Enter' || e.key === ' ') {
               e.preventDefault();
               toggleVisualizerCollapse();
            }
         });
      }

      // Mini bar (expand) - click and keyboard (entire bar is clickable)
      if (DawnElements.visualizerMini) {
         DawnElements.visualizerMini.addEventListener('click', toggleVisualizerCollapse);
         DawnElements.visualizerMini.addEventListener('keydown', function (e) {
            if (e.key === 'Enter' || e.key === ' ') {
               e.preventDefault();
               toggleVisualizerCollapse();
            }
         });
      }

      // LLM controls collapse/expand setup
      const llmMini = document.getElementById('llm-controls-mini');
      const llmGrid = document.getElementById('llm-controls-grid');
      if (llmMini && llmGrid) {
         const savedLlmCollapsed = localStorage.getItem('dawn_llm_controls_collapsed');
         if (savedLlmCollapsed === 'true' || (savedLlmCollapsed === null && isMobile)) {
            llmControlsCollapsed = true;
            llmGrid.classList.add('collapsed');
            updateLlmMiniSummary();
            llmMini.classList.remove('hidden');
            llmMini.setAttribute('aria-expanded', 'false');
            const llmCollapseInit = document.getElementById('llm-controls-collapse');
            if (llmCollapseInit) llmCollapseInit.setAttribute('aria-expanded', 'false');
         }

         llmMini.addEventListener('click', toggleLlmControlsCollapse);
         llmMini.addEventListener('keydown', function (e) {
            if (e.key === 'Enter' || e.key === ' ') {
               e.preventDefault();
               toggleLlmControlsCollapse();
            }
         });

         // Update mini summary when selects change
         ['llm-type-select', 'llm-model-select'].forEach((id) => {
            const sel = document.getElementById(id);
            if (sel) sel.addEventListener('change', updateLlmMiniSummary);
         });

         // Collapse toggle inside the grid
         const llmCollapseToggle = document.getElementById('llm-controls-collapse');
         if (llmCollapseToggle) {
            llmCollapseToggle.addEventListener('click', toggleLlmControlsCollapse);
            llmCollapseToggle.addEventListener('keydown', function (e) {
               if (e.key === 'Enter' || e.key === ' ') {
                  e.preventDefault();
                  toggleLlmControlsCollapse();
               }
            });
         }
      }

      // Event delegation for transcript (handles dynamically added elements)
      if (DawnElements.transcript) {
         DawnElements.transcript.addEventListener('click', function (e) {
            // Handle continuation banner toggle
            const bannerHeader = e.target.closest('.continuation-header');
            if (bannerHeader) {
               e.preventDefault();
               const content = bannerHeader.parentElement.querySelector('.continuation-content');
               const toggle = bannerHeader.querySelector('.continuation-toggle');
               if (content && toggle) {
                  content.classList.toggle('collapsed');
                  toggle.textContent = content.classList.contains('collapsed') ? '▼' : '▲';
               }
               return;
            }

            // Handle continuation link (View Continuation button)
            const continuationLink = e.target.closest('.continuation-link');
            if (continuationLink) {
               e.preventDefault();
               const convId = continuationLink.dataset.convId;
               if (convId) {
                  requestLoadConversation(parseInt(convId, 10));
               }
               return;
            }
         });
      }

      // Initialize audio capture module
      DawnAudioCapture.setCallbacks({
         onMicButton: updateMicButton,
         onError: function (msg) {
            DawnTranscript.addEntry('system', msg);
         },
         getOpusEncoder: function () {
            return { ready: opusReady, worker: opusWorker };
         },
      });

      // Initialize audio playback module
      DawnAudioPlayback.setCallbacks({
         onPlaybackStart: function () {
            DawnVisualization.startFFT();
            // Pause always-on mic capture while we speak (echo prevention).
            // Playback-driven so a turn with no TTS never mutes.
            if (typeof DawnAlwaysOn !== 'undefined') {
               DawnAlwaysOn.onPlaybackStart();
            }
         },
         onPlaybackEnd: function () {
            DawnVisualization.stopFFT();
            // If server sent "idle" while we were playing, apply it now
            if (pendingIdleState) {
               pendingIdleState = false;
               console.log('Audio playback finished, applying deferred idle state');
               updateState('idle', null, null);
            }
            // Resume always-on mic capture after TTS finishes
            if (typeof DawnAlwaysOn !== 'undefined') {
               DawnAlwaysOn.onPlaybackEnd();
            }
         },
      });

      // Initialize streaming module
      DawnStreaming.setCallbacks({
         onStateChange: updateState,
         onSaveMessage: DawnHistory.saveMessage,
         getPendingVisuals: function () {
            var visuals = pendingVisualsForSave.slice();
            pendingVisualsForSave = [];
            return visuals;
         },
      });

      const audioResult = await DawnAudioCapture.init();
      if (!audioResult.supported) {
         // Disable voice mode dropdown items (Send still works)
         if (typeof DawnAlwaysOn !== 'undefined') {
            DawnAlwaysOn.disableAudioModes();
         }
         console.warn('Audio disabled:', audioResult.reason);
      }

      // Initialize visualization (rings, bars, default waveform)
      DawnVisualization.init();
      DawnVisualization.drawDefault();

      // Initialize context pressure gauge
      DawnContextGauge.init();

      // Initialize settings panel (includes modals, auth visibility, LLM controls)
      DawnSettings.setCallbacks({
         getAuthState: () => DawnState.authState,
         setAuthState: (state) => {
            DawnState.authState.authenticated = state.authenticated;
            DawnState.authState.isAdmin = state.isAdmin;
            DawnState.authState.username = state.username;
         },
         updateHistoryButtonVisibility: DawnHistory.updateButtonVisibility,
         updateMemoryButtonVisibility: DawnMemory.updateVisibility,
         // Auth-gated reveal for the header popovers.  Runs on EVERY
         // updateAuthVisibility() call — the `session` frame AND every
         // get_config_response — so it must stay cheap: the visibility toggles
         // are idempotent, but the scheduler REFRESH is a DB read on the lws
         // service thread holding the global auth_db mutex, so it is gated on an
         // actual authenticated transition rather than on every config reply.
         // (Before the callback was wired up this whole body was dead, which is
         // why "it always did this" is not a defence.)
         updateSchedulerButtonVisibility: () => {
            const authed = !!(DawnState.authState && DawnState.authState.authenticated);
            const becameAuthed = authed && !lastAuthFanOutState;
            lastAuthFanOutState = authed;

            if (window.DawnSchedulerQueue) {
               DawnSchedulerQueue.updateVisibility(DawnState.authState);
               if (becameAuthed) {
                  DawnSchedulerQueue.refresh();
               }
            }
            // Coding popover shares the same auth-gated reveal lifecycle.
            if (window.DawnCodeProjects) {
               DawnCodeProjects.updateVisibility(DawnState.authState);
            }
            // Background-jobs popover — same lifecycle (jobs are per-user).
            if (window.DawnJobs) {
               DawnJobs.updateVisibility(DawnState.authState);
            }
         },
         restoreHistorySidebarState: DawnHistory.restoreSidebarState,
      });
      DawnSettings.init();
      DawnSettings.initConversationLlmControls();
      DawnTools.init();
      DawnMetricsPanel.init();
      if (typeof DawnJobsActivity !== 'undefined') {
         DawnJobsActivity.init(
            typeof DawnHistory !== 'undefined' ? DawnHistory.getActiveConversationId : null
         );
      }
      if (typeof DawnJobs !== 'undefined') {
         // Must precede DawnWS.connect() further down: init() self-heals its
         // auth-gated reveal from DawnState, and the button would otherwise
         // stay hidden until the next auth event if the `session` frame landed
         // first. (No ordering dependency on DawnJobsActivity — the pill is a
         // real <button> in the markup, not something this module adorns.)
         DawnJobs.setCallbacks({ trapFocus: DawnSettings.trapFocus });
         DawnJobs.init();
      }
      DawnUserBadge.init({
         openSection: DawnSettings.openSection,
         metricsToggle: typeof DawnMetricsPanel !== 'undefined' ? DawnMetricsPanel.toggle : null,
      });
      DawnUsers.setCallbacks({
         trapFocus: DawnSettings.trapFocus,
         getAuthState: () => DawnState.authState,
      });
      DawnUsers.init();
      DawnSatellites.setCallbacks({
         trapFocus: DawnSettings.trapFocus,
      });
      DawnMySettings.setCallbacks({
         setTheme: DawnTheme.set,
         getAuthState: () => DawnState.authState,
      });
      DawnMySettings.init();
      DawnMySessions.setCallbacks({
         getAuthState: () => DawnState.authState,
      });
      DawnMySessions.init();
      if (typeof DawnCalendarAccounts !== 'undefined') {
         DawnCalendarAccounts.setCallbacks({
            getAuthState: () => DawnState.authState,
         });
         DawnCalendarAccounts.init();
      }
      if (typeof DawnEmailAccounts !== 'undefined') {
         DawnEmailAccounts.setCallbacks({
            getAuthState: () => DawnState.authState,
         });
         DawnEmailAccounts.init();
      }
      DawnHistory.setCallbacks({
         trapFocus: DawnSettings.trapFocus,
         getAuthState: () => DawnState.authState,
      });
      DawnHistory.init();

      // Initialize memory module (memory panel for viewing/managing user memories)
      DawnMemory.init({
         trapFocus: DawnSettings.trapFocus,
         getAuthState: () => DawnState.authState,
      });

      // Initialize watches panel (SAGE proactive attention — a tab inside the
      // scheduler popover, so init it before the scheduler queue below).
      if (typeof DawnWatches !== 'undefined') {
         DawnWatches.init();
      }

      // Initialize calendar pane (browsable CalDAV calendar — also a tab inside
      // the scheduler popover, init before the scheduler queue below).
      if (typeof DawnCalendar !== 'undefined') {
         DawnCalendar.init();
      }

      // Initialize scheduler queue panel
      if (window.DawnSchedulerQueue) {
         DawnSchedulerQueue.init();
         DawnSchedulerQueue.updateVisibility(DawnState.authState);
      }

      // Initialize vision module (paste, camera, image processing)
      DawnVision.init();

      // Initialize visual renderer (inline SVG/HTML diagrams)
      if (typeof DawnVisualRender !== 'undefined') {
         DawnVisualRender.init();
      }

      // Initialize document upload module (chip UI, upload)
      if (typeof DawnDocuments !== 'undefined') {
         DawnDocuments.init();
      }

      // Initialize unified attach module (file picker, drag-drop, counter)
      if (typeof DawnAttach !== 'undefined') {
         DawnAttach.init();
      }

      // Initialize document library (RAG)
      if (typeof DawnDocLibrary !== 'undefined') {
         DawnDocLibrary.init({
            trapFocus: DawnSettings.trapFocus,
         });
      }

      // Initialize code projects (coding harness)
      if (typeof DawnCodeProjects !== 'undefined') {
         DawnCodeProjects.init({
            trapFocus: DawnSettings.trapFocus,
         });
      }

      // Initialize music player UI
      if (typeof DawnMusicUI !== 'undefined') {
         DawnMusicUI.init();
      }

      // Set up WebSocket callbacks and connect
      initWebSocketCallbacks();
      DawnWS.connect();

      // Allow manual reconnect by clicking connection status
      DawnElements.connectionStatus.addEventListener('click', () => {
         // Fire on a dead OR half-open/suspect link. A half-open socket still
         // reports isConnected()=true, so gating on that would leave the click
         // inert exactly when the user needs to force a reconnect; isLive() is
         // false for a half-open or superseded link.
         if (!DawnWS.isLive()) {
            DawnWS.forceReconnect();
         }
      });
      DawnElements.connectionStatus.style.cursor = 'pointer';

      // On regaining foreground / connectivity, probe immediately: a hidden tab's
      // heartbeat timers are throttled, so a half-open link may be minutes-stale
      // and a hidden-deferred reconnect may be pending. probeNow() reconnects a
      // down socket (respecting the sibling-claim + superseded guards, so it won't
      // re-steal a session another tab took over) or fast-pings an open-but-stale
      // one. Deliberate reclaim after a takeover is still an explicit status click.
      document.addEventListener('visibilitychange', function () {
         if (!document.hidden) {
            DawnWS.probeNow();
         }
      });
      window.addEventListener('online', function () {
         DawnWS.probeNow();
      });
      window.addEventListener('pageshow', function () {
         DawnWS.probeNow();
      });

      // Fetch and display version info in footer
      fetchVersionInfo();

      // Claim document focus on load so the first click lands on a control
      // rather than just "activating" the page (after a browser-chrome reload
      // the document has no focus until clicked). Cursor-ready in the composer
      // is also nicer UX. Skip on touch (pointer: coarse) so we don't force the
      // on-screen keyboard up; preventScroll avoids a jump if it's below the fold.
      if (DawnElements.textInput && window.matchMedia('(pointer: fine)').matches) {
         DawnElements.textInput.focus({ preventScroll: true });
      }

      console.log(
         'DAWN WebUI initialized (audio:',
         audioResult.supported ? 'enabled' : 'disabled',
         ')'
      );
   }

   /**
    * Fetch version info from /health endpoint and update footer
    */
   async function fetchVersionInfo() {
      try {
         const response = await fetch('/health');
         if (response.ok) {
            const data = await response.json();
            const footerVersion = document.getElementById('footer-version');
            if (footerVersion && data.version && data.git_sha) {
               footerVersion.textContent = `Dawn WebUI v${data.version}: ${data.git_sha}`;
            }
         }
      } catch (e) {
         console.warn('Failed to fetch version info:', e);
      }
   }

   // =============================================================================
   // NOTE: Settings Panel moved to /js/ui/settings.js (DawnSettings module)
   // NOTE: User Badge Dropdown moved to /js/ui/user-badge.js (DawnUserBadge module)
   // =============================================================================

   // Start when DOM is ready
   if (document.readyState === 'loading') {
      document.addEventListener('DOMContentLoaded', init);
   } else {
      init();
   }

   // Expose visualization toggle for testing/debugging
   // Usage: DAWN.toggleVisualization()
   window.DAWN = window.DAWN || {};
   window.DAWN.toggleVisualization = DawnVisualization.toggleMode;
   window.DAWN.getVisualizationMode = DawnVisualization.getMode;
   window.DAWN.toggleFFTDebug = DawnVisualization.toggleFFTDebug;
   window.DAWN.updateLlmMiniSummary = updateLlmMiniSummary;
   // A rendered visual's prompt (visual-render.js bridge): sent as its own turn,
   // marked, without touching the user's draft.
   window.DAWN.sendVisualPrompt = function (text) {
      return sendTextMessage(text, { fromVisual: true });
   };

   // Test helper for console access
   // Usage: DAWN.send({type: 'get_my_settings'})
   window.DAWN.send = function (msg) {
      if (DawnWS.isConnected()) {
         DawnWS.send(msg);
         console.log('Sent:', msg);
      } else {
         console.error('WebSocket not connected');
      }
   };
})();
