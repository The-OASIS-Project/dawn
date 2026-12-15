/**
 * DAWN Conversation Drafts
 *
 * A link in a reply opens another conversation with one click, and the
 * composer is shared by all of them: a message half typed would arrive in the
 * conversation opened and could be sent there by habit.  So such an open puts
 * the unsent text and its pending images and documents aside under the
 * conversation being left, and they come back when that conversation is shown
 * again with an empty composer.  A switch made in the sidebar moves nothing:
 * typing first and then choosing where to send it keeps working.  Kept for the
 * page's life only.
 *
 * Usage (from conversation-chip.js):
 *   DawnConversationDrafts.stash(id)    // leaving this conversation by a link
 *   DawnConversationDrafts.restore(id)  // this conversation is shown
 */
(function (global) {
   'use strict';

   // Keyed by conversation id.
   const drafts = new Map();

   function keyOf(id) {
      return String(id);
   }

   // Empty the composer; what it held, or null when it held nothing.
   function take() {
      const input = DawnElements.textInput;
      const text = input ? input.value : '';
      let images = [];
      if (typeof DawnVision !== 'undefined' && DawnVision.hasPendingImages()) {
         images = DawnState.visionState.pendingImages.slice();
         DawnVision.clearImages(true);
      }
      const documents =
         typeof DawnDocuments !== 'undefined' && DawnDocuments.hasPendingDocuments()
            ? DawnDocuments.getAndClearDocuments()
            : [];
      if (input && text) {
         input.value = '';
         input.dispatchEvent(new Event('input', { bubbles: true }));
      }
      return text.trim() || images.length || documents.length ? { text, images, documents } : null;
   }

   function put(draft) {
      const input = DawnElements.textInput;
      if (input && draft.text) {
         input.value = draft.text;
         input.dispatchEvent(new Event('input', { bubbles: true }));
      }
      // The composer was emptied first, so the limits that let these in still do.
      if (draft.images.length) DawnVision.restoreImages(draft.images);
      if (draft.documents.length) DawnDocuments.restoreDocuments(draft.documents);
   }

   function composerHolds() {
      const input = DawnElements.textInput;
      return (
         (input && input.value.trim() !== '') ||
         (typeof DawnVision !== 'undefined' && DawnVision.hasPendingImages()) ||
         (typeof DawnDocuments !== 'undefined' && DawnDocuments.hasPendingDocuments())
      );
   }

   /** Put the composer's content aside under the conversation being left. */
   function stash(id) {
      if (!id) return;
      const left = take();
      if (!left) return;
      // Something already aside for it (left by a link, then returned to with
      // other text typed): keep both, the earlier first.
      const held = drafts.get(keyOf(id));
      drafts.set(
         keyOf(id),
         held
            ? {
                 text: [held.text, left.text].filter((t) => t.trim()).join('\n'),
                 images: held.images.concat(left.images),
                 documents: held.documents.concat(left.documents),
              }
            : left
      );
   }

   /** Give the conversation shown its content back, unless something newer is typed. */
   function restore(id) {
      const draft = id ? drafts.get(keyOf(id)) : null;
      if (!draft || composerHolds()) return;
      drafts.delete(keyOf(id));
      put(draft);
   }

   global.DawnConversationDrafts = { stash, restore };
})(window);
