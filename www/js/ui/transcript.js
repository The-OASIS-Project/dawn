/**
 * DAWN Transcript Module
 * Renders chat messages with debug/tool-result separation
 *
 * Usage:
 *   DawnTranscript.addEntry(role, text)        // Add transcript entry (routes debug content)
 *   DawnTranscript.addDebug(label, content)    // Add debug entry directly
 *   DawnTranscript.addNormal(role, text)       // Add normal entry directly
 */
(function (global) {
   'use strict';

   // =============================================================================
   // Thinking Block Helpers
   // =============================================================================

   /**
    * Check if text contains thinking content
    * @param {string} text - Text to check
    * @returns {boolean}
    */
   function containsThinkingContent(text) {
      return text.includes('<dawn:thinking');
   }

   /**
    * Extract thinking content and remaining message from text
    * @param {string} text - Text to parse
    * @returns {{thinking: {content: string, provider: string, duration: string}|null, remaining: string}}
    */
   function extractThinkingContent(text) {
      const thinkingRegex =
         /<dawn:thinking\s+provider="([^"]+)"\s+duration="([^"]+)">\n([\s\S]*?)\n<\/dawn:thinking>\n?/;
      const match = thinkingRegex.exec(text);

      if (!match) {
         return { thinking: null, remaining: text };
      }

      return {
         thinking: {
            provider: match[1],
            duration: match[2],
            content: match[3],
         },
         remaining: text.replace(match[0], '').trim(),
      };
   }

   /**
    * Format a thinking-block stats line. Mirrors the live-streaming helper so
    * historical messages render with the same "(2.0s, 43 tokens)" shape.
    */
   function formatThinkingStats(durationSec, tokens) {
      const parts = [];
      if (durationSec) parts.push(`${durationSec}s`);
      if (tokens > 0) parts.push(`${tokens.toLocaleString()} tokens`);
      return parts.length ? `(${parts.join(', ')})` : '';
   }

   /**
    * Coerce a persisted reasoning duration to a clean positive numeric string, or null
    * when there is none (so no "0s" is shown for a reply whose reasoning wasn't timed).
    * Guards against a malformed/corrupted server-delivered value rendering verbatim.
    * @param {*} d - raw duration from the reasoning field
    * @returns {string|null}
    */
   function coerceReasoningDuration(d) {
      const n = parseFloat(d);
      if (!Number.isFinite(n) || n <= 0) return null;
      /* One decimal, as the live block shows it; a time that rounds to 0.0
       * is no time to show. */
      const shown = n.toFixed(1);
      return shown === '0.0' ? null : shown;
   }

   /**
    * Create a thinking block element for display
    * @param {Object} thinking - Thinking data {provider, duration, content, tokens?}
    * @returns {HTMLElement}
    */
   function createThinkingBlock(thinking) {
      // SECURITY: on reload, `thinking` is parsed from the persisted (attacker-controllable)
      // `reasoning` column. `thinking.content` is rendered as markdown via DawnFormat.markdown,
      // which runs marked + DOMPurify (the same sanitized pipeline as message bodies). It MUST
      // stay on that DOMPurify-sanitized path — never assign raw content or unsanitized
      // marked output to innerHTML, which would be stored XSS.
      const entry = document.createElement('div');
      entry.className = 'thinking-block collapsed completed';
      entry.setAttribute('role', 'region');
      entry.setAttribute('aria-label', 'AI thinking process');

      // Label by the assistant's name (e.g. "Friday"), never the model/provider —
      // provider is mutable infrastructure detail the user shouldn't see.
      const stats = formatThinkingStats(thinking.duration, thinking.tokens || 0);
      const hasContent = thinking.content && thinking.content.trim().length > 0;
      // "thought" when there's a summary, "reasoned" when only token counts (no summary).
      const verb = hasContent ? 'thought' : 'reasoned';
      const contentHtml = hasContent
         ? DawnFormat.markdown(thinking.content)
         : '<em>No reasoning summary available for this turn.</em>';
      const contentClass = hasContent ? 'thinking-content' : 'thinking-content no-summary';

      // Defense-in-depth: thinking.duration could in principle contain HTML — escape.
      const safeDuration = DawnFormat.escapeHtml(stats);
      const safeLabel = DawnFormat.escapeHtml(`${DawnFormat.assistantName()} ${verb}`);

      entry.innerHTML = `
      <div class="thinking-header" role="button" tabindex="0" aria-expanded="false">
        <span class="thinking-icon" aria-hidden="true">💭</span>
        <span class="thinking-label">${safeLabel}</span>
        <span class="thinking-duration">${safeDuration}</span>
        <span class="thinking-toggle" aria-hidden="true">▼</span>
      </div>
      <div class="${contentClass}">${contentHtml}</div>
    `;

      // Add click handler for toggle
      const header = entry.querySelector('.thinking-header');
      header.addEventListener('click', () => toggleThinkingBlock(entry));
      header.addEventListener('keydown', (e) => {
         if (e.key === 'Enter' || e.key === ' ') {
            e.preventDefault();
            toggleThinkingBlock(entry);
         }
      });

      return entry;
   }

   /**
    * Toggle thinking block expanded/collapsed state
    * @param {HTMLElement} entry - The thinking block element
    */
   function toggleThinkingBlock(entry) {
      const isCollapsed = entry.classList.contains('collapsed');
      entry.classList.toggle('collapsed', !isCollapsed);

      const header = entry.querySelector('.thinking-header');
      if (header) {
         header.setAttribute('aria-expanded', isCollapsed ? 'true' : 'false');
      }
   }

   // =============================================================================
   // Reasoning Block Helpers (OpenAI o-series)
   // =============================================================================

   /**
    * Check if text contains reasoning token marker
    * @param {string} text - Text to check
    * @returns {boolean}
    */
   function containsReasoningContent(text) {
      return text.includes('<dawn:reasoning');
   }

   /**
    * Extract reasoning tokens and remaining message from text
    * @param {string} text - Text to parse
    * @returns {{reasoning: {tokens: number}|null, remaining: string}}
    */
   function extractReasoningContent(text) {
      const reasoningRegex = /<dawn:reasoning\s+tokens="(\d+)"\/>\n?/;
      const match = reasoningRegex.exec(text);

      if (!match) {
         return { reasoning: null, remaining: text };
      }

      return {
         reasoning: {
            tokens: parseInt(match[1], 10),
         },
         remaining: text.replace(match[0], '').trim(),
      };
   }

   /**
    * Create a reasoning block element for display (OpenAI o-series)
    * @param {Object} reasoning - Reasoning data {tokens}
    * @returns {HTMLElement}
    */
   function createReasoningBlock(reasoning) {
      // Opaque reasoning has no summary text to reveal, so this is a static,
      // non-interactive note (token count only) — no fake expand button.
      // SECURITY: `reasoning` is attacker-controllable persisted JSON; every value
      // interpolated below MUST go through escapeHtml (never markdown()/raw innerHTML),
      // or a crafted reasoning blob becomes stored XSS. Keep this block on the escaped path.
      // Must stay markup-identical to streaming.js Case 2 so live and reload match.
      const entry = document.createElement('div');
      entry.className = 'thinking-block completed reasoning-only';
      entry.setAttribute('role', 'note');
      entry.setAttribute('aria-label', `${DawnFormat.assistantName()} reasoning summary`);

      const tokens = reasoning.tokens || 0;
      const stats = DawnFormat.escapeHtml(formatThinkingStats(null, tokens));
      const safeLabel = DawnFormat.escapeHtml(`${DawnFormat.assistantName()} reasoned`);
      entry.innerHTML = `
      <div class="thinking-header static">
        <span class="thinking-icon" aria-hidden="true">🧠</span>
        <span class="thinking-label">${safeLabel}</span>
        <span class="thinking-duration">${stats}</span>
      </div>
    `;

      return entry;
   }

   // =============================================================================
   // Image Marker Helpers
   // =============================================================================

   /**
    * Create a secure image element from a validated data URI
    * SECURITY: Only renders images with safe data URI prefixes
    * @param {string} dataUrl - The validated data URI
    * @returns {HTMLElement|null} - Image wrapper element or null if invalid
    */
   function createImageElement(dataUrl) {
      // SECURITY: Validate data URI using DawnVision's security check
      if (!DawnVision || !DawnVision.isSafeDataUri(dataUrl)) {
         console.warn('Transcript: Rejected unsafe image data URI');
         return null;
      }

      const wrapper = document.createElement('div');
      wrapper.className = 'transcript-image-wrapper';

      const img = document.createElement('img');
      img.className = 'transcript-image';
      img.alt = 'Uploaded image';
      img.src = dataUrl;

      /* Click-to-enlarge is handled by the shared image lightbox (delegated
       * click in setupImageLightbox), same as every other transcript image. */

      wrapper.appendChild(img);
      return wrapper;
   }

   // =============================================================================
   // Content Detection Helpers
   // =============================================================================

   /**
    * Check if text contains model-written tool results
    * @param {string} text - Text to check
    * @returns {boolean}
    */
   function containsToolResults(text) {
      return text.includes('[Tool Result:');
   }

   /**
    * Check if text is ONLY debug content (no user-facing text)
    * @param {string} text - Text to check
    * @returns {boolean}
    */
   function isOnlyDebugContent(text) {
      // Remove all tool results, see if anything meaningful remains
      const stripped = text.replace(/\[Tool Result:[\s\S]*?\]/g, '').trim();
      return stripped.length === 0;
   }

   /**
    * Extract the text outside tool results from a mixed message
    * @param {string} text - Text to extract from
    * @returns {string}
    */
   function extractUserFacingText(text) {
      return text.replace(/\[Tool Result:[\s\S]*?\]/g, '').trim();
   }

   /**
    * Extract the tool results from a message
    * @param {string} text - Text to extract from
    * @returns {{toolResults: string[]}}
    */
   function extractDebugContent(text) {
      const toolResults = [];
      const toolRegex = /\[Tool Result:[\s\S]*?\]/g;
      let match;
      while ((match = toolRegex.exec(text)) !== null) {
         toolResults.push(match[0]);
      }

      return { toolResults };
   }

   // =============================================================================
   // Document Chip Rendering
   // =============================================================================

   /** SVG document icon (small, inline) */
   const DOC_ICON_SVG =
      '<svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" ' +
      'stroke-width="2" stroke-linecap="round" stroke-linejoin="round">' +
      '<path d="M14 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V8z"/>' +
      '<polyline points="14 2 14 8 20 8"/>' +
      '<line x1="16" y1="13" x2="8" y2="13"/>' +
      '<line x1="16" y1="17" x2="8" y2="17"/>' +
      '<polyline points="10 9 9 9 8 9"/>' +
      '</svg>';

   /** SVG envelope icon, for the email a question was asked about */
   const EMAIL_ICON_SVG =
      '<svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" ' +
      'stroke-width="2" stroke-linecap="round" stroke-linejoin="round">' +
      '<rect x="3" y="5" width="18" height="14" rx="2"/>' +
      '<path d="m3 7 9 6 9-6"/>' +
      '</svg>';

   /** Small download-arrow glyph shown on chips backed by a stored original. */
   const DOWNLOAD_ICON_SVG =
      '<svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" ' +
      'stroke-width="2" stroke-linecap="round" stroke-linejoin="round">' +
      '<path d="M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4"/>' +
      '<polyline points="7 10 12 15 17 10"/>' +
      '<line x1="12" y1="15" x2="12" y2="3"/>' +
      '</svg>';

   /**
    * Download a stored original file.  Fetches first so a non-2xx (403/404/410
    * after retention/orphan-sweep) surfaces a toast instead of a silent no-op.
    * @returns {Promise<boolean>} true if the download started, false on failure.
    */
   async function downloadOriginal(blobId, filename) {
      try {
         const resp = await fetch('/api/documents/original/' + encodeURIComponent(blobId));
         if (!resp.ok) {
            const gone = resp.status === 404 || resp.status === 410;
            if (typeof DawnToast !== 'undefined') {
               DawnToast.show(
                  gone
                     ? 'Original file is no longer stored — showing extracted text instead.'
                     : 'Could not download the original file.',
                  'warning'
               );
            }
            return false;
         }
         const blob = await resp.blob();
         const url = URL.createObjectURL(blob);
         const a = document.createElement('a');
         a.href = url;
         a.download = filename || '';
         document.body.appendChild(a);
         a.click();
         a.remove();
         URL.revokeObjectURL(url);
         return true;
      } catch (e) {
         if (typeof DawnToast !== 'undefined') {
            DawnToast.show('Could not download the original file.', 'error');
         }
         return false;
      }
   }

   /**
    * The chip on a question asked about an attached email: who it's from and
    * its subject (the row's email_ref), text only.  Not a control: the email
    * itself lives in the mail panel.
    * @param {{from?: string, subject?: string}} emailRef
    * @returns {HTMLElement|null}
    */
   function createEmailChip(emailRef) {
      if (!emailRef || typeof emailRef !== 'object') return null;
      const from = typeof emailRef.from === 'string' ? emailRef.from : '';
      const subject = typeof emailRef.subject === 'string' ? emailRef.subject : '';
      const container = document.createElement('div');
      container.className = 'transcript-doc-container';
      const chip = document.createElement('span');
      chip.className = 'transcript-doc-chip email-ref-chip';
      chip.setAttribute('role', 'note');
      chip.setAttribute(
         'aria-label',
         'Asked about an email' + (from ? ' from ' + from : '') + (subject ? ': ' + subject : '')
      );
      chip.title = (subject || '(no subject)') + (from ? ' \u2014 ' + from : '');
      const icon = document.createElement('span');
      icon.className = 'transcript-doc-icon';
      icon.setAttribute('aria-hidden', 'true');
      icon.innerHTML = EMAIL_ICON_SVG;
      const type = document.createElement('span');
      type.className = 'transcript-doc-type';
      type.dataset.category = 'email';
      type.textContent = 'EMAIL';
      const name = document.createElement('span');
      name.className = 'transcript-doc-name';
      name.dir = 'auto';
      name.textContent = subject || '(no subject)';
      chip.appendChild(icon);
      chip.appendChild(type);
      chip.appendChild(name);
      if (from) {
         const who = document.createElement('span');
         who.className = 'transcript-doc-size';
         who.dir = 'auto';
         who.textContent = from;
         chip.appendChild(who);
      }
      container.appendChild(chip);
      return container;
   }

   /**
    * Create a container of document chips for a transcript entry.  Reloaded
    * documents render as a file-type chip (matching the upload UI); when the
    * original file was stored (v68 blobId) the chip downloads the real PDF/DOCX,
    * otherwise it falls back to the extracted-text viewer.
    * @param {Array<{filename: string, size: string, content: string, blobId?: string}>} documents
    * @returns {HTMLElement}
    */
   function createDocumentChips(documents) {
      const container = document.createElement('div');
      container.className = 'transcript-doc-container';

      const docs = typeof DawnDocuments !== 'undefined' ? DawnDocuments : null;

      documents.forEach((doc) => {
         // Dot-prefixed (".pdf") to match getFormatCategory's keys; formatExtension
         // strips the dot for display. Fall back to a dot-less ext only when the
         // documents module isn't loaded (category coloring is skipped then anyway).
         const ext = docs
            ? docs.getExtension(doc.filename)
            : (doc.filename.split('.').pop() || '').toLowerCase();
         const hasOriginal = !!doc.blobId;

         const chip = document.createElement('button');
         chip.className = 'transcript-doc-chip';
         if (hasOriginal) chip.classList.add('has-original');
         chip.title = `${doc.filename} \u2014 click to ${hasOriginal ? 'download original' : 'view text'}`;
         chip.setAttribute(
            'aria-label',
            `${hasOriginal ? 'Download original file' : 'View extracted text'}: ${doc.filename}, ${doc.size}`
         );

         const icon = document.createElement('span');
         icon.className = 'transcript-doc-icon';
         icon.innerHTML = DOC_ICON_SVG;

         // Colored type badge (e.g. PDF / DOCX), matching the composer upload chip.
         const typeBadge = document.createElement('span');
         typeBadge.className = 'transcript-doc-type';
         typeBadge.textContent = docs ? docs.formatExtension(ext) : ext.toUpperCase();
         if (docs) typeBadge.dataset.category = docs.getFormatCategory(ext);

         const name = document.createElement('span');
         name.className = 'transcript-doc-name';
         name.textContent = doc.filename;

         const size = document.createElement('span');
         size.className = 'transcript-doc-size';
         size.textContent = doc.size;

         chip.appendChild(icon);
         chip.appendChild(typeBadge);
         chip.appendChild(name);
         chip.appendChild(size);
         // Visible download affordance distinguishes a downloadable chip from a
         // text-viewer chip (the two are otherwise pixel-identical).
         if (hasOriginal) {
            const dl = document.createElement('span');
            dl.className = 'transcript-doc-download';
            dl.innerHTML = DOWNLOAD_ICON_SVG;
            dl.setAttribute('aria-hidden', 'true');
            chip.appendChild(dl);
         }
         chip.addEventListener('click', async () => {
            // On a failed/expired original, fall back to the extracted-text viewer.
            if (hasOriginal && (await downloadOriginal(doc.blobId, doc.filename))) {
               return;
            }
            DawnDocuments.openDocumentViewer(doc.filename, doc.content);
         });
         container.appendChild(chip);
      });

      return container;
   }

   // =============================================================================
   // Entry Formatting
   // =============================================================================

   /**
    * Format escaped text for debug display
    * @param {string} text - Escaped text to format
    * @returns {string}
    */
   function formatDebugText(text) {
      // Highlight tool results (success) via theme tokens.
      return text.replace(
         /(\[Tool Result:[\s\S]*?(?:\](?=\s*$)|$))/g,
         '<span class="tool-result-tag">$1</span>'
      );
   }

   // =============================================================================
   // Entry Rendering
   // =============================================================================

   /**
    * Add a debug entry to the transcript
    * @param {string} label - Debug label (tool call, tool result, etc.)
    * @param {string} content - Debug content
    */
   function addDebugEntry(label, content) {
      const transcript = DawnElements.transcript;
      if (!transcript) return;

      const entry = document.createElement('div');

      // Determine specific debug class based on label
      let debugClass = 'debug';
      if (label === 'tool result') {
         debugClass = 'debug tool-result';
      } else if (label === 'tool call') {
         debugClass = 'debug tool-call';
      }

      entry.className = `transcript-entry ${debugClass}`;
      entry.innerHTML = `
      <div class="role">${DawnFormat.escapeHtml(label)}</div>
      <div class="text">${formatDebugText(DawnFormat.escapeHtml(content))}</div>
    `;
      // Visibility controlled by CSS via body.debug-mode class
      transcript.appendChild(entry);
   }

   /**
    * Add a normal entry to the transcript
    * @param {string} role - Message role (user, assistant, system)
    * @param {string} text - Message text
    */
   async function addNormalEntry(role, text, extractedDocs, messageId, emailRef) {
      const transcript = DawnElements.transcript;
      if (!transcript) return;

      /* NOTE: the marker pre-render ORDER below (documents -> images -> strip
       * <thinking> -> extract <dawn-visual> -> markdown) is mirrored by the
       * static source viewer in memory_source.js (renderSourceMessage).  If you
       * add or reorder a marker family here, update that mirror too. */

      // Parse document markers (strip from display, extract for chips)
      // If caller already extracted docs (addTranscriptEntry), use those directly
      let docData;
      if (extractedDocs && extractedDocs.length > 0) {
         docData = { cleanText: text, documents: extractedDocs };
      } else if (DawnDocuments && DawnDocuments.parseDocumentMarkers) {
         docData = DawnDocuments.parseDocumentMarkers(text);
      } else {
         docData = { cleanText: text, documents: [] };
      }

      // Parse image markers if present (user messages may have embedded images)
      let parsed = null;
      let displayText = docData.cleanText;

      if (DawnVision && DawnVision.parseImageMarkers) {
         parsed = DawnVision.parseImageMarkers(displayText);
         displayText = parsed.text;
      }

      // Strip self-inserted <thinking> tags (Claude chain-of-thought leaking into text)
      displayText = displayText.replace(/<thinking>[\s\S]*?<\/thinking>\s*/g, '');

      // Extract <dawn-visual> blocks before markdown/sanitize (DOMPurify strips custom tags)
      let visualBlocks = [];
      // Split text around visual tags iteratively for inline positioning.
      // Produces alternating text/visual segments: text, visual, text, visual, text
      let segments = []; // { type: 'text'|'visual', content: string, visual: object }
      if (typeof DawnVisualRender !== 'undefined') {
         const extracted = DawnVisualRender.extractVisuals(displayText);
         visualBlocks = extracted.visuals;
         if (visualBlocks.length > 0) {
            const tagRe =
               /<dawn-visual\s+title="[^"]*"\s+type="(?:svg|html)">[\s\S]*?<\/dawn-visual>/g;
            let lastIdx = 0;
            let match;
            let vi = 0;
            while ((match = tagRe.exec(displayText)) !== null) {
               const before = displayText.substring(lastIdx, match.index).trim();
               if (before) segments.push({ type: 'text', content: before });
               if (vi < visualBlocks.length) {
                  segments.push({ type: 'visual', visual: visualBlocks[vi++] });
               }
               lastIdx = match.index + match[0].length;
            }
            const after = displayText.substring(lastIdx).trim();
            if (after) segments.push({ type: 'text', content: after });
         } else {
            segments.push({ type: 'text', content: extracted.cleanText });
         }
      } else {
         segments.push({ type: 'text', content: displayText });
      }

      // Create entry with first text segment
      // Only the message's last piece ends the message (a trailing citation tag).
      const lastIdx = segments.length - 1;
      const mdOpts = (i) => ({ user: role === 'user', inner: i < lastIdx });
      const entry = document.createElement('div');
      entry.className = `transcript-entry ${role}`;
      const firstText =
         segments.length > 0 && segments[0].type === 'text' ? segments[0].content : '';
      entry.innerHTML = `
      <div class="role">${DawnFormat.escapeHtml(role)}</div>
      <div class="text">${DawnFormat.markdown(firstText, mdOpts(0))}</div>
    `;
      transcript.appendChild(entry);
      // Server-authoritative persistence (§6a/§12c): stamp the DB message_id on THIS
      // node SYNCHRONOUSLY (before the image-load await below), so a fanned-out
      // message_appended for the same row dedups even when this render parks on an
      // async image fetch, and so the id lands on the bubble — never a later sibling.
      if (messageId != null) {
         entry.setAttribute('data-message-id', String(messageId));
      }

      // Append remaining segments (visuals + text blocks)
      for (let i = firstText ? 1 : 0; i < segments.length; i++) {
         if (segments[i].type === 'visual') {
            DawnVisualRender.renderVisuals(entry, [segments[i].visual]);
         } else if (segments[i].content) {
            const textDiv = document.createElement('div');
            textDiv.className = 'text';
            textDiv.innerHTML = DawnFormat.markdown(segments[i].content, mdOpts(i));
            entry.appendChild(textDiv);
         }
      }

      // Scroll immediately after adding entry
      transcript.scrollTop = transcript.scrollHeight;

      // Store raw text and add copy buttons on all .text elements
      const firstTextEl = entry.querySelector('.text');
      entry.querySelectorAll('.text').forEach(function (el) {
         if (!el.getAttribute('data-raw-text')) {
            el.setAttribute('data-raw-text', docData.cleanText);
         }
         DawnFormat.addCopyButtons(el);
         DawnFormat.addMessageCopyButton(el);
      });

      // Render document chips if any documents were attached
      if (docData.documents.length > 0 && firstTextEl) {
         firstTextEl.appendChild(createDocumentChips(docData.documents));
         transcript.scrollTop = transcript.scrollHeight;
      }
      // And the email the question was asked about (a user row's email_ref)
      const emailChip = role === 'user' && firstTextEl ? createEmailChip(emailRef) : null;
      if (emailChip) {
         firstTextEl.appendChild(emailChip);
         transcript.scrollTop = transcript.scrollHeight;
      }

      // Load and add images AFTER entry is visible (async, may involve network requests)
      if (parsed && DawnVision.loadParsedImages) {
         const imageDataUrls = await DawnVision.loadParsedImages(parsed);
         if (imageDataUrls.length > 0) {
            const imagesContainer = document.createElement('div');
            imagesContainer.className = 'transcript-images-container';
            for (const dataUrl of imageDataUrls) {
               const imageEl = createImageElement(dataUrl);
               if (imageEl) {
                  imagesContainer.appendChild(imageEl);
               }
            }
            if (imagesContainer.children.length > 0 && firstTextEl) {
               firstTextEl.appendChild(imagesContainer);
               // Scroll again after images are added (they increase height)
               transcript.scrollTop = transcript.scrollHeight;
            }
         }
      }
   }

   /**
    * Add a transcript entry with automatic debug content routing
    * @param {string} role - Message role
    * @param {string} text - Message text
    */
   /**
    * The thinking block for a saved structured reasoning object ({provider,
    * duration_ms?, content?, tokens?}; older client-saved rows carry duration in
    * seconds instead), or null when it holds nothing to show.
    * @param {Object} reasoning - The row's reasoning object
    * @returns {HTMLElement|null}
    */
   function blockFromReasoning(reasoning) {
      if (!reasoning || typeof reasoning !== 'object') return null;
      if (reasoning.content) {
         const ms = Number(reasoning.duration_ms);
         return createThinkingBlock({
            duration: coerceReasoningDuration(ms > 0 ? ms / 1000 : reasoning.duration),
            content: reasoning.content,
            tokens: reasoning.tokens || 0,
         });
      }
      return reasoning.tokens ? createReasoningBlock({ tokens: reasoning.tokens }) : null;
   }

   async function addTranscriptEntry(role, text, reasoning, messageId, emailRef) {
      const transcript = DawnElements.transcript;
      if (!transcript) return;

      // Remove placeholder if present
      const placeholder = transcript.querySelector('.transcript-placeholder');
      if (placeholder) {
         placeholder.remove();
      }

      // Strip document markers BEFORE any routing logic — document content may
      // contain [Tool Result:] text that would cause misrouting
      let extractedDocs = [];
      if (DawnDocuments && DawnDocuments.parseDocumentMarkers) {
         const docData = DawnDocuments.parseDocumentMarkers(text);
         if (docData.documents.length > 0) {
            extractedDocs = docData.documents;
            text = docData.cleanText;
         }
      }

      // Check for thinking + reasoning markers in assistant messages (from history).
      // Persistence stores them as separate <dawn:thinking> and <dawn:reasoning>
      // tags. When both are present (Responses API), merge token count into the
      // thinking block — single panel with both stats.
      if (role === 'assistant') {
         let block = null;
         if (reasoning && typeof reasoning === 'object') {
            // E3: server-provided structured reasoning.  Preferred over inline-marker
            // parsing; markers are the legacy fallback below.
            block = blockFromReasoning(reasoning);
         } else {
            // Legacy: parse inline <dawn:thinking>/<dawn:reasoning> markers from content.
            let thinkingData = null;
            let reasoningData = null;
            if (containsThinkingContent(text)) {
               const r = extractThinkingContent(text);
               thinkingData = r.thinking;
               text = r.remaining;
            }
            if (containsReasoningContent(text)) {
               const r = extractReasoningContent(text);
               reasoningData = r.reasoning;
               text = r.remaining;
            }
            if (thinkingData) {
               if (reasoningData) thinkingData.tokens = reasoningData.tokens;
               block = createThinkingBlock(thinkingData);
            } else if (reasoningData) {
               block = createReasoningBlock(reasoningData);
            }
         }
         if (block) {
            transcript.appendChild(block);
            if (text.length === 0) {
               transcript.scrollTop = transcript.scrollHeight;
               return;
            }
         }
      }

      // Visual tool results: stash for attachment to the next assistant message.
      // The actual rendering happens in addNormalEntry via extractVisuals() when
      // the assistant response arrives with the visual content appended.
      // (Stashing is handled in dawn.js handleTextMessage via pendingVisualsForSave)
      if (role === 'visual') {
         return;
      }

      // Route tool role messages to debug entries. The server sends BOTH native tool
      // calls (combined "[Tool Call: name(args) -> result]") and plain results under
      // role:"tool", so label by content — a call gets the 'tool call' badge, anything
      // else (e.g. legacy device "[Tool Result: ...]") gets 'tool result' — instead of
      // blanket-labeling every role:tool message as a result. Keeps the live view
      // consistent with the reloaded view (history.js renders calls as 'tool call').
      if (role === 'tool') {
         addDebugEntry(text.startsWith('[Tool Call:') ? 'tool call' : 'tool result', text);
         transcript.scrollTop = transcript.scrollHeight;
         return;
      }

      // Detect Claude native tool format: JSON arrays with tool_use or tool_result objects
      // These come from conversation history and look like:
      // [ { "type": "tool_use", "id": "...", "name": "...", "input": {...} } ]
      // [ { "type": "tool_result", "tool_use_id": "...", "content": "..." } ]
      if (text.trimStart().startsWith('[')) {
         try {
            const parsed = JSON.parse(text);
            if (Array.isArray(parsed) && parsed.length > 0) {
               const firstItem = parsed[0];
               if (firstItem.type === 'tool_use') {
                  // Format tool calls nicely
                  parsed.forEach((item) => {
                     const formatted = `[Tool Call: ${item.name}]\n${JSON.stringify(item.input, null, 2)}`;
                     addDebugEntry('tool call', formatted);
                  });
                  transcript.scrollTop = transcript.scrollHeight;
                  return;
               }
               if (firstItem.type === 'tool_result') {
                  // Format tool results nicely
                  parsed.forEach((item) => {
                     const formatted = `[Tool Result: ${item.tool_use_id}]\n${item.content}`;
                     addDebugEntry('tool result', formatted);
                  });
                  transcript.scrollTop = transcript.scrollHeight;
                  return;
               }
            }
         } catch (e) {
            // Not valid JSON, continue with normal processing
         }
      }

      // Special case: Tool calls/results are sent as complete messages
      // These can contain ] characters in the content, so don't try to parse with regex
      if (text.startsWith('[Tool Result:')) {
         addDebugEntry('tool result', text);
         transcript.scrollTop = transcript.scrollHeight;
         return;
      }
      if (text.startsWith('[Tool Call:')) {
         addDebugEntry('tool call', text);
         transcript.scrollTop = transcript.scrollHeight;
         return;
      }

      const hasDebugContent = containsToolResults(text);

      // messageId is passed into addNormalEntry so it stamps data-message-id on the
      // bubble SYNCHRONOUSLY at creation (§6a/§12c) — robust against the fan-out dedup
      // racing an async image render, and correct even when other entries interleave.
      if (!hasDebugContent) {
         // Pure user-facing message - show normally
         await addNormalEntry(role, text, extractedDocs, messageId, emailRef);
      } else if (isOnlyDebugContent(text)) {
         // Pure debug message (only tool results) - debug only
         // Still render document chips if present
         if (extractedDocs.length > 0 || emailRef) {
            await addNormalEntry(role, '', extractedDocs, messageId, emailRef);
         } else {
            addDebugEntry(`debug (${role})`, text);
         }
      } else {
         // Mixed message - show user-facing text normally AND debug content separately
         const userText = extractUserFacingText(text);
         const { toolResults } = extractDebugContent(text);

         // Add debug entries for tool results
         toolResults.forEach((result) => {
            addDebugEntry('tool result', result);
         });

         // Add user-facing text if any (or if documents are attached)
         if (userText.length > 0 || extractedDocs.length > 0 || emailRef) {
            await addNormalEntry(role, userText, extractedDocs, messageId, emailRef);
         }
      }

      transcript.scrollTop = transcript.scrollHeight;
   }

   /**
    * Mark a transcript entry as a reply the user stopped before it finished:
    * its text becomes what was saved (when given; a reply holding a visual or
    * an image keeps what was drawn) and a "Stopped" label follows it.
    * @param {HTMLElement} entry - The assistant's .transcript-entry
    * @param {string} [savedText] - The saved row's text
    */
   function markStopped(entry, savedText) {
      if (!entry) return;
      const textEl = entry.querySelector('.text');
      // As a streamed reply is drawn: without the tags a model writes itself.
      const shown =
         typeof savedText === 'string'
            ? savedText.replace(/<thinking>[\s\S]*?<\/thinking>\s*/g, '')
            : null;
      if (
         textEl &&
         shown !== null &&
         shown !== textEl.getAttribute('data-raw-text') &&
         shown.indexOf('<dawn-visual') === -1 &&
         shown.indexOf('[IMAGE:') === -1
      ) {
         textEl.innerHTML = DawnFormat.markdown(shown);
         DawnFormat.addCopyButtons(textEl);
         textEl.setAttribute('data-raw-text', shown);
         DawnFormat.addMessageCopyButton(textEl);
      }
      if (entry.querySelector('.transcript-stopped')) return;
      const label = document.createElement('div');
      label.className = 'transcript-stopped';
      label.textContent = 'Stopped';
      entry.appendChild(label);
   }

   // =============================================================================
   // Export Module
   // =============================================================================

   // =============================================================================
   // Image Lightbox (click-to-enlarge for chat images)
   // =============================================================================

   function setupImageLightbox() {
      var lightbox = document.createElement('div');
      lightbox.className = 'image-lightbox';
      lightbox.setAttribute('role', 'dialog');
      lightbox.setAttribute('aria-modal', 'true');
      lightbox.setAttribute('aria-label', 'Enlarged image');
      lightbox.innerHTML =
         '<button class="image-lightbox-close" aria-label="Close">&times;</button>' +
         '<img alt="Enlarged view">';
      /* Start hidden — it's only made visible (display:flex) on open. Without
       * this it sits in the DOM as display:flex/opacity:0 from page load until
       * the first close, covering the viewport. */
      lightbox.style.display = 'none';
      document.body.appendChild(lightbox);

      var lightboxImg = lightbox.querySelector('img');
      var closeBtn = lightbox.querySelector('.image-lightbox-close');
      var previousFocus = null;
      var lightboxEscToken = null; // DawnEscStack registration while the lightbox is visible

      function closeLightbox() {
         lightbox.classList.remove('visible');
         if (lightboxEscToken !== null) {
            DawnEscStack.unregister(lightboxEscToken);
            lightboxEscToken = null;
         }
         setTimeout(function () {
            lightbox.style.display = 'none';
         }, 200);
         if (previousFocus) {
            previousFocus.focus();
            previousFocus = null;
         }
      }

      /* A coding job's report links its changes viewer (Publish, Close) as
       * "#coding-job-N"; the viewer checks on the server that the job is the user's. */
      document.addEventListener('click', function (e) {
         var link = e.target.closest('.transcript-entry a[href^="#coding-job-"]');
         if (!link || typeof DawnCodingViewer === 'undefined') return;
         var job = parseInt(link.getAttribute('href').slice('#coding-job-'.length), 10);
         if (!(job > 0)) return;
         e.preventDefault();
         DawnCodingViewer.open(job, '', link);
      });

      /* Delegated click on transcript — catches all images including dynamically added */
      document.addEventListener('click', function (e) {
         var img = e.target.closest('.transcript-entry img');
         if (!img || !img.src) return;

         previousFocus = document.activeElement;
         lightboxImg.src = img.src;
         lightboxImg.alt = img.alt || 'Enlarged view';
         lightbox.style.display = 'flex';
         /* Trigger reflow for transition */
         lightbox.offsetHeight;
         lightbox.classList.add('visible');
         if (lightboxEscToken === null) {
            lightboxEscToken = DawnEscStack.register(function () {
               closeLightbox();
               return true;
            });
         }
         closeBtn.focus();
      });

      /* Close on backdrop click or close button */
      lightbox.addEventListener('click', function (e) {
         if (e.target === lightbox || e.target === closeBtn) {
            closeLightbox();
         }
      });

      /* Tab trap within lightbox (Escape close is handled via DawnEscStack —
       * register-on-open above / unregister in closeLightbox). */
      document.addEventListener('keydown', function (e) {
         if (!lightbox.classList.contains('visible')) return;

         if (e.key === 'Tab') {
            /* Trap focus within lightbox — only focusable element is close button */
            e.preventDefault();
            closeBtn.focus();
         }
      });
   }

   /* Init lightbox after DOM is ready */
   if (document.readyState === 'loading') {
      document.addEventListener('DOMContentLoaded', setupImageLightbox);
   } else {
      setupImageLightbox();
   }

   global.DawnTranscript = {
      addEntry: addTranscriptEntry,
      addDebug: addDebugEntry,
      addNormal: addNormalEntry,
      // Expose helpers for other modules
      containsToolResults: containsToolResults,
      isOnlyDebugContent: isOnlyDebugContent,
      extractUserFacingText: extractUserFacingText,
      // Reused by the memory source viewer (mini-chat render)
      createImageElement: createImageElement,
      createDocumentChips: createDocumentChips,
      createEmailChip: createEmailChip,
      markStopped: markStopped,
      blockFromReasoning: blockFromReasoning,
   };
})(window);
