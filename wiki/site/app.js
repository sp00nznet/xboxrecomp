// xboxrecomp guide: renders the wiki's Markdown pages (pages/*.md) in the browser.
// The wiki stays the single source of text; this file only adds layout, icons and search.

const $ = (s, el = document) => el.querySelector(s);
const slug = name => name.trim().replace(/[?]/g, '').replace(/\s+/g, '-');
const cache = {};

// Small line icons, one per page. Unknown pages fall back to "doc".
const ICONS = {
  doc: '<path d="M6 3h8l4 4v14H6z"/><path d="M14 3v4h4M9 12h6M9 16h6"/>',
  home: '<path d="M3 11l9-7 9 7"/><path d="M5 10v10h14V10"/>',
  compass: '<circle cx="12" cy="12" r="9"/><path d="M15.5 8.5l-2 5-5 2 2-5z"/>',
  wrench: '<path d="M14.7 6.3a4 4 0 0 0 5 5L12 19a2.1 2.1 0 0 1-3-3z"/><path d="M14.7 6.3L17 4"/>',
  play: '<circle cx="12" cy="12" r="9"/><path d="M10 8.5v7l5.5-3.5z"/>',
  folder: '<path d="M3 6h6l2 2h10v11H3z"/>',
  rocket: '<path d="M12 15l-3-3c1-4 4-8 10-9-1 6-5 9-9 10z"/><path d="M9 12l-4 1-2 3 4 1M12 15l-1 4-3 2-1-4"/>',
  alert: '<path d="M12 3l10 18H2z"/><path d="M12 10v5M12 18h.01"/>',
  bug: '<rect x="7" y="8" width="10" height="12" rx="5"/><path d="M12 8V5M9 5l1.5 2M15 5l-1.5 2M3 13h4M17 13h4M4 19l3-2M20 19l-3-2M4 8l3 2M20 8l-3 2"/>',
  flag: '<path d="M5 21V4M5 4h11l-2 4 2 4H5"/>',
  chat: '<path d="M4 5h16v11H9l-5 4z"/>',
  gear: '<circle cx="12" cy="12" r="3"/><path d="M12 2v3M12 19v3M2 12h3M19 12h3M4.9 4.9L7 7M17 17l2.1 2.1M4.9 19.1L7 17M17 7l2.1-2.1"/>',
  target: '<circle cx="12" cy="12" r="9"/><circle cx="12" cy="12" r="5"/><circle cx="12" cy="12" r="1"/>',
  sliders: '<path d="M4 6h10M18 6h2M4 12h4M12 12h8M4 18h12M20 18h0"/><circle cx="16" cy="6" r="2"/><circle cx="10" cy="12" r="2"/><circle cx="18" cy="18" r="2"/>',
  box: '<path d="M3 7l9-4 9 4v10l-9 4-9-4z"/><path d="M3 7l9 4 9-4M12 11v10"/>',
  terminal: '<rect x="3" y="4" width="18" height="16" rx="2"/><path d="M7 9l3 3-3 3M13 15h4"/>',
  book: '<path d="M4 4h6a2 2 0 0 1 2 2v14a2 2 0 0 0-2-2H4zM20 4h-6a2 2 0 0 0-2 2v14a2 2 0 0 1 2-2h6z"/>',
  help: '<circle cx="12" cy="12" r="9"/><path d="M9.5 9a2.5 2.5 0 1 1 3.5 2.3c-.6.3-1 .9-1 1.7M12 17h.01"/>',
  heart: '<path d="M12 20s-8-5-8-11a4.5 4.5 0 0 1 8-2.5A4.5 4.5 0 0 1 20 9c0 6-8 11-8 11z"/>',
  clock: '<circle cx="12" cy="12" r="9"/><path d="M12 7v5l3 2"/>',
  level: '<path d="M5 20v-5M12 20V9M19 20V4"/>',
  info: '<circle cx="12" cy="12" r="9"/><path d="M12 11v6M12 7.5h.01"/>',
};
const PAGE_ICON = {
  'Home': 'home', 'Is-This-For-Me': 'compass', 'Set-Up-Your-PC': 'wrench', 'Your-First-Run': 'play',
  'Game-Repo-Workflow': 'folder', 'Getting-Started': 'rocket', 'Common-Issues': 'alert', 'Debugging': 'bug',
  'Road-to-the-Title-Screen': 'flag', 'Asking-for-Help': 'chat', 'How-It-Works': 'gear', 'Choosing-a-Game': 'target',
  'Environment-Variables': 'sliders', 'Tools': 'box', 'xboxrecomp-CLI': 'terminal', 'Glossary': 'book', 'FAQ': 'help',
  'Contributing': 'heart',
};
const icon = (name, cls = '') => `<svg class="${cls}" viewBox="0 0 24 24" aria-hidden="true">${ICONS[name] || ICONS.doc}</svg>`;
const pageIcon = page => icon(PAGE_ICON[page] || 'doc');

