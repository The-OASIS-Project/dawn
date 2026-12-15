/**
 * DAWN Memory — Replace my memory with a file
 *
 * A complete DAWN export (version 2) can replace the user's memory instead of
 * adding to it: everything there now is removed and the file put in its
 * place, in one step on the daemon, which first keeps a copy of what was
 * there for a few days.  Putting that copy back is a Replace too, and keeps a
 * copy of its own.  This module owns what is Replace's own in the Import
 * dialog: telling a complete export from its first bytes (so Add / Replace is
 * offered before the preview), the choice itself, the report's section (what
 * is removed, what a Replace costs beyond the counts, the copy), the one
 * confirm before it runs, the line in the dialog saying a copy is kept, and
 * "Download what was there" (GET /api/memory/export/saved) and "Put it back"
 * (the import with from=saved).  memory_import.js runs the requests (attach()
 * gives this module its hooks); all text is set with textContent.
 *
 * Loaded before memory_import_report.js and memory_import.js.
 */
(function () {
   'use strict';

   /* Bytes read from a chosen file to see what it is (the export writes its
    * format and version on the first line). */
   const SNIFF_BYTES = 4096;
   /* Days a copy is kept, until a reply says (MEMORY_EXPORT_SAVED_DAYS). */
   const SAVED_DAYS_FALLBACK = 7;
   const DAY_MS = 86400000;

   const PROGRESS_REPLACE = 'Replacing your memory… this takes a few seconds.';
   const PROGRESS_PUT_BACK = 'Putting back what was there… this takes a few seconds.';

   /* The daemon advertises Replace (feature memory_replace). */
   let enabled = false;
   /* The copy kept of what was there before the last Replace: {at, until}
    * (epoch s), or null. */
   let savedCopy = null;
   let savedDays = SAVED_DAYS_FALLBACK;
   /* memory_import.js's hooks (attach). */
   let host = null;

   function el(tag, className, text) {
      const node = document.createElement(tag);
      if (className) node.className = className;
      if (text !== undefined) node.textContent = text;
      return node;
   }

   function byId(id) {
      return document.getElementById(id);
   }

   function plural(n, one, many) {
      return `${n.toLocaleString()} ${n === 1 ? one : many}`;
   }

   function dateOf(epochSec) {
      return new Date(epochSec * 1000).toLocaleDateString(undefined, {
         year: 'numeric',
         month: 'long',
         day: 'numeric',
      });
   }

   /* What a Replace removes, kind by kind, in the order shown. */
   const REMOVED = [
      ['facts', 'fact', 'facts'],
      ['preferences', 'preference', 'preferences'],
      ['entities', 'person or thing', 'people and things'],
      ['relations', 'link', 'links'],
      ['summaries', 'conversation summary', 'conversation summaries'],
      ['contacts', 'contact', 'contacts'],
   ];

   /* What a Replace costs beyond the counts: listed under the preview; the
    * search item is said after it too (COST_SEARCH_AFTER). */
   const COST_SEARCH =
      'For a few minutes, search matches words only, until DAWN has worked out the meanings again.';
   const COST_SEARCH_AFTER =
      'For the next few minutes, search matches words only, until DAWN has worked out the ' +
      'meanings again.';
   const COSTS = [
      COST_SEARCH,
      'The Learned tab is emptied, so what DAWN learned from past conversations can no longer ' +
         'be undone there.',
      "Forgetting a conversation later won't remove memories that came from it.",
      'Your profile, settings, notes and conversations are not touched.',
   ];

   function removedTotal(p) {
      const r = p.replace?.removes || {};
      return REMOVED.reduce((n, [key]) => n + (r[key] || 0), 0);
   }

   /* "6,200 facts, 880 preferences, …", or "nothing". */
   function removedList(p) {
      const r = p.replace?.removes || {};
      const parts = REMOVED.filter(([key]) => r[key] > 0).map(([key, one, many]) =>
         plural(r[key], one, many)
      );
      return parts.length ? parts.join(', ') : 'nothing';
   }

   /* A Replace's rows the import's own rules leave out, in words ("2 people
    * and things nothing refers to, …"), with their total (none, putting the
    * copy back).  The store is emptied first, so a row known or kept is one
    * that repeats or conflicts with another row of the file. */
   function leftOut(p) {
      const parts = [];
      let total = 0;
      const unused = p.entities?.unused || 0;
      if (unused > 0) {
         parts.push(`${plural(unused, 'person or thing', 'people and things')} nothing refers to`);
         total += unused;
      }
      REMOVED.forEach(([key, one, many]) => {
         const n = (p[key]?.known || 0) + (p[key]?.kept_current || 0);
         if (n > 0) {
            parts.push(
               `${plural(n, one, many)} that ${n === 1 ? 'repeats or conflicts' : 'repeat or conflict'} with another`
            );
            total += n;
         }
      });
      return { total, text: parts.join(', ') };
   }

   function addedTotal(p) {
      return window.DawnMemoryImportReport ? DawnMemoryImportReport.addedTotal(p) : 0;
   }

   function daysOf(p) {
      return p?.replace?.saved_days || savedDays;
   }

   function setEnabled(on) {
      enabled = !!on;
   }

   /* Whether @p file is a complete DAWN export (version 2), from its first
    * bytes; false for anything else, or when Replace isn't offered. */
   async function isCompleteExport(file) {
      if (!enabled || !file || typeof file.slice !== 'function') return false;
      try {
         const head = await file.slice(0, SNIFF_BYTES).text();
         return (
            /^\s*\{/.test(head) &&
            /"format"\s*:\s*"dawn_memory"/.test(head) &&
            /"version"\s*:\s*2\b/.test(head)
         );
      } catch {
         return false;
      }
   }

   /* ---------------------------------------------------------------------------
    * The report
    * ------------------------------------------------------------------------- */

   /* The report's headline for a Replace (a preview, or what was done). */
   function headline(p, committed) {
      const added = plural(addedTotal(p), 'item', 'items');
      if (p.replace?.from_saved) {
         return committed
            ? `Put back what was there: ${added}.`
            : `Will put back what was there: ${added}.`;
      }
      const removed = removedTotal(p);
      if (removed === 0) {
         return committed
            ? `Your memory was empty; brought in ${added} from the file.`
            : `Your memory is empty now; this brings in ${added} from the file.`;
      }
      return committed
         ? `Replaced your memory: removed ${plural(removed, 'item', 'items')}, brought in ${added}.`
         : `Will replace your memory: removes ${plural(removed, 'item', 'items')} and brings in ${added}.`;
   }

   /* The copy of what was there, as the report says it. */
   function copyNote(p, committed) {
      const days = daysOf(p);
      if (!committed) {
         return `A copy of what is there now is kept for ${days} days: you can download it or put it back.`;
      }
      if (!p.replace?.saved) {
         /* Committed, but its copy waits to be put in place at DAWN's next start. */
         return 'The copy of what was there is put in place when DAWN next starts.';
      }
      return `A copy of what was there is kept for ${days} days.`;
   }

   /**
    * The report's Replace section: what it removes (removed), what it costs,
    * the copy; after a Replace whose copy is in place, its two buttons.
    * @param {object} p - the memory_import payload (p.replace set)
    * @param {boolean} committed
    */
   function reportSection(p, committed) {
      const wrap = el('section', 'memory-import-section memory-import-replace');
      const back = !!p.replace?.from_saved;
      const title = back
         ? committed
            ? 'Put back'
            : 'Put back what was there'
         : committed
           ? 'Replaced'
           : 'Replace removes';
      wrap.appendChild(el('h4', 'memory-import-section-title', title));
      wrap.appendChild(
         el(
            'p',
            'memory-import-note',
            `${committed ? 'Removed' : 'Removes everything there now'}: ${removedList(p)}.`
         )
      );
      const out = leftOut(p);
      if (out.total > 0) {
         wrap.appendChild(
            el(
               'p',
               'memory-import-note',
               `${plural(out.total, 'item', 'items')} in the file ${committed ? "weren't" : "won't be"} brought in: ${out.text}.`
            )
         );
      }
      wrap.appendChild(el('p', 'memory-import-note', copyNote(p, committed)));
      wrap.appendChild(el('p', 'memory-import-note', 'Also, after a Replace:'));
      const ul = el('ul', 'memory-import-items');
      ul.setAttribute('role', 'list');
      (committed ? [COST_SEARCH_AFTER] : COSTS).forEach((text) =>
         ul.appendChild(el('li', 'preview-item', text))
      );
      wrap.appendChild(ul);
      if (committed && p.replace?.saved) {
         wrap.appendChild(copyButtons('memory-import-report'));
      }
      return wrap;
   }

   /* "Download what was there" and "Put it back", ids prefixed @p prefix. */
   function copyButtons(prefix) {
      const row = el('div', 'memory-import-replace-actions');
      const download = el('button', 'btn btn-secondary', 'Download what was there');
      download.type = 'button';
      download.id = `${prefix}-download-saved`;
      download.addEventListener('click', downloadSaved);
      const back = el('button', 'btn btn-secondary memory-import-put-back', 'Put it back');
      back.type = 'button';
      back.id = `${prefix}-put-back`;
      back.addEventListener('click', putBack);
      row.appendChild(download);
      row.appendChild(back);
      return row;
   }

   /* ---------------------------------------------------------------------------
    * Confirms
    * ------------------------------------------------------------------------- */

   /* The one confirm before a Replace runs: what goes, and the copy kept.
    * Without the dialog component nothing runs. */
   function confirmReplace(p) {
      if (typeof DawnDialog === 'undefined') return Promise.resolve(false);
      const previous = p.replace?.saved_copy?.at;
      return DawnDialog.confirm('Replace your memory with this file?', {
         title: 'Replace memory',
         detail:
            `This removes ${removedList(p)}, and brings in ` +
            `${plural(addedTotal(p), 'item', 'items')} from the file. A copy of what is there ` +
            `now is kept for ${daysOf(p)} days, so you can put it back.` +
            (previous ? ` This replaces the copy saved on ${dateOf(previous)}.` : ''),
         danger: true,
         okText: 'Replace',
      });
   }

   /* The one confirm before putting the copy back. */
   function confirmPutBack() {
      if (typeof DawnDialog === 'undefined') return Promise.resolve(false);
      return DawnDialog.confirm('Put back the memory from before the Replace?', {
         title: 'Put it back',
         detail:
            'Everything in your memory now is removed, including anything learned since the ' +
            'Replace, and your memory as it was before comes back. A copy of what is removed ' +
            `is kept for ${savedDays} days.`,
         danger: true,
         okText: 'Put it back',
      });
   }

   /* ---------------------------------------------------------------------------
    * The copy kept: download it, put it back, the line that says it exists
    * ------------------------------------------------------------------------- */

   /* "Download what was there": the copy, saved as the bytes the daemon kept. */
   async function downloadSaved() {
      let response;
      try {
         response = await fetch('/api/memory/export/saved', { credentials: 'include' });
      } catch {
         DawnToast.show('Could not reach DAWN; try again.', 'error');
         return;
      }
      if (!response.ok) {
         const reply = await response.json().catch(() => null);
         let msg = reply?.error || 'Download failed';
         if (response.status === 401) msg = 'Your login has ended; sign in again to download.';
         DawnToast.show(msg, 'error');
         return;
      }
      const disposition = response.headers.get('Content-Disposition') || '';
      const named = /filename="([^"]+)"/.exec(disposition);
      let blob;
      try {
         blob = await response.blob(); /* the connection can drop mid-body */
      } catch {
         DawnToast.show('Could not reach DAWN; try again.', 'error');
         return;
      }
      const url = URL.createObjectURL(blob);
      const a = document.createElement('a');
      a.href = url;
      a.download = named ? named[1] : 'dawn-memory-before-replace.json';
      document.body.appendChild(a);
      a.click();
      document.body.removeChild(a);
      setTimeout(() => URL.revokeObjectURL(url), 0);
   }

   function setPutBackDisabled(disabled) {
      document.querySelectorAll('.memory-import-put-back').forEach((b) => (b.disabled = disabled));
   }

   /* "Put it back": the copy replaces the memory again (one confirm, no
    * preview: it is what was there). */
   async function putBack() {
      if (!host || host.busy() || !(await confirmPutBack()) || host.busy()) return;
      setPutBackDisabled(true);
      /* Not started: everything the request froze comes back, as after any. */
      if (!(await host.post(true, false, true, PROGRESS_PUT_BACK))) host.restoreButtons();
   }

   /* The copy there is now ({at, until}, or null): from the memory panel's
    * stats and each Replace's report. */
   function setSavedCopy(copy) {
      savedCopy = copy && copy.at ? copy : null;
      if (savedCopy && savedCopy.until > savedCopy.at) {
         savedDays = Math.round(((savedCopy.until - savedCopy.at) * 1000) / DAY_MS);
      }
      renderSavedLine();
   }

   /* After a Replace's (or a put back's) report: its copy is the one there. */
   function noteReport(p) {
      if (p?.committed && p.success && p.replace) {
         if (p.replace.saved_days) savedDays = p.replace.saved_days;
         if (p.replace.saved_copy) setSavedCopy(p.replace.saved_copy);
      }
   }

   /* The dialog's entry view says when a copy is kept, with its two buttons. */
   function renderSavedLine() {
      const box = byId('memory-import-saved');
      if (!box) return;
      box.textContent = '';
      const show = !!savedCopy && !!host && !host.state().done && host.inEntryView();
      box.classList.toggle('hidden', !show);
      if (!show) return;
      box.appendChild(
         el(
            'p',
            'memory-import-note',
            `A copy of your memory from before the last Replace is kept until ${dateOf(savedCopy.until)}.`
         )
      );
      box.appendChild(copyButtons('memory-import-saved'));
      setPutBackDisabled(host.busy());
   }

   /* ---------------------------------------------------------------------------
    * Add or Replace
    * ------------------------------------------------------------------------- */

   /* The choice: shown for a complete export chosen as a file (not once an
    * import has run), set to the mode the next request uses. */
   function syncMode() {
      const box = byId('memory-import-mode');
      if (!box || !host) return;
      const st = host.state();
      box.classList.toggle('hidden', !st.completeExport || st.source !== 'file' || st.done);
      const desc = byId('memory-import-mode-replace-desc');
      if (desc) {
         desc.textContent =
            'Everything in your memory now is removed and this file is put in its place. A ' +
            `copy of what is there now is kept for ${savedDays} days.`;
      }
      box.querySelectorAll('input[name="memory_import_mode"]').forEach((input) => {
         input.checked = (input.value === 'replace') === st.replace;
         input.disabled = host.busy();
         input.closest('.persona-mode-option')?.classList.toggle('selected', input.checked);
      });
      renderSavedLine();
   }

   /* Add or Replace chosen.  Replace keeps the file's own confidence and tags
    * by default (the switch can turn it off); a preview shown is made again. */
   function onModeChange(e) {
      const st = host.state();
      if (host.busy()) {
         syncMode();
         return;
      }
      st.replace = e.target.value === 'replace';
      st.asInFile = st.replace;
      syncMode();
      if (!st.previewBody) return;
      st.switchMoved = e.target.id;
      st.gen++;
      host.post(false, true, false, 'Checking the file again…').then((started) => {
         if (!started) host.restoreButtons();
      });
   }

   /* A file was chosen (or the source changed): no choice until its first
    * bytes say it is a complete export. */
   function onFileChosen(file) {
      const st = host.state();
      st.completeExport = false;
      st.replace = false;
      st.asInFile = false;
      syncMode();
      if (!file) return;
      isCompleteExport(file).then((complete) => {
         if (host.state().file !== file) return; /* another file chosen meanwhile */
         host.state().completeExport = complete;
         syncMode();
      });
   }

   /**
    * Give this module memory_import.js's hooks.
    * @param {{state: Function, busy: Function, inEntryView: Function,
    *          post: Function, restoreButtons: Function}} hooks
    */
   function attach(hooks) {
      host = hooks;
      document
         .querySelectorAll('input[name="memory_import_mode"]')
         .forEach((input) => input.addEventListener('change', onModeChange));
   }

   window.DawnMemoryImportReplace = {
      attach,
      setEnabled,
      setSavedCopy,
      noteReport,
      syncMode,
      onFileChosen,
      headline,
      reportSection,
      confirmReplace,
      progressText: PROGRESS_REPLACE,
   };
})();
