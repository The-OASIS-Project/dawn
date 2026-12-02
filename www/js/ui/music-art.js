/**
 * DAWN Music Art Module
 * Album covers for the music panel and the OS media controls
 *
 * A track or album in a music frame may carry `art`: its cover's name in the
 * server's art cache ("<hash>.<ext>"), served at /api/music/art/<name>.  List
 * rows ask for a thumbnail (?size=); the server sends the full cover until it
 * has made one.  Now playing shows the full cover: the OS media controls fetch
 * it for the same track anyway, so one download serves both.
 *
 * Usage:
 *   DawnMusicArt.thumb(track.art)          // <img> (or an empty box) for a list row
 *   DawnMusicArt.show(imgElement, art)     // the now-playing cover; hides it without art
 *   DawnMusicArt.mediaArtwork(track.art)   // MediaSession artwork list ([] without art)
 */
(function (global) {
   'use strict';

   /* An art name as the server writes it (the formats of core/image_sniff.c):
    * nothing else becomes a URL */
   const ART_NAME = /^[0-9a-f]{32}\.(jpg|png|webp|gif|bmp)$/;

   /* The thumbnails a 32 px list row offers: 64 px for screens up to 2x, the
    * 128 px one for denser (most phones) */
   const ROW_SIZE = 64;
   const ROW_DENSE_SIZE = 128;

   /**
    * The cover's URL, or null for no (or an unexpected) name
    * @param {string} art - Art name from a music frame
    * @param {number} [size] - A thumbnail size; the full cover without one
    * @returns {string|null}
    */
   function url(art, size) {
      if (typeof art !== 'string' || !ART_NAME.test(art)) return null;
      return '/api/music/art/' + art + (size ? '?size=' + size : '');
   }

   /**
    * A list row's cover: the image, or an empty box keeping the row aligned
    * @param {string} art - Art name from a music frame
    * @returns {string} HTML
    */
   function thumb(art) {
      const u = url(art, ROW_SIZE);
      return u
         ? `<img class="music-thumb" src="${u}" srcset="${u} 2x, ${url(art, ROW_DENSE_SIZE)} 4x" ` +
              'alt="" loading="lazy" decoding="async">'
         : '<span class="music-thumb music-thumb-none" aria-hidden="true"></span>';
   }

   /**
    * Show a cover in an <img>, or hide the <img> when there is none
    * @param {HTMLImageElement|null} img
    * @param {string} art - Art name from a music frame
    */
   function show(img, art) {
      if (!img) return;
      const u = url(art);
      /* A failure is remembered only until another cover is shown: coming
       * back to that one tries it again (the failure may have been the network) */
      if (img.dataset.failed && img.dataset.failed !== u) delete img.dataset.failed;
      if (u && img.dataset.failed !== u) {
         if (img.getAttribute('src') !== u) img.setAttribute('src', u);
         img.classList.add('visible');
      } else {
         img.classList.remove('visible');
         img.removeAttribute('src');
      }
   }

   /* Each format's MIME type, for MediaSession (some OS surfaces skip artwork without it) */
   const MIME = {
      jpg: 'image/jpeg',
      png: 'image/png',
      webp: 'image/webp',
      gif: 'image/gif',
      bmp: 'image/bmp',
   };

   /**
    * The cover for MediaSession metadata (lock screen, OS media controls).
    * Always the full cover: its type is taken from the name, which a sized
    * reply (a thumbnail's own format) doesn't match
    * @param {string} art - Art name from a music frame
    * @returns {Array<{src: string, type: string}>}
    */
   function mediaArtwork(art) {
      const u = url(art);
      return u
         ? [{ src: new URL(u, global.location.href).href, type: MIME[art.split('.')[1]] }]
         : [];
   }

   /* A cover that fails to load (removed since the list was sent) becomes the
    * empty box rather than a broken-image icon.  'error' doesn't bubble: capture. */
   global.document.addEventListener(
      'error',
      (e) => {
         const el = e.target;
         if (el instanceof HTMLImageElement && el.classList.contains('music-thumb')) {
            el.outerHTML = thumb(null);
         } else if (el instanceof HTMLImageElement && el.classList.contains('music-artwork')) {
            /* Not asked for again until another cover is shown */
            el.dataset.failed = el.getAttribute('src') || '';
            el.classList.remove('visible');
            el.removeAttribute('src');
         }
      },
      true
   );

   global.DawnMusicArt = { url, thumb, show, mediaArtwork };
})(window);