// CSS variables don't work inside SVG presentation attributes, so move those into style="".
const cssify = svg => svg.replace(/<[a-z][^>]*>/g, tag => {
  const css = [];
  tag = tag.replace(/\s(fill|stroke|stop-color|font-family)="(var\([^"]+\))"/g, (_, k, v) => { css.push(`${k}:${v}`); return ''; });
  return css.length ? tag.replace(/\s*(\/?)>$/, ` style="${css.join(';')}"$1>`) : tag;
});

// Hero picture: disc -> code -> running window. Drawn here so it follows the theme colours.
const HERO_ART = cssify(`
<svg class="art" viewBox="0 0 520 300" role="img" aria-label="An Xbox disc becomes C code, which becomes a native program">
  <defs>
    <linearGradient id="g1" x1="0" x2="1" y1="0" y2="1"><stop offset="0" stop-color="var(--accent)"/><stop offset="1" stop-color="#0b7d5e"/></linearGradient>
    <linearGradient id="g2" x1="0" x2="0" y1="0" y2="1"><stop offset="0" stop-color="var(--bg-3)"/><stop offset="1" stop-color="var(--bg-2)"/></linearGradient>
  </defs>
  <circle cx="260" cy="150" r="140" fill="var(--accent)" opacity=".06"/>
  <g transform="translate(70 150)">
    <circle r="58" fill="url(#g2)" stroke="var(--line)" stroke-width="2"/>
    <circle r="44" fill="none" stroke="var(--accent)" stroke-width="1.5" opacity=".35"/>
    <circle r="30" fill="none" stroke="var(--accent)" stroke-width="1.5" opacity=".5"/>
    <circle r="12" fill="var(--bg)" stroke="var(--line)" stroke-width="2"/>
    <path d="M-40 -30 A50 50 0 0 1 -5 -50" stroke="#fff" stroke-width="5" stroke-linecap="round" opacity=".18" fill="none"/>
    <text y="88" text-anchor="middle" font-family="var(--mono)" font-size="14" fill="var(--muted)">default.xbe</text>
  </g>
  <g fill="none" stroke="var(--accent)" stroke-width="3" stroke-linecap="round" stroke-dasharray="2 9">
    <path d="M140 150h50"/><path d="M330 150h50"/>
  </g>
  <path d="M188 142l10 8-10 8M378 142l10 8-10 8" fill="none" stroke="var(--accent)" stroke-width="3" stroke-linecap="round" stroke-linejoin="round"/>
  <g transform="translate(205 85)">
    <rect width="120" height="130" rx="14" fill="url(#g2)" stroke="var(--line)" stroke-width="2"/>
    <circle cx="18" cy="18" r="4" fill="#ef5350"/><circle cx="32" cy="18" r="4" fill="var(--accent-2)"/><circle cx="46" cy="18" r="4" fill="var(--accent)"/>
    <text x="16" y="52" font-family="var(--mono)" font-size="13" fill="var(--muted)">mov eax,1</text>
    <text x="16" y="72" font-family="var(--mono)" font-size="13" fill="var(--muted)">call 0x1D28</text>
    <rect x="16" y="84" width="88" height="2" fill="var(--line)"/>
    <text x="16" y="104" font-family="var(--mono)" font-size="13" fill="var(--accent)">eax = 1;</text>
    <text x="16" y="122" font-family="var(--mono)" font-size="13" fill="var(--accent)">sub_1D28();</text>
    <text x="60" y="160" text-anchor="middle" font-family="var(--mono)" font-size="14" fill="var(--muted)">x86 → C</text>
  </g>
  <g transform="translate(395 92)">
    <rect width="110" height="82" rx="10" fill="url(#g1)"/>
    <rect x="6" y="6" width="98" height="70" rx="6" fill="var(--bg)" opacity=".9"/>
    <path d="M47 27v28l22-14z" fill="var(--accent)"/>
    <path d="M40 82h30l6 18H34z" fill="var(--line)"/>
    <rect x="24" y="100" width="62" height="6" rx="3" fill="var(--line)"/>
    <text x="55" y="128" text-anchor="middle" font-family="var(--mono)" font-size="14" fill="var(--muted)">game.exe</text>
  </g>
</svg>`);

