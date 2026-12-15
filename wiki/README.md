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

## Website

`site/` is the project website: home page, Games, Contributors, License, Legal, Privacy, and the Wiki at `/guide/`. The Wiki shows these same pages (the workflow copies `wiki/*.md` into `guide/pages/`), so it has no page text of its own. The workflow publishes it to GitHub Pages whenever `wiki/` or `site/` changes on `main`.

- One-time setup: **Settings → Pages → Source: GitHub Actions**.
- Owner: @sp00nznet. Maintainer: @BearddOddity (see `.github/CODEOWNERS`).
- Role request: @BearddOddity needs the **Maintain** role (Settings → Collaborators and teams) to keep working on the site and to triage `game listing` issues.
- "Add your game" on the Games page opens an issue labelled `game listing`. A moderator or maintainer approves it before the game goes into `site/games/status.json` and the README table.
- Preview locally: copy `wiki/*.md` into `site/guide/pages/`, then run `python -m http.server` in `site/`.
