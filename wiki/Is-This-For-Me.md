# Is This For Me?

> **Level:** Beginner · **Read:** 3 min

**TL;DR:** If you can use a terminal and read basic C, you can start. You learn the rest as you go.

## What xboxrecomp does

It turns an original Xbox game into a program that runs natively on your PC. You don't get a finished port by pressing a button. You get the game's code as C, and then you fix it, one crash at a time, until it runs.

## What you need to know

| Skill | Needed? |
|---|---|
| Using a terminal (typing commands) | **Yes** |
| Basic C (functions, pointers, structs) | **Yes**, for fixing crashes |
| Git basics (clone, commit, push) | **Yes**, for your game repo |
| x86 assembly | **No** to start. You'll pick it up |
| Reverse engineering | Helps, not required |
| Graphics programming | Only later, for rendering bugs |

New to some of these? See [Learn the basics](#learn-the-basics) below.

## What you need to have

- A PC: Windows 10/11 is easiest. Linux and macOS work too
- About 20 GB free disk space for a game
- An original Xbox game **you own**, dumped to your PC
- Time: a few evenings to get a first build. Weeks to months for a full port

## What "done" looks like

There are steps along the way, and each one is progress:

1. **It builds**: you have an `.exe` (day 1)
2. **It boots**: the game's own code runs and logs kernel calls
3. **First frame**: something the game drew is on screen
4. **Title screen**: you can see the menu
5. **Playable**: you can play it

Burnout 3 reached 3D tracks in about two weeks. Your game may be faster or slower. See [[Road to the Title Screen]].

## The rules (please read)

- **Only use games you own.** Dump your own disc.
- **Never share game files**: no XBEs, ISOs or game assets, in repos, Discord or anywhere else.
- **Share your code, not the game.** Your game repo holds code only. Players supply their own copy.
- **Keep game work out of xboxrecomp.** Each game gets its own repo. See [[Game Repo Workflow]].

## Learn the basics

Free and beginner friendly:

- Terminal: [The Missing Semester: Shell](https://missing.csail.mit.edu/2020/course-shell/)
- Git: [GitHub Skills](https://skills.github.com/), [Git Book (chapters 1–3)](https://git-scm.com/book/en/v2)
- C: [Learn C](https://www.learn-c.org/)
- x86 assembly (later): [x86 Assembly Guide (UVA)](https://www.cs.virginia.edu/~evans/cs216/guides/x86.html)
- CMake (only what you need): you run two commands; the template does the rest

## Ready?

1. [[Set Up Your PC]]
2. [[Your First Run]] (no game needed)
3. [[Game Repo Workflow]]
4. [[Getting Started]]
