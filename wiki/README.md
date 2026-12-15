# Wiki source

These files are the pages of the xboxrecomp GitHub Wiki. File name = page name (`Getting-Started.md` → "Getting Started"). `_Sidebar.md` and `_Footer.md` show on every page.

## Publish

The `Guide site` workflow (`.github/workflows/guide-site.yml`) copies these pages into the wiki automatically whenever `wiki/` changes on `main`. It needs two things once:

1. Turn on the Wiki: repo **Settings → Features → Wikis**.
2. Create any first page in the browser. GitHub only makes the wiki repo after that.

Then run the workflow once from the **Actions** tab, or wait for the next change to `wiki/`.

**Edit pages here, through pull requests.** Edits made in the wiki's web editor are overwritten on the next sync.

### Manual copy (fallback)

1. Clone the wiki: `git clone https://github.com/<owner>/xboxrecomp.wiki.git`
2. Copy every `*.md` here **except this README** into it.
3. `git add -A && git commit -m "Wiki: update pages" && git push`

## Keep it fresh

Wiki pages summarize the repo docs and link to them. When a doc changes, update the matching page here.

## Guide site

`site/` holds a styled, searchable view of these same pages (no page text of its own). The same workflow publishes it to GitHub Pages whenever `wiki/` changes on `main`.

One-time setup: **Settings → Pages → Source: GitHub Actions**. To preview locally, copy the `*.md` files into `site/pages/` and run `python -m http.server` in `site/`.
