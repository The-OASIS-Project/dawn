/**
 * DAWN Conversation Chips
 *
 * A reply can point at another conversation (or a message in it).  The reply's
 * text shows such a link as its words only (format.js); what opens it is a list
 * under the reply, one item per entry of the row's `conversation_refs` list,
 * which the server builds and re-checks each time it sends the row.  The list
 * is the only source: nothing here reads ids or titles from the rendered
 * reply, whose HTML the model shaped.  An item's label is the link's words,
 * and the conversation's title is always shown beside them, so words that
 * misdescribe their target show it.
 *
 * Wire (flag `conversation_refs`): an assistant row in load_conversation_response
 * and message_appended may carry
 *   conversation_refs: [{conversation_id, msg_id?, title, words?}]
 *
 * Usage:
 *   DawnConversationChip.setEnabled(bool)          // from the config frame's features
 *   DawnConversationChip.attach(entry, refs)       // under one reply's entry
 *   DawnConversationChip.attachToRow(id, refs)     // under the reply with that message id
 *   DawnConversationChip.rendered(convId)          // a load's render finished
 *   DawnConversationChip.loadFailed() → bool       // a load was refused
 *   DawnConversationChip.reset()                   // the connection dropped
 */
(function (global) {
   'use strict';

   const UNTITLED = 'Untitled conversation';
   // Long enough to find the marked message after the scroll ends, short
   // enough not to read as a lasting state.
   const MARK_MS = 4000;
   // A visual drawn after the render (a chart, an iframe) can push the target
   // down; one more look after this long puts it back in view.
   const SETTLE_MS = 600;
   // Movement below this is layout jitter, not a reason to scroll again.
   const SETTLE_SLACK_PX = 4;
   // "Already open" needs only a glance; the toast default is longer.
   const ACK_MS = 2500;
   // A title past this would wrap the toast to several lines; the list item
   // under the reply shows the whole title.
   const TOAST_TITLE_MAX = 80;

   const CHAT_ICON_SVG =
      '<svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" ' +
      'stroke-width="2" stroke-linecap="round" stroke-linejoin="round">' +
      '<path d="M21 15a2 2 0 0 1-2 2H7l-4 4V5a2 2 0 0 1 2-2h14a2 2 0 0 1 2 2z"/></svg>';
   const OPEN_ICON_SVG =
      '<svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" ' +
      'stroke-width="2" stroke-linecap="round" stroke-linejoin="round">' +
      '<path d="M5 12h14"/><path d="M13 6l6 6-6 6"/></svg>';

   let enabled = false;
   // The open this tab asked for, until its load renders or is refused:
   // {convId, msgId, title, back, from: {convId, msgId} | null}
   let pending = null;
   // The "Opened" toast whose Back is still offered: one at a time.
   let backToast = null;

   function isId(v) {
      return Number.isInteger(v) && v > 0;
   }

   function validRefs(refs) {
      if (!Array.isArray(refs)) return [];
      return refs.filter(
         (r) =>
            r &&
            typeof r === 'object' &&
            isId(r.conversation_id) &&
            (r.msg_id === undefined || r.msg_id === null || isId(r.msg_id)) &&
            typeof r.title === 'string' &&
            (r.words === undefined || r.words === null || typeof r.words === 'string')
      );
   }

   function iconSpan(className, svg) {
      const span = document.createElement('span');
      span.className = className;
      span.setAttribute('aria-hidden', 'true');
      span.innerHTML = svg; // a constant above, never server text
      return span;
   }

   function textSpan(tag, className, text) {
      const el = document.createElement(tag);
      el.className = className;
      el.textContent = text;
      return el;
   }

   /**
    * @param {object} ref - one checked list entry
    * @param {HTMLElement} entry - the reply holding the item (Back returns to it)
    */
   function createItem(ref, entry) {
      const title = ref.title || UNTITLED;
      const words = ref.words || '';
      const chip = document.createElement('button');
      chip.type = 'button';
      chip.className = 'transcript-doc-chip conversation-ref-chip';
      const text = document.createElement('span');
      text.className = 'conversation-ref-text';
      // The words lead; the title is always shown with them.  Without words,
      // the title leads and the second line says only where it opens.
      const main = textSpan('bdi', '', words || title);
      const dest = document.createElement('span');
      dest.className = 'conversation-ref-dest';
      let destName;
      if (words) {
         const at = ref.msg_id ? ' · at a message' : '';
         dest.append('Chat: ', textSpan('bdi', '', title), at); // strings become text nodes
         destName = 'Chat: ' + title + (ref.msg_id ? ', at a message' : '');
      } else {
         dest.textContent = destName = ref.msg_id ? 'At a message' : 'Whole conversation';
      }
      text.appendChild(main);
      text.appendChild(dest);
      // Both lines, in order, as the name a screen reader or voice control uses.
      chip.setAttribute('aria-label', (words || title) + '. ' + destName);
      chip.appendChild(iconSpan('transcript-doc-icon', CHAT_ICON_SVG));
      chip.appendChild(text);
      chip.appendChild(iconSpan('transcript-doc-download', OPEN_ICON_SVG));
      chip.addEventListener('click', () => open(ref, entry));
      const li = document.createElement('li');
      li.appendChild(chip);
      return li;
   }

   /** One list of items under a reply's text; a reply that has one keeps it. */
   function attach(entry, refs) {
      if (!enabled || !entry || entry.querySelector('.conversation-ref-container')) return;
      const list = validRefs(refs);
      if (list.length === 0) return;
      const ul = document.createElement('ul');
      ul.className = 'conversation-ref-container';
      // Explicit: some browsers drop a list's role once its markers are hidden.
      ul.setAttribute('role', 'list');
      ul.setAttribute('aria-label', 'Linked conversations');
      list.forEach((ref) => ul.appendChild(createItem(ref, entry)));
      // After the text, ahead of what trails it (the "Stopped" label), whichever
      // of the two arrives first: a reload and a live reply add them in
      // different orders.
      entry.insertBefore(ul, entry.querySelector(':scope > .transcript-stopped'));
   }

   function attachToRow(msgId, refs) {
      // Most rows link nothing: skip the transcript search for them.
      if (!enabled || !Array.isArray(refs) || refs.length === 0 || msgId == null) return;
      const t = DawnElements.transcript;
      if (!t) return;
      attach(
         t.querySelector('.transcript-entry.assistant[data-message-id="' + String(msgId) + '"]'),
         refs
      );
   }

   function dismissBackToast() {
      if (backToast) backToast.dismiss();
      backToast = null;
   }

   function open(ref, entry) {
      if (typeof DawnWS === 'undefined' || !DawnWS.isConnected()) {
         DawnToast.show('Not connected', 'error');
         return;
      }
      const target = ref.conversation_id;
      const active = DawnHistory.getActiveConversationId();
      // Already here: reloading would discard a reply still streaming.
      if (active && String(active) === String(target)) {
         showInPlace(ref.msg_id || 0);
         return;
      }
      // A second click on the way: the first load's render would take the
      // pending scroll and leave this one at the bottom.
      if (pending && String(pending.convId) === String(target)) return;
      dismissBackToast();
      stashDraft(active);
      const fromMsg = entry ? Number(entry.getAttribute('data-message-id')) : 0;
      pending = {
         convId: target,
         msgId: ref.msg_id || 0,
         title: ref.title || UNTITLED,
         back: false,
         // Back returns to the reply that held the chip.
         from: active ? { convId: active, msgId: isId(fromMsg) ? fromMsg : 0 } : null,
      };
      DawnHistory.loadConversation(target);
   }

   // A chip for the conversation on screen: go to its message, or, with none
   // named (or none shown), say it is this one rather than move the view.
   function showInPlace(msgId) {
      const target = msgId ? findMessage(msgId) : null;
      if (target) {
         markAndFocus(target);
      } else {
         DawnToast.show('Already in this conversation', 'info', ACK_MS);
      }
   }

   // What is typed belongs to the conversation on screen: put it aside before
   // a link leaves it, and give it back when that conversation is shown again
   // or the open comes to nothing.
   function stashDraft(convId) {
      if (window.DawnConversationDrafts) DawnConversationDrafts.stash(convId);
   }

   function restoreDraft(convId) {
      if (window.DawnConversationDrafts) DawnConversationDrafts.restore(convId);
   }

   function goBack(from) {
      if (typeof DawnWS === 'undefined' || !DawnWS.isConnected()) return;
      if (pending && String(pending.convId) === String(from.convId)) return;
      stashDraft(DawnHistory.getActiveConversationId());
      pending = { convId: from.convId, msgId: from.msgId, title: '', back: true, from: null };
      DawnHistory.loadConversation(from.convId);
   }

   // The message with that id, or the next one shown when it isn't (a tool row,
   // a hidden one): ids grow through a conversation.
   function findMessage(msgId) {
      const t = DawnElements.transcript;
      if (!t) return null;
      for (const el of t.querySelectorAll('[data-message-id]')) {
         if (Number(el.getAttribute('data-message-id')) >= msgId && el.getClientRects().length) {
            return el;
         }
      }
      return null;
   }

   function reduceMotion() {
      return window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches;
   }

   // Where the element sits in the transcript's scrolled content, whatever
   // the current scroll: it changes only when something above it grows.
   function contentTop(el, t) {
      return el.getBoundingClientRect().top - t.getBoundingClientRect().top + t.scrollTop;
   }

   function markAndFocus(target) {
      const t = DawnElements.transcript;
      const behavior = reduceMotion() ? 'auto' : 'smooth';
      target.scrollIntoView({ block: 'center', behavior });
      target.classList.add('conversation-ref-target');
      setTimeout(() => target.classList.remove('conversation-ref-target'), MARK_MS);
      if (!target.hasAttribute('tabindex')) target.setAttribute('tabindex', '-1');
      target.focus({ preventScroll: true });
      if (!t) return;
      const top = contentTop(target, t);
      setTimeout(() => {
         if (target.isConnected && Math.abs(contentTop(target, t) - top) > SETTLE_SLACK_PX) {
            target.scrollIntoView({ block: 'center', behavior });
         }
      }, SETTLE_MS);
   }

   // Opened with no message named: focus the last message, where the load left
   // the view, so a screen reader reads one message and not the transcript.
   function focusLastMessage() {
      const t = DawnElements.transcript;
      if (!t) return;
      const entries = t.querySelectorAll('.transcript-entry[data-message-id]');
      const last = entries.length ? entries[entries.length - 1] : null;
      if (!last) return;
      if (!last.hasAttribute('tabindex')) last.setAttribute('tabindex', '-1');
      last.focus({ preventScroll: true });
   }

   /** Called once the render of a load finished (and no newer load started). */
   function rendered(convId) {
      restoreDraft(convId);
      // Any other render is a load asked for elsewhere, or an earlier click's:
      // forget ours, so it can't be taken for a later open of that conversation.
      const p = pending;
      pending = null;
      if (!p || String(p.convId) !== String(convId)) return;
      // After the load's own scroll to the bottom, and after layout.
      requestAnimationFrame(() => {
         const target = p.msgId ? findMessage(p.msgId) : null;
         if (target) markAndFocus(target);
         else focusLastMessage();
      });
      if (p.back) return;
      const shown =
         p.title.length > TOAST_TITLE_MAX ? p.title.slice(0, TOAST_TITLE_MAX) + '…' : p.title;
      const from = p.from;
      if (!from) {
         DawnToast.show("Opened '" + shown + "'", 'info');
         return;
      }
      // Back is the only way back to the reply, so it stays until dismissed.
      const toast = DawnToast.show("Opened '" + shown + "'", 'info', 0, {
         actions: [
            {
               label: 'Back',
               onClick: () => {
                  dismissBackToast();
                  goBack(from);
               },
            },
         ],
         onDismiss: () => {
            if (backToast === toast) backToast = null;
         },
      });
      backToast = toast;
   }

   /** A load was refused: when it was ours, say so here and keep the view. */
   function loadFailed() {
      if (!pending) return false;
      pending = null;
      restoreDraft(DawnHistory.getActiveConversationId());
      DawnToast.show('That conversation is no longer available', 'error');
      return true;
   }

   /** The connection dropped: no load asked for here can still answer. */
   function reset() {
      if (pending) restoreDraft(DawnHistory.getActiveConversationId());
      pending = null;
   }

   function setEnabled(on) {
      enabled = !!on;
   }

   global.DawnConversationChip = { setEnabled, attach, attachToRow, rendered, loadFailed, reset };
})(window);
