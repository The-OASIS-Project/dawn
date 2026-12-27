/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * By contributing to this project, you agree to license your contributions
 * under the GPLv3 (or any later version) or any future licenses chosen by
 * the project author(s).
 *
 * Unit test for the media-source rule of the WebUI's message renderer
 * (www/js/ui/format.js): rendered content loads an image, video or poster from
 * this server only from the image store, however the address is spelled; data:
 * and other origins are left as they were; a refused image shows as its alt
 * text.
 *
 * Dependency-free: loads the real format.js in a vm context and drives the hook
 * it registers with DOMPurify on stand-in elements.
 * Run: node tests/test_format_media_sources.js
 */
'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const ORIGIN = 'https://dawn.local:3000';
let hook = null;
const ctx = {
   URL,
   location: new URL(ORIGIN + '/'),
   marked: { Renderer: function () {} },
   DOMPurify: {
      addHook: (name, fn) => {
         assert.strictEqual(name, 'afterSanitizeAttributes');
         hook = fn;
      },
   },
};
ctx.window = ctx;
vm.createContext(ctx);
vm.runInContext(
   fs.readFileSync(path.join(__dirname, '..', 'www', 'js', 'ui', 'format.js'), 'utf8'),
   ctx
);
assert.ok(hook, 'format.js registers a sanitizer hook');

/* A stand-in element: what the hook leaves of it, or the text it became. */
function run(tag, attrs, ns) {
   const el = {
      localName: tag,
      namespaceURI: ns || 'http://www.w3.org/1999/xhtml',
      attrs: Object.assign({}, attrs),
      get attributes() {
         return Object.keys(this.attrs).map((name) => ({ name, value: this.attrs[name] }));
      },
      replacedBy: null,
      getAttribute(n) {
         return n in this.attrs ? this.attrs[n] : null;
      },
      removeAttribute(n) {
         delete this.attrs[n];
      },
      replaceWith(node) {
         this.replacedBy = node.text;
      },
      ownerDocument: { createTextNode: (text) => ({ text }) },
   };
   hook(el);
   return el;
}
const loads = (src) => run('img', { src, alt: 'x' }).replacedBy === null;

const IMAGE = '/api/images/img_abcdefABCD12';
assert.ok(loads(IMAGE));
assert.ok(loads('api/images/img_abcdefABCD12'));
assert.ok(loads(ORIGIN + IMAGE));
assert.ok(loads('data:image/png;base64,iVBORw0KGgo='));
/* Another origin is the Content-Security-Policy's call, as before. */
assert.ok(loads('https://example.com/cat.png'));
assert.ok(loads('https://192.168.1.10:3000/api/memory/export'));
/* Another port is another server; the image store by the other scheme is still the image store. */
assert.ok(loads('http://dawn.local:8080/api/memory/export'));
assert.ok(loads('http://dawn.local/api/memory/export'));
assert.ok(loads('http://dawn.local:3000' + IMAGE));

for (const src of [
   '/api/memory/export',
   '/api/auth/logout',
   '/api/auth/status',
   '/',
   '/api/images/',
   '/api/images/img_abcdefABCD12/x',
   '/api/images/../memory/export',
   '/api/images/%2e%2e/memory/export',
   '/api/images/%2E%2E%2Fmemory%2Fexport',
   '//dawn.local:3000/api/memory/export',
   ORIGIN + '/api/memory/export',
   'HTTPS://DAWN.LOCAL:3000/api/memory/export',
   'https://user@dawn.local:3000/api/memory/export',
   '\\api\\memory\\export',
   '\\\\dawn.local:3000\\api\\memory\\export',
   ' /api/memory/export',
   '/api/mem\tory/export',
   '/api/mem\nory/export',
   /* The other scheme, same host and port: a browser upgrades it to this origin. */
   'http://dawn.local:3000/api/memory/export',
   'HTTP://DAWN.LOCAL:3000/api/auth/status',
   'http://[',
]) {
   assert.ok(!loads(src), 'refused: ' + JSON.stringify(src));
}