// Pipeline picture for How It Works.
function pipelineSvg() {
  const steps = [['XBE', 'your game'], ['parse', 'xbe_parser'], ['find', 'disasm'], ['label', 'func_id'],
    ['ABI', 'abi_analysis'], ['lift', 'recomp'], ['build', 'CMake'], ['.exe', 'native']];
  const w = 96, gap = 14;
  const boxes = steps.map(([t, s], i) => {
    const x = i * (w + gap), last = i === steps.length - 1, first = i === 0;
    const fill = last ? 'var(--accent)' : 'var(--bg-2)', col = last ? '#fff' : 'var(--text)';
    return `<g transform="translate(${x} 10)">
      <rect width="${w}" height="64" rx="12" fill="${fill}" stroke="${first || last ? 'var(--accent)' : 'var(--line)'}" stroke-width="2"/>
      <text x="${w / 2}" y="30" text-anchor="middle" font-family="var(--font)" font-weight="700" font-size="16" fill="${col}">${t}</text>
      <text x="${w / 2}" y="50" text-anchor="middle" font-family="var(--mono)" font-size="11" fill="${last ? '#fff' : 'var(--muted)'}">${s}</text>
      ${last ? '' : `<path d="M${w + 3} 32h${gap - 6}" stroke="var(--accent)" stroke-width="2.5" stroke-linecap="round"/>`}
    </g>`;
  }).join('');
  const total = steps.length * (w + gap) - gap;
  return cssify(`<svg class="pipeline" viewBox="0 0 ${total} 84" role="img" aria-label="Pipeline: ${steps.map(s => s[0]).join(', then ')}">${boxes}</svg>`);
}

// ---------- Markdown ----------
const headingIds = new Map();
function ghSlug(text) {
  return text.toLowerCase().replace(/<[^>]+>/g, '').replace(/[^\w\s-]/g, '').trim().replace(/\s/g, '-');
}
marked.use({
  gfm: true,
  renderer: {
    heading(text, level, raw) {
      if (level === 1) return `<h1>${text}</h1>`;
      let id = ghSlug(raw), n = headingIds.get(id) || 0;
      headingIds.set(id, n + 1);
      if (n) id += '-' + n;
      return `<h${level} id="${id}">${text}<a class="anchor" href="#/${current}#${id}" aria-label="Link to this section">#</a></h${level}>`;
    },
  },
});
const wikiLinks = md => md.replace(/\[\[([^\]|]+)(?:\|([^\]]+))?\]\]/g, (_, a, b) => {
  const [text, page] = b ? [a, b] : [a, a];
  return `[${text}](#/${slug(page)})`;
});

