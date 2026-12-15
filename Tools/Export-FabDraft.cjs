// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Run with Node.js to refresh the local copy fields and gallery from Fab/Listing.md.
'use strict';
const fs = require('node:fs');
const path = require('node:path');
const root = path.resolve(__dirname, '..');
const fab = path.join(root, 'Fab');
const output = path.join(root, 'Saved', 'Fab', 'Review');
const source = fs.readFileSync(path.join(fab, 'Listing.md'), 'utf8').replace(/\r\n/g, '\n');
const plugin = JSON.parse(fs.readFileSync(path.join(root, 'RepMultiThreads.uplugin'), 'utf8'));
const media = [
  ['Thumbnail.png', 'Thumbnail'],
  ['Architecture.png', 'Replication workers'],
  ['Benchmark.png', '60-client benchmark'],
  ['RepMultiThreads-Demo.mp4', 'Five-client test replay']
];

// Keep the listing separate from translated documentation and internal release notes.
if (/\p{Script=Han}/u.test(source)) throw Error('Link to the bilingual guide instead of embedding translated text.');
const [heading, ...sections] = source.trim().split(/^## /m);
const fields = new Map([['Title', heading.trim().replace(/^# /, '')]]);
for (const section of sections) {
  const [label, ...lines] = section.trim().split('\n');
  if (fields.has(label)) throw Error('Duplicate field ' + label);
  fields.set(label, lines.join('\n').trim());
}
for (const label of ['Title', 'Short description', 'Description', 'Technical details', 'Suggested tags', 'AI disclosure']) {
  if (!fields.get(label)) throw Error('Missing listing field ' + label);
}

// Fab's plain-text fields need the actual URLs, including the two versioned downloads.
const rows = fields.get('Technical details').split('\n').slice(2);
const details = rows.map(row => {
  const match = row.match(/^\| ([^|]+) \| ([^|]+) \|$/);
  if (!match) throw Error('Unexpected technical detail ' + row);
  return match[1] + ' — ' + match[2];
});
fields.set('Technical details', details.join('\n'));
for (const version of ['5.8', '5.9']) {
  const name = 'RmtHost-' + plugin.VersionName + '-UE' + version + '.zip';
  if (!fields.get('Technical details').includes('/Fab/Examples/' + name + ')') ||
      !fs.existsSync(path.join(fab, 'Examples', name))) {
    throw Error('Missing example download or listing link for ' + name);
  }
}
const linkPattern = /\[([^\]]+)\]\((https:\/\/[^)]+)\)/g;
const links = [...source.matchAll(linkPattern)];
for (const [label, body] of fields) {
  fields.set(label, body.replace(/\*\*/g, '').replace(linkPattern, '$1 ($2)'));
}
for (const [, label, url] of links) fields.set(label, url);

const escape = text => text.replaceAll('&', '&amp;').replaceAll('<', '&lt;')
  .replaceAll('>', '&gt;').replaceAll('"', '&quot;');
const gallery = media.map(([name, caption]) => {
  const file = 'Media/' + name;
  const picture = name.endsWith('.mp4')
    ? `<video controls preload="metadata" src="${file}"></video>`
    : `<img src="${file}" alt="${caption}">`;
  return `<figure>${picture}<figcaption><a href="${file}">${caption}</a></figcaption></figure>`;
});
const cards = [...fields].map(([label, body]) => {
  const value = escape(body);
  const content = body.startsWith('https://') ? `<a href="${value}">${value}</a>` : value;
  return `<section><div><h2>${escape(label)}</h2><button type="button" aria-label="Copy ${escape(label)}">Copy</button></div>
<article lang="en">${content}</article></section>`;
});

const page = `<!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>RepMultiThreads · Fab listing draft</title><style>
*{box-sizing:border-box}body{background:#0c1722;color:#edf5fb;font:16px/1.55 "Segoe UI",sans-serif;margin:auto;max-width:1040px;padding:4vw 24px}
h1{font-size:clamp(30px,6vw,58px);line-height:1.1;letter-spacing:-.04em;margin:16px 0}small{font-weight:700;letter-spacing:.08em}
small,a{color:#84e6d5;text-underline-offset:4px}section,aside{margin:14px 0;background:#142636;padding:20px;border:1px solid #254355;border-radius:12px}
section>div{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:12px}h2{margin:0;font-size:18px}
article{white-space:pre-wrap;overflow-wrap:anywhere;color:#dbe9f3}button{border:1px solid #477376;border-radius:7px;background:#1c4249;color:#adf7ea;padding:7px 15px;cursor:pointer;font-weight:600}
button:hover{background:#22545d}main{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,340px),1fr));gap:20px;margin:24px 0}
figure{margin:0}img,video{display:block;width:100%;border-radius:10px;aspect-ratio:16/9}figcaption{margin-top:6px}aside{border-left:4px solid #e1ba77}</style>
<header><small>LOCAL DRAFT &nbsp; / &nbsp; FAB &nbsp; / &nbsp; CODE PLUGIN</small><h1>RepMultiThreads ${escape(plugin.VersionName)}</h1>
<p>Unreal Engine 5.8 and 5.9 · Win64 · C++ · Dedicated servers</p>
<a href="https://www.fab.com/portal/listings">Open Fab Listings</a> · <a href="https://www.fab.com/o/technical-requirements">Technical requirements</a></header>
<aside>This preview works offline. Copy only the fields you need into the draft. Confirm the license, price, AI and software disclosures in Fab. Use the product ID to build both plugin ZIPs. Keep all PREFLIGHT files private.</aside>
<main>
${gallery.join('\n')}
</main>
${cards.join('\n')}
<footer>Local review copy · © 2026 ${escape(plugin.CreatedBy)}</footer>
<script>for (const button of document.querySelectorAll("button")) {
  button.onclick = async () => {
    const article = button.closest("section").querySelector("article");
    try { await navigator.clipboard.writeText(article.textContent); button.textContent = "Copied"; }
    catch {
      const range = document.createRange(); range.selectNodeContents(article);
      window.getSelection().removeAllRanges(); window.getSelection().addRange(range);
      button.textContent = "Press Ctrl+C";
    }
    setTimeout(() => button.textContent = "Copy", 2500);
  };
}</script></html>`;
fs.mkdirSync(path.join(output, 'Media'), { recursive: true });
for (const [name] of media) fs.copyFileSync(path.join(fab, 'Media', name), path.join(output, 'Media', name));
fs.writeFileSync(path.join(output, 'Listing.md'), source);
fs.writeFileSync(path.join(output, 'Fab-Draft.html'), page);
console.log('Exported ' + fields.size + ' fields and ' + media.length + ' media files to ' + output);
