# Choosing a Game

> **Level:** Beginner · **Read:** 3 min · New words? See the [[Glossary]].

**First game? Pick something small, offline and single-threaded.** Full guide: [candidate-games.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/candidate-games.md).

## What makes a game easier

| Factor | Easier | Harder |
|---|---|---|
| Engine | RenderWare (known patterns) | Custom engine |
| Threads | Single-threaded | Many threads + sync |
| GPU | Normal D3D8 calls | Raw NV2A push buffer code |
| Code size | Under 2 MB `.text` | Over 4 MB, LTCG |
| Online | Offline | Needs Xbox Live |
| PC port | None (worth it!) | A good one exists |

Avoid launch titles (2001–2002); they often use odd early XDK libraries.

## Check before you commit

1. Run `tools.xbe_parser` on it. Note: `.text` size, kernel import count (under ~150 is normal), XDK version, linked libraries.
2. Function count ≈ `.text` size ÷ 130 bytes.
3. Look at the asset formats: standard (DDS, WAV) or custom?
4. Does it use XMV movies? Many threads at startup? Xbox Live at boot?
5. Is there a modding community? They may have mapped formats and functions already.

## Already done (or in progress)

Before you start, check whether someone is on it: [Projects Using This Toolkit](https://github.com/sp00nznet/xboxrecomp/blob/main/README.md#projects-using-this-toolkit), and ask in the [Discord](https://discord.gg/CRpzGWZFcu).

Playable today include 007: Nightfire, Amped 2, BLiNX 2, Burnout 3, DOA Xtreme Beach Volleyball, Def Jam: Fight for NY, Jet Set Radio Future, Kung Fu Chaos, Mortal Kombat: Deadly Alliance, SSX 3, SSX Tricky and StarCraft: Ghost.

Added yours? Open a PR that edits the table in the README.
