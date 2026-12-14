/*
 * DAWN Memory: what a forget did, and the review of what it kept
 * (DawnMemoryForgetReview)
 *
 * Forgetting a fact takes the copies in its words; memories only similar to it
 * stay, and the server lists them (delete_memory_fact_response "near").  The
 * forget's toast says it all in one line, with a Review action when similar
 * memories are left; the dialog lists them, each with its own Forget, sent
 * with no_near so that forget lists none of its own.  Its own module because
 * memory.js is over the JS file-size limit; memory.js only hands it each
 * response.
 */
(function () {
   'use strict';

   /* A toast that names memories brought back stays long enough to read; one
    * that offers a review stays until dismissed, the only way to its list. */
   const LONG_TOAST_MS = 8000;
   const STAYS = 0; /* DawnToast: no auto-dismiss */
   const TOAST_MS_PER_CHAR = 60; /* reading time for a long one */
   const QUOTE_CHARS = 80; /* a memory quoted in the toast */
   const LABEL_CHARS = 60; /* a memory named in a button's label */

   const pending = new Set(); /* fact ids a Forget was sent for from the dialog */
   const gone = new Set(); /* fact ids forgotten since the page loaded: never listed again */
   let escToken = null;
   let trigger = null;
   let trapCleanup = null;
   let more = 0; /* similar memories the server didn't list */

   function el(id) {
      return document.getElementById(id);
   }

   function connected() {
      return typeof DawnWS !== 'undefined' && DawnWS.isConnected();
   }

   /* @p text cut to @p max characters, never inside one (a surrogate pair). */
   function shorten(text, max) {
      const chars = Array.from(String(text || ''));
      return chars.length > max ? chars.slice(0, max).join('') + '…' : chars.join('');
   }

   function plural(n, one, many) {
      return `${n} ${n === 1 ? one : many}`;
   }

   /* The toast's one line: what went, what is current again, what stays. */
   function summary(payload, near) {
      const copies = payload.copies || 0;
      const parts = [
         copies === 0
            ? 'Forgotten.'
            : `Forgotten, with ${plural(copies, 'copy', 'copies')} in the same words.`,
      ];
      /* Forgetting a value brings back the one it had replaced: say which. */
      const back = Array.isArray(payload.restored) ? payload.restored : [];
      const count = Math.max(back.length, payload.restored_count || 0);
      if (back.length > 0) {
         const quoted = back.map((t) => `"${shorten(t, QUOTE_CHARS)}"`).join(', ');
         const rest = count > back.length ? ` and ${count - back.length} more` : '';
         parts.push(
            count === 1
               ? `${quoted} is current again.`
               : `These are current again: ${quoted}${rest}.`
         );
      }
      /* The count past the list is the server's estimate. */
      const similar = near.length + (payload.near_more || 0);
      if (similar > 0) {
         parts.push(
            (payload.near_more > 0 ? 'About ' : '') +
               `${plural(similar, 'similar memory is', 'similar memories are')} still stored.`
         );
      }
      return parts.join(' ');
   }

   function setStatus() {
      const body = el('memory-forget-review-body');
      const left = body ? body.querySelectorAll('.memory-item').length : 0;
      const status = el('memory-forget-review-status');
      if (!status) return;
      status.textContent =
         plural(left, 'similar memory', 'similar memories') +
         ' still stored' +
         (more > 0 ? `, and about ${more} more not shown` : '') +
         '.';
   }

   function renderRow(f) {
      const item = document.createElement('div');
      item.className = 'memory-item fact';
      item.setAttribute('role', 'listitem');
      item.dataset.factId = String(f.id);

      const header = document.createElement('div');
      header.className = 'memory-item-header';
      const text = document.createElement('div');
      text.className = 'memory-item-text';
      text.textContent = f.text || '';
      const forget = document.createElement('button');
      forget.type = 'button';
      forget.className = 'btn-danger-small memory-forget-review-forget';
      forget.dataset.factId = String(f.id);
      forget.textContent = 'Forget';
      forget.setAttribute('aria-label', 'Forget: ' + shorten(f.text, LABEL_CHARS));
      header.appendChild(text);
      header.appendChild(forget);
      item.appendChild(header);

      /* How it was learned, as the Facts list shows it ("told, outside"). */
      if (f.kind) {
         const meta = document.createElement('div');
         meta.className = 'memory-item-meta';
         const kind = document.createElement('span');
         kind.className = 'memory-item-source';
         kind.textContent = f.kind;
         meta.appendChild(kind);
         item.appendChild(meta);
      }
      return item;
   }

   function open(items, notShown) {
      const modal = el('memory-forget-review-modal');
      const body = el('memory-forget-review-body');
      /* The list is the one its forget returned: leave out what went since. */
      const left = items.filter((f) => !gone.has(String(f.id)));
      if (!modal || !body || left.length === 0) return;
      body.textContent = '';
      left.forEach((f) => body.appendChild(renderRow(f)));
      more = notShown;
      setStatus();
      if (!modal.classList.contains('hidden')) return;
      trigger = document.activeElement;
      modal.classList.remove('hidden');
      const M = window.DawnSettingsModals;
      if (trapCleanup) trapCleanup();
      trapCleanup = M && typeof M.trapFocus === 'function' ? M.trapFocus(modal) : null;
      if (escToken === null && typeof DawnEscStack !== 'undefined') {
         escToken = DawnEscStack.register(() => {
            close();
            return true;
         });
      }
      /* Not on a Forget: a held Enter on Review would repeat into it. */
      const closeBtn = el('memory-forget-review-close');
      if (closeBtn) closeBtn.focus();
   }

   function close() {
      const modal = el('memory-forget-review-modal');
      if (modal) modal.classList.add('hidden');
      if (trapCleanup) {
         trapCleanup();
         trapCleanup = null;
      }
      if (escToken !== null && typeof DawnEscStack !== 'undefined') {
         DawnEscStack.unregister(escToken);
         escToken = null;
      }
      /* The toast that opened it is gone by now: back to the panel's search,
       * or, with the panel closed (the toast outlives it), to its button. */
      const search = el('memory-search-input');
      const back =
         trigger && trigger.isConnected && typeof trigger.focus === 'function'
            ? trigger
            : search && search.offsetParent !== null
              ? search
              : el('memory-btn');
      if (back) back.focus();
      trigger = null;
   }

   function rowOf(body, id) {
      return body.querySelector(`.memory-item[data-fact-id="${id}"]`);
   }

   /* A Forget sent from here came back: its row leaves on success, with the
    * rows of the copies that went with it, the keyboard kept near; an empty
    * list closes the dialog. */
   function settleRow(payload) {
      const body = el('memory-forget-review-body');
      const row = body && rowOf(body, payload.fact_id);
      if (!row) return;
      if (!payload.success) {
         const btn = row.querySelector('.memory-forget-review-forget');
         if (btn) btn.disabled = false;
         return;
      }
      /* More copies went than the reply names: which rows are still stored
       * is unknown, and a row for one that went would only fail. */
      const named = Array.isArray(payload.copy_ids) ? payload.copy_ids : [];
      if ((payload.copies || 0) > named.length) {
         close();
         return;
      }
      const copies = named.map((id) => rowOf(body, id)).filter(Boolean);
      const focused = document.activeElement;
      const wasHere =
         !focused ||
         focused === document.body ||
         row.contains(focused) ||
         copies.some((r) => r.contains(focused));
      const usable = (r) => {
         const b = r && !copies.includes(r) && r.querySelector('.memory-forget-review-forget');
         return b && !b.disabled ? b : null;
      };
      const target = usable(row.nextElementSibling) || usable(row.previousElementSibling);
      row.remove();
      copies.forEach((r) => r.remove());
      if (!body.querySelector('.memory-item')) {
         close();
         return;
      }
      setStatus();
      const next = target || el('memory-forget-review-close');
      if (wasHere && next) next.focus();
   }

   /** Every delete_memory_fact_response: the toast for one that worked, and
    *  the dialog's row for one sent from it. */
   function handleResponse(payload) {
      if (!payload || payload.fact_id == null) return;
      if (payload.success) {
         gone.add(String(payload.fact_id));
         (Array.isArray(payload.copy_ids) ? payload.copy_ids : []).forEach((id) =>
            gone.add(String(id))
         );
      }
      if (pending.delete(String(payload.fact_id))) settleRow(payload);
      if (!payload.success || typeof DawnToast === 'undefined') return;
      const near = Array.isArray(payload.near) ? payload.near : [];
      const text = summary(payload, near);
      if (near.length === 0) {
         const long = (payload.restored_count || 0) > 0;
         DawnToast.show(
            text,
            'success',
            long ? Math.max(LONG_TOAST_MS, TOAST_MS_PER_CHAR * text.length) : undefined
         );
         return;
      }
      /* Review takes its toast with it: pressed again, it would list rows the
       * dialog has since dropped. */
      const toast = DawnToast.show(text, 'success', STAYS, {
         actions: [
            {
               label: 'Review',
               onClick: () => {
                  if (toast && typeof toast.dismiss === 'function') toast.dismiss();
                  open(near, payload.near_more || 0);
               },
            },
         ],
      });
   }

   function init() {
      const closeBtn = el('memory-forget-review-close');
      if (closeBtn) closeBtn.addEventListener('click', close);
      const modal = el('memory-forget-review-modal');
      if (modal) {
         modal.addEventListener('click', (e) => {
            if (e.target === modal) close();
         });
      }
      const body = el('memory-forget-review-body');
      if (body) {
         body.addEventListener('click', (e) => {
            const btn = e.target.closest('.memory-forget-review-forget');
            if (!btn || btn.disabled) return;
            const id = Number(btn.dataset.factId);
            if (!Number.isFinite(id) || id <= 0) return;
            if (!connected()) {
               if (typeof DawnToast !== 'undefined') {
                  DawnToast.show('Not connected; try again in a moment', 'error');
               }
               return;
            }
            btn.disabled = true;
            pending.add(String(id));
            DawnWS.send({ type: 'delete_memory_fact', payload: { fact_id: id, no_near: true } });
         });
      }
   }

   if (document.readyState === 'loading') {
      document.addEventListener('DOMContentLoaded', init);
   } else {
      init();
   }

   /* The connection came back: a Forget whose answer was lost with the old one
    * would stay disabled for good.  Its row is usable again; pressed again, a
    * memory that did go answers "not found" and the row stays for a retry. */
   function handleReconnect() {
      pending.clear();
      const body = el('memory-forget-review-body');
      if (!body) return;
      body.querySelectorAll('.memory-forget-review-forget').forEach((btn) => {
         btn.disabled = false;
      });
   }

   window.DawnMemoryForgetReview = { handleResponse, handleReconnect, close };
})();
