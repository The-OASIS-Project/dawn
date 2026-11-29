/**
 * DAWN Scheduler Queue Panel
 *
 * Surfaces the user's scheduled-events queue (timers / alarms / reminders /
 * tasks / briefings) with a per-row delete affordance.  Companion module to
 * scheduler.js (which owns the fire-time banners).
 *
 * Network surface:
 *   - Outbound: { type: "scheduler_action", payload: { action: "list" } }
 *   - Outbound: { type: "scheduler_action", payload: { action: "cancel" | "cancel_occurrence", event_id } }
 *   - Inbound:  scheduler_events_response { payload: { events: [...] } }
 *   - Inbound:  scheduler_events_changed { } (refetch trigger)
 *
 * Security: every string from the WS payload that ends up in the DOM goes
 * through DawnFormat.escapeHtml (or .textContent on a freshly-created node).
 * Fields covered: name, message, source_location, recurrence_days,
 * original_time, tool_name, tool_action, tool_value.
 */
(function () {
   'use strict';

   /* The server stores briefing instructions in a char[SCHED_INSTRUCTIONS_MAX]
    * (1024) and caps at SCHED_INSTRUCTIONS_MAX-1 = 1023 UTF-8 BYTES on a
    * codepoint boundary.  The textarea maxlength counts UTF-16 code units, so a
    * non-ASCII value under 1024 units can still exceed 1023 bytes — we validate
    * the true byte length on save (below) rather than rely on maxlength. */
   const INSTR_MAX_BYTES = 1023;

   /* =============================================================================
    * State
    * ============================================================================= */

   const state = {
      events: [],
      activeTab: 'all',
      searchQuery: '',
      isOpen: false,
      armedRowId: null /* event_id of the row whose delete is in "Confirm?" state */,
      armedTimer: null,
      clearMissedArmed: false,
      clearMissedTimer: null,
      countdownTimer: null,
      lastRingingIds: new Set(),
      docClickHandler: null,
      menuOpenForId: null,
      triggerEl: null,
      /* Cleanup fn returned by Modals.trapFocus when the popover opens;
       * null when closed.  Keeps Tab/Shift+Tab cycling within the
       * popover instead of escaping to the rest of the page. */
      focusTrapCleanup: null,
      /* event_ids of rows the user has expanded to show briefing steps.
       * Lost on broadcast refresh — acceptable since the steps don't change
       * (a briefing's step list is set at create time and cloned on
       * recurrence; they don't drift between fires). */
      expandedRowIds: new Set(),
   };

   const els = {
      btn: null,
      popover: null,
      closeBtn: null,
      list: null,
      searchInput: null,
      tabs: null,
      statActive: null,
      statSnoozed: null,
      statRinging: null,
      statMissed: null,
      clearMissedBtn: null,
      srAnnounce: null,
      /* Scheduler-only chrome hidden when the Watches tab is active, plus the
       * Watches pane it swaps in. */
      statsBar: null,
      searchWrap: null,
      footer: null,
      watchesPane: null,
   };

   /* =============================================================================
    * Type metadata
    * ============================================================================= */

   const TYPE_LABEL = {
      timer: 'Timer',
      alarm: 'Alarm',
      reminder: 'Reminder',
      task: 'Task',
      briefing: 'Briefing',
   };

   /* Inline SVG glyphs per event type — 16x16, currentColor stroke. */
   const TYPE_ICON_SVG = {
      timer:
         '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' +
         '<path d="M10 2h4"/><path d="M12 14V8"/>' +
         '<circle cx="12" cy="14" r="8"/></svg>',
      alarm:
         '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' +
         '<path d="M6 8a6 6 0 0 1 12 0c0 7 3 9 3 9H3s3-2 3-9"/>' +
         '<path d="M10.3 21a1.94 1.94 0 0 0 3.4 0"/></svg>',
      reminder:
         '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' +
         '<rect x="4" y="4" width="16" height="16" rx="2"/>' +
         '<path d="M8 10h8M8 14h5"/></svg>',
      task:
         '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' +
         '<polygon points="13 2 3 14 12 14 11 22 21 10 12 10 13 2"/></svg>',
      briefing:
         '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' +
         '<path d="M14 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V8z"/>' +
         '<polyline points="14 2 14 8 20 8"/>' +
         '<line x1="8" y1="13" x2="16" y2="13"/>' +
         '<line x1="8" y1="17" x2="14" y2="17"/></svg>',
   };

   const RECURRENCE_LABEL = {
      once: '',
      daily: 'daily',
      weekdays: 'weekdays',
      weekends: 'weekends',
      weekly: 'weekly',
      custom: 'custom',
   };

   /* say_aloud enum mirrors sched_say_aloud_t (scheduler_db.h v53).
    * 0 = DEFAULT (source-heuristic), 1 = ALWAYS, 2 = NEVER.  DEFAULT is
    * the no-op case — UI only surfaces 1 / 2 because those override the
    * source-heuristic and are the values users opted into. */
   const SAY_ALOUD_LABEL = {
      0: '' /* DEFAULT — don't surface; behavior matches source heuristic */,
      1: 'Always speaks aloud',
      2: 'Never speaks aloud',
   };

   /* Compact label for the collapsed meta-line indicator. */
   const SAY_ALOUD_META_LABEL = {
      0: '',
      1: 'TTS: always',
      2: 'TTS: never',
   };

   /* =============================================================================
    * Time formatting helpers
    * ============================================================================= */

   function pad2(n) {
      return n < 10 ? '0' + n : '' + n;
   }

   function formatCountdown(secs) {
      if (secs < 0) secs = 0;
      if (secs < 3600) {
         const m = Math.floor(secs / 60);
         const s = secs % 60;
         return m + ':' + pad2(s);
      }
      const h = Math.floor(secs / 3600);
      const rem = secs % 3600;
      return h + ':' + pad2(Math.floor(rem / 60)) + ':' + pad2(rem % 60);
   }

   /* A task or briefing is 'ringing' while it runs; it ends itself and can't
    * be dismissed. */
   function isRunning(event) {
      return (
         event.status === 'ringing' &&
         (event.event_type === 'task' || event.event_type === 'briefing')
      );
   }

   function sameDay(a, b) {
      return (
         a.getFullYear() === b.getFullYear() &&
         a.getMonth() === b.getMonth() &&
         a.getDate() === b.getDate()
      );
   }

   function isTomorrow(target, now) {
      const t = new Date(now);
      t.setDate(t.getDate() + 1);
      return sameDay(target, t);
   }

   /* Times and days are the user's zone's (DawnTime), as Friday says them;
    * sameDay/isTomorrow compare its civil dates. */
   function formatAbsTime(ts) {
      const p = DawnTime.parts(ts);
      let h = p.hour;
      const m = p.minute;
      const ampm = h >= 12 ? 'PM' : 'AM';
      h = h % 12;
      if (h === 0) h = 12;
      return h + ':' + pad2(m) + ' ' + ampm;
   }

   /* Human-readable "when": "in 4 minutes", "tomorrow at 7:00 AM", etc. */
   function formatWhen(event) {
      const now = DawnTime.today();
      const fireTs = event.effective_fire_at || event.fire_at;
      const fire = DawnTime.dateOf(fireTs);
      const diffSec = fireTs - DawnTime.nowSec();

      if (event.status === 'missed') {
         const day = sameDay(fire, now)
            ? 'today'
            : sameDay(fire, new Date(now.getFullYear(), now.getMonth(), now.getDate() - 1))
              ? 'yesterday'
              : fire.toLocaleDateString(undefined, {
                   weekday: 'short',
                   month: 'short',
                   day: 'numeric',
                });
         return 'missed ' + day + ' ' + formatAbsTime(fireTs);
      }
      if (event.status === 'ringing') return isRunning(event) ? 'RUNNING NOW' : 'RINGING NOW';
      if (event.status === 'snoozed') {
         return 'snoozed until ' + formatAbsTime(fireTs);
      }

      if (diffSec <= 60) return 'in ' + Math.max(0, diffSec) + 's';
      if (diffSec < 3600) return 'in ' + Math.floor(diffSec / 60) + ' minutes';
      if (sameDay(fire, now)) return 'in ' + Math.floor(diffSec / 3600) + ' hours';
      if (isTomorrow(fire, now)) return 'tomorrow at ' + formatAbsTime(fireTs);
      if (diffSec < 86400 * 7) {
         const wd = fire.toLocaleDateString(undefined, { weekday: 'short' });
         return wd + ' at ' + formatAbsTime(fireTs);
      }
      const monthDay = fire.toLocaleDateString(undefined, { month: 'short', day: 'numeric' });
      return monthDay + ' at ' + formatAbsTime(fireTs);
   }

   /* Right-column time string — countdown for short-fuse timers, absolute otherwise. */
   function formatTimeColumn(event) {
      const now = Math.floor(Date.now() / 1000);
      const fireTs = event.effective_fire_at || event.fire_at;

      if (event.status === 'missed') return formatAbsTime(fireTs);
      if (event.status === 'ringing') return formatAbsTime(fireTs);

      const diff = fireTs - now;
      if (event.event_type === 'timer' && diff > 0 && diff < 3600) {
         return formatCountdown(diff);
      }
      return formatAbsTime(fireTs);
   }

   /* =============================================================================
    * DOM helpers
    * ============================================================================= */

   function escape(s) {
      if (typeof DawnFormat !== 'undefined' && DawnFormat.escapeHtml) {
         return DawnFormat.escapeHtml(s || '');
      }
      const div = document.createElement('div');
      div.textContent = s == null ? '' : String(s);
      return div.innerHTML;
   }

   /* escape() above is for text-context insertion only — it does NOT escape
    * quotes, so it's UNSAFE for `attr="..."` interpolation.  Use escapeAttr
    * for every HTML attribute value that includes user/LLM-supplied data. */
   function escapeAttr(s) {
      if (typeof DawnFormat !== 'undefined' && DawnFormat.escapeAttr) {
         return DawnFormat.escapeAttr(s);
      }
      if (s == null) return '';
      return String(s)
         .replace(/&/g, '&amp;')
         .replace(/"/g, '&quot;')
         .replace(/'/g, '&#39;')
         .replace(/</g, '&lt;')
         .replace(/>/g, '&gt;');
   }

   function recurrenceMeta(event) {
      const r = RECURRENCE_LABEL[event.recurrence] || '';
      if (!r) return '';
      if (event.recurrence === 'custom' && event.recurrence_days) {
         return r + ' (' + escape(event.recurrence_days) + ')';
      }
      return r;
   }

   /* True if the event has any non-default delivery metadata worth surfacing
    * (channel fan-out OR overridden TTS routing).  Used both to decide
    * whether to draw the collapsed-row indicator AND whether to render the
    * delivery panel inside the expanded view. */
   function hasDeliveryMeta(event) {
      const sa = event.say_aloud | 0; /* int coercion: 0 / 1 / 2 */
      const dt = (event.deliver_to || '').trim();
      return dt.length > 0 || sa === 1 || sa === 2;
   }

   /* Collapsed-row indicator(s).  Compact glyph-style pills inside the
    * existing flex-wrap meta line — no new row chrome, no horizontal
    * pressure on the always-tight collapsed row.  When unset, contributes
    * nothing so plain local-only events stay unchanged.
    *
    * The full channel name + TTS-override semantic live in the expanded
    * view (buildDeliveryPanel) and as native `title=""` tooltips on the
    * pills themselves so hover/long-press surfaces the detail.
    *
    * Provider-agnostic on purpose: one generic envelope glyph regardless
    * of slack/telegram/discord/sms.  Reduces glyph weight, and the
    * channel name in the tooltip already carries the provider info
    * (e.g., "slack_main", "telegram_personal"). */
   function buildDeliveryMetaBits(event) {
      const bits = [];
      const dt = (event.deliver_to || '').trim();
      const sa = event.say_aloud | 0;
      if (dt) {
         /* Envelope glyph as unicode (matches the SMS/messaging
          * notification language used throughout the panel banners). */
         const tipTxt = 'Delivers to: ' + dt;
         bits.push('<span class="sched-row-meta-sep" aria-hidden="true">·</span>');
         bits.push(
            '<span class="sched-row-deliver" title="' +
               escapeAttr(tipTxt) +
               '" aria-label="' +
               escapeAttr(tipTxt) +
               '">' +
               '<span class="sched-row-deliver-glyph" aria-hidden="true">✉</span>' +
               '<span class="sched-row-deliver-name">' +
               escape(dt) +
               '</span>' +
               '</span>'
         );
      }
      if (sa === 1 || sa === 2) {
         const label = SAY_ALOUD_META_LABEL[sa] || '';
         bits.push('<span class="sched-row-meta-sep" aria-hidden="true">·</span>');
         bits.push(
            '<span class="sched-row-tts" title="' +
               escapeAttr(SAY_ALOUD_LABEL[sa] || '') +
               '">' +
               escape(label) +
               '</span>'
         );
      }
      return bits;
   }

   function buildMetaLine(event) {
      const bits = [];
      bits.push('<span class="sched-row-when">' + escape(formatWhen(event)) + '</span>');
      if (event.source_location) {
         bits.push('<span class="sched-row-meta-sep" aria-hidden="true">·</span>');
         bits.push('<span class="sched-row-source">' + escape(event.source_location) + '</span>');
      }
      const rec = recurrenceMeta(event);
      if (rec) {
         bits.push('<span class="sched-row-meta-sep" aria-hidden="true">·</span>');
         bits.push('<span class="sched-row-recurrence">' + escape(rec) + '</span>');
      }
      if (event.status === 'snoozed' && event.snooze_count > 0) {
         bits.push('<span class="sched-row-meta-sep" aria-hidden="true">·</span>');
         bits.push('<span class="sched-row-snooze-count">×' + event.snooze_count + '</span>');
      }
      /* Delivery indicators trail the rest of the meta line — they're
       * secondary to the time/source/recurrence info and benefit from
       * being last because they're optional, so the dominant case
       * (no delivery override) doesn't get a trailing separator. */
      const deliveryBits = buildDeliveryMetaBits(event);
      for (const b of deliveryBits) bits.push(b);
      return bits.join('');
   }

   function buildToolLine(event) {
      if (event.event_type !== 'task' && event.event_type !== 'briefing') return '';
      /* Multi-step briefing: surface "runs N steps" with a click target.  The
       * expanded view (rendered separately by buildStepsPanel) shows each
       * step on its own line. */
      if (event.event_type === 'briefing' && Array.isArray(event.steps) && event.steps.length > 0) {
         const isExpanded = state.expandedRowIds.has(event.id);
         const chevron = isExpanded ? '▼' : '▶';
         const n = event.steps.length;
         return (
            '<div class="sched-row-tool sched-row-tool-expandable" data-expand-trigger="1">' +
            '<span class="sched-row-tool-chevron" aria-hidden="true">' +
            chevron +
            '</span> runs ' +
            n +
            ' step' +
            (n === 1 ? '' : 's') +
            '</div>'
         );
      }
      /* Single-tool (legacy single-step briefing or task) — same inline shape
       * the panel shipped with originally. */
      if (!event.tool_name) return '';
      const action = event.tool_action || '';
      const value = event.tool_value || '';
      const verb = event.event_type === 'briefing' ? 'briefs' : 'runs';
      const txt =
         verb +
         ': ' +
         event.tool_name +
         (action ? '.' + action : '') +
         (value ? ' (' + value + ')' : '');
      return '<div class="sched-row-tool">' + escape(txt) + '</div>';
   }

   /* Expanded delivery panel — rendered ABOVE the steps panel when a
    * briefing row is expanded AND has any non-default delivery metadata
    * (channel fan-out or TTS override).  Companion to buildDeliveryMetaBits
    * which surfaces the same info inline on the collapsed meta line.
    *
    * Non-briefing rows can't expand (no chevron), so for those the inline
    * meta-line indicators are the only surface — that's the deliberate
    * scope choice: extending expand-affordance to all event types would
    * add row chrome without enough payoff (timers/alarms/reminders don't
    * have a "steps list" to host alongside).  Users who want the full
    * "Delivers to" string for those still get it via the title="" tooltip
    * on the collapsed-meta pill. */
   function buildDeliveryPanel(event) {
      if (event.event_type !== 'briefing') return '';
      if (!state.expandedRowIds.has(event.id)) return '';
      if (!hasDeliveryMeta(event)) return '';
      const lines = [];
      const dt = (event.deliver_to || '').trim();
      const sa = event.say_aloud | 0;
      if (dt) {
         lines.push(
            '<li><span class="sched-row-delivery-label">Delivers to:</span> ' +
               '<span class="sched-row-delivery-value">' +
               escape(dt) +
               '</span></li>'
         );
      }
      if (sa === 1 || sa === 2) {
         lines.push(
            '<li><span class="sched-row-delivery-label">Speaks aloud:</span> ' +
               '<span class="sched-row-delivery-value">' +
               escape(sa === 1 ? 'Always' : 'Never') +
               '</span></li>'
         );
      }
      return '<ul class="sched-row-delivery">' + lines.join('') + '</ul>';
   }

   /* Expanded instructions panel (briefings only) — shows the per-briefing
    * summarization instructions (or a muted "none" state) plus an Edit button
    * that opens the editor modal.  Always present for an expanded briefing so
    * instructions can be ADDED even when none are set yet.  Presence is keyed on
    * state.expandedRowIds (see the cursor-safe-replaceWith note above); the
    * body text is keyed on event.instructions (event data), so a server-side
    * change re-renders the row cleanly. */
   function buildInstructionsPanel(event) {
      if (event.event_type !== 'briefing') return '';
      if (!state.expandedRowIds.has(event.id)) return '';
      const instr = (event.instructions || '').trim();
      const body = instr
         ? '<div class="sched-row-instr-text">' + escape(instr) + '</div>'
         : '<div class="sched-row-instr-empty">No custom instructions — uses the default ' +
           'briefing format.</div>';
      const btnLabel = instr ? 'Edit' : 'Add';
      return (
         '<div class="sched-row-instr">' +
         '<div class="sched-row-instr-head">' +
         '<span class="sched-row-delivery-label">Summarization instructions</span>' +
         '<button type="button" class="sched-row-instr-edit" data-edit-instructions="1"' +
         ' aria-label="' +
         escapeAttr(
            (instr ? 'Edit' : 'Add') +
               ' summarization instructions for ' +
               (event.name || 'briefing')
         ) +
         '">' +
         btnLabel +
         '</button>' +
         '</div>' +
         body +
         '</div>'
      );
   }

   /* Expanded steps panel — rendered inside the row body when the row is in
    * state.expandedRowIds.  One <ol> with one <li> per step. */
   function buildStepsPanel(event) {
      if (event.event_type !== 'briefing') return '';
      if (!Array.isArray(event.steps) || event.steps.length === 0) return '';
      if (!state.expandedRowIds.has(event.id)) return '';
      let html = '<ol class="sched-row-steps">';
      for (let i = 0; i < event.steps.length; i++) {
         const s = event.steps[i];
         const name = s.tool_name || '';
         const action = s.tool_action || '';
         const value = s.tool_value || '';
         const tail = action ? '.' + action : '';
         const argText = value ? ' (' + value + ')' : '';
         html +=
            '<li><span class="sched-row-steps-tool">' +
            escape(name + tail) +
            '</span>' +
            (argText ? '<span class="sched-row-steps-arg">' + escape(argText) + '</span>' : '') +
            '</li>';
      }
      html += '</ol>';
      return html;
   }

   /* State-coupled HTML fields — when render() reconciles existing rows
    * against the new state.events list, it compares the cached row HTML
    * against a freshly-built one to decide whether to keep the existing
    * DOM node or replace it.  These fields leak from `state.*` (NOT from
    * `event.*`) into the row HTML, which means a state flip OUTSIDE the
    * events list still produces fresh HTML for one row → triggers the
    * replaceWith branch in render() → which MUST keep cursor valid (the
    * 2026-05-28 delete-button regression was the cursor going stale on
    * this exact path).  Any future state field added here must be
    * audited against the cursor-safe-replaceWith invariant in render().
    *
    * Currently state-coupled fields:
    *   - state.armedRowId      →  `is-armed` class on the matching row
    *   - state.expandedRowIds  →  chevron glyph in buildToolLine, plus the
    *                              presence of buildStepsPanel, buildDeliveryPanel,
    *                              and buildInstructionsPanel output (briefings only)
    *
    * If the list grows, also update the block comment in render() at
    * the cursor-fix site to keep both surfaces honest. */
   function buildRowHTML(event) {
      const type = event.event_type || 'timer';
      const icon = TYPE_ICON_SVG[type] || '';
      const stateClasses = [];
      if (event.status === 'snoozed') stateClasses.push('is-snoozed');
      if (event.status === 'ringing') stateClasses.push('is-ringing');
      if (event.status === 'missed') stateClasses.push('is-missed');
      const armed = state.armedRowId === event.id ? ' is-armed' : '';

      let deleteLabel;
      let deleteAria;
      switch (event.status) {
         case 'ringing':
            deleteLabel = 'Dismiss';
            deleteAria = 'Dismiss ringing ' + (event.name || TYPE_LABEL[type] || '');
            break;
         case 'missed':
            deleteLabel = 'Acknowledge';
            deleteAria = 'Acknowledge missed ' + (event.name || '');
            break;
         default:
            deleteLabel = 'Cancel';
            deleteAria = 'Cancel ' + (event.name || '');
            break;
      }

      const snoozeGlyph =
         event.status === 'snoozed'
            ? '<span class="sched-row-snooze-glyph" aria-hidden="true">Z</span>'
            : '';

      /* The server won't dismiss a running task or briefing: no button. */
      const deleteBtn = isRunning(event)
         ? ''
         : '<button type="button" class="sched-row-delete"' +
           ' aria-label="' +
           escapeAttr(deleteAria) +
           '"' +
           ' data-delete-label="' +
           escapeAttr(deleteLabel) +
           '">' +
           '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"' +
           ' stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' +
           '<path d="M3 6h18M8 6V4a2 2 0 0 1 2-2h4a2 2 0 0 1 2 2v2m-9 0v14a2 2 0 0 0 2 2h6a2 2 0 0 0 2-2V6"/>' +
           '</svg>' +
           '</button>';

      return (
         '<li class="sched-row sched-type-' +
         type +
         ' ' +
         stateClasses.join(' ') +
         armed +
         '" data-event-id="' +
         event.id +
         '"' +
         ' data-type="' +
         escapeAttr(type) +
         '" data-status="' +
         escapeAttr(event.status) +
         '"' +
         ' data-recurrence="' +
         escapeAttr(event.recurrence) +
         '"' +
         ' tabindex="0">' +
         '<div class="sched-row-accent" aria-hidden="true"></div>' +
         '<div class="sched-row-icon" aria-hidden="true">' +
         icon +
         '</div>' +
         '<span class="sched-row-badge">' +
         escape(TYPE_LABEL[type] || type) +
         '</span>' +
         '<div class="sched-row-body">' +
         '<div class="sched-row-name">' +
         snoozeGlyph +
         escape(event.name || '') +
         '</div>' +
         '<div class="sched-row-meta">' +
         buildMetaLine(event) +
         '</div>' +
         buildToolLine(event) +
         buildDeliveryPanel(event) +
         buildInstructionsPanel(event) +
         buildStepsPanel(event) +
         '</div>' +
         '<time class="sched-row-time">' +
         escape(formatTimeColumn(event)) +
         '</time>' +
         '<div class="sched-row-actions">' +
         deleteBtn +
         '</div>' +
         '</li>'
      );
   }

   /* =============================================================================
    * Filtering + sorting
    * ============================================================================= */

   function isActiveStatus(s) {
      return s === 'pending' || s === 'snoozed' || s === 'ringing';
   }

   function eventMatchesTab(event, tab) {
      if (tab === 'all') return isActiveStatus(event.status);
      if (tab === 'missed') return event.status === 'missed';
      return isActiveStatus(event.status) && event.event_type === tab;
   }

   function eventMatchesSearch(event, q) {
      if (!q) return true;
      const qq = q.toLowerCase();
      const fields = [event.name, event.message, event.source_location];
      return fields.some((f) => f && f.toLowerCase().indexOf(qq) >= 0);
   }

   function sortForTab(events, tab) {
      if (tab === 'missed') {
         return events.slice().sort((a, b) => b.fire_at - a.fire_at);
      }
      return events.slice().sort((a, b) => {
         /* Ringing pins to top */
         if (a.status === 'ringing' && b.status !== 'ringing') return -1;
         if (b.status === 'ringing' && a.status !== 'ringing') return 1;
         return (a.effective_fire_at || a.fire_at) - (b.effective_fire_at || b.fire_at);
      });
   }

   /* =============================================================================
    * Render
    * ============================================================================= */

   function renderStats() {
      let active = 0,
         snoozed = 0,
         ringing = 0,
         missed = 0;
      state.events.forEach((e) => {
         if (e.status === 'pending') active++;
         else if (e.status === 'snoozed') snoozed++;
         else if (e.status === 'ringing') ringing++;
         else if (e.status === 'missed') missed++;
      });
      if (els.statActive) els.statActive.textContent = active;
      if (els.statSnoozed) els.statSnoozed.textContent = snoozed;
      if (els.statRinging) els.statRinging.textContent = ringing;
      if (els.statMissed) els.statMissed.textContent = missed;
   }

   function renderEmpty(tab, q) {
      if (q) {
         return (
            '<div class="sched-popover-empty-compact">No events match "' + escape(q) + '"</div>'
         );
      }
      if (tab === 'all') {
         return (
            '<div class="sched-popover-empty">' +
            '<svg class="sched-popover-empty-icon" viewBox="0 0 24 24" fill="none"' +
            ' stroke="currentColor" stroke-width="1.5" stroke-linecap="round"' +
            ' stroke-linejoin="round" aria-hidden="true">' +
            '<circle cx="12" cy="12" r="9"/>' +
            '<polyline points="12 7 12 12 15 14"/>' +
            '</svg>' +
            '<p class="sched-popover-empty-headline">Nothing scheduled</p>' +
            '<p class="sched-popover-empty-hint">' +
            'Try: <code>"set a 5 minute timer"</code><br>' +
            'or <code>"remind me at 7 PM"</code>' +
            '</p>' +
            '</div>'
         );
      }
      const tabLabel =
         tab === 'missed'
            ? 'missed events'
            : tab === 'timer'
              ? 'timers running'
              : tab === 'alarm'
                ? 'alarms scheduled'
                : tab === 'reminder'
                  ? 'reminders scheduled'
                  : tab === 'task'
                    ? 'tasks scheduled'
                    : tab === 'briefing'
                      ? 'briefings scheduled'
                      : 'events';
      return '<div class="sched-popover-empty-compact">No ' + escape(tabLabel) + '</div>';
   }

   /* Diff-driven render keyed on data-event-id.  Compared to the
    * previous full-innerHTML-replace shape, this preserves:
    *   - Scroll position (parent identity unchanged, no scrollTop reset)
    *   - Keyboard focus on rows whose HTML didn't change between renders
    *   - Open menus / armed pills (their element instances survive)
    * The cost is one extra string per visible row (cached HTML on the
    * element itself for the "did anything change" check).  Falls back
    * to full replace for the empty-state transition since there are
    * no rows to preserve in either direction.
    *
    * Recovery layer: the entire reconciliation runs inside try/catch.
    * Any uncaught DOM exception (cursor staleness, missing parent
    * pointer, etc.) silently falls back to a full innerHTML rebuild
    * from state.events — one-time flicker but the UI never lies about
    * its state.  Errors are console-logged for the next bisect. */
   function render() {
      if (!els.list) return;
      /* Pane tab (Watches / Calendar): the pane's module owns the visible
       * content; skip the scheduler event list. */
      if (isPaneTab(state.activeTab)) return;
      renderStats();
      try {
         renderInternal();
      } catch (err) {
         /* Diff-render fell over — likely an invariant the algorithm
          * depends on (cursor staleness, parent-pointer mismatch) that
          * isn't caught by the cursor-fix.  Rebuild from scratch so
          * the row state matches state.events; lose scroll/focus this
          * one render but never strand the user with a row whose click
          * handlers won't fire. */
         console.error('scheduler-queue diff-render failed; falling back to full rebuild', err);
         fullRebuild();
      }
   }

   function fullRebuild() {
      if (!els.list) return;
      const filtered = state.events.filter(
         (e) => eventMatchesTab(e, state.activeTab) && eventMatchesSearch(e, state.searchQuery)
      );
      const sorted = sortForTab(filtered, state.activeTab);
      if (sorted.length === 0) {
         els.list.innerHTML = renderEmpty(state.activeTab, state.searchQuery);
         return;
      }
      let html = '';
      for (const ev of sorted) {
         html += buildRowHTML(ev);
      }
      els.list.innerHTML = html;
      /* Re-cache _sqRowHtml on each fresh row so the next diff-render
       * has the same per-element cache invariant the diff path uses. */
      for (const child of Array.from(els.list.children)) {
         const idAttr = child.getAttribute('data-event-id');
         const id = idAttr ? parseInt(idAttr, 10) : NaN;
         if (!isNaN(id)) {
            const ev = state.events.find((e) => e.id === id);
            if (ev) child._sqRowHtml = buildRowHTML(ev);
         }
      }
      if (state.armedRowId !== null) applyArmedPillContent();
   }

   function renderInternal() {
      const filtered = state.events.filter(
         (e) => eventMatchesTab(e, state.activeTab) && eventMatchesSearch(e, state.searchQuery)
      );
      const sorted = sortForTab(filtered, state.activeTab);

      if (sorted.length === 0) {
         els.list.innerHTML = renderEmpty(state.activeTab, state.searchQuery);
         return;
      }

      /* Index existing children by event id.  Children with no
       * data-event-id (e.g., a leftover empty-state div) get cleaned
       * up by the trailing remove-orphans pass. */
      const existing = new Map();
      for (const child of Array.from(els.list.children)) {
         const idAttr = child.getAttribute('data-event-id');
         const id = idAttr ? parseInt(idAttr, 10) : NaN;
         if (!isNaN(id)) {
            existing.set(id, child);
         }
      }

      /* Walk the new ordered set and reconcile in place.  `cursor`
       * tracks where the next-expected element should land; matching
       * elements advance the cursor, mismatched elements are moved
       * via insertBefore.
       *
       * Cursor invariant: cursor MUST point at a node that is currently
       * a child of els.list (or null).  When replaceWith below detaches
       * an old node, we MUST advance cursor first if cursor was that
       * old node — otherwise the subsequent insertBefore(elem, cursor)
       * throws NotFoundError because the cursor's reference node is no
       * longer a child of the list.  This bug surfaced on the delete-
       * pill click path: buildRowHTML embeds state.armedRowId into the
       * row's `is-armed` class, so arming a row produces fresh HTML for
       * that row, replaceWith fires, and cursor would have pointed at
       * the now-detached old element. */
      const keptIds = new Set();
      let cursor = els.list.firstElementChild;
      for (const ev of sorted) {
         const html = buildRowHTML(ev);
         let elem = existing.get(ev.id);
         if (!elem) {
            /* New row — parse HTML and let the cursor placement
             * below insert it at the right spot. */
            const tmpl = document.createElement('template');
            tmpl.innerHTML = html.trim();
            elem = tmpl.content.firstElementChild;
            if (!elem) continue;
         } else if (elem._sqRowHtml !== html) {
            /* Existing row, HTML changed — replace in place.  The
             * focused descendant (if any) is unavoidably lost on this
             * row only; rows with unchanged HTML keep their focus. */
            const tmpl = document.createElement('template');
            tmpl.innerHTML = html.trim();
            const fresh = tmpl.content.firstElementChild;
            if (!fresh) continue;
            /* CURSOR FIX: if cursor was the node we're about to detach,
             * advance it to fresh first — fresh will take old elem's
             * exact slot in the list after replaceWith.  This keeps
             * cursor pointing at a live child of els.list. */
            if (cursor === elem) cursor = fresh;
            elem.replaceWith(fresh);
            elem = fresh;
         }
         elem._sqRowHtml = html;
         keptIds.add(ev.id);

         if (cursor === elem) {
            /* Already in the right slot; advance. */
            cursor = cursor.nextElementSibling;
         } else {
            /* Move (or insert) before the current cursor.  Doesn't
             * advance `cursor` — the original `cursor` element is
             * still the next-expected one in the OLD order, and we
             * haven't visited it yet.  `cursor` may be null here
             * (we walked off the end); insertBefore(elem, null) is
             * equivalent to appendChild — also valid. */
            els.list.insertBefore(elem, cursor);
         }
      }

      /* Drop any leftover children (removed events or stale empty-
       * state markup).  Defensive guard at loop top: if a future change
       * inside the reconciliation above ever detaches cursor without
       * advancing it (the documented hazard the CURSOR FIX prevents on
       * the replaceWith path), `cursor.nextElementSibling` would throw
       * NotFoundError here too.  Bail cleanly — anything we haven't
       * cleaned up gets caught by the fullRebuild fallback in render(). */
      while (cursor) {
         if (!cursor.parentNode || cursor.parentNode !== els.list) break;
         const next = cursor.nextElementSibling;
         const idAttr = cursor.getAttribute('data-event-id');
         const id = idAttr ? parseInt(idAttr, 10) : NaN;
         if (isNaN(id) || !keptIds.has(id)) {
            cursor.remove();
         }
         cursor = next;
      }

      /* Re-apply the inline-confirm pill content as post-render
       * decoration.  buildRowHTML doesn't render the "Confirm?" pill
       * markup — that's added imperatively by applyArmedPillContent()
       * on arm and stripped on disarm.  ANY row HTML change replaces
       * the row element via diff-render's replaceWith path (status
       * flip, name update, recurrence change, etc.), and the new
       * element has no pill.  state.armedRowId persists across
       * renders, so we re-apply unconditionally when armed.  If a
       * future refactor moves pill content INTO buildRowHTML, this
       * call becomes redundant but harmless (idempotent on the same
       * row id). */
      if (state.armedRowId !== null) applyArmedPillContent();

      /* Track ringing IDs so we can announce transitions via aria-live. */
      const nowRinging = new Set();
      state.events.forEach((e) => {
         if (e.status === 'ringing') nowRinging.add(e.id);
      });
      nowRinging.forEach((id) => {
         if (!state.lastRingingIds.has(id)) {
            const ev = state.events.find((e) => e.id === id);
            if (ev && els.srAnnounce) {
               els.srAnnounce.textContent =
                  (ev.name || TYPE_LABEL[ev.event_type] || 'Event') +
                  (isRunning(ev) ? ' is running' : ' is ringing');
            }
         }
      });
      state.lastRingingIds = nowRinging;
   }

   function updateIndicator() {
      if (!els.btn) return;
      let hasRinging = false;
      let hasMissed = false;
      state.events.forEach((e) => {
         if (e.status === 'ringing') hasRinging = true;
         if (e.status === 'missed') hasMissed = true;
      });
      if (hasRinging || hasMissed) {
         els.btn.classList.add('has-attention');
      } else {
         els.btn.classList.remove('has-attention');
      }
      if (hasRinging) {
         els.btn.classList.add('has-ringing');
      } else {
         els.btn.classList.remove('has-ringing');
      }
      /* aria-label reflects counts for screen-reader users */
      let label = 'Open scheduler and watches';
      const ringingCount = state.events.filter((e) => e.status === 'ringing').length;
      const missedCount = state.events.filter((e) => e.status === 'missed').length;
      if (ringingCount || missedCount) {
         const bits = [];
         if (ringingCount) bits.push(ringingCount + ' ringing');
         if (missedCount) bits.push(missedCount + ' missed');
         label += ' (' + bits.join(', ') + ')';
      }
      els.btn.setAttribute('aria-label', label);
   }

   /* =============================================================================
    * Network
    * =========================================================================== */

   function sendList() {
      if (typeof DawnWS === 'undefined' || !DawnWS.send) return;
      DawnWS.send({ type: 'scheduler_action', payload: { action: 'list' } });
   }

   function sendCancel(eventId, occurrenceOnly) {
      if (typeof DawnWS === 'undefined' || !DawnWS.send) return;
      DawnWS.send({
         type: 'scheduler_action',
         payload: {
            action: occurrenceOnly ? 'cancel_occurrence' : 'cancel',
            event_id: eventId,
         },
      });
   }

   function sendClearMissed(eventId) {
      if (typeof DawnWS === 'undefined' || !DawnWS.send) return;
      DawnWS.send({
         type: 'scheduler_action',
         payload: { action: 'clear_missed', event_id: eventId },
      });
   }

   /* Set/clear a briefing's summarization instructions.  Empty string clears
    * (server contract).  The server broadcasts scheduler_events_changed on
    * success → refresh() re-renders, so no optimistic update is needed. */
   function sendUpdateInstructions(eventId, instructions) {
      if (typeof DawnWS === 'undefined' || !DawnWS.send) return;
      DawnWS.send({
         type: 'scheduler_action',
         payload: { action: 'update', event_id: eventId, instructions: instructions },
      });
   }

   function handleListResponse(payload) {
      if (!payload) return;
      if (payload.success === false) {
         /* Keep what the panel shows; an empty list would read as "nothing scheduled". */
         if (typeof DawnToast !== 'undefined') DawnToast.show(payload.error, 'error');
         return;
      }
      state.events = Array.isArray(payload.events) ? payload.events : [];
      updateIndicator();
      if (state.isOpen) render();
   }

   function refresh() {
      sendList();
   }

   /* =============================================================================
    * Inline-confirm flow
    * ============================================================================= */

   function clearArm() {
      if (state.armedTimer) {
         clearTimeout(state.armedTimer);
         state.armedTimer = null;
      }
      if (state.armedRowId !== null) {
         /* Re-render to disarm the row's visual state */
         state.armedRowId = null;
         if (state.isOpen) render();
         announce('Cancel discarded');
      }
   }

   function announce(text) {
      if (els.srAnnounce) els.srAnnounce.textContent = text;
   }

   function armRow(eventId, nameText) {
      /* Single-armed invariant — arming row B disarms row A */
      if (state.armedRowId !== null && state.armedRowId !== eventId) {
         clearTimeout(state.armedTimer);
         state.armedTimer = null;
      }
      state.armedRowId = eventId;
      state.armedTimer = setTimeout(() => {
         clearArm();
      }, 3000);
      render();
      announce('Confirm cancel ' + (nameText || ''));
   }

   function applyArmedPillContent() {
      if (state.armedRowId === null) return;
      const sel = els.list.querySelector(
         '.sched-row[data-event-id="' + state.armedRowId + '"] .sched-row-delete'
      );
      if (!sel) return;
      sel.classList.add('armed');
      const label = sel.getAttribute('data-delete-label') || 'Cancel';
      sel.textContent = '× ' + label + '?';
   }

   /* =============================================================================
    * Recurring-cancel disambiguation popup
    * ============================================================================= */

   function closeMenu() {
      const existing = els.popover.querySelector('.sched-recurring-menu');
      if (existing) existing.remove();
      state.menuOpenForId = null;
   }

   function openRecurringMenu(rowEl, eventId, nameText) {
      closeMenu();
      const menu = document.createElement('div');
      menu.className = 'dawn-split-menu anchor-right below sched-recurring-menu';
      menu.setAttribute('role', 'menu');
      menu.innerHTML =
         '<button type="button" class="dropdown-item" role="menuitem"' +
         ' data-cancel-mode="occurrence">Cancel this occurrence</button>' +
         '<button type="button" class="dropdown-item" role="menuitem"' +
         ' data-cancel-mode="series">Cancel the series</button>';

      /* Anchor the menu to the trash button via inline position. */
      const trash = rowEl.querySelector('.sched-row-delete');
      if (!trash) return;
      const actions = rowEl.querySelector('.sched-row-actions');
      if (!actions) return;
      /* Make actions a relative anchor so the absolute menu lands beneath it */
      if (getComputedStyle(actions).position === 'static') {
         actions.style.position = 'relative';
      }
      actions.appendChild(menu);
      state.menuOpenForId = eventId;

      const onSelect = (mode) => {
         closeMenu();
         clearArm();
         /* Optimistic remove */
         removeRowOptimistic(eventId);
         sendCancel(eventId, mode === 'occurrence');
      };
      menu.addEventListener('click', (e) => {
         const btn = e.target.closest('[data-cancel-mode]');
         if (!btn) return;
         e.stopPropagation();
         onSelect(btn.getAttribute('data-cancel-mode'));
      });
   }

   function removeRowOptimistic(eventId) {
      const idx = state.events.findIndex((e) => e.id === eventId);
      if (idx >= 0) {
         state.events.splice(idx, 1);
         state.expandedRowIds.delete(eventId);
         updateIndicator();
         render();
      }
   }

   /* =============================================================================
    * Event delegation — clicks within the list and the popover
    * ============================================================================= */

   function onListClick(e) {
      /* Edit-instructions button (inside an expanded briefing) opens the editor
       * modal — checked first so it isn't read as an expand/disarm click. */
      const instrEditBtn = e.target.closest('[data-edit-instructions]');
      if (instrEditBtn) {
         const row = instrEditBtn.closest('.sched-row');
         if (row) {
            const eventId = parseInt(row.getAttribute('data-event-id'), 10);
            e.stopPropagation();
            openInstructionsEditor(eventId);
            return;
         }
      }

      /* Expand-toggle has priority over the disarm-on-empty-click default —
       * clicking the chevron should expand/collapse, not just disarm. */
      const expandTrigger = e.target.closest('[data-expand-trigger]');
      if (expandTrigger) {
         const row = expandTrigger.closest('.sched-row');
         if (row) {
            const eventId = parseInt(row.getAttribute('data-event-id'), 10);
            if (state.expandedRowIds.has(eventId)) {
               state.expandedRowIds.delete(eventId);
            } else {
               state.expandedRowIds.add(eventId);
            }
            e.stopPropagation();
            render();
            return;
         }
      }

      const trashBtn = e.target.closest('.sched-row-delete');
      if (!trashBtn) {
         /* Click was elsewhere in the list — disarm any pending row */
         clearArm();
         return;
      }
      const row = trashBtn.closest('.sched-row');
      if (!row) return;
      const eventId = parseInt(row.getAttribute('data-event-id'), 10);
      const status = row.getAttribute('data-status');
      const recurrence = row.getAttribute('data-recurrence');
      const event = state.events.find((ev) => ev.id === eventId);
      const nameText = event ? event.name || '' : '';

      e.stopPropagation();

      if (status === 'ringing') {
         /* Send existing dismiss action — same handler used by banner */
         DawnWS.send({
            type: 'scheduler_action',
            payload: { action: 'dismiss', event_id: eventId },
         });
         removeRowOptimistic(eventId);
         return;
      }
      if (status === 'missed') {
         /* Server-side clear: flips status='missed' → 'dismissed' so the row
          * stops surfacing in the panel.  Without this, a local-only remove
          * would come back on the next scheduler_events_changed refresh and
          * re-light the dot. */
         removeRowOptimistic(eventId);
         sendClearMissed(eventId);
         return;
      }

      /* Pending / snoozed: inline-confirm flow */
      if (recurrence && recurrence !== 'once') {
         /* Skip inline-confirm — open the disambiguation menu directly */
         openRecurringMenu(row, eventId, nameText);
         return;
      }

      if (state.armedRowId === eventId) {
         /* Second click → confirm */
         const id = eventId;
         clearArm();
         removeRowOptimistic(id);
         sendCancel(id, false);
         return;
      }
      armRow(eventId, nameText);
      /* After re-render, set the armed pill content */
      applyArmedPillContent();
   }

   function onListKeydown(e) {
      // Escape (staged menu → armed-row → close-panel) is handled by the
      // DawnEscStack registration in open(); this handler owns only the
      // row-level Delete/Backspace/Enter shortcuts.
      if (e.key === 'Delete' || e.key === 'Backspace' || e.key === 'Enter') {
         const row = e.target.closest('.sched-row');
         /* Enter on a child element (e.g. the trash button) already fires
          * the button's click handler — don't double-fire.  Only intercept
          * Enter when focus is on the LI itself.  Delete/Backspace are
          * row-level shortcuts regardless of inner focus. */
         if (row && (e.key !== 'Enter' || e.target === row)) {
            const trash = row.querySelector('.sched-row-delete');
            if (trash) {
               e.preventDefault();
               trash.click();
            }
         }
      }
   }

   function onDocClick(e) {
      if (!state.isOpen) return;
      /* A layered dialog — the Watches add/edit modal or a confirm dialog — is
       * rendered at BODY level, outside this popover.  Without this guard the
       * outside-click test below would read a click inside such a modal as an
       * outside click and tear the popover (and the modal) down on the first
       * interaction.  Skip while any modal is open. */
      if (
         e.target.closest &&
         e.target.closest('.modal:not(.hidden), .modal-overlay:not(.hidden)')
      ) {
         return;
      }
      /* Click outside the popover entirely → close it */
      if (
         els.popover &&
         !els.popover.contains(e.target) &&
         e.target !== els.btn &&
         (!els.btn || !els.btn.contains(e.target))
      ) {
         close();
         return;
      }
      /* Click inside the popover but outside any armed row / open menu → disarm */
      if (state.armedRowId !== null) {
         const armedRow = els.list.querySelector(
            '.sched-row[data-event-id="' + state.armedRowId + '"]'
         );
         if (armedRow && !armedRow.contains(e.target)) {
            clearArm();
         }
      }
      if (state.menuOpenForId !== null) {
         const openMenu = els.popover.querySelector('.sched-recurring-menu');
         if (openMenu && !openMenu.contains(e.target)) {
            closeMenu();
         }
      }
      if (state.clearMissedArmed && e.target !== els.clearMissedBtn) {
         disarmClearMissed();
      }
   }

   /* =============================================================================
    * Clear-all-missed footer (inline-confirm pattern)
    * ============================================================================= */

   function disarmClearMissed() {
      if (state.clearMissedTimer) {
         clearTimeout(state.clearMissedTimer);
         state.clearMissedTimer = null;
      }
      state.clearMissedArmed = false;
      if (els.clearMissedBtn) {
         els.clearMissedBtn.classList.remove('armed');
         els.clearMissedBtn.textContent = 'Clear all missed';
      }
   }

   function onClearMissedClick(e) {
      e.stopPropagation();
      const missed = state.events.filter((ev) => ev.status === 'missed');
      if (missed.length === 0) return;
      if (!state.clearMissedArmed) {
         state.clearMissedArmed = true;
         els.clearMissedBtn.classList.add('armed');
         els.clearMissedBtn.textContent = 'Confirm clear (' + missed.length + ')?';
         state.clearMissedTimer = setTimeout(disarmClearMissed, 3000);
         return;
      }
      /* Confirmed — server-side clear for each missed event so the dot
       * actually goes away (local-only removal would return on next refetch). */
      missed.forEach((ev) => {
         removeRowOptimistic(ev.id);
         sendClearMissed(ev.id);
      });
      disarmClearMissed();
   }

   /* =============================================================================
    * Tab + search wiring
    * ============================================================================= */

   /* Tab strip — bound to the shared DawnTablist helper in init().
    * Click + ←/→/Home/End handled centrally; consumer just owns
    * state and re-applies DOM via tablist.sync() after state change. */
   let tablist = null;

   /* Pane tabs: tabs that swap the WHOLE pane (genuinely different content,
    * owned by another module) rather than filtering the shared event list.
    * Each entry maps a tab name → its DOM pane element + its owning module
    * (both resolved lazily: els is populated in init(), the modules are
    * separate globals loaded before this file).  Adding a pane tab is one
    * entry here instead of editing the four sites below (applyPaneVisibility,
    * close, render, the ticker) — this is the local answer to the N-pane
    * hand-wiring smell. */
   const PANES = {
      watches: {
         pane: () => els.watchesPane,
         mod: () => (typeof DawnWatches !== 'undefined' ? DawnWatches : null),
      },
      calendar: {
         pane: () => els.calendarPane,
         mod: () => (typeof DawnCalendar !== 'undefined' ? DawnCalendar : null),
      },
   };

   function isPaneTab(tab) {
      return Object.prototype.hasOwnProperty.call(PANES, tab);
   }

   /* Swap between the scheduler event list and a pane (Watches / Calendar) based
    * on the active tab.  A pane tab shows genuinely different content owned by
    * its module, so we hide the scheduler-only chrome (stats / search / list /
    * footer) rather than filter the shared list, and hand activation to the
    * owning module (which owns that pane's data + rendering + live polling). */
   function applyPaneVisibility() {
      const onPane = isPaneTab(state.activeTab);
      if (els.statsBar) els.statsBar.classList.toggle('hidden', onPane);
      if (els.searchWrap) els.searchWrap.classList.toggle('hidden', onPane);
      if (els.list) els.list.classList.toggle('hidden', onPane);
      if (els.footer) els.footer.classList.toggle('hidden', onPane);
      for (const key of Object.keys(PANES)) {
         const active = state.activeTab === key;
         const paneEl = PANES[key].pane();
         if (paneEl) paneEl.classList.toggle('hidden', !active);
         const mod = PANES[key].mod();
         if (mod) {
            if (active) mod.activate();
            else mod.deactivate();
         }
      }
   }

   function setTab(tab) {
      if (state.activeTab === tab) return;
      state.activeTab = tab;
      clearArm();
      if (tablist) tablist.sync();
      applyPaneVisibility();
      render();
   }

   function onSearchInput(e) {
      state.searchQuery = (e.target.value || '').trim();
      render();
   }

   /* =============================================================================
    * Countdown ticker — only runs while popover is open
    * ============================================================================= */

   function startCountdown() {
      stopCountdown();
      state.countdownTimer = setInterval(() => {
         /* Only re-render time columns if there's at least one short-fuse
          * timer in the visible set.  Skip otherwise to avoid pointless
          * DOM churn. */
         const needsTick = state.events.some(
            (e) =>
               e.event_type === 'timer' &&
               isActiveStatus(e.status) &&
               (e.effective_fire_at || e.fire_at) - Math.floor(Date.now() / 1000) < 3600
         );
         if (needsTick && state.isOpen && !isPaneTab(state.activeTab)) {
            /* Only update time columns in-place — avoids tearing down the
             * armed pill or open menu.  Skipped on a pane tab (Watches /
             * Calendar), where the event list is hidden. */
            updateTimeColumns();
         }
      }, 1000);
   }

   function stopCountdown() {
      if (state.countdownTimer) {
         clearInterval(state.countdownTimer);
         state.countdownTimer = null;
      }
   }

   function updateTimeColumns() {
      if (!els.list) return;
      const rows = els.list.querySelectorAll('.sched-row');
      rows.forEach((row) => {
         const eventId = parseInt(row.getAttribute('data-event-id'), 10);
         const event = state.events.find((e) => e.id === eventId);
         if (!event) return;
         const t = row.querySelector('.sched-row-time');
         if (t) t.textContent = formatTimeColumn(event);
         const when = row.querySelector('.sched-row-when');
         if (when && event.status !== 'ringing' && event.status !== 'missed') {
            when.textContent = formatWhen(event);
         }
      });
   }

   /* =============================================================================
    * Open / close / toggle
    * ============================================================================= */

   function open() {
      if (!els.popover) return;
      // Close the doc-library panel if it's open — it shares this top-right slot
      // but is sticky (no outside-click close), so it must be closed explicitly.
      if (typeof DawnDocLibrary !== 'undefined') DawnDocLibrary.close();
      if (typeof DawnCodeProjects !== 'undefined') DawnCodeProjects.close();
      if (typeof DawnJobs !== 'undefined') DawnJobs.close();
      state.triggerEl = document.activeElement;
      els.popover.classList.remove('hidden');
      if (els.btn) els.btn.setAttribute('aria-expanded', 'true');
      state.isOpen = true;
      /* Staged Escape on the global stack: close an open row menu first, then an
       * armed row, then the panel. */
      if (state.escToken) DawnEscStack.unregister(state.escToken);
      state.escToken = DawnEscStack.register(() => {
         if (state.menuOpenForId !== null) {
            closeMenu();
            return true;
         }
         if (state.armedRowId !== null) {
            clearArm();
            return true;
         }
         close();
         return true;
      });
      sendList();
      startCountdown();
      /* Restore the correct pane (event list vs Watches) for the active tab —
       * activeTab persists across close/open, so a user who left on Watches
       * gets it back (and its live-value polling restarts). */
      applyPaneVisibility();
      /* Defer focus so the popover is in the layout when we focus the close
       * button — avoids triggering the focus-back-to-trigger fallback. */
      setTimeout(() => {
         if (els.closeBtn) els.closeBtn.focus();
      }, 0);
      /* Trap Tab/Shift+Tab within the popover.  skipInitialFocus
       * because we manage initial focus above (close button after
       * layout settles).  Cleanup stored on state and fired in
       * close() so the listener is removed when the popover hides.
       * The shared helper is exposed on window.DawnSettingsModals
       * (the `Modals` short alias is local to settings.js). */
      const M = window.DawnSettingsModals;
      if (M && typeof M.trapFocus === 'function') {
         state.focusTrapCleanup = M.trapFocus(els.popover, { skipInitialFocus: true });
      }
   }

   function close() {
      if (!els.popover) return;
      els.popover.classList.add('hidden');
      if (els.btn) els.btn.setAttribute('aria-expanded', 'false');
      state.isOpen = false;
      if (state.escToken) {
         DawnEscStack.unregister(state.escToken);
         state.escToken = null;
      }
      clearArm();
      disarmClearMissed();
      closeMenu();
      stopCountdown();
      /* Stop every pane's live polling / servicing while the popover is hidden. */
      for (const key of Object.keys(PANES)) {
         const mod = PANES[key].mod();
         if (mod) mod.deactivate();
      }
      if (state.focusTrapCleanup) {
         state.focusTrapCleanup();
         state.focusTrapCleanup = null;
      }
      /* Focus return: back to the trigger button if it's the canonical
       * source, otherwise leave focus where it was. */
      if (els.btn && (!state.triggerEl || state.triggerEl === document.body)) {
         els.btn.focus();
      } else if (state.triggerEl && document.contains(state.triggerEl)) {
         state.triggerEl.focus();
      }
   }

   function toggle() {
      if (state.isOpen) close();
      else open();
   }

   /* =============================================================================
    * Instructions editor modal (briefings)
    *
    * Rendered at BODY level (outside the popover list) so it sidesteps the
    * row-HTML diff-reconcile entirely, and onDocClick already skips clicks
    * inside `.modal:not(.hidden)`.  Mirrors the Watches modal pattern:
    * DawnEscStack for Escape, an element-scoped focus trap, backdrop-click
    * dismiss, and trigger-focus restore.
    * ============================================================================= */

   let instrModalEl = null;
   let instrModalPrevFocus = null;
   let instrModalEscToken = null;
   let instrModalEventId = 0;

   function instrModalKeydown(e) {
      if (e.key !== 'Tab' || !instrModalEl) return;
      const focusable = Array.from(
         instrModalEl.querySelectorAll(
            'button, input, select, textarea, [tabindex]:not([tabindex="-1"])'
         )
      ).filter((el) => el.offsetParent !== null);
      if (focusable.length === 0) return;
      const first = focusable[0];
      const last = focusable[focusable.length - 1];
      if (e.shiftKey && document.activeElement === first) {
         e.preventDefault();
         last.focus();
      } else if (!e.shiftKey && document.activeElement === last) {
         e.preventDefault();
         first.focus();
      }
   }

   function createInstructionsModal() {
      if (instrModalEl) return instrModalEl;
      instrModalEl = document.createElement('div');
      instrModalEl.className = 'modal hidden';
      instrModalEl.setAttribute('role', 'dialog');
      instrModalEl.setAttribute('aria-modal', 'true');
      instrModalEl.setAttribute('aria-labelledby', 'sched-instr-modal-title');
      instrModalEl.innerHTML =
         '<div class="modal-content">' +
         '<h3 id="sched-instr-modal-title">Briefing instructions</h3>' +
         '<div class="dawn-form">' +
         '<div class="form-group">' +
         '<label for="sched-instr-textarea">How should this briefing be summarized?</label>' +
         '<textarea id="sched-instr-textarea" rows="7" maxlength="1023" ' +
         'placeholder="e.g. Lead with anything time-sensitive, keep it under five bullets, ' +
         'skip the pleasantries."></textarea>' +
         '<div class="form-hint">Steers tone, structure, length, and emphasis (up to about ' +
         '1000 characters). Saving replaces the current instructions; leave empty to clear and ' +
         'use the default briefing format.</div>' +
         '</div>' +
         '<div class="form-actions">' +
         '<button type="button" class="btn btn-secondary" data-instr-cancel>Cancel</button>' +
         '<button type="button" class="btn btn-primary" data-instr-save>Save</button>' +
         '</div>' +
         '</div>' +
         '</div>';
      instrModalEl.addEventListener('click', (e) => {
         if (e.target === instrModalEl) hideInstructionsModal();
      });
      instrModalEl.addEventListener('keydown', instrModalKeydown);
      instrModalEl
         .querySelector('[data-instr-cancel]')
         .addEventListener('click', hideInstructionsModal);
      instrModalEl.querySelector('[data-instr-save]').addEventListener('click', saveInstructions);
      document.body.appendChild(instrModalEl);
      return instrModalEl;
   }

   function openInstructionsEditor(eventId) {
      const event = state.events.find((ev) => ev.id === eventId);
      if (!event || event.event_type !== 'briefing') return;
      createInstructionsModal();
      instrModalEventId = eventId;
      /* Capture the trigger for focus-restore only on a genuine fresh open
       * (token not yet registered) — re-entering while already open must not
       * overwrite the saved trigger with an in-modal element. */
      if (instrModalEscToken === null) instrModalPrevFocus = document.activeElement;
      /* Name the briefing in the title so multi-briefing setups don't lose the
       * edit target (also what the screen reader announces via aria-labelledby). */
      const titleEl = instrModalEl.querySelector('#sched-instr-modal-title');
      if (titleEl) {
         titleEl.textContent = event.name
            ? 'Instructions — ' + event.name
            : 'Briefing instructions';
      }
      const ta = instrModalEl.querySelector('#sched-instr-textarea');
      const existing = event.instructions || '';
      if (ta) ta.value = existing;
      instrModalEl.classList.remove('hidden');
      if (instrModalEscToken === null) {
         instrModalEscToken = DawnEscStack.register(() => {
            hideInstructionsModal();
            return true;
         });
      }
      if (ta) {
         ta.focus();
         /* Select-all only when adding fresh; for an edit, place the caret at the
          * end so the first keystroke doesn't wipe existing instructions. */
         if (existing) ta.setSelectionRange(existing.length, existing.length);
         else ta.select();
      }
   }

   function hideInstructionsModal() {
      if (instrModalEl) instrModalEl.classList.add('hidden');
      if (instrModalEscToken !== null) {
         DawnEscStack.unregister(instrModalEscToken);
         instrModalEscToken = null;
      }
      instrModalEventId = 0;
      if (instrModalPrevFocus) {
         instrModalPrevFocus.focus();
         instrModalPrevFocus = null;
      }
   }

   function saveInstructions() {
      if (!instrModalEl || instrModalEventId <= 0) {
         hideInstructionsModal();
         return;
      }
      const ta = instrModalEl.querySelector('#sched-instr-textarea');
      const value = ta ? ta.value : '';
      /* Enforce the server's true limit (UTF-8 bytes), not the textarea's UTF-16
       * maxlength, so a non-ASCII value isn't silently truncated on the server. */
      const bytes =
         typeof TextEncoder !== 'undefined' ? new TextEncoder().encode(value).length : value.length;
      if (bytes > INSTR_MAX_BYTES) {
         /* Blocking error on the primary action: announce assertively (not the
          * default polite warning) so assistive tech surfaces it, and keep the
          * modal open so the user can trim in place. */
         if (typeof DawnToast !== 'undefined') {
            DawnToast.show(
               'Instructions are a bit too long — please shorten them and try again.',
               'warning',
               4000,
               { assertive: true }
            );
         }
         return; /* keep the modal open so the user can trim */
      }
      sendUpdateInstructions(instrModalEventId, value);
      hideInstructionsModal();
   }

   /* =============================================================================
    * Visibility (auth-gated header button)
    * ============================================================================= */

   function updateVisibility(authState) {
      if (!els.btn) return;
      const ok = authState && authState.authenticated;
      els.btn.classList.toggle('hidden', !ok);
      if (!ok && state.isOpen) close();
   }

   /* =============================================================================
    * Init
    * ============================================================================= */

   function init() {
      els.btn = document.getElementById('scheduler-btn');
      els.popover = document.getElementById('scheduler-popover');
      els.closeBtn = document.getElementById('scheduler-close');
      els.list = document.getElementById('sched-popover-list');
      els.searchInput = document.getElementById('sched-popover-search-input');
      els.statActive = document.getElementById('sched-stat-active');
      els.statSnoozed = document.getElementById('sched-stat-snoozed');
      els.statRinging = document.getElementById('sched-stat-ringing');
      els.statMissed = document.getElementById('sched-stat-missed');
      els.clearMissedBtn = document.getElementById('sched-clear-missed');
      els.srAnnounce = document.getElementById('sched-popover-sr-announce');
      els.tabs = els.popover ? Array.from(els.popover.querySelectorAll('.sched-popover-tab')) : [];
      els.statsBar = els.popover ? els.popover.querySelector('.sched-popover-stats') : null;
      els.searchWrap = els.popover ? els.popover.querySelector('.sched-popover-search') : null;
      els.footer = els.popover ? els.popover.querySelector('.sched-popover-footer') : null;
      els.watchesPane = document.getElementById('watches-pane');
      els.calendarPane = document.getElementById('calendar-pane');

      if (!els.btn || !els.popover) return;

      els.btn.addEventListener('click', toggle);
      if (els.closeBtn) els.closeBtn.addEventListener('click', close);
      /* Another zone changes every time shown. */
      DawnEvents.on('timezone', function () {
         if (state.isOpen) render();
      });
      if (els.searchInput) els.searchInput.addEventListener('input', onSearchInput);
      if (els.clearMissedBtn) els.clearMissedBtn.addEventListener('click', onClearMissedClick);

      /* Bind tab strip via shared helper: handles click + arrow-key
       * navigation + roving tabindex.  Consumer just owns activeTab
       * state and calls tablist.sync() inside setTab() after updating. */
      if (window.DawnTablist && els.tabs.length > 0) {
         tablist = window.DawnTablist.bind({
            tabs: els.tabs,
            getActive: () => state.activeTab,
            onActivate: (name) => setTab(name),
         });
         tablist.sync(); /* initial markup → matches state.activeTab */
      }

      if (els.list) {
         els.list.addEventListener('click', onListClick);
         els.list.addEventListener('keydown', onListKeydown);
      }

      /* Escape (including the staged menu/armed-row cases) is handled via
       * DawnEscStack — registered in open(), unregistered in close(). */

      state.docClickHandler = onDocClick;
      document.addEventListener('click', state.docClickHandler, true);

      /* Initial fetch if already authenticated.  If not, the auth event will
       * trigger updateVisibility + the next dawn.js init pass calls refresh. */
      if (
         typeof DawnState !== 'undefined' &&
         DawnState.authState &&
         DawnState.authState.authenticated
      ) {
         sendList();
      }
   }

   window.DawnSchedulerQueue = {
      init,
      open,
      close,
      toggle,
      refresh,
      handleListResponse,
      updateVisibility,
   };
})();
