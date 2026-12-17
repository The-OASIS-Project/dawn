/**
 * DAWN Memory — Import / Export surface
 *
 * Owns the memory Export modal (the download, GET /api/memory/export) and
 * the Import modal (paste / file / preview / commit), their private state,
 * the memory_import frame handler, and the answer to a retired
 * import_memories request (handleImportResponse: "reload the page").
 * Split out of memory.js on 2026-06-16 because that file exceeded the
 * 1500-line JS soft limit.
 *
 * Loaded BEFORE memory.js in index.html so memory.js's init() can call
 * DawnMemoryImport.init(ctx) once the parent module's state is ready.
 * The DawnMemory.handleImportResponse surface is preserved via a thin
 * forwarder in memory.js so dawn.js's dispatch switch stays pointed at
 * DawnMemory.*.
 */
(function () {
   'use strict';

   /* =============================================================================
    * Module state — owned here, NOT shared with memory.js's memoryState.
    * ============================================================================= */

   /* The daemon's cap on an upload (MEMORY_IMPORT_MAX_BYTES); every reply's
    * max_bytes replaces it. */
   const DEFAULT_MAX_BYTES = 32 * 1024 * 1024;
   /* No result yet after this long: say it's still working. */
   const SLOW_MS = 15000;
   /* No result after this long: stop waiting (a commit may still have finished). */
   const GIVE_UP_MS = 180000;
   /* Frames for an import id this tab hasn't learned yet, kept while a POST is out. */
   const EARLY_FRAMES_MAX = 8;

   /* Import modal state */
   let importState = {
      source: 'paste', // 'paste' or 'file'
      file: null, // The chosen File, or null
      posting: false, // a POST is out (its import_id not known yet)
      gen: 0, // bumped on every change of what would be imported (and on close/open)
      waiting: null, // {id, commit, gen, body}: the import this tab posted, its frame not in yet
      previewBody: null, // exactly what the shown preview was made from (posted again to import)
      timers: [], // the waiting import's slow / give-up timers
      early: new Map(), // import_id -> a memory_import frame that came before its 202
      previewData: null, // The preview's memory_import payload
      /* The two switches the next preview is posted with; an import posts the
       * ones its preview echoed. */
      includeForgotten: false,
      asInFile: false,
      /* A complete DAWN export chosen (version 2): Replace is offered, and
       * replace says whether the next preview is one. */
      completeExport: false,
      replace: false,
      done: false, // an import has run (the dialog shows its result)
      replaceOut: false, // a Replace or a put back is out: the dialog stays open
      switchMoved: null, // the id of the switch whose move asked for a preview again, else null
      maxBytes: DEFAULT_MAX_BYTES,
   };
   /* Commits this tab posted, kept past a close: their result still refreshes the
    * list and is told (a toast once the dialog is closed). */
   const myCommits = new Set();
   let importEscToken = null;

   /* Import-modal tab strip — bound to the shared DawnTablist helper
    * via importTablist below.  attr='source' because the HTML uses
    * data-source="paste|file" instead of data-tab. */
   let importTablist = null;

   /* Separate focus-trap cleanup for the import modal — it's a child
    * dialog of the memory popover, so it needs its own trap that
    * cycles Tab within the modal instead of the parent popover. */
   let importFocusTrapCleanup = null;

   /* Injected at init() time — references to parent module helpers (the
    * post-import refresh path, and the stats request for the copy's line). */
   let ctx = null;

   /* =============================================================================
    * Init
    * ============================================================================= */

   function init(injectedCtx) {
      ctx = injectedCtx;

      // Export/Import button handlers.
      const exportBtn = document.getElementById('memory-export');
      if (exportBtn) {
         exportBtn.addEventListener('click', handleExport);
      }
      const importBtn = document.getElementById('memory-import');
      if (importBtn) {
         importBtn.addEventListener('click', openImportModal);
      }

      // Wire the modals.
      initImportModal();
      initExportModal();
   }

   /* =============================================================================
    * Export Handling
    * ============================================================================= */

   /* An export is on its way down (a second click meanwhile is ignored). */
   let exporting = false;

   function handleExport() {
      const modal = document.getElementById('memory-export-modal');
      if (modal) modal.classList.remove('hidden');
   }

   function closeExportModal() {
      const modal = document.getElementById('memory-export-modal');
      if (modal) modal.classList.add('hidden');
   }

   /* The file name the daemon gave (Content-Disposition), else today's. */
   function exportFilename(response, format) {
      const disposition = response.headers.get('Content-Disposition') || '';
      const named = /filename="([^"]+)"/.exec(disposition);
      if (named) return named[1];
      const ext = format === 'text' ? 'txt' : 'json';
      return `dawn-memory-${DawnTime.dayKey(DawnTime.nowSec())}.${ext}`;
   }

   /* The file comes over HTTP (GET /api/memory/export), not the WebSocket: it
    * works while the socket is down, as long as the login is good.  It is
    * fetched rather than linked to so a refusal shows as a message, and saved
    * as the bytes the daemon wrote. */
   async function doExport(format) {
      closeExportModal();
      if (exporting) return;
      exporting = true;
      try {
         let response;
         try {
            response = await fetch(`/api/memory/export?format=${encodeURIComponent(format)}`, {
               credentials: 'include',
            });
         } catch {
            DawnToast.show('Could not reach DAWN; try again.', 'error');
            return;
         }
         if (!response.ok) {
            const reply = await response.json().catch(() => null);
            let msg = reply?.error || 'Export failed';
            if (response.status === 401) msg = 'Your login has ended; sign in again to export.';
            DawnToast.show(msg, 'error');
            return;
         }
         const blob = await response.blob();
         const url = URL.createObjectURL(blob);
         const a = document.createElement('a');
         a.href = url;
         a.download = exportFilename(response, format);
         document.body.appendChild(a);
         a.click();
         document.body.removeChild(a);
         setTimeout(() => URL.revokeObjectURL(url), 0);
         DawnToast.show('Memories exported', 'success');
      } catch {
         DawnToast.show('Export failed', 'error');
      } finally {
         exporting = false;
      }
   }

   function initExportModal() {
      const modal = document.getElementById('memory-export-modal');
      if (!modal) return;

      const textBtn = document.getElementById('memory-export-text-btn');
      const jsonBtn = document.getElementById('memory-export-json-btn');
      const cancelBtn = document.getElementById('memory-export-cancel-btn');

      if (textBtn) textBtn.addEventListener('click', () => doExport('text'));
      if (jsonBtn) jsonBtn.addEventListener('click', () => doExport('json'));
      if (cancelBtn) cancelBtn.addEventListener('click', closeExportModal);

      modal.addEventListener('click', (e) => {
         if (e.target === modal) closeExportModal();
      });
   }

   /* =============================================================================
    * Import Handling
    *
    * The file or pasted text goes up as the body of POST /api/memory/import; the
    * daemon answers 202 {import_id} and runs the import on a worker, whose
    * result arrives as a memory_import frame on the WebSocket.  A preview and
    * the import post the same body (the daemon keeps nothing in between).
    * ============================================================================= */

   function byId(id) {
      return document.getElementById(id);
   }

   function modalOpen() {
      const modal = byId('memory-import-modal');
      return !!modal && !modal.classList.contains('hidden');
   }

   function busy() {
      return importState.posting || importState.waiting !== null;
   }

   function openImportModal() {
      const modal = byId('memory-import-modal');
      if (!modal || importState.replaceOut) return; /* open, and waiting for a Replace */
      modal.classList.remove('hidden');
      resetImportState();
      requestStats(); /* the copy's line as it is now (a Replace may have ended unseen) */
      /* Focus the textarea for immediate input.  Defer via
       * setTimeout(0) so the .hidden-removed visibility transition
       * settles before focus moves — consistent with the same
       * pattern in music.js and scheduler-queue.js. */
      const textArea = byId('memory-import-text');
      if (textArea) setTimeout(() => textArea.focus(), 0);
      /* Trap Tab/Shift+Tab within the modal so it doesn't escape to
       * the parent memory popover.  skipInitialFocus because the
       * textarea focus above (deferred via setTimeout) is the
       * intended initial focus target. */
      const M = window.DawnSettingsModals;
      if (M && typeof M.trapFocus === 'function') {
         /* Release a prior trap first — a double-open (button clicked while the
          * modal is already up) would otherwise leak the old cleanup handle and
          * leave two competing traps installed. */
         if (importFocusTrapCleanup) {
            importFocusTrapCleanup();
            importFocusTrapCleanup = null;
         }
         importFocusTrapCleanup = M.trapFocus(modal, { skipInitialFocus: true });
      }
      /* Esc closes this dialog, not the memory panel beneath it. */
      if (importEscToken === null && window.DawnEscStack) {
         importEscToken = DawnEscStack.register(() => {
            closeImportModal();
            return true;
         });
      }
   }

   /* Close the dialog.  An import still running keeps going: its result
    * refreshes the list and comes as a toast (myCommits).  Not while a Replace
    * or a put back is out (a few seconds): the dialog stays for its result. */
   function closeImportModal() {
      /* A Replace or a put back runs a few seconds: its result is shown here. */
      if (importState.replaceOut) return;
      const modal = byId('memory-import-modal');
      if (modal) modal.classList.add('hidden');
      resetImportState();
      if (importFocusTrapCleanup) {
         importFocusTrapCleanup();
         importFocusTrapCleanup = null;
      }
      if (importEscToken !== null && window.DawnEscStack) {
         DawnEscStack.unregister(importEscToken);
         importEscToken = null;
      }
      const importBtn = byId('memory-import');
      if (importBtn) importBtn.focus();
   }

   function setButton(id, { hidden, disabled, text } = {}) {
      const btn = byId(id);
      if (!btn) return;
      if (hidden !== undefined) btn.classList.toggle('hidden', hidden);
      if (disabled !== undefined) btn.disabled = disabled;
      if (text !== undefined) btn.textContent = text;
   }

   /* The dialog's one status line (an error in red); a toast instead when the
    * dialog is closed.  Empty text hides it. */
   function showStatus(text, isError) {
      if (!modalOpen()) {
         if (text) DawnToast.show(text, isError ? 'error' : 'info');
         return;
      }
      const line = byId('memory-import-status');
      if (!line) return;
      line.textContent = text || '';
      /* Progress is read out politely; an error interrupts. */
      line.setAttribute('role', isError ? 'alert' : 'status');
      line.classList.toggle('error', !!isError);
      line.classList.toggle('hidden', !text);
   }

   function clearTimers() {
      importState.timers.forEach((t) => clearTimeout(t));
      importState.timers = [];
   }

   function stopWaiting() {
      clearTimers();
      importState.waiting = null;
      setReplaceOut(false);
   }

   /* A Replace or a put back is out (its POST, then its result): the entry
    * view is frozen, so nothing can change or post what the dialog waits for,
    * until the result, the give-up timer, a failed start or a disconnect. */
   function setReplaceOut(out) {
      importState.replaceOut = out;
      ['memory-import-text', 'memory-import-file-input', 'memory-import-change'].forEach((id) => {
         const input = byId(id);
         if (input) input.disabled = out;
      });
      document.querySelectorAll('.memory-import-tab').forEach((tab) => (tab.disabled = out));
      byId('memory-import-dropzone')?.classList.toggle('disabled', out);
      if (out) setButton('memory-import-preview-btn', { disabled: true });
      syncMode(); /* the mode radios follow busy() */
   }

   /* The Add / Replace choice and the copy's line (memory_import_replace.js). */
   function syncMode() {
      if (window.DawnMemoryImportReplace) DawnMemoryImportReplace.syncMode();
   }

   function resetImportState() {
      importState.gen++;
      importState.previewBody = null;
      stopWaiting();
      importState.posting = false;
      importState.early.clear();
      importState.source = 'paste';
      importState.file = null;
      importState.previewData = null;
      importState.includeForgotten = false;
      importState.asInFile = false;
      importState.completeExport = false;
      importState.replace = false;
      importState.switchMoved = null;
      syncMode();

      const textArea = byId('memory-import-text');
      if (textArea) textArea.value = '';
      const fileInput = byId('memory-import-file-input');
      if (fileInput) fileInput.value = '';
      const filenameEl = byId('memory-import-filename');
      if (filenameEl) {
         filenameEl.textContent = '';
         filenameEl.classList.add('hidden');
      }
      const cap = byId('memory-import-cap');
      if (cap) cap.textContent = `Files up to ${formatBytes(importState.maxBytes)}`;

      showEntryView();
      showStatus('');
      setButton('memory-import-preview-btn', { hidden: false, disabled: true, text: 'Preview' });
      setButton('memory-import-commit-btn', { hidden: true, disabled: false, text: 'Import' });
      setDone(false);

      // Reset tab state — tablist.sync() reads importState.source
      // (just set to 'paste' above) and re-applies markup.
      if (importTablist) importTablist.sync();
      switchPanels('paste');
   }

   /* The Cancel button is Done, styled primary, once an import has run. */
   function setDone(done) {
      importState.done = done;
      const btn = byId('memory-import-cancel');
      if (btn) {
         btn.textContent = done ? 'Done' : 'Cancel';
         btn.classList.toggle('btn-primary', done);
         btn.classList.toggle('btn-link', !done);
      }
      syncMode();
   }

   function switchPanels(source) {
      const pastePanel = byId('memory-import-paste');
      const filePanel = byId('memory-import-file');
      const helpPanel = byId('memory-import-help');
      if (pastePanel) pastePanel.classList.toggle('hidden', source !== 'paste');
      if (filePanel) filePanel.classList.toggle('hidden', source !== 'file');
      if (helpPanel) helpPanel.classList.add('hidden');
   }

   /* The entry view: the tabs and the chosen source's panel. */
   function showEntryView() {
      const tabs = document.querySelector('.memory-import-tabs');
      if (tabs) tabs.classList.remove('hidden');
      switchPanels(importState.source);
      const chosen = byId('memory-import-chosen');
      if (chosen) chosen.classList.add('hidden');
      const preview = byId('memory-import-preview');
      if (preview) preview.classList.add('hidden');
      syncMode();
   }

   function inEntryView() {
      return !!byId('memory-import-preview')?.classList.contains('hidden');
   }

   /* The report view: the source named in one line (Change goes back). */
   function showReportView() {
      const tabs = document.querySelector('.memory-import-tabs');
      if (tabs) tabs.classList.add('hidden');
      ['memory-import-paste', 'memory-import-file', 'memory-import-help'].forEach((id) => {
         const panel = byId(id);
         if (panel) panel.classList.add('hidden');
      });
      const name = byId('memory-import-chosen-name');
      if (name) name.textContent = sourceLabel();
      const chosen = byId('memory-import-chosen');
      if (chosen) chosen.classList.remove('hidden');
   }

   function sourceLabel() {
      if (importState.source === 'file' && importState.file) return importState.file.name;
      const textArea = byId('memory-import-text');
      const lines = textArea ? textArea.value.split('\n').filter((l) => l.trim()).length : 0;
      return `Pasted text, ${lines} ${lines === 1 ? 'line' : 'lines'}`;
   }

   /* Back from the report to the entry, keeping what was pasted or chosen. */
   function changeSource() {
      if (busy()) return;
      importState.gen++;
      importState.previewData = null;
      importState.previewBody = null;
      importState.includeForgotten = false;
      importState.asInFile = importState.replace; /* kept as written by default for Replace */
      showEntryView();
      showStatus('');
      setButton('memory-import-preview-btn', { hidden: false, text: 'Preview' });
      setButton('memory-import-commit-btn', { hidden: true });
      setDone(false);
      updateImportPreviewBtn();
   }

   function switchImportSource(source) {
      if (importState.replaceOut) return;
      importState.source = source;
      if (source !== 'file') {
         importState.replace = false; /* a paste can only be added */
         importState.asInFile = false;
      }
      syncMode();
      if (importTablist) importTablist.sync();
      switchPanels(source);
      onImportContentChanged();
   }

   function updateImportPreviewBtn() {
      if (importState.replaceOut) {
         setButton('memory-import-preview-btn', { disabled: true });
      } else if (importState.source === 'paste') {
         const textArea = byId('memory-import-text');
         setButton('memory-import-preview-btn', {
            disabled: !textArea || textArea.value.trim().length < 3,
         });
      } else {
         setButton('memory-import-preview-btn', { disabled: !importState.file });
      }
   }

   /* A file chosen with the picker or dropped on the zone. */
   function selectFile(file) {
      if (!file || importState.replaceOut) return;
      /* No size check here: the daemon states its cap (413 with max_bytes). */
      importState.file = file;
      const filenameEl = byId('memory-import-filename');
      if (filenameEl) {
         filenameEl.textContent = file.name;
         filenameEl.classList.remove('hidden');
      }
      if (window.DawnMemoryImportReplace) DawnMemoryImportReplace.onFileChosen(file);
      onImportContentChanged();
   }

   /* The body to post, or null when there is nothing to import.  The daemon
    * tells a DAWN file from a list by its content, whatever the file is named. */
   function importBody() {
      if (importState.source === 'paste') {
         const textArea = byId('memory-import-text');
         const text = textArea ? textArea.value.trim() : '';
         return text || null;
      }
      return importState.file || null;
   }

   /* "32 MB", or with one decimal under 10 MB. */
   function formatBytes(n) {
      const mb = n / 1048576;
      if (mb >= 1) return `${mb < 10 ? mb.toFixed(1) : Math.round(mb)} MB`;
      return `${Math.round(n / 1024)} KB`;
   }

   /* Wait for import @p id's frame: say so when it's slow, give up after a while. */
   function startWaiting(id, commit, gen, body) {
      stopWaiting();
      importState.waiting = { id, commit, gen, body };
      importState.timers.push(setTimeout(() => showStatus('Still working…', false), SLOW_MS));
      importState.timers.push(
         setTimeout(() => {
            stopWaiting();
            restoreButtons();
            if (commit) {
               showStatus('The import may have finished; check the list.', true);
               refreshList();
            } else {
               showStatus('No answer from DAWN; try again.', true);
            }
         }, GIVE_UP_MS)
      );
   }

   function refreshList() {
      if (ctx && typeof ctx.onMemoriesChanged === 'function') ctx.onMemoriesChanged();
   }

   /* The buttons as they were before a request (counted labels included).  A
    * preview still shown is the one an import would post: both switches go back
    * to what that preview was made with, whatever request just failed. */
   function restoreButtons() {
      const p = importState.previewData;
      if (p) {
         importState.switchMoved = null;
         importState.asInFile = !!p.as_in_file;
         importState.includeForgotten = !!p.include_forgotten;
         importState.replace = !!p.replace && !p.replace.from_saved;
         syncMode();
         const trust = byId('memory-import-as-in-file');
         if (trust) trust.checked = importState.asInFile;
         const forgotten = byId('memory-import-forgotten');
         if (forgotten) forgotten.checked = importState.includeForgotten;
      }
      setButton('memory-import-preview-btn', { text: 'Preview' });
      updateImportPreviewBtn();
      updateCommitButton();
      document.querySelectorAll('.memory-import-put-back').forEach((b) => (b.disabled = false));
   }

   /* Post the import; the result comes as a memory_import frame.  An import
    * posts exactly the body and switches its preview was made from (as the
    * preview echoed them); a preview again after a switch moved, the same body.
    * @p fromSaved: put back the copy a Replace kept (no body); @p progress: the
    * status line while it is out. */
   async function postImport(commit, again, fromSaved, progress) {
      if (importState.replaceOut) return false; /* one Replace's result is waited for */
      const body = fromSaved ? '' : commit || again ? importState.previewBody : importBody();
      if (!body && !fromSaved) return false;
      const gen = importState.gen;
      if (typeof DawnWS === 'undefined' || !DawnWS.isConnected()) {
         showStatus('Not connected to DAWN; try again when the connection is back.', true);
         return false;
      }
      const params = new URLSearchParams({ commit: commit ? '1' : '0' });
      const shown = importState.previewData;
      const forgotten = commit ? !!shown?.include_forgotten : importState.includeForgotten;
      const trusted = commit ? !!shown?.as_in_file : importState.asInFile;
      if (forgotten && !fromSaved) params.set('forgotten', '1');
      if (trusted && !fromSaved) params.set('as_in_file', '1');
      if (fromSaved) params.set('from', 'saved');
      const replacing = fromSaved || (commit ? !!shown?.replace : importState.replace);
      if (replacing) params.set('replace', '1');

      showStatus(progress || '');
      importState.posting = true;
      setReplaceOut(commit && replacing); /* the dialog stays open for it */
      importState.early.clear();
      updateCommitButton(); /* the switch and Import stay off while this is out */
      let response;
      let reply = null;
      try {
         response = await fetch(`/api/memory/import?${params}`, {
            method: 'POST',
            credentials: 'include',
            body,
         });
         reply = await response.json().catch(() => null);
      } catch {
         /* A newer request owns the posting flag and the status line by now. */
         if (gen !== importState.gen) return true;
         importState.posting = false;
         setReplaceOut(false);
         showStatus('Could not reach DAWN; try again.', true);
         return false;
      }
      if (reply && reply.max_bytes) importState.maxBytes = reply.max_bytes;
      if (gen !== importState.gen) {
         /* The content changed, or the dialog closed, while this was out: its
          * preview would be of something no longer chosen.  A commit still
          * runs on the daemon; its result comes as a toast.  The posting flag
          * and the early frames are a newer request's now: left alone. */
         if (commit && reply && reply.import_id) myCommits.add(reply.import_id);
         return true;
      }
      importState.posting = false;
      if (!response.ok || !reply || !reply.import_id) {
         setReplaceOut(false);
         importState.early.clear();
         let msg = reply?.error || 'The import could not start.';
         if (response.status === 413)
            msg = `Too large (up to ${formatBytes(importState.maxBytes)})`;
         showStatus(msg, true);
         return false;
      }
      if (commit) myCommits.add(reply.import_id);
      startWaiting(reply.import_id, commit, gen, fromSaved ? null : body);
      setReplaceOut(commit && replacing); /* the dialog stays open for it */
      /* The frame may have come before this reply; others are stale. */
      const early = importState.early.get(reply.import_id);
      importState.early.clear();
      if (early) handleImportFrame(early);
      return true;
   }

   async function handleImportPreview() {
      setButton('memory-import-preview-btn', { disabled: true, text: 'Analyzing...' });
      if (!(await postImport(false))) restoreButtons();
   }

   /* A switch moved: preview the same body again with both, so the import does
    * exactly what is shown (its counts, lists and the flagged-row limit). */
   async function handleSwitchToggle(e) {
      if (busy() || !importState.previewBody) return;
      const box = e.target;
      if (box.id === 'memory-import-as-in-file') importState.asInFile = !!box.checked;
      if (box.id === 'memory-import-forgotten') importState.includeForgotten = !!box.checked;
      importState.switchMoved = box.id;
      importState.gen++;
      /* On a failure the report shown is still the last preview's, and
       * restoreButtons puts the switch back to match it. */
      if (!(await postImport(false, true, false, 'Checking the file again…'))) restoreButtons();
   }

   async function handleImportCommit() {
      const p = importState.previewData;
      if (!p) return;
      if (p.replace && !(await DawnMemoryImportReplace.confirmReplace(p))) return;
      if (importState.previewData !== p || busy()) return; /* changed while asked */
      setButton('memory-import-commit-btn', {
         disabled: true,
         text: p.replace ? 'Replacing...' : 'Importing...',
      });
      const progress = p.replace ? DawnMemoryImportReplace.progressText : '';
      if (!(await postImport(true, false, false, progress))) restoreButtons();
   }

   /**
    * Reset to preview mode when content changes after a preview
    */
   function onImportContentChanged() {
      if (importState.replaceOut) return; /* frozen until its result */
      importState.gen++; /* a reply to what was posted before is for other content */
      updateImportPreviewBtn();
      if (importState.waiting && !importState.waiting.commit) {
         stopWaiting();
      }
      if (importState.posting || !importState.waiting) {
         /* A preview still out is for other content now (its reply is dropped). */
         importState.posting = false;
         setButton('memory-import-preview-btn', { text: 'Preview' });
         updateImportPreviewBtn();
      }
      showStatus('');
      if (importState.previewData) {
         importState.previewData = null;
         importState.previewBody = null;
         setButton('memory-import-preview-btn', { hidden: false, text: 'Preview' });
         setButton('memory-import-commit-btn', { hidden: true });
      }
   }

   /* The memory stats, for the saved copy's line (answered to memory.js). */
   function requestStats() {
      if (ctx && typeof ctx.requestStats === 'function') ctx.requestStats();
   }

   /* The socket is back: with the dialog open, the copy's line is asked for
    * again (a Replace may have ended while it was down). */
   function onReconnect() {
      if (modalOpen()) requestStats();
   }

   /* The socket dropped: a frame for the import waited on can't come now. */
   function onDisconnect() {
      if (!busy()) return;
      /* A reply to a POST still out is for a result this socket may have
       * missed: drop it too. */
      const replacing = importState.replaceOut;
      importState.gen++;
      stopWaiting();
      importState.posting = false;
      importState.early.clear();
      restoreButtons();
      showStatus(
         replacing
            ? 'The connection dropped while replacing. Open Import again to see whether it ' +
                 'finished: the copy of what was there is listed there if it did.'
            : 'The connection dropped before the result came. Importing again is safe: ' +
                 "nothing that's here is added twice.",
         true
      );
   }

   function addedTotal(p) {
      return DawnMemoryImportReport.addedTotal(p);
   }

   function forgottenTotal(p) {
      return DawnMemoryImportReport.forgottenTotal(p);
   }

   /**
    * The memory_import frame: this tab's preview or import (by import_id).  A
    * commit this tab posted always refreshes the list; one the dialog no
    * longer waits for is told as a toast.  A frame for an id not known yet is
    * kept while a POST is out (it can beat the 202).
    */
   function handleImportFrame(payload) {
      if (!payload) return;
      const id = payload.import_id;
      const w = importState.waiting;
      const mine = myCommits.delete(id);
      if (mine) refreshList();
      if (window.DawnMemoryImportReplace) DawnMemoryImportReplace.noteReport(payload);
      if (!w || w.id !== id || w.gen !== importState.gen || !modalOpen()) {
         if (importState.posting) {
            importState.early.set(id, payload);
            if (importState.early.size > EARLY_FRAMES_MAX) {
               importState.early.delete(importState.early.keys().next().value);
            }
         } else if (mine) {
            if (w && w.id === id) stopWaiting();
            DawnToast.show(resultText(payload), payload.success ? 'success' : 'error');
         }
         return;
      }
      stopWaiting();
      if (!payload.success && !payload.stopped) {
         showStatus(payload.error || 'Import failed', true);
         restoreButtons();
         return;
      }
      showStatus('');
      if (payload.committed) {
         showImportResult(payload);
         return;
      }
      showPreview(payload, w.body);
   }

   function resultText(p) {
      if (p.stopped || !p.success) return p.error || 'Import failed';
      return DawnMemoryImportReport.headline(p, true);
   }

   function showPreview(payload, body) {
      importState.previewData = payload;
      importState.previewBody = body;
      /* The switches as the preview applied them (the daemon may withhold
       * trust): the next preview again starts from what is shown. */
      importState.asInFile = !!payload.as_in_file;
      importState.includeForgotten = !!payload.include_forgotten;
      importState.replace = !!payload.replace;
      renderImportReport(payload, false);
      showReportView();
      setButton('memory-import-preview-btn', { hidden: true });
      setButton('memory-import-commit-btn', { hidden: false });
      updateCommitButton();
      syncMode();
      const moved = importState.switchMoved ? byId(importState.switchMoved) : null;
      importState.switchMoved = null;
      if (moved) {
         /* The switch that moved keeps the focus: a second key press must not import. */
         moved.focus();
         return;
      }
      /* The Preview button just hid under the focus: hand it to the next step
       * (the switch when the only thing to import is what was forgotten). */
      const added = DawnMemoryImportReport.changeTotal(payload);
      const next =
         added > 0 || payload.replace
            ? byId('memory-import-commit-btn')
            : forgottenTotal(payload) > 0
              ? byId('memory-import-forgotten')
              : byId('memory-import-cancel');
      if (next) next.focus();
   }

   function showImportResult(payload) {
      renderImportReport(payload, true);
      showReportView();
      if (payload.stopped) {
         /* What was posted is still here: the same file again finishes it. */
         showStatus(payload.error, true);
         setButton('memory-import-commit-btn', {
            hidden: false,
            disabled: false,
            text: 'Import again',
         });
      } else {
         setButton('memory-import-commit-btn', { hidden: true });
      }
      setDone(true);
      syncMode();
      const done = byId(payload.stopped ? 'memory-import-commit-btn' : 'memory-import-cancel');
      if (done) done.focus();
   }

   function updateCommitButton() {
      const p = importState.previewData;
      if (!p) return;
      const forgotten = byId('memory-import-forgotten');
      const trust = byId('memory-import-as-in-file');
      /* While a request is out nothing re-arms: one import with one set of options. */
      if (forgotten) forgotten.disabled = busy();
      if (trust) trust.disabled = busy();
      syncMode();
      if (busy()) {
         setButton('memory-import-commit-btn', { disabled: true });
         return;
      }
      byId('memory-import-commit-btn')?.classList.toggle('confirm-danger', !!p.replace);
      if (p.replace) {
         /* Replacing with what removes everything is still a choice to make. */
         setButton('memory-import-commit-btn', { disabled: false, text: 'Replace My Memory' });
         return;
      }
      /* The preview's own counts: it was made with the switches shown. */
      const n = addedTotal(p);
      const changes = DawnMemoryImportReport.changeTotal(p);
      setButton('memory-import-commit-btn', {
         disabled: changes === 0,
         text:
            n > 0
               ? `Import ${n} ${n === 1 ? 'Item' : 'Items'}`
               : changes > 0
                 ? 'Apply'
                 : 'Nothing to Import',
      });
   }

   function renderImportReport(payload, committed) {
      const preview = byId('memory-import-preview');
      if (preview && window.DawnMemoryImportReport) {
         DawnMemoryImportReport.render(
            preview,
            payload,
            committed,
            handleSwitchToggle,
            handleSwitchToggle
         );
      }
   }

   /* import_memories_response: only a page from before the upload route sends
    * that request; the daemon answers it "reload". */
   function handleImportResponse(payload) {
      if (payload && !payload.success) {
         DawnToast.show(payload.error || 'Import failed', 'error');
      }
   }

   /* Dropping a file on the zone picks it (and keeps the browser from opening it). */
   function wireDropZone() {
      const zone = byId('memory-import-dropzone');
      if (!zone) return;
      zone.addEventListener('dragover', (e) => {
         e.preventDefault();
         zone.classList.add('drag-over');
      });
      zone.addEventListener('dragleave', () => zone.classList.remove('drag-over'));
      zone.addEventListener('drop', (e) => {
         e.preventDefault();
         zone.classList.remove('drag-over');
         const file = e.dataTransfer && e.dataTransfer.files && e.dataTransfer.files[0];
         selectFile(file);
      });
   }

   function initImportModal() {
      const closeBtn = document.getElementById('memory-import-close');
      const cancelBtn = document.getElementById('memory-import-cancel');
      const previewBtn = document.getElementById('memory-import-preview-btn');
      const commitBtn = document.getElementById('memory-import-commit-btn');
      const fileInput = document.getElementById('memory-import-file-input');
      const textArea = document.getElementById('memory-import-text');

      if (closeBtn) closeBtn.addEventListener('click', closeImportModal);
      if (cancelBtn) cancelBtn.addEventListener('click', closeImportModal);
      if (previewBtn) previewBtn.addEventListener('click', handleImportPreview);
      if (commitBtn) commitBtn.addEventListener('click', handleImportCommit);
      if (fileInput) fileInput.addEventListener('change', (e) => selectFile(e.target.files[0]));
      if (textArea) textArea.addEventListener('input', onImportContentChanged);
      const changeBtn = byId('memory-import-change');
      if (changeBtn) changeBtn.addEventListener('click', changeSource);
      if (window.DawnMemoryImportReplace) {
         DawnMemoryImportReplace.attach({
            state: () => importState,
            busy,
            inEntryView,
            post: postImport,
            restoreButtons,
         });
      }
      wireDropZone();

      // Help popup toggle
      const helpBtn = document.getElementById('memory-import-help-btn');
      const helpPanel = document.getElementById('memory-import-help');
      const helpClose = document.getElementById('memory-import-help-close');
      const pastePanel = document.getElementById('memory-import-paste');

      if (helpBtn && helpPanel && pastePanel) {
         helpBtn.addEventListener('click', () => {
            pastePanel.classList.add('hidden');
            helpPanel.classList.remove('hidden');
         });
      }
      if (helpClose && helpPanel && pastePanel) {
         helpClose.addEventListener('click', () => {
            helpPanel.classList.add('hidden');
            pastePanel.classList.remove('hidden');
         });
      }

      // Copy prompt button (SVG icon swap)
      const ICON_COPY =
         '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" ' +
         'stroke-width="2" stroke-linecap="round" stroke-linejoin="round">' +
         '<rect x="9" y="9" width="13" height="13" rx="2" ry="2"/>' +
         '<path d="M5 15H4a2 2 0 0 1-2-2V4a2 2 0 0 1 2-2h9a2 2 0 0 1 2 2v1"/></svg>';
      const ICON_CHECK =
         '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" ' +
         'stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round">' +
         '<polyline points="20 6 9 17 4 12"/></svg>';

      const copyPromptBtn = document.getElementById('memory-import-copy-prompt');
      if (copyPromptBtn) {
         copyPromptBtn.addEventListener('click', () => {
            const promptText = document.getElementById('memory-import-prompt-text');
            if (!promptText) return;
            navigator.clipboard.writeText(promptText.textContent).then(() => {
               copyPromptBtn.innerHTML = ICON_CHECK;
               setTimeout(() => (copyPromptBtn.innerHTML = ICON_COPY), 2000);
            });
         });
      }

      // Tab switching — shared DawnTablist helper, attr='source'.
      const importTabs = document.querySelectorAll('.memory-import-tab');
      if (window.DawnTablist && importTabs.length > 0) {
         importTablist = window.DawnTablist.bind({
            tabs: importTabs,
            attr: 'source',
            getActive: () => importState.source,
            onActivate: (name) => switchImportSource(name),
         });
         importTablist.sync(); /* initial markup → matches importState.source */
      }

      // Close on overlay click, unless a request is out (a stray click
      // mustn't hide its outcome).
      const modal = byId('memory-import-modal');
      if (modal) {
         modal.addEventListener('click', (e) => {
            if (e.target === modal && !busy()) closeImportModal();
         });
      }
   }

   /* =============================================================================
    * Public surface
    * ============================================================================= */

   window.DawnMemoryImport = {
      init,
      /* The retired import_memories' answer (dispatched from dawn.js via the
       * DawnMemory.handleImportResponse thin-forwarder in memory.js). */
      handleImportResponse,
      /* The memory_import frame (dispatched from dawn.js). */
      handleImportFrame,
      /* The socket dropped (dawn.js): a result waited on can't arrive. */
      onDisconnect,
      /* The socket is back, its session authenticated (dawn.js, once a connection). */
      onReconnect,
      /* Opened from the memory popover's Import button (wired in init). */
      openImportModal,
   };
})();