async function load(page) {
  if (!(page in cache)) {
    const r = await fetch(`pages/${page}.md`, { cache: 'no-cache' });
    cache[page] = r.ok ? await r.text() : null;
  }
  return cache[page];
}

function enhance(root) {
  // GitHub alerts: > [!TIP] ...
  root.querySelectorAll('blockquote').forEach(bq => {
    const p = bq.querySelector('p');
    const m = p && p.innerHTML.match(/^\[!(TIP|NOTE|IMPORTANT|WARNING|CAUTION)\]\s*/);
    if (m) {
      const kind = m[1].toLowerCase();
      p.innerHTML = p.innerHTML.slice(m[0].length);
      if (!p.innerHTML.trim()) p.remove();
      const div = document.createElement('div');
      div.className = `callout ${kind}`;
      div.innerHTML = icon(kind === 'tip' ? 'rocket' : kind === 'note' ? 'info' : 'alert') +
        `<div class="ttl">${{ tip: 'Tip', note: 'Note', important: 'Important', warning: 'Warning', caution: 'Careful' }[kind]}</div>` + bq.innerHTML;
      bq.replaceWith(div);
      return;
    }
    // "> **Level:** Beginner · **Read:** 3 min" -> pills
    if (p && /^<strong>Level:<\/strong>/.test(p.innerHTML.trim())) {
      const parts = p.innerHTML.split(' · ');
      const meta = document.createElement('div');
      meta.className = 'meta';
      meta.innerHTML = parts.map(part => {
        const km = part.match(/<strong>(\w+):<\/strong>\s*(.*)/);
        if (!km) return `<span class="pill">${part}</span>`;
        const [, k, v] = km;
        if (k === 'Level') return `<span class="pill lv-${v.toLowerCase().split(/\W/)[0]}">${icon('level')}${v}</span>`;
        return `<span class="pill">${icon('clock')}${k}: ${v}</span>`;
      }).join('');
      bq.replaceWith(meta);
    }
  });
  root.querySelectorAll('table').forEach(t => {
    const w = document.createElement('div');
    w.className = 'table-wrap';
    t.replaceWith(w);
    w.appendChild(t);
  });
  root.querySelectorAll('pre').forEach(pre => {
    const b = document.createElement('button');
    b.className = 'copy';
    b.textContent = 'Copy';
    b.onclick = async () => {
      await navigator.clipboard.writeText(pre.querySelector('code').innerText);
      b.textContent = 'Copied'; b.classList.add('done');
      setTimeout(() => { b.textContent = 'Copy'; b.classList.remove('done'); }, 1500);
    };
    pre.appendChild(b);
  });
  // In-page anchors (#1-setup) -> keep them on this page.
  root.querySelectorAll('a[href^="#"]:not([href^="#/"])').forEach(a => a.setAttribute('href', `#/${current}${a.getAttribute('href')}`));
  root.querySelectorAll('a[href^="http"]').forEach(a => { a.target = '_blank'; a.rel = 'noopener'; });
}

// ---------- Sidebar ----------
let order = [];
async function buildSidebar() {
  const md = await load('_Sidebar') || '';
  let html = '', first = true;
  for (const line of md.split('\n')) {
    const sec = line.match(/^\*\*(.+)\*\*\s*$/);
    const link = line.match(/^-\s*\[\[(.+?)\]\]/);
    if (sec) { if (!first) html += `<h4>${sec[1]}</h4>`; first = false; }
    else if (link) {
      const p = slug(link[1]);
      order.push([p, link[1]]);
      html += `<a href="#/${p}" data-page="${p}">${pageIcon(p)}<span>${link[1]}</span></a>`;
    } else if (line.trim().startsWith('[')) {
      html += `<div class="side-links">${marked.parseInline(line)}</div>`;
    }
  }
  $('#sidebar').innerHTML = html;
  $('#sidebar').querySelectorAll('a[href^="http"]').forEach(a => { a.target = '_blank'; a.rel = 'noopener'; });
}

