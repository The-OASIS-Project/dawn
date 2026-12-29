/**
 * DAWN Settings - LLM Controls
 * LLM runtime controls, conversation settings, and model management
 */
(function () {
   'use strict';

   // LLM runtime state (updated from server on connect)
   let llmRuntimeState = {
      type: 'local',
      provider: '',
      model: '',
      openai_available: false,
      claude_available: false,
      gemini_available: false,
   };

   /**
    * Normalize a stored thinking_mode.  Legacy "auto" meant "reasoning on"; the
    * server settles everything else against the model (disabled / adaptive /
    * enabled), so those pass through.
    */
   function normalizeThinkingMode(mode) {
      return mode === 'auto' ? 'enabled' : mode || 'disabled';
   }

   /* The capabilities the controls were last drawn from: a server-stamped set
    * covers a model the client maps don't (a local model before its list
    * arrives, a restored model no longer configured). */
   let shownReasoningCaps = null;

   /** The current model's reasoning capabilities, if the server has sent them. */
   function currentReasoningCaps() {
      return (
         DawnReasoning.capsFor(
            llmRuntimeState.type,
            llmRuntimeState.provider,
            llmRuntimeState.model
         ) || shownReasoningCaps
      );
   }

   /**
    * Render the Reasoning + Effort selects for @p caps (only the modes and
    * levels that model takes) showing @p mode / @p effort.  Display only: the
    * user's pick lives in conversationLlmState, which only user input (and a
    * server-reported pick) changes, so no model switch or reload rewrites it.
    */
   function renderReasoning(caps, mode, effort) {
      shownReasoningCaps = caps;
      const shown = DawnReasoning.render(caps, normalizeThinkingMode(mode), effort);
      if (typeof DAWN !== 'undefined' && DAWN.updateLlmMiniSummary) {
         DAWN.updateLlmMiniSummary();
      }
      return shown;
   }

   // Per-conversation LLM settings state
   let conversationLlmState = {
      thinking_mode: 'enabled',
      reasoning_effort: 'medium',
      locked: false,
      is_private: false,
      conversation_id: null, // Current conversation ID for privacy toggle
   };

   // Global defaults from config (populated on config load)
   let globalDefaults = {
      type: 'cloud',
      provider: '',
      openai_model: '',
      claude_model: '',
      gemini_model: '',
      openrouter_model: '',
      thinking_mode: 'disabled', // disabled/enabled
      reasoning_effort: 'medium', // low/medium/high - controls token budget
   };

   // Cached model lists from config and local LLM (includes default indices)
   let cloudModelLists = {
      openai: [],
      claude: [],
      gemini: [],
      openrouter: [],
      openaiDefaultIdx: 0,
      claudeDefaultIdx: 0,
      geminiDefaultIdx: 0,
      openrouterDefaultIdx: 0,
   };
   let localModelList = [];
   let localProviderType = 'unknown'; // 'ollama', 'llama.cpp', 'Generic', 'Unknown'

   // Local provider detection timeout
   let detectLocalProviderTimeout = null;
   // The local list being fetched follows the user's own switch to local, made in
   // this conversation (0: one not saved yet); null when it doesn't.
   let localSwitchConv = null;
   // A model the user picked that the server hasn't answered yet.
   let pendingModelPick = null;
   const DETECT_TIMEOUT_MS = 10000; // 10 seconds

   /**
    * Set or clear an inline hint for a disabled control (touch-friendly)
    * @param {string} hintId - ID of the hint element
    * @param {string|null} text - Hint text, or null to clear
    */
   function setControlHint(hintId, text) {
      const el = document.getElementById(hintId);
      if (!el) return;
      if (text) {
         el.textContent = text;
         el.classList.remove('hidden');
      } else {
         el.textContent = '';
         el.classList.add('hidden');
      }
   }

   /**
    * Get current LLM runtime state
    * @returns {Object} Runtime state object
    */
   function getLlmRuntimeState() {
      return llmRuntimeState;
   }

   /**
    * Get conversation LLM state
    * @returns {Object} Conversation LLM state
    */
   function getConversationLlmState() {
      return conversationLlmState;
   }

   /**
    * Get global defaults
    * @returns {Object} Global defaults object
    */
   function getGlobalDefaults() {
      return globalDefaults;
   }

   const CLOUD_PROVIDERS = [
      ['openai', 'OpenAI'],
      ['claude', 'Claude'],
      ['gemini', 'Gemini'],
      ['openrouter', 'OpenRouter'],
   ];

   /**
    * The cloud providers to offer: each one with a key, and @p current even
    * without one (marked), so the selection is never hidden or shown as another.
    * With no current provider, a placeholder until one is picked.
    * @param {HTMLSelectElement} providerSelect
    * @param {string} current - The selected provider ('' for none)
    */
   function fillCloudProviders(providerSelect, current) {
      current = providerKey(current);
      providerSelect.innerHTML = '';
      providerSelect.title = 'Switch cloud provider';
      setControlHint('provider-hint', null);
      for (const [value, label] of CLOUD_PROVIDERS) {
         const keyed = !!llmRuntimeState[`${value}_available`];
         if (!keyed && value !== current) continue;
         const opt = document.createElement('option');
         opt.value = value;
         opt.textContent = keyed ? label : `${label} (no API key)`;
         opt.selected = value === current;
         providerSelect.appendChild(opt);
      }
      if (!current) {
         const opt = document.createElement('option');
         opt.value = '';
         opt.textContent = providerSelect.options.length
            ? 'Pick a provider'
            : 'No API keys configured';
         opt.disabled = true;
         opt.selected = true;
         providerSelect.prepend(opt);
      }
      providerSelect.disabled = providerSelect.options.length < 2;
      // The select is narrow: say it under it too
      if (current && !llmRuntimeState[`${current}_available`]) {
         setControlHint('provider-hint', 'No API key');
         providerSelect.title = 'This provider has no API key: add one in Settings';
      } else if (providerSelect.options.length < 2 && !current) {
         setControlHint('provider-hint', 'Add a key in Settings');
         providerSelect.title = 'No cloud provider has an API key';
      }
   }

   /**
    * The local provider's slot until list_llm_models_response names it
    * @param {HTMLSelectElement} providerSelect
    */
   function showLocalDetecting(providerSelect) {
      providerSelect.innerHTML = '';
      const opt = document.createElement('option');
      opt.value = 'detecting';
      opt.textContent = 'Detecting...';
      providerSelect.appendChild(opt);
      providerSelect.disabled = true;
      providerSelect.title = 'Auto-detecting local provider';
      setControlHint('provider-hint', 'Detecting...');
   }

   /**
    * A provider name as the picker's option values ('' for none or one it
    * doesn't offer)
    * @param {string} name - A provider as the server sends it ("Claude", "none")
    * @returns {string}
    */
   function providerKey(name) {
      const key = (name || '').toLowerCase();
      if (key === 'anthropic') return 'claude';
      return CLOUD_PROVIDERS.some(([value]) => value === key) ? key : '';
   }

   /**
    * Initialize LLM quick controls event listeners
    */
   function activeConversationId() {
      return (
         (typeof DawnHistory !== 'undefined' &&
            DawnHistory.getActiveConversationId &&
            DawnHistory.getActiveConversationId()) ||
         0
      );
   }

   function wsConnected() {
      return typeof DawnWS !== 'undefined' && DawnWS.isConnected();
   }

   /** "Use the default" shows only while the conversation has a model of its own. */
   function updateFollowDefaultControl() {
      const btn = document.getElementById('llm-follow-default');
      if (!btn) return;
      const pinned = llmRuntimeState.follows_default === false;
      btn.classList.toggle('hidden', !pinned);
      btn.disabled = !pinned;
   }

   function initLlmControls() {
      const typeSelect = document.getElementById('llm-type-select');
      const providerSelect = document.getElementById('llm-provider-select');
      const modelSelect = document.getElementById('llm-model-select');

      if (typeSelect) {
         typeSelect.addEventListener('change', () => {
            const newType = typeSelect.value;

            // Local: the server's local LLM; its models arrive with the list.  Cloud:
            // one message with the provider and model below (the server checks the
            // whole pick, so never "cloud" alone).
            if (newType === 'local') {
               if (providerSelect) {
                  showLocalDetecting(providerSelect);
               }
               setSessionLlm({ type: 'local' });
               localSwitchConv = wsConnected() ? activeConversationId() : null;
               requestLocalModels();
            } else {
               // Cloud means the provider dawn.toml names (as the server does), never
               // a guess from which keys exist
               if (providerSelect) {
                  fillCloudProviders(providerSelect, globalDefaults.provider);
               }
               // Populate cloud models and send the pick to the session
               updateModelDropdownForCloud(true);
            }
         });
      }

      const followDefault = document.getElementById('llm-follow-default');
      if (followDefault) {
         followDefault.addEventListener('click', () => {
            // Saved: the conversation follows the default from now on (its reasoning kept)
            llmRuntimeState.follows_default = true;
            updateFollowDefaultControl();
            document.getElementById('llm-type-select')?.focus(); // it hid itself
            setSessionLlm({
               type: 'reset',
               thinking_mode: conversationLlmState.thinking_mode,
               reasoning_effort: conversationLlmState.reasoning_effort,
            });
         });
      }

      if (providerSelect) {
         providerSelect.addEventListener('change', () => {
            // The new provider's models, and the pick sent as one message
            updateModelDropdownForCloud(true);
         });
      }

      if (modelSelect) {
         modelSelect.addEventListener('change', () => {
            if (modelSelect.value) {
               /* The whole pick: a model name never decides local vs cloud. */
               const pick = { type: typeSelect ? typeSelect.value : llmRuntimeState.type };
               if (pick.type === 'cloud' && providerSelect && providerSelect.value) {
                  pick.provider = providerSelect.value;
               }
               pick.model = modelSelect.value;
               if (wsConnected()) pendingModelPick = modelSelect.value;
               setSessionLlm(pick);
               /* Show the new model's options now; the server's reply carries
                * the settled values. */
               renderReasoning(
                  DawnReasoning.capsFor(
                     llmRuntimeState.type,
                     llmRuntimeState.provider,
                     modelSelect.value
                  ),
                  conversationLlmState.thinking_mode,
                  conversationLlmState.reasoning_effort
               );
            }
         });
      }
   }

   /**
    * Set the locked state for conversation LLM controls
    * @param {boolean} locked - Whether controls should be locked
    */
   function setConversationLlmLocked(locked) {
      conversationLlmState.locked = locked;
      const grid = document.getElementById('llm-controls-grid');
      const reasoningSelect = document.getElementById('reasoning-mode-select');

      if (grid) {
         grid.classList.toggle('locked', locked);
      }
      // Reasoning mode + effort stay editable mid-conversation: every change is
      // sent, and the server resolves it to what the model accepts.
      if (reasoningSelect) {
         reasoningSelect.disabled = false;
      }
   }

   /**
    * Initialize per-conversation LLM controls
    */
   function initConversationLlmControls() {
      const reasoningSelect = document.getElementById('reasoning-mode-select');
      const depthSelect = document.getElementById('reasoning-effort-select');

      if (reasoningSelect) {
         reasoningSelect.addEventListener('change', () => {
            /* The new mode's levels, keeping the pick where the mode has it;
             * takes effect on the next request, mid-conversation included. */
            const caps = currentReasoningCaps();
            conversationLlmState.thinking_mode = reasoningSelect.value;
            conversationLlmState.reasoning_effort = DawnReasoning.effortForMode(
               caps,
               reasoningSelect.value,
               conversationLlmState.reasoning_effort
            );
            renderReasoning(
               caps,
               conversationLlmState.thinking_mode,
               conversationLlmState.reasoning_effort
            );
            setSessionLlm({
               thinking_mode: conversationLlmState.thinking_mode,
               reasoning_effort: conversationLlmState.reasoning_effort,
            });
         });
      }

      if (depthSelect) {
         depthSelect.addEventListener('change', () => {
            /* Sent with the mode the control shows, so a stored mode the model
             * can't honor (an Off default on a model that can't turn it off) is
             * replaced by what the user sees; takes effect on the next request. */
            conversationLlmState.thinking_mode = reasoningSelect
               ? reasoningSelect.value
               : conversationLlmState.thinking_mode;
            conversationLlmState.reasoning_effort = depthSelect.value;
            renderReasoning(
               currentReasoningCaps(),
               conversationLlmState.thinking_mode,
               conversationLlmState.reasoning_effort
            );
            setSessionLlm({
               thinking_mode: conversationLlmState.thinking_mode,
               reasoning_effort: conversationLlmState.reasoning_effort,
            });
         });
      }

      // Initial session defaults are applied after config loads via applyGlobalDefaultsToControls()

      // Privacy toggle button
      initPrivacyToggle();
   }

   /**
    * Initialize privacy toggle button and keyboard shortcut
    */
   function initPrivacyToggle() {
      const privacyToggle = document.getElementById('privacy-toggle');
      if (!privacyToggle) return;

      // Toggle on click
      privacyToggle.addEventListener('click', () => {
         if (conversationLlmState.is_private) {
            // Turning OFF privacy - show confirmation
            showPrivacyConfirmation();
         } else {
            // Turning ON privacy - no confirmation needed
            setPrivacy(true);
         }
      });

      // Keyboard shortcut: Ctrl+Shift+P (works before and during conversation)
      document.addEventListener('keydown', (e) => {
         if (e.ctrlKey && e.shiftKey && e.key === 'P') {
            e.preventDefault();
            if (conversationLlmState.is_private) {
               showPrivacyConfirmation();
            } else {
               setPrivacy(true);
            }
         }
      });
   }

   /**
    * Show confirmation modal before turning off privacy
    */
   async function showPrivacyConfirmation() {
      const confirmed = await DawnDialog.confirm(
         'Future messages in this conversation may be analyzed to extract memories and preferences. ' +
            'Messages already sent while private will remain unanalyzed.',
         {
            title: 'Disable Private Mode?',
            okText: 'Disable Privacy',
            cancelText: 'Keep Private',
            danger: true,
         }
      );
      if (confirmed) {
         setPrivacy(false);
      }
   }

   /**
    * Tell the server the privacy of the next conversation it creates for this
    * connection (conversation_id 0; no reply).
    * @param {boolean} isPrivate
    */
   function sendPendingPrivacy(isPrivate) {
      if (typeof DawnWS !== 'undefined' && DawnWS.isConnected()) {
         DawnWS.send({
            type: 'set_private',
            payload: { conversation_id: 0, is_private: isPrivate },
         });
      }
   }

   /**
    * After a (re)connect: the server forgot a private toggle still waiting for its
    * conversation (it lives on the connection), so send it again.
    */
   function resendPendingPrivacy() {
      if (!conversationLlmState.conversation_id && conversationLlmState.is_private) {
         sendPendingPrivacy(true);
      }
   }

   /**
    * Set privacy mode for current conversation (or pending state for new conversation)
    * @param {boolean} isPrivate - True to enable private mode
    */
   function setPrivacy(isPrivate) {
      // Always update local state and UI - privacy can be set before conversation exists
      updatePrivacyToggleUI(isPrivate);

      // No conversation yet: the server creates the next one with it (typed or voice)
      if (!conversationLlmState.conversation_id) {
         sendPendingPrivacy(isPrivate);
         if (typeof DawnToast !== 'undefined') {
            DawnToast.show(
               isPrivate ? 'Private mode enabled for new conversation' : 'Private mode disabled',
               'info'
            );
         }
         return;
      }

      // Conversation exists - send to server
      if (!DawnWS || !DawnWS.isConnected()) {
         console.error('WebSocket not connected');
         if (typeof DawnToast !== 'undefined') {
            DawnToast.show('Cannot update privacy: not connected', 'error');
         }
         return;
      }

      DawnWS.send({
         type: 'set_private',
         payload: {
            conversation_id: conversationLlmState.conversation_id,
            is_private: isPrivate,
         },
      });
   }

   /**
    * Handle set_private_response from server
    * @param {Object} payload - Response payload
    */
   function handleSetPrivateResponse(payload) {
      if (payload.success) {
         conversationLlmState.is_private = payload.is_private;
         updatePrivacyToggleUI(payload.is_private);

         if (typeof DawnToast !== 'undefined') {
            DawnToast.show(
               payload.message ||
                  (payload.is_private ? 'Private mode enabled' : 'Private mode disabled'),
               'success'
            );
         }

         // Update history list if visible
         if (typeof DawnHistory !== 'undefined' && DawnHistory.updateConversationPrivacy) {
            DawnHistory.updateConversationPrivacy(payload.conversation_id, payload.is_private);
            // Conversations split from this one before June 2026 went private with it.
            (payload.also_private || []).forEach((id) =>
               DawnHistory.updateConversationPrivacy(id, true)
            );
         }

         // Private stops future learning; the server follows up with
         // conversation_learned so the user can forget what was already learned.
      } else {
         // Revert UI on failure
         updatePrivacyToggleUI(conversationLlmState.is_private);

         if (typeof DawnToast !== 'undefined') {
            DawnToast.show(
               'Failed to update privacy: ' + (payload.error || 'Unknown error'),
               'error'
            );
         }
      }
   }

   /**
    * Update privacy toggle button UI
    * @param {boolean} isPrivate - Current privacy state
    */
   function updatePrivacyToggleUI(isPrivate) {
      conversationLlmState.is_private = isPrivate;

      const privacyToggle = document.getElementById('privacy-toggle');
      if (!privacyToggle) return;

      privacyToggle.setAttribute('aria-pressed', isPrivate ? 'true' : 'false');

      const eyeIcon = privacyToggle.querySelector('.eye-icon');
      const eyeOffIcon = privacyToggle.querySelector('.eye-off-icon');

      if (eyeIcon && eyeOffIcon) {
         if (isPrivate) {
            eyeIcon.classList.add('hidden');
            eyeOffIcon.classList.remove('hidden');
         } else {
            eyeIcon.classList.remove('hidden');
            eyeOffIcon.classList.add('hidden');
         }
      }
   }

   /**
    * Set the current conversation ID for privacy toggle
    * @param {number|null} convId - Conversation ID or null
    * @param {boolean} isPrivate - Initial privacy state (optional, preserves pending state if not provided)
    */
   function setCurrentConversation(convId, isPrivate) {
      conversationLlmState.conversation_id = convId;
      // Only update privacy if explicitly provided; otherwise preserve pending state
      if (typeof isPrivate === 'boolean') {
         conversationLlmState.is_private = isPrivate;
         updatePrivacyToggleUI(isPrivate);
      }
   }

   /**
    * Get the current (or pending) privacy state
    * @returns {boolean} True if private mode is set
    */
   function getPrivacyState() {
      return conversationLlmState.is_private;
   }

   /**
    * Reset conversation LLM controls for a new conversation
    * Resets all controls (mode, provider, model, reasoning, tools) to global defaults
    */
   function resetConversationLlmControls() {
      setConversationLlmLocked(false);

      // Reset privacy state (new conversations start as public); a private toggle
      // still waiting for its conversation is withdrawn on the server too
      if (!conversationLlmState.conversation_id && conversationLlmState.is_private) {
         sendPendingPrivacy(false);
      }
      conversationLlmState.conversation_id = null;
      conversationLlmState.is_private = false;
      updatePrivacyToggleUI(false);

      // Clear thinking tokens from previous conversation to prevent stale display
      if (typeof DawnState !== 'undefined') {
         DawnState.metricsState.last_thinking_tokens = 0;
      }

      const typeSelect = document.getElementById('llm-type-select');
      const providerSelect = document.getElementById('llm-provider-select');
      const modelSelect = document.getElementById('llm-model-select');

      // Reset type (local/cloud)
      if (typeSelect) {
         typeSelect.value = globalDefaults.type;
      }

      // Build session reset payload
      const sessionReset = {
         type: globalDefaults.type,
         thinking_mode: globalDefaults.thinking_mode,
         reasoning_effort: globalDefaults.reasoning_effort,
      };

      // Reset provider and model based on type: only to a provider this
      // server has a key for (the server rejects the whole reset otherwise,
      // and the session keeps its current provider and model)
      const defaultProviderAvailable =
         !!globalDefaults.provider && !!llmRuntimeState[`${globalDefaults.provider}_available`];
      if (globalDefaults.type === 'cloud' && providerSelect && !defaultProviderAvailable) {
         // Shown now (placeholder or "no API key"); the reply settles the rest
         fillCloudProviders(providerSelect, globalDefaults.provider);
         llmRuntimeState.model = ''; // the previous session's model isn't this provider's
         updateModelDropdownForCloud();
      }
      if (globalDefaults.type === 'cloud' && defaultProviderAvailable) {
         if (providerSelect) {
            fillCloudProviders(providerSelect, globalDefaults.provider);
         }

         // Reset model to provider's default
         let defaultModel;
         if (globalDefaults.provider === 'claude') {
            defaultModel = globalDefaults.claude_model;
         } else if (globalDefaults.provider === 'gemini') {
            defaultModel = globalDefaults.gemini_model;
         } else if (globalDefaults.provider === 'openrouter') {
            defaultModel = globalDefaults.openrouter_model;
         } else {
            defaultModel = globalDefaults.openai_model;
         }

         if (modelSelect && defaultModel) {
            // Update dropdown options first
            updateModelDropdownForCloud();
            modelSelect.value = defaultModel;
         }

         sessionReset.provider = globalDefaults.provider;
         sessionReset.model = defaultModel;
      }

      // Reasoning: the configured default is the new pick, shown as the default
      // model takes it
      conversationLlmState.thinking_mode = globalDefaults.thinking_mode;
      conversationLlmState.reasoning_effort = globalDefaults.reasoning_effort;
      renderReasoning(
         DawnReasoning.capsFor(globalDefaults.type, globalDefaults.provider, sessionReset.model),
         globalDefaults.thinking_mode,
         globalDefaults.reasoning_effort
      );

      // Update runtime state (the server's reply confirms it)
      llmRuntimeState.type = globalDefaults.type;
      if (sessionReset.provider) {
         llmRuntimeState.provider = sessionReset.provider;
      }
      if (sessionReset.model) {
         llmRuntimeState.model = sessionReset.model;
      }

      // The session follows the default again: the server applies dawn.toml's
      // (the controls above only show it).  Mark as from_restore so the server's
      // active-conversation persistence cascade is skipped — the new-conversation
      // reset fires BEFORE clear_session, and without the flag it would silently
      // overwrite the locked settings of the conversation the user just left.
      llmRuntimeState.follows_default = true; /* the server's reply confirms it */
      updateFollowDefaultControl();
      setSessionLlm({
         type: 'reset',
         thinking_mode: sessionReset.thinking_mode,
         reasoning_effort: sessionReset.reasoning_effort,
         from_restore: true,
      });
   }

   /**
    * Apply LLM settings from a loaded conversation
    * @param {Object} settings - LLM settings from conversation
    * @param {boolean} isLocked - Whether the conversation is locked
    */
   function applyConversationLlmSettings(settings, isLocked) {
      if (settings) {
         /* The conversation's pick (what's stored), and its reasoning as the
          * model is sent it, from the model's capabilities (both stamped on the
          * settings by the server). */
         conversationLlmState.thinking_mode =
            settings.thinking_mode_pick || settings.thinking_mode || 'disabled';
         conversationLlmState.reasoning_effort =
            settings.reasoning_effort_pick || settings.reasoning_effort || 'medium';
         renderReasoning(
            settings.reasoning_capabilities ||
               DawnReasoning.capsFor(settings.llm_type, settings.cloud_provider, settings.model),
            settings.thinking_mode,
            settings.reasoning_effort
         );

         // Push restored settings back to the server session. Without this, the
         // session keeps whichever defaults were sent by applyGlobalDefaultsToControls
         // at page load — the UI shows the conversation's value but the server
         // uses the global default for the next request.
         // A conversation with no selection of its own follows the default:
         // reset, never pin the default's values onto it.
         const sessionPayload = {};
         llmRuntimeState.follows_default = !!settings.follows_default;
         updateFollowDefaultControl();
         if (settings.follows_default) {
            sessionPayload.type = 'reset';
         } else {
            if (settings.llm_type) sessionPayload.type = settings.llm_type;
            if (settings.cloud_provider) sessionPayload.provider = settings.cloud_provider;
            if (settings.model) sessionPayload.model = settings.model;
         }
         /* The pick, not the effective value: the session stores what was picked. */
         sessionPayload.thinking_mode = conversationLlmState.thinking_mode;
         sessionPayload.reasoning_effort = conversationLlmState.reasoning_effort;

         if (Object.keys(sessionPayload).length > 0) {
            // Show loading state while syncing if provider/model is changing
            if (sessionPayload.type || sessionPayload.provider || sessionPayload.model) {
               const llmGrid = document.getElementById('llm-controls-grid');
               if (llmGrid) {
                  llmGrid.classList.add('llm-syncing');
               }
            }

            // from_restore tells the server "apply these to the session, but
            // DON'T cascade them into the active conversation's DB row." Rapid
            // conversation clicks would otherwise race: a restore for conv Y
            // can arrive after the active pointer has moved to conv Z, and the
            // unguarded cascade would silently overwrite Z's locked settings
            // with Y's values.
            sessionPayload.from_restore = true;

            if (typeof DawnWS !== 'undefined' && DawnWS.isConnected()) {
               DawnWS.send({
                  type: 'set_session_llm',
                  payload: sessionPayload,
               });
            }
         }
      }

      setConversationLlmLocked(isLocked);
   }

   /**
    * Get current conversation LLM settings for locking
    * @returns {Object} Current LLM settings
    */
   function getConversationLlmSettings() {
      // Following the default: no selection is stored, so the conversation
      // keeps following it.
      const follows = !!llmRuntimeState.follows_default;
      return {
         llm_type: follows ? '' : llmRuntimeState.type,
         cloud_provider: follows ? '' : llmRuntimeState.provider,
         model: follows ? '' : llmRuntimeState.model,
         thinking_mode: conversationLlmState.thinking_mode,
         reasoning_effort: conversationLlmState.reasoning_effort,
      };
   }

   /**
    * Lock conversation LLM settings (called when first message is sent)
    * @param {string} conversationId - ID of the conversation to lock
    */
   function lockConversationLlmSettings(conversationId) {
      if (conversationLlmState.locked) {
         return; // Already locked
      }

      const settings = getConversationLlmSettings();
      if (typeof DawnWS !== 'undefined' && DawnWS.isConnected()) {
         DawnWS.send({
            type: 'lock_conversation_llm',
            payload: {
               conversation_id: conversationId,
               llm_settings: settings,
            },
         });
      }

      // Optimistically lock the UI
      setConversationLlmLocked(true);
   }

   /**
    * Request local models from server
    */
   function requestLocalModels() {
      if (typeof DawnWS !== 'undefined' && DawnWS.isConnected()) {
         DawnWS.send({ type: 'list_llm_models' });

         // Set timeout to show "Unknown" if detection takes too long
         if (detectLocalProviderTimeout) {
            clearTimeout(detectLocalProviderTimeout);
         }
         detectLocalProviderTimeout = setTimeout(() => {
            const providerSelect = document.getElementById('llm-provider-select');
            const typeSelect = document.getElementById('llm-type-select');
            if (
               providerSelect &&
               typeSelect &&
               typeSelect.value === 'local' &&
               providerSelect.value === 'detecting'
            ) {
               providerSelect.innerHTML = '';
               const opt = document.createElement('option');
               opt.value = 'unknown';
               opt.textContent = 'Unknown';
               providerSelect.appendChild(opt);
               providerSelect.title = 'Could not detect local provider';
               setControlHint('provider-hint', 'Could not detect provider');
               console.warn('Local provider detection timed out');
            }
         }, DETECT_TIMEOUT_MS);
      }
   }

   /**
    * Handle list_llm_models response from server
    * @param {Object} payload - Response payload
    */
   function handleListLlmModelsResponse(payload) {
      // Clear detection timeout since we received a response
      if (detectLocalProviderTimeout) {
         clearTimeout(detectLocalProviderTimeout);
         detectLocalProviderTimeout = null;
      }

      const switchConv = localSwitchConv;
      localSwitchConv = null;

      localModelList = payload.models || [];
      DawnReasoning.setLocalCapabilities(localModelList);
      localProviderType = payload.provider || 'Unknown';

      // Update provider dropdown to show detected local provider
      const providerSelect = document.getElementById('llm-provider-select');
      const typeSelect = document.getElementById('llm-type-select');

      if (providerSelect && typeSelect && typeSelect.value === 'local') {
         providerSelect.innerHTML = '';
         const opt = document.createElement('option');
         opt.value = localProviderType.toLowerCase();
         opt.textContent = localProviderType;
         providerSelect.appendChild(opt);
         providerSelect.disabled = true;
         providerSelect.title = `Local provider: ${localProviderType}`;
         setControlHint('provider-hint', `Provider: ${localProviderType}`);
      }

      const modelSelect = document.getElementById('llm-model-select');
      if (!modelSelect) return;

      // Only update model dropdown if we're in local mode
      if (typeSelect && typeSelect.value !== 'local') return;

      modelSelect.innerHTML = '';

      // llama.cpp doesn't support model switching (only shows loaded model)
      if (localProviderType === 'llama.cpp') {
         const opt = document.createElement('option');
         opt.value = payload.current_model || '';
         opt.textContent = payload.current_model || '(server default)';
         modelSelect.appendChild(opt);
         modelSelect.disabled = true;
         modelSelect.title = 'Model switching not supported with llama.cpp';
         setControlHint('model-hint', 'Set by llama.cpp');
         // Update session with the loaded model (only if changed to avoid feedback loop).
         // from_restore: server-side cascade must NOT persist this auto-detected model
         // onto the active conversation's DB row — the user didn't choose this; the
         // local provider just told us what's loaded.
         // A session following the default isn't pinned to what's loaded.
         if (
            payload.current_model &&
            llmRuntimeState.model !== payload.current_model &&
            !llmRuntimeState.follows_default
         ) {
            llmRuntimeState.model = payload.current_model;
            setSessionLlm({ type: 'local', model: payload.current_model, from_restore: true });
         }
         // Update collapsed mini bar summary
         if (typeof DAWN !== 'undefined' && DAWN.updateLlmMiniSummary) {
            DAWN.updateLlmMiniSummary();
         }
         return;
      }

      // Ollama or Generic - enable selection
      if (localModelList.length === 0) {
         const opt = document.createElement('option');
         opt.value = '';
         opt.textContent = 'No models available';
         modelSelect.appendChild(opt);
         modelSelect.disabled = true;
         setControlHint('model-hint', null);
         return;
      }

      localModelList.forEach((model) => {
         const opt = document.createElement('option');
         opt.value = model.name;
         opt.textContent = model.name + (model.loaded ? ' (loaded)' : '');
         opt.title = opt.textContent;
         modelSelect.appendChild(opt);
      });

      // The session's model when this endpoint has it, else the first listed: a name
      // the endpoint doesn't have fails the next turn.
      const current = localModelList.some((m) => m.name === payload.current_model)
         ? payload.current_model
         : localModelList[0].name;
      if (pendingModelPick) {
         // This list was built before the server saw the user's pick: keep the pick.
         modelSelect.value = pendingModelPick;
      } else {
         modelSelect.value = current;
         // After the user's own switch to local this is their choice: always sent, and
         // saved with the conversation they made it in.  Otherwise it is detection
         // (from_restore: not saved), sent only if changed to avoid a feedback loop.
         if (switchConv !== null) {
            llmRuntimeState.model = current;
            setSessionLlm({ type: 'local', model: current, conversation_id: switchConv });
         } else if (llmRuntimeState.model !== current && !llmRuntimeState.follows_default) {
            llmRuntimeState.model = current;
            setSessionLlm({ type: 'local', model: current, from_restore: true });
         }
      }
      modelSelect.disabled = false;
      modelSelect.title = 'Select local model';
      setControlHint('model-hint', null);

      // Update collapsed mini bar summary if available
      if (typeof DAWN !== 'undefined' && DAWN.updateLlmMiniSummary) {
         DAWN.updateLlmMiniSummary();
      }
   }

   /**
    * Update model dropdown for cloud providers
    * @param {boolean} sendToSession - Whether to send selected model to session
    */
   function updateModelDropdownForCloud(sendToSession = false) {
      const modelSelect = document.getElementById('llm-model-select');
      const providerSelect = document.getElementById('llm-provider-select');
      if (!modelSelect || !providerSelect) return;

      const provider = providerSelect.value?.toLowerCase() || '';
      const baseModels = cloudModelLists[provider] || [];

      // On a passive render (load/reconnect) the runtime provider+model are
      // consistent, so a live model outside the curated list (common for OpenRouter
      // vendor/model slugs) is shown honestly — prepended and selected — instead of
      // snapping to the provider default. On an ACTIVE switch (sendToSession) the
      // current model still belongs to the OLD provider, so it must NOT be prepended;
      // fall through to the new provider's default and push that to the session.
      const currentModel = llmRuntimeState?.model;
      const models =
         !sendToSession && currentModel && !baseModels.includes(currentModel)
            ? [currentModel, ...baseModels]
            : baseModels;

      modelSelect.innerHTML = '';

      if (!provider) {
         // Nothing is sent until a provider is picked (its change event sends it)
         const opt = document.createElement('option');
         opt.value = '';
         opt.textContent = 'Pick a provider first';
         modelSelect.appendChild(opt);
         modelSelect.disabled = true;
         modelSelect.title = 'Pick a cloud provider first';
         setControlHint('model-hint', null);
         return;
      }

      if (models.length === 0) {
         const opt = document.createElement('option');
         opt.value = '';
         opt.textContent = 'Configure in settings';
         modelSelect.appendChild(opt);
         modelSelect.disabled = true;
         modelSelect.title = 'Add models in Settings > LLM > Cloud Settings';
         setControlHint('model-hint', 'Configure in Settings');
         if (sendToSession) {
            setSessionLlm({ type: 'cloud', provider });
         }
         return;
      }

      models.forEach((model) => {
         const opt = document.createElement('option');
         opt.value = model;
         opt.textContent = model;
         opt.title = model;
         modelSelect.appendChild(opt);
      });

      // Select current model if present, otherwise use provider's default
      if (currentModel && models.includes(currentModel)) {
         modelSelect.value = currentModel;
      } else {
         // Use default index for this provider, fall back to first model
         let defaultIdx;
         if (provider === 'claude') {
            defaultIdx = cloudModelLists.claudeDefaultIdx;
         } else if (provider === 'gemini') {
            defaultIdx = cloudModelLists.geminiDefaultIdx;
         } else if (provider === 'openrouter') {
            defaultIdx = cloudModelLists.openrouterDefaultIdx;
         } else {
            defaultIdx = cloudModelLists.openaiDefaultIdx;
         }
         // Ensure index is valid
         if (defaultIdx >= 0 && defaultIdx < models.length) {
            modelSelect.value = models[defaultIdx];
         } else {
            modelSelect.value = models[0];
         }
      }

      modelSelect.disabled = false;
      modelSelect.title = 'Select cloud model';
      setControlHint('model-hint', null);

      // An active switch (type or provider changed): the whole pick, in one message
      if (sendToSession && provider) {
         llmRuntimeState.model = modelSelect.value;
         setSessionLlm({ type: 'cloud', provider, model: modelSelect.value });
      }
   }

   /**
    * Update cloud model lists from config
    * @param {Object} config - Config object
    */
   function updateCloudModelLists(config) {
      // Extract model lists and default indices from config response
      if (config?.llm?.cloud) {
         const cloud = config.llm.cloud;
         cloudModelLists.openai = cloud.openai_models || [];
         cloudModelLists.claude = cloud.claude_models || [];
         cloudModelLists.gemini = cloud.gemini_models || [];
         cloudModelLists.openrouter = cloud.openrouter_models || [];
         cloudModelLists.openaiDefaultIdx = cloud.openai_default_model_idx || 0;
         cloudModelLists.claudeDefaultIdx = cloud.claude_default_model_idx || 0;
         cloudModelLists.geminiDefaultIdx = cloud.gemini_default_model_idx || 0;
         cloudModelLists.openrouterDefaultIdx = cloud.openrouter_default_model_idx || 0;
      }
   }

   /**
    * Extract global defaults from config for resetting new conversations
    * @param {Object} config - Config object
    */
   function extractGlobalDefaults(config) {
      if (!config) return;

      // LLM type (local/cloud)
      if (config.llm?.type) {
         globalDefaults.type = config.llm.type;
      }

      // Cloud provider: as saved, including none (a cleared one never lingers)
      if (config.llm?.cloud) {
         globalDefaults.provider = providerKey(config.llm.cloud.provider);
      }
      // Default models (resolve idx to model name)
      if (config.llm?.cloud) {
         const cloud = config.llm.cloud;
         const openaiModels = cloud.openai_models || [];
         const claudeModels = cloud.claude_models || [];
         const geminiModels = cloud.gemini_models || [];
         const openrouterModels = cloud.openrouter_models || [];
         const openaiIdx = cloud.openai_default_model_idx || 0;
         const claudeIdx = cloud.claude_default_model_idx || 0;
         const geminiIdx = cloud.gemini_default_model_idx || 0;
         const openrouterIdx = cloud.openrouter_default_model_idx || 0;

         globalDefaults.openai_model = openaiModels[openaiIdx] || openaiModels[0] || '';
         globalDefaults.claude_model = claudeModels[claudeIdx] || claudeModels[0] || '';
         globalDefaults.gemini_model = geminiModels[geminiIdx] || geminiModels[0] || '';
         globalDefaults.openrouter_model =
            openrouterModels[openrouterIdx] || openrouterModels[0] || '';
      }

      // Thinking mode (Claude/local) — normalize legacy "auto" to "enabled"
      if (config.llm?.thinking?.mode) {
         globalDefaults.thinking_mode = normalizeThinkingMode(config.llm.thinking.mode);
      }

      // Reasoning effort (OpenAI o-series/GPT-5)
      if (config.llm?.thinking?.reasoning_effort) {
         globalDefaults.reasoning_effort = config.llm.thinking.reasoning_effort;
      }
   }

   /**
    * Apply global defaults to conversation LLM controls
    * Called after config loads to set initial UI state
    */
   function applyGlobalDefaultsToControls() {
      conversationLlmState.thinking_mode = globalDefaults.thinking_mode;
      conversationLlmState.reasoning_effort = globalDefaults.reasoning_effort;
      renderReasoning(
         currentReasoningCaps(),
         globalDefaults.thinking_mode,
         globalDefaults.reasoning_effort
      );

      /* Display only.  A new server session already starts on these defaults,
       * and a new conversation's reset sends them; pushing them here would
       * overwrite a live session's reasoning on every page reload. */
   }

   /**
    * Update LLM controls from runtime state
    * @param {Object} runtime - Runtime state object
    */
   /**
    * Apply the session's reasoning from an llm_runtime / set_session_llm_response
    * payload: the values its model is actually sent, rendered from that model's
    * capabilities (both stamped by the server).
    */
   function applyRuntimeReasoning(runtime) {
      if (!runtime.thinking_mode && !runtime.reasoning_capabilities) return;
      /* The session's stored pick, when the server reports it. */
      if (runtime.thinking_mode_pick) {
         conversationLlmState.thinking_mode = runtime.thinking_mode_pick;
      }
      if (runtime.reasoning_effort_pick) {
         conversationLlmState.reasoning_effort = runtime.reasoning_effort_pick;
      }
      renderReasoning(
         runtime.reasoning_capabilities || currentReasoningCaps(),
         runtime.thinking_mode || conversationLlmState.thinking_mode,
         runtime.reasoning_effort || conversationLlmState.reasoning_effort
      );
   }

   function updateLlmControls(runtime) {
      llmRuntimeState = { ...llmRuntimeState, ...runtime };
      if (typeof DawnVision !== 'undefined') DawnVision.setLlmType(llmRuntimeState.type);
      updateFollowDefaultControl();

      const typeSelect = document.getElementById('llm-type-select');
      const providerSelect = document.getElementById('llm-provider-select');

      if (typeSelect) {
         typeSelect.value = runtime.type || 'cloud';
      }

      if (providerSelect) {
         fillCloudProviders(providerSelect, runtime.provider);
      }

      // Enable/disable provider selector based on LLM type
      if (providerSelect) {
         if (runtime.type === 'local') {
            showLocalDetecting(providerSelect);
         }
      }

      // Update model dropdown based on mode
      if (runtime.type === 'local') {
         // Request local models to populate dropdown
         requestLocalModels();
      } else {
         // Populate cloud models dropdown
         updateModelDropdownForCloud();
      }

      // The session's actual reasoning, rendered for its model.
      applyRuntimeReasoning(runtime);

      // Update collapsed mini bar summary if available
      if (typeof DAWN !== 'undefined' && DAWN.updateLlmMiniSummary) {
         DAWN.updateLlmMiniSummary();
      }
   }

   /**
    * Send LLM changes to session
    * @param {Object} changes - Changes to send
    */
   function setSessionLlm(changes) {
      if (typeof DawnWS === 'undefined' || !DawnWS.isConnected()) {
         console.error('WebSocket not connected');
         return;
      }
      // A pick of its own, from now (the server's reply confirms it)
      const picked =
         (changes.type && changes.type !== 'reset') || changes.provider || changes.model;
      if (picked && !changes.from_restore) {
         llmRuntimeState.follows_default = false;
         updateFollowDefaultControl();
      }

      DawnWS.send({
         type: 'set_session_llm',
         payload: changes,
      });
   }

   /**
    * Handle set_session_llm response from server
    * @param {Object} payload - Response payload
    */
   function handleSetSessionLlmResponse(payload) {
      pendingModelPick = null;
      // Clear loading state
      const llmGrid = document.getElementById('llm-controls-grid');
      if (llmGrid) {
         llmGrid.classList.remove('llm-syncing');
      }

      if (payload.success) {
         updateLlmControls(payload);
         /* The user's change was adjusted to what the model takes: say so, in
          * the controls' own words. */
         if (payload.reasoning_adjusted && typeof DawnToast !== 'undefined') {
            DawnToast.show(
               `${payload.model || 'This model'} doesn't offer that reasoning setting; ` +
                  `using ${DawnReasoning.summary()}.`,
               'info'
            );
         }
      } else {
         console.error('Failed to update session LLM:', payload.error);
         if (typeof DawnToast !== 'undefined') {
            DawnToast.show('Failed to switch LLM: ' + (payload.error || 'Unknown error'), 'error');
         }

         // Back to what the session has: the server's reply carries it
         if (payload.type) {
            updateLlmControls(payload);
         } else if (llmRuntimeState) {
            updateLlmControls(llmRuntimeState);
         }
      }
   }

   /**
    * Check if conversation LLM is locked
    * @returns {boolean} True if locked
    */
   function isConversationLlmLocked() {
      return conversationLlmState.locked;
   }

   // Export for settings module
   window.DawnSettingsLlm = {
      getLlmRuntimeState,
      getConversationLlmState,
      getGlobalDefaults,
      initLlmControls,
      setConversationLlmLocked,
      initConversationLlmControls,
      resetConversationLlmControls,
      applyConversationLlmSettings,
      getConversationLlmSettings,
      lockConversationLlmSettings,
      requestLocalModels,
      handleListLlmModelsResponse,
      updateModelDropdownForCloud,
      updateCloudModelLists,
      extractGlobalDefaults,
      applyGlobalDefaultsToControls,
      updateLlmControls,
      setSessionLlm,
      handleSetSessionLlmResponse,
      isConversationLlmLocked,
      setCurrentConversation,
      getPrivacyState,
      resendPendingPrivacy,
      setPrivacy,
      handleSetPrivateResponse,
      updatePrivacyToggleUI,
   };
})();
