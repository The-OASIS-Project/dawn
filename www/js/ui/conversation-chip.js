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
 *   DawnConversationChip.activeChanged(convId)     // the conversation on screen changed
 *   DawnConversationChip.deleted(convId)           // a conversation was deleted
 *   DawnConversationChip.reset()                   // the connection dropped
 *
 * While the conversation on screen is one a link opened, a bar above the
 * transcript offers the way back to the reply that held the link.  It lasts
 * until the view leaves that conversation by any route; a reload of the same
 * conversation keeps it.  The message a link opened at (or Back returned to)
 * stays marked the same way, one message at a time.
 */
(function (global) {
   'use strict';

   const UNTITLED = 'Untitled conversation';
   // The bar's name for an origin the conversation list doesn't hold (a search
   // narrowed it, or it hasn't been fetched yet).
   const UNKNOWN_ORIGIN = 'previous chat';
   // A visual drawn after the render (a chart, an iframe) can push the target
   // down; one more look after this long puts it back in view.
   const SETTLE_MS = 600;
   // Movement below this is layout jitter, not a reason to scroll again.
   const SETTLE_SLACK_PX = 4;
   // "Already open" needs only a glance; the toast default is longer.
   const ACK_MS = 2500;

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
   // {convId, msgId, back, from: {convId, msgId, title} | null}
   let pending = null;
   // The Back bar's DOM (built once) and what it offers while shown:
   // {convId: the conversation a link opened, from: {convId, msgId, title}}
   let barEls = null;
   let bar = null;
   // The one marked message: {convId, msgId, el}
   let mark = null;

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
      stashDraft(active);
      const fromMsg = entry ? Number(entry.getAttribute('data-message-id')) : 0;
      pending = {
         convId: target,
         msgId: ref.msg_id || 0,
         back: false,
         // Back returns to the reply that held the chip.
         from: active
            ? { convId: active, msgId: isId(fromMsg) ? fromMsg : 0, title: titleOf(active) }
            : null,
      };
      DawnHistory.loadConversation(target);
   }

   // A chip for the conversation on screen: go to its message, or, with none
   // named (or none shown), say it is this one rather than move the view.
   function showInPlace(msgId) {
      const target = msgId ? findMessage(msgId) : null;
      if (target) {
         markAndFocus(target, DawnHistory.getActiveConversationId());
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

   // The bar stays until the load answers: the view changing removes it, a
   // refusal removes it with a word, a dropped connection leaves it to retry.
   function goBack() {
      if (!bar) return;
      const from = bar.from;
      if (typeof DawnWS === 'undefined' || !DawnWS.isConnected()) {
         DawnToast.show('Not connected', 'error');
         return;
      }
      if (pending && String(pending.convId) === String(from.convId)) return;
      stashDraft(DawnHistory.getActiveConversationId());
      pending = { convId: from.convId, msgId: from.msgId, back: true, from: null };
      DawnHistory.loadConversation(from.convId);
   }

   // A conversation's title as the sidebar list shows it, or '' when the list
   // doesn't hold it.
   function titleOf(convId) {
      const el = document.querySelector(
         '.history-item[data-conv-id="' + CSS.escape(String(convId)) + '"] .history-item-title-text'
      );
      return el ? el.textContent.trim() : '';
   }

   // Built once, just above the transcript: outside its scroll, so it stays in
   // view, and outside what a load clears, so a reload of the same
   // conversation keeps it.  The live region stays in the page while the row
   // is hidden, so the text put in it when the bar appears is announced.
   function ensureBar() {
      if (barEls) return barEls;
      const t = DawnElements.transcript;
      if (!t || !t.parentNode) return null;
      const wrap = document.createElement('div');
      wrap.className = 'conversation-back';
      const row = document.createElement('div');
      row.className = 'conversation-back-bar';
      row.hidden = true;
      const back = document.createElement('button');
      back.type = 'button';
      back.className = 'conversation-back-btn';
      back.appendChild(textSpan('span', 'conversation-back-arrow', '\u2190'));
      back.lastChild.setAttribute('aria-hidden', 'true');
      back.appendChild(textSpan('span', 'conversation-back-label', ''));
      back.addEventListener('click', goBack);
      const close = document.createElement('button');
      close.type = 'button';
      close.className = 'dawn-dialog-close conversation-back-close';
      close.setAttribute('aria-label', 'Dismiss the back link');
      close.textContent = '\u00d7';
      close.addEventListener('click', hideBar);
      const live = document.createElement('div');
      live.className = 'sr-only';
      live.setAttribute('role', 'status');
      row.appendChild(back);
      row.appendChild(close);
      wrap.appendChild(row);
      wrap.appendChild(live);
      t.parentNode.insertBefore(wrap, t);
      barEls = { row, back, label: back.lastChild, live };
      return barEls;
   }

   function showBar(convId, from) {
      const els = ensureBar();
      if (!els) return;
      // The list as it is now: the load just rendered it, and an origin created
      // moments before the click may have its title only by now.
      const title = titleOf(from.convId) || from.title || UNKNOWN_ORIGIN;
      bar = { convId, from };
      // The label's text is the whole title (only drawn cut), so it is the
      // button's name as well; the tooltip shows it whole to the pointer.
      els.label.textContent = 'Back to ' + title;
      els.back.title = 'Back to ' + title;
      els.row.hidden = false;
      // A frame later, so the region's change is seen as one.
      requestAnimationFrame(() => {
         if (bar) els.live.textContent = 'Back to ' + title + ' is above the conversation.';
      });
   }

   function hideBar() {
      bar = null;
      if (!barEls) return;
      // Focus on the bar would be lost with it: hand it to the transcript.
      const hadFocus = barEls.row.contains(document.activeElement);
      barEls.row.hidden = true;
      barEls.live.textContent = '';
      if (hadFocus && DawnElements.transcript) {
         const t = DawnElements.transcript;
         if (!t.hasAttribute('tabindex')) t.setAttribute('tabindex', '-1');
         t.focus({ preventScroll: true });
      }
   }

   function clearMark() {
      if (mark && mark.el) mark.el.classList.remove('conversation-ref-target');
      mark = null;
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

   function markAndFocus(target, convId) {
      const t = DawnElements.transcript;
      const behavior = reduceMotion() ? 'auto' : 'smooth';
      target.scrollIntoView({ block: 'center', behavior });
      clearMark();
      target.classList.add('conversation-ref-target');
      mark = { convId, msgId: Number(target.getAttribute('data-message-id')), el: target };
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
      // A render that finished after the view moved on (a new chat begun while
      // it drew): nothing here belongs on screen.
      if (String(DawnHistory.getActiveConversationId() || '') !== String(convId)) {
         pending = null;
         return;
      }
      restoreDraft(convId);
      // Any other render is a load asked for elsewhere, or an earlier click's:
      // forget ours, so it can't be taken for a later open of that conversation.
      const p = pending;
      pending = null;
      if (!p || String(p.convId) !== String(convId)) {
         // The same conversation drawn again (a reconnect, new messages): its
         // marked message is a new element now.
         if (mark && String(mark.convId) === String(convId)) {
            // That very message, not the next one shown: a mark on another
            // message would point at the wrong thing.
            const t = DawnElements.transcript;
            const el = t ? t.querySelector('[data-message-id="' + String(mark.msgId) + '"]') : null;
            if (el) el.classList.add('conversation-ref-target');
            mark.el = el;
         }
         return;
      }
      // After the load's own scroll to the bottom, and after layout.
      requestAnimationFrame(() => {
         const target = p.msgId ? findMessage(p.msgId) : null;
         if (target) markAndFocus(target, convId);
         else focusLastMessage();
      });
      if (!p.back && p.from) showBar(convId, p.from);
   }

   /** A load was refused: when it was ours, say so here and keep the view. */
   function loadFailed() {
      if (!pending) return false;
      const back = pending.back;
      pending = null;
      if (back) hideBar();
      restoreDraft(DawnHistory.getActiveConversationId());
      DawnToast.show('That conversation is no longer available', 'error');
      return true;
   }

   /** The conversation on screen changed (or none is): what belonged to the last one goes. */
   function activeChanged(convId) {
      const key = String(convId || '');
      if (bar && String(bar.convId) !== key) hideBar();
      if (mark && String(mark.convId) !== key) clearMark();
   }

   /** A conversation was deleted: a Back to it would only be refused. */
   function deleted(convId) {
      if (bar && String(bar.from.convId) === String(convId)) hideBar();
   }

   /** The connection dropped: no load asked for here can still answer. */
   function reset() {
      if (pending) restoreDraft(DawnHistory.getActiveConversationId());
      pending = null;
   }

   function setEnabled(on) {
      enabled = !!on;
   }

   global.DawnConversationChip = {
      setEnabled,
      attach,
      attachToRow,
      rendered,
      loadFailed,
      activeChanged,
      deleted,
      reset,
   };
})(window);