// ---------- Home ----------
function renderHome(md, root) {
  const steps = [...md.matchAll(/\d\.\s*\[\[(.+?)\]\]\s*\((.+?)\):\s*(.+)/g)];
  const rows = [...md.matchAll(/^\|\s*([^|]+?)\s*\|\s*\[\[(.+?)\]\]\s*\|$/gm)];
  $('#hero').innerHTML = `
    <section class="hero">
      <div>
        <h1>Turn an original Xbox game into a <span>native program</span>.</h1>
        <p>xboxrecomp translates a game's x86 code into C, then builds it for Windows, Linux or macOS. No emulator. This guide walks you through it, one step at a time.</p>
        <a class="btn btn-primary" href="#/Is-This-For-Me">${icon('compass')}Start here</a>
        <a class="btn btn-ghost" href="#/Your-First-Run">${icon('play')}Try it without a game</a>
      </div>
      ${HERO_ART}
    </section>
    <h2 class="section-title">Your first hour</h2>
    <div class="steps">${steps.map(([, page, time, desc], i) => `
      <a class="step" href="#/${slug(page)}">
        <span class="num">0${i + 1}</span>
        <span class="ico">${pageIcon(slug(page))}</span>
        <h3>${page}</h3><p>${marked.parseInline(wikiLinks(desc.replace(/\*\*/g, '')))}</p>
        <span class="time">${time}</span>
      </a>`).join('')}
    </div>
    <h2 class="section-title">Which page do I need?</h2>
    <div class="cards">${rows.map(([, want, page]) => `
      <a class="card" href="#/${slug(page)}">${pageIcon(slug(page))}<span><b>${want}</b><small>${page}</small></span></a>`).join('')}
    </div>`;
  // Drop the parts the hero already shows; keep the rest of Home (rules, full docs).
  root.querySelector('h1')?.remove();
  root.querySelector('p')?.remove();
  root.querySelector('.callout.tip')?.remove();
  for (const title of ['which-page-do-i-need', 'all-pages']) {
    const h = root.querySelector(`#${title}`);
    while (h && h.nextElementSibling && h.nextElementSibling.tagName !== 'H2') h.nextElementSibling.remove();
    h?.remove();
  }
}

