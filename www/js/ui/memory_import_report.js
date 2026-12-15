/**
 * DAWN Memory — Import report
 *
 * Renders a memory_import frame (a preview, or a finished import) into the
 * Import modal's preview area: the counts per kind, what needs a look (values
 * kept because this store already has another, items forgotten since the file
 * was made, text that reads like instructions with the switch that keeps a
 * backup's own tags, near-duplicates of a pasted line, the file's "you",
 * every new preference and contact), a sample of the new facts as they will
 * be stored, and what the file does not carry; a Replace's own section comes
 * from memory_import_replace.js.  All text is set with
 * textContent (it is the user's data).
 *
 * Loaded before memory_import.js, which calls DawnMemoryImportReport.render
 * and .headline.
 */
(function () {
   'use strict';

   function el(tag, className, text) {
      const node = document.createElement(tag);
      if (className) node.className = className;
      if (text !== undefined) node.textContent = text;
      return node;
   }

   function plural(n, one, many) {
      return `${n} ${n === 1 ? one : many}`;
   }

   /* Each kind's counts in the frame, in the order shown. */
   const KINDS = [
      ['facts', 'Facts', 'fact', 'facts'],
      ['preferences', 'Preferences', 'preference', 'preferences'],
      ['entities', 'People and things', 'person or thing', 'people and things'],
      ['relations', 'Links between people and things', 'link', 'links'],
      ['summaries', 'Conversation summaries', 'conversation summary', 'conversation summaries'],
      ['contacts', 'Contacts', 'contact', 'contacts'],
   ];

   /* A file's own tag on a row that reads like instructions, in words. */
   const TAG_WORDS = {
      yours: 'yours',
      web: 'from a web page',
      email: 'from an email',
      research: 'from a research report',
      messaging: 'from a chat message',
      document: 'from a document',
      mcp: 'from a connected tool',
      other: 'from somewhere else',
      calendar: 'from a calendar',
   };

   function addedTotal(p) {
      return KINDS.reduce((n, [key]) => n + (p[key]?.added || 0), 0);
   }

   /* The forgotten items the file has (each counted once). */
   function forgottenTotal(p) {
      return p.attention?.totals?.forgotten || 0;
   }

   /* The badges for one kind's counts, zeros left out; the words carry the
    * meaning, the colour only repeats it. */
   function countChips(label, c, forgotten, key) {
      if (!c) return null;
      const links = key === 'relations';
      const chips = [
         [c.added, 'new', 'accent'],
         [c.known, 'already here', 'muted'],
         [
            c.kept_current,
            links ? 'different value already here (kept)' : "differ from what's here (yours kept)",
            'warning soft',
         ],
         [
            forgotten,
            links
               ? 'belong to a fact you asked me to forget (skipped)'
               : 'you asked me to forget (skipped)',
            'warning soft',
         ],
         [c.marked_outside, 'read like instructions', 'warning soft'],
         [c.expired, 'no longer current in the file (skipped)', 'muted'],
         [c.too_old, 'older than your summary retention limit (skipped)', 'muted'],
         [c.detached, "skipped: the fact, person or thing they go with wasn't imported", 'muted'],
         [c.unused, 'skipped: nothing in the file mentions them', 'muted'],
         [c.shortened, 'shortened to fit', 'muted'],
         [c.invalid, 'unreadable', 'error'],
         [c.failed, "couldn't be saved", 'error'],
      ].filter(([n]) => n > 0);
      if (chips.length === 0) return null;
      const line = el('div', 'memory-import-counts');
      line.appendChild(el('span', 'memory-import-count-label', `${label}:`));
      chips.forEach(([n, words, tone]) => {
         line.appendChild(el('span', `dawn-badge ${tone}`, `${n} ${words}`));
      });
      return line;
   }

   function itemText(item) {
      if (item.kind === 'preference') return `${item.category}: ${item.text}`;
      if (item.kind === 'relation') return `${item.subject}, ${item.relation}: ${item.text}`;
      if (item.kind === 'contact') {
         const label = item.label ? ` (${item.label})` : '';
         return `${item.entity}, ${item.field_type}${label}: ${item.text}`;
      }
      return item.text;
   }

   /* A section: its title with the total, the items, "and N more" past the list. */
   function section(title, items, total, renderItem) {
      if (!items || items.length === 0) return null;
      const wrap = el('section', 'memory-import-section');
      wrap.appendChild(el('h4', 'memory-import-section-title', `${title} (${total})`));
      const ul = el('ul', 'memory-import-items');
      ul.setAttribute('role', 'list');
      items.forEach((item) => ul.appendChild(renderItem(item)));
      wrap.appendChild(ul);
      if (total > items.length) {
         wrap.appendChild(el('p', 'memory-import-more', `and ${total - items.length} more`));
      }
      return wrap;
   }

   function plainItem(item) {
      return el('li', 'preview-item', itemText(item));
   }

   function pairItem(item, fileLabel, otherLabel, otherKey) {
      const li = el('li', 'preview-item');
      li.appendChild(el('div', null, `${fileLabel}: ${itemText(item)}`));
      li.appendChild(el('div', 'memory-import-pair', `${otherLabel}: ${item[otherKey] || ''}`));
      return li;
   }

   /**
    * The one-line summary: what will happen (a preview, following the
    * forgotten switch) or what did.
    */
   /* "3 facts, 1 preference" for each kind with new rows. */
   function byKind(p) {
      return KINDS.map(([key, , one, many]) => {
         const n = p[key]?.added || 0;
         return n > 0 ? plural(n, one, many) : null;
      })
         .filter(Boolean)
         .join(', ');
   }

   /* An entity already here marked as you: the one change an import makes to
    * what's here, and one that needs no new rows. */
   function promotes(p) {
      return p.attention?.self?.action === 'promoted';
   }

   /* What an import of this preview changes: rows it adds, and a promotion. */
   function changeTotal(p) {
      return addedTotal(p) + (promotes(p) ? 1 : 0);
   }

   /* The headline: what will happen (a preview, made with the switches shown)
    * or what did. */
   function headline(p, committed) {
      if (committed && p.stopped) return p.error;
      if (p.replace && window.DawnMemoryImportReplace) {
         return DawnMemoryImportReplace.headline(p, committed);
      }
      const added = addedTotal(p);
      const name = p.attention?.self?.name;
      if (committed) {
         if (added > 0) return `Imported ${plural(added, 'item', 'items')}: ${byKind(p)}.`;
         return promotes(p) ? `Marked ${name} as you.` : 'Nothing new was imported.';
      }
      if (added > 0) {
         return (
            `Will add ${plural(added, 'item', 'items')}: ${byKind(p)}.` +
            (promotes(p) ? '' : ' Nothing already here changes.')
         );
      }
      if (promotes(p)) return `Will mark ${name} as you. Nothing else changes.`;
      if (forgottenTotal(p) > 0) {
         return (
            'Nothing new to import, unless you include the ' +
            `${plural(forgottenTotal(p), 'memory', 'memories')} you asked me to forget.`
         );
      }
      return 'Nothing new to import.';
   }

   /* Where the file's "you" goes here, when that isn't plain (in the tense of
    * a preview or of what was done). */
   function selfNote(p, committed) {
      const self = p.attention?.self;
      if (!self) return null;
      const x = self.file_name;
      const y = self.name;
      if (self.action === 'mapped') {
         return (
            `In the file you are ${x}. Here you are ${y}, so what it says about ${x} ` +
            `${committed ? 'was' : 'is'} added to ${y}.`
         );
      }
      if (self.action === 'promoted') {
         return `${y} here ${committed ? 'was' : 'will be'} marked as you, because the file says it is you.`;
      }
      if (self.action === 'added') {
         return `${x} ${committed ? 'was' : 'will be'} added as you, because the file says it is you.`;
      }
      return (
         `The file names ${x} as its owner. That ${committed ? "wasn't" : "isn't"} applied, ` +
         "because the file isn't marked as your own DAWN backup."
      );
   }

   /* Notes about what the file holds that isn't imported. */
   function notes(p, committed) {
      const out = [];
      const self = selfNote(p, committed);
      if (self) out.push(self);
      const ni = p.not_imported;
      if (ni && (ni.entities > 0 || ni.relations > 0)) {
         out.push(
            'Not imported from this older (version 1) file: ' +
               `${plural(ni.entities, 'person or thing', 'people and things')} and ` +
               `${plural(ni.relations, 'link', 'links')} between them. An import of a ` +
               'version 1 file brings in facts and preferences only. Export again from this ' +
               'DAWN to get a file that carries them.'
         );
      }
      if (p.format === 'json' || p.format === 'dawn_text') {
         out.push("A memory file doesn't carry your profile, settings, notes or conversations.");
      }
      return out;
   }

   function forgottenTitle(p, committed) {
      if (!committed) {
         return p.include_forgotten
            ? 'You asked me to forget these: they will be imported'
            : 'You asked me to forget these';
      }
      return p.include_forgotten
         ? 'Imported although you had forgotten them'
         : 'Skipped: you asked me to forget these';
   }

   /* The forgotten facts and the links that go with them, with the switch to
    * import them anyway (preview only; moving it previews again). */
   function forgottenSection(p, committed, onToggle) {
      const a = p.attention || {};
      const t = a.totals || {};
      const items = (a.forgotten || []).concat(a.forgotten_links || []);
      const total = (t.forgotten || 0) + (t.forgotten_links || 0);
      const wrap = section(forgottenTitle(p, committed), items, total, plainItem);
      if (!wrap || committed) return wrap;
      const row = el('label', 'dawn-toggle-row memory-import-forgotten-row');
      const box = el('input', 'dawn-toggle');
      box.type = 'checkbox';
      box.id = 'memory-import-forgotten';
      box.checked = !!p.include_forgotten;
      box.addEventListener('change', onToggle);
      row.appendChild(box);
      row.appendChild(el('span', 'dawn-toggle-label', 'Import these too'));
      wrap.appendChild(row);
      return wrap;
   }

   /* The rows the injection filter flagged, each with the file's own tag. */
   function flaggedSection(p) {
      const a = p.attention || {};
      const title = p.as_in_file
         ? 'Read like instructions: saved with the tag the file gave them'
         : 'Read like instructions: saved as outside text, not as your words';
      return section(title, a.flagged, a.totals?.flagged || 0, (item) => {
         const li = el('li', 'preview-item');
         li.appendChild(el('div', null, itemText(item)));
         const tag = TAG_WORDS[item.file_tag] || TAG_WORDS.other;
         li.appendChild(el('div', 'memory-import-pair', `In the file: ${tag}`));
         return li;
      });
   }

   /* A DAWN file's preview: the switch that keeps a backup's own confidence
    * and tags, unless more rows read like instructions than can be shown. */
   function trustSection(p, committed, onTrust) {
      if (committed || p.format !== 'json') return null;
      const wrap = el('section', 'memory-import-section');
      if (p.as_in_file_offered === false) {
         wrap.appendChild(
            el(
               'p',
               'memory-import-note',
               'Too many items read like instructions to list them all, so this file ' +
                  "isn't kept as saved: they are imported as outside text. Split the file to " +
                  'keep it as saved.'
            )
         );
         return wrap;
      }
      const row = el('label', 'dawn-toggle-row memory-import-forgotten-row');
      const box = el('input', 'dawn-toggle');
      box.type = 'checkbox';
      box.id = 'memory-import-as-in-file';
      box.checked = !!p.as_in_file;
      box.setAttribute('aria-describedby', 'memory-import-as-in-file-hint');
      box.addEventListener('change', onTrust);
      row.appendChild(box);
      row.appendChild(
         el(
            'span',
            'dawn-toggle-label',
            "This is my own DAWN backup: keep each memory's confidence and tags as saved"
         )
      );
      wrap.appendChild(row);
      const hint = el('p', 'memory-import-note', 'Applies to the whole file.');
      hint.id = 'memory-import-as-in-file-hint';
      wrap.appendChild(hint);
      return wrap;
   }

   /* A new contact, saying when it goes on someone already here. */
   function contactItem(item) {
      const li = el('li', 'preview-item', itemText(item));
      if (item.entity_existing) {
         li.appendChild(el('div', 'memory-import-pair', 'Added to someone already here'));
      }
      return li;
   }

   function render(container, p, committed, onToggle, onTrust) {
      const summary = container.querySelector('.memory-import-summary');
      const list = container.querySelector('.memory-import-list');
      if (!summary || !list) return;
      summary.textContent = '';
      list.textContent = '';

      summary.appendChild(el('div', 'memory-import-headline', headline(p, committed)));
      /* Forgotten as the list counts it: each text once, repeats in the file aside. */
      const forgotten = p.facts?.forgotten > 0 ? forgottenTotal(p) : 0;
      KINDS.map(([key, label]) =>
         countChips(label, p[key], key === 'facts' ? forgotten : p[key]?.forgotten || 0, key)
      )
         .filter(Boolean)
         .forEach((line) => summary.appendChild(line));
      notes(p, committed).forEach((text) =>
         summary.appendChild(el('p', 'memory-import-note', text))
      );

      const a = p.attention || {};
      const t = a.totals || {};
      [
         p.replace && window.DawnMemoryImportReplace
            ? DawnMemoryImportReplace.reportSection(p, committed)
            : null,
         trustSection(p, committed, onTrust),
         section(
            "Differ from what's here (yours kept)",
            a.kept_current,
            t.kept_current || 0,
            (item) => pairItem(item, 'In the file', 'Kept', 'current')
         ),
         forgottenSection(p, committed, onToggle),
         /* A daemon that lists flagged rows lists them all there. */
         a.flagged
            ? flaggedSection(p)
            : section(
                 'Read like instructions: saved, but never treated as your words',
                 a.marked_outside,
                 t.marked_outside || 0,
                 plainItem
              ),
         section('Already here in other words', a.near_duplicates, t.near_duplicates || 0, (item) =>
            pairItem(item, 'In the file', 'Matches', 'matched')
         ),
         section('New preferences', a.new_preferences, t.new_preferences || 0, plainItem),
         section(
            'New contacts (DAWN calls, texts and emails them)',
            a.new_contacts,
            t.new_contacts || 0,
            contactItem
         ),
         section(
            'Links added to people and things you already have',
            a.existing_links,
            t.existing_links || 0,
            plainItem
         ),
         section(
            'New conversation summaries (DAWN reads the latest at the start of each conversation)',
            a.new_summaries,
            t.new_summaries || 0,
            plainItem
         ),
         section('New facts', p.sample, p.facts?.added || 0, (item) =>
            el('li', 'preview-item', item.text)
         ),
      ]
         .filter(Boolean)
         .forEach((node) => list.appendChild(node));

      container.classList.remove('hidden');
   }

   window.DawnMemoryImportReport = { render, headline, addedTotal, changeTotal, forgottenTotal };
})();
