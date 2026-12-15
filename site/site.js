// Folder this file is served from = site root, at any page depth.
const SITE_ROOT = new URL('.', document.currentScript.src).href;

// Shared by every page: theme button + site footer. Links are built from this file's own URL,
// so the same footer works at any depth (/, /contributors/, /guide/, 404).
(() => {
  const root = new URL('.', document.currentScript.src).href;
  const btn = document.getElementById('themeBtn');
  if (btn) btn.onclick = () => {
    const t = document.documentElement.dataset.theme === 'dark' ? 'light' : 'dark';
    document.documentElement.dataset.theme = t; localStorage.setItem('theme', t);
  };
  const f = document.getElementById('site-foot');
  if (!f) return;
  const a = (href, text) => `<a href="${/^https?:/.test(href) ? href : root + href}">${text}</a>`;
  f.innerHTML = `
    <div class="sf-top">
      <div class="sf-brand"><img src="${root}icon.svg" alt="" width="36" height="36">
        <div><b>xboxrecomp</b><small>Unofficial open-source project. Not made by, affiliated with, or endorsed by Microsoft or Xbox.</small>
        <small class="sf-maint">Website: ${a('https://github.com/sp00nznet', '@sp00nznet')} (owner) and ${a('https://github.com/BearddOddity', '@BearddOddity')} (maintainer)</small></div></div>
      <nav aria-label="Project"><h4>Project</h4>${a('', 'Home page')}${a('guide/', 'Wiki')}${a('games/', 'Games')}${a('contributors/', 'Contributors')}${a('https://github.com/sp00nznet/xboxrecomp', 'GitHub')}${a('https://discord.gg/CRpzGWZFcu', 'Discord')}</nav>
      <nav aria-label="Legal"><h4>Legal</h4>${a('license/', 'License')}${a('legal/', 'Legal')}${a('privacy/', 'Privacy')}</nav>
    </div>
    <p class="sf-bottom">© 2026 sp00nz and xboxrecomp contributors · Code: MIT, some files LGPL-2.1 · Xbox is a trademark of Microsoft.</p>`;
})();

// Games list = the "Projects Using This Toolkit" table in upstream README (that table is the source of truth).
// Cached 15 min like the rest. Used by the home page strip and /games/.
async function loadGames() {
  const key = 'gh:games', hit = JSON.parse(localStorage.getItem(key) || 'null');
  let sec = hit && Date.now() - hit.t < 15 * 60e3 ? hit.v : null;
  if (!sec) {
    const r = await fetch('https://raw.githubusercontent.com/sp00nznet/xboxrecomp/main/README.md');
    if (!r.ok) throw new Error(r.status);
    sec = ((await r.text()).split(/^## Projects Using This Toolkit/m)[1] || '').split(/^## /m)[0];
    try { localStorage.setItem(key, JSON.stringify({ t: Date.now(), v: sec })); } catch {}
  }
  // Our hand-checked levels (games/status.json) beat the README's three words. ponytail: static file, edited by a maintainer.
  const checked = await fetch(SITE_ROOT + 'games/status.json').then(r => r.ok ? r.json() : {}).catch(() => ({}));
  const link = s => s.match(/\[([^\]]+)\]\((https:\/\/github\.com\/[^)\s]+)\)/) || [];
  return sec.split('\n').filter(l => /^\|/.test(l) && !/^\|\s*:?-/.test(l)).slice(1).map(l => {
    const [game, creator = '', repo = '', version = '', platforms = '', status = ''] = l.split('|').slice(1, -1).map(s => s.trim());
    const [, login = '', creatorUrl] = link(creator), [, repoName, repoUrl] = link(repo);
    const c = checked[(repoName || '').toLowerCase()] || {};
    const level = c.level || { playable: 'playable', booting: 'booting', early: 'early' }[status.toLowerCase()] || 'early';
    return { game, login: login.replace(/^@/, ''), creatorUrl, repoName, repoUrl, version, platforms, status, level,
      summary: c.summary || '', checked: c.checked || '', inactive: !!c.inactive };
  }).filter(g => g.game);
}

// Game covers come from xemu's Xbox Database (xdb), found by Xbox title ID.
// Title ID: the port's own game.toml first (xboxrecomp-cli's [xbe] title_id), else this list.
// ponytail: hand list for ports without a game.toml title_id (ids from redump/xdb); a port can add title_id to drop out of it.
const TITLE_IDS = { '007: nightfire': '45410026', 'amped 2': '4d530041', 'blinx 2': '4d530065', 'blood wake': '4d530010',
  'burnout 3': '4541005b', 'dead or alive xtreme beach volleyball': '54430007', 'def jam: fight for ny': '45410049',
  'jet set radio future': '49470018', 'kung fu chaos': '4d530031', 'mortal kombat: deadly alliance': '4d57000c',
  'ssx 3': '4541003c', 'ssx tricky': '45410004', 'wreckless': '4156000a' };
const xdbCover = tid => { const n = parseInt(tid, 16);
  return `https://raw.githubusercontent.com/xemu-project/xdb/master/titles/${String.fromCharCode(n >>> 24, (n >>> 16) & 255)}/${String(n & 0xffff).padStart(3, '0')}/cover_front_thumbnail.jpg`; };
async function titleId(g) {
  const key = 'gh:tid:' + g.repoUrl, hit = JSON.parse(localStorage.getItem(key) || 'null');
  let tid = hit && Date.now() - hit.t < 864e5 ? hit.v : null;
  if (tid == null && g.repoUrl) {
    try {
      const r = await fetch(g.repoUrl.replace('https://github.com/', 'https://raw.githubusercontent.com/') + '/HEAD/game.toml');
      tid = r.ok ? ((await r.text()).match(/^\s*title_id\s*=\s*["']?(?:0x)?([0-9a-f]{8})\b/im) || [, ''])[1].toLowerCase() : '';
      localStorage.setItem(key, JSON.stringify({ t: Date.now(), v: tid }));
    } catch { tid = ''; }
  }
  const name = g.game.toLowerCase().replace(/^jsrf: /, '');
  return tid || Object.entries(TITLE_IDS).find(([k]) => name.startsWith(k))?.[1] || '';
}