// ---------- Router ----------
let current = 'Home';
async function route() {
  const [page, anchor] = (location.hash.replace(/^#\/?/, '') || 'Home').split('#');
  const changed = page !== current || !$('#content').innerHTML;
  current = page || 'Home';
  document.body.classList.remove('nav-open');
  $('#scrim').hidden = true;
  if (changed) {
    $('#content').innerHTML = '<p class="loading">Loading…</p>';
    const md = await load(current);
    headingIds.clear();
    $('#hero').innerHTML = '';
    if (md == null) {
      $('#content').innerHTML = `<h1>Page not found</h1><p>No page called “${current}”. Try the search or go <a href="#/Home">home</a>.</p>`;
    } else {
      $('#content').innerHTML = marked.parse(wikiLinks(md));
      enhance($('#content'));
      if (current === 'Home') renderHome(md, $('#content'));
      if (current === 'How-It-Works') $('#the-pipeline')?.insertAdjacentHTML('afterend', pipelineSvg());
    }
    const title = $('#content h1')?.textContent;
    document.title = (current === 'Home' ? '' : (title || current) + ' · ') + 'xboxrecomp Guide';
    document.querySelectorAll('.sidebar a').forEach(a => a.classList.toggle('active', a.dataset.page === current));
    const i = order.findIndex(([p]) => p === current);
    const prev = order[i - 1], next = order[i + 1];
    $('#pager').innerHTML = i < 0 ? '' :
      (prev ? `<a class="prev" href="#/${prev[0]}"><small>← Previous</small><b>${prev[1]}</b></a>` : '') +
      (next ? `<a class="next" href="#/${next[0]}"><small>Next →</small><b>${next[1]}</b></a>` : '');
  }
  const target = anchor && document.getElementById(decodeURIComponent(anchor));
  if (target) target.scrollIntoView();
  else if (changed) window.scrollTo(0, 0);
}

// ---------- Search ----------
let indexed = false;
async function buildIndex() {
  if (indexed) return;
  indexed = true;
  await Promise.all(order.map(([p]) => load(p)));
}
function strip(md) {
  return md.replace(/```[\s\S]*?```/g, ' ').replace(/\[\[([^\]]+)\]\]/g, '$1').replace(/\[([^\]]+)\]\([^)]+\)/g, '$1').replace(/[#>*`|_-]+/g, ' ').replace(/\s+/g, ' ');
}
const esc = s => s.replace(/[&<>"]/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
function search(q) {
  const box = $('#results');
  q = q.trim().toLowerCase();
  if (q.length < 2) { box.hidden = true; return; }
  const hits = [];
  for (const [p, name] of order) {
    const text = strip(cache[p] || '');
    const at = text.toLowerCase().indexOf(q);
    const inTitle = name.toLowerCase().includes(q);
    if (!inTitle && at < 0) continue;
    let snip = at < 0 ? text.slice(0, 110) : text.slice(Math.max(0, at - 45), at + 75);
    snip = esc(snip).replace(new RegExp(q.replace(/[.*+?^${}()|[\]\\]/g, '\\$&'), 'ig'), m => `<mark>${m}</mark>`);
    hits.push({ p, name, snip, score: inTitle ? 0 : 1 });
  }
  hits.sort((a, b) => a.score - b.score);
  box.innerHTML = hits.length
    ? hits.slice(0, 8).map((h, i) => `<a href="#/${h.p}" class="${i ? '' : 'sel'}" role="option"><b>${esc(h.name)}</b><small>…${h.snip}…</small></a>`).join('')
    : '<a><small>No matches. Try a shorter word, or ask on Discord.</small></a>';
  box.hidden = false;
}

// ---------- Wiring ----------
(async () => {
  await buildSidebar();
  const foot = await load('_Footer');
  if (foot) $('#foot').innerHTML = marked.parse(foot);
  $('#foot').querySelectorAll('a[href^="http"]').forEach(a => { a.target = '_blank'; a.rel = 'noopener'; });
  window.addEventListener('hashchange', () => { $('#results').hidden = true; route(); });
  route();
})();

const input = $('#search');
input.addEventListener('focus', buildIndex);
input.addEventListener('input', async () => { await buildIndex(); search(input.value); });
input.addEventListener('keydown', e => {
  const items = [...$('#results').querySelectorAll('a[href]')];
  const sel = items.findIndex(a => a.classList.contains('sel'));
  if (e.key === 'ArrowDown' || e.key === 'ArrowUp') {
    e.preventDefault();
    const n = (sel + (e.key === 'ArrowDown' ? 1 : -1) + items.length) % items.length;
    items.forEach((a, i) => a.classList.toggle('sel', i === n));
  } else if (e.key === 'Enter' && items[sel]) {
    location.hash = items[sel].getAttribute('href');
    input.value = ''; $('#results').hidden = true; input.blur();
  } else if (e.key === 'Escape') { $('#results').hidden = true; input.blur(); }
});
$('#results').addEventListener('click', () => { input.value = ''; $('#results').hidden = true; });
document.addEventListener('click', e => { if (!e.target.closest('.search')) $('#results').hidden = true; });
document.addEventListener('keydown', e => {
  if (e.key === '/' && document.activeElement !== input) { e.preventDefault(); input.focus(); }
});
$('#themeBtn').onclick = () => {
  const t = document.documentElement.dataset.theme === 'dark' ? 'light' : 'dark';
  document.documentElement.dataset.theme = t;
  localStorage.setItem('theme', t);
};
$('#menuBtn').onclick = () => {
  const open = document.body.classList.toggle('nav-open');
  $('#scrim').hidden = !open;
  $('#menuBtn').setAttribute('aria-expanded', open);
};
$('#scrim').onclick = () => $('#menuBtn').click();