/* A refused image shows its alt text, or its address when it has none. */
assert.strictEqual(run('img', { src: '/api/memory/export', alt: 'cat' }).replacedBy, 'cat');
assert.strictEqual(
   run('img', { src: '/api/memory/export', alt: '' }).replacedBy,
   '/api/memory/export'
);

/* Video, audio, poster, table background, svg image: the source goes. */
let el = run('video', { src: '/api/memory/export', poster: '/api/auth/status' });
assert.deepStrictEqual(Object.keys(el.attrs), []);
el = run('audio', { src: IMAGE });
assert.strictEqual(el.attrs.src, IMAGE);
el = run('table', { background: '/api/memory/export' });
assert.deepStrictEqual(Object.keys(el.attrs), []);
el = run('image', { href: '/api/memory/export', 'xlink:href': '/api/memory/export' });
assert.deepStrictEqual(Object.keys(el.attrs), []);
el = run('feImage', { href: IMAGE });
assert.strictEqual(el.attrs.href, IMAGE);
/* srcset always goes; a link's href is a click, not a load, and stays. */
el = run('img', { src: IMAGE, srcset: '/api/memory/export 2x' });
assert.deepStrictEqual(el.attrs, { src: IMAGE });
el = run('a', { href: '/api/memory/export' });
assert.strictEqual(el.attrs.href, '/api/memory/export');

/* In a drawing: a paint, filter, mask or marker naming a document goes, however
 * url( is spelled; one naming a part of the same drawing stays, and so does a
 * plain colour.  A pattern's or gradient's href stays only as #id; a link's
 * stays (a click). */
const SVG = 'http://www.w3.org/2000/svg';
el = run(
   'rect',
   {
      fill: 'url(/api/memory/export#a)',
      stroke: "url( '/api/memory/export#a')",
      filter: 'URL("/api/memory/export#f")',
      mask: 'u\\72l(/api/memory/export#m)',
      'clip-path': 'url(#clip)',
      'marker-end': "url('#arrow')",
      width: '9',
      style: 'ignored',
   },
   SVG
);
assert.deepStrictEqual(Object.keys(el.attrs).sort(), ['clip-path', 'marker-end', 'style', 'width']);
el = run('rect', { fill: '#ff0000', stroke: 'red' }, SVG);
assert.deepStrictEqual(el.attrs, { fill: '#ff0000', stroke: 'red' });
el = run('pattern', { href: '/api/memory/export#p', 'xlink:href': ' #own' }, SVG);
assert.deepStrictEqual(el.attrs, { 'xlink:href': ' #own' });
el = run('linearGradient', { href: '#g' }, SVG);
assert.deepStrictEqual(el.attrs, { href: '#g' });
el = run('a', { href: '/api/memory/export' }, SVG);
assert.strictEqual(el.attrs.href, '/api/memory/export');
el = run('image', { href: IMAGE }, SVG);
assert.strictEqual(el.attrs.href, IMAGE);
el = run('image', { href: '/api/memory/export' }, SVG);
assert.deepStrictEqual(Object.keys(el.attrs), []);
/* Outside a drawing the same words are only text in an attribute. */
el = run('td', { title: 'url(/api/memory/export)' });
assert.strictEqual(el.attrs.title, 'url(/api/memory/export)');

/* A page on the default https port: http://host:443 keeps its port in the
 * address though the page's has none, and is this server once upgraded; so are
 * the other spellings of the two default ports.  Another port is another server. */
ctx.location = new URL('https://dawn.example/');
for (const src of [
   'http://dawn.example:443/api/memory/export',
   'http://dawn.example/api/memory/export',
   'http://dawn.example:80/api/memory/export',
   'https://dawn.example:443/api/memory/export',
   'https://dawn.example/api/memory/export',
   '/api/memory/export',
]) {
   assert.ok(!loads(src), 'refused on a default-port page: ' + src);
}
assert.ok(loads('http://dawn.example:8080/api/memory/export'));
assert.ok(loads('https://other.example/api/memory/export'));
assert.ok(loads('http://dawn.example:443' + IMAGE));
assert.ok(loads(IMAGE));

console.log('test_format_media_sources: OK');
