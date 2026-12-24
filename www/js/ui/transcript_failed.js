/*
 * DAWN Failed Turns (DawnTranscriptFailed)
 *
 * A question whose turn ended with no reply the user didn't stop: the line
 * under it, the thinking a wordless ending left, and the live `turn_failed`
 * frame that replaces the turn's stand-ins (its error entry, the empty-reply
 * notice) with that line.
 *
 * Kept apart from transcript.js (over the JS file-size limit).
 */
(function (global) {
   'use strict';

   // The line under a question whose turn ended with no reply, by its reason.
   const FAILED_TEXT = {
      unavailable: "No reply: couldn't reach the model, try again",
      error: 'No reply: the request failed',
      no_reply: 'ended without answering',
   };

   // What stands in for a turn's mark until turn_failed arrives.
   const STAND_IN_CLASS = 'transcript-turn-stand-in';

   /**
    * Mark a user entry as a question whose turn ended with no reply: a line
    * under it naming why.  Idempotent.
    * @param {HTMLElement} entry - The user's .transcript-entry
    * @param {{reason: string}} failed - The row's `failed` (or a turn_failed payload)
    */
   function markFailed(entry, failed) {
      if (!entry || !failed || !FAILED_TEXT[failed.reason]) return;
      if (entry.querySelector('.transcript-failed')) return;
      const line = document.createElement('div');
      line.className = 'transcript-failed';
      line.textContent =
         failed.reason === 'no_reply'
            ? `No reply: ${DawnFormat.assistantName()} ${FAILED_TEXT.no_reply}`
            : FAILED_TEXT[failed.reason];
      entry.appendChild(line);
   }

   /**
    * The thinking a wordless ending left (a `failed.reasoning` object), as the
    * block a reply's thinking is shown in, or null when it holds none.
    */
   function failedThinkingBlock(reasoning) {
      return DawnTranscript.blockFromReasoning(reasoning);
   }

   /**
    * The newest user entry whose @p attr is @p value (the question, not a
    * later chip row), or null.
    */
   function lastUserEntry(attr, value) {
      const transcript = DawnElements.transcript;
      if (!transcript) return null;
      const all = transcript.querySelectorAll(
         `.transcript-entry.user[${attr}="${CSS.escape(String(value))}"]`
      );
      return all.length > 0 ? all[all.length - 1] : null;
   }

   // The newest entry matching @p selector, or null.
   function lastEntry(selector) {
      const all = DawnElements.transcript ? DawnElements.transcript.querySelectorAll(selector) : [];
      return all.length > 0 ? all[all.length - 1] : null;
   }

   /**
    * The turn's own question echo just rendered: name it by the turn's
    * client_ref, so turn_failed finds it even before it has a message id.
    */
   function tagTurnQuestion(clientRef) {
      if (typeof clientRef !== 'string' || !clientRef) return;
      const entry = lastEntry('.transcript-entry.user:not(.turn-wait-entry)');
      if (entry) entry.setAttribute('data-client-ref', clientRef);
   }

   /**
    * The newest @p role entry just rendered (the turn's error, or its
    * empty-reply notice) stands in for its turn until turn_failed marks it.
    * @param {string} role - 'system' or 'assistant'
    */
   function tagTurnStandIn(role) {
      const entry = lastEntry(`.transcript-entry.${role}`);
      if (entry) entry.classList.add(STAND_IN_CLASS);
   }

   /**
    * Handle a `turn_failed` frame: the question of a turn that ended with no
    * reply is marked, and what stood in for the mark in this tab gives way.
    * @param {Object} payload - {conversation_id, message_id, reason, client_ref?}
    */
   function handleTurnFailed(payload) {
      if (!payload || typeof DawnHistory === 'undefined') return;
      const active = DawnHistory.getActiveConversationId
         ? DawnHistory.getActiveConversationId()
         : null;
      if (active == null || String(active) !== String(payload.conversation_id)) return;
      let entry = null;
      if (typeof payload.client_ref === 'string' && payload.client_ref) {
         entry = lastUserEntry('data-client-ref', payload.client_ref);
      }
      if (!entry && payload.message_id != null) {
         entry = lastUserEntry('data-message-id', payload.message_id);
      }
      if (!entry) return;
      if (payload.message_id != null && !entry.hasAttribute('data-message-id')) {
         entry.setAttribute('data-message-id', String(payload.message_id));
      }
      // The turn's entries run to the next question.
      for (let el = entry.nextElementSibling; el && !el.classList.contains('user'); ) {
         const next = el.nextElementSibling;
         if (el.classList.contains(STAND_IN_CLASS)) el.remove();
         el = next;
      }
      markFailed(entry, payload);
   }

   global.DawnTranscriptFailed = {
      markFailed: markFailed,
      failedThinkingBlock: failedThinkingBlock,
      lastUserEntry: lastUserEntry,
      tagTurnQuestion: tagTurnQuestion,
      tagTurnStandIn: tagTurnStandIn,
      handleTurnFailed: handleTurnFailed,
   };
})(window);
