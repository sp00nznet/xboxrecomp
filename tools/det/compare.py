"""Compare two deterministic-mode runs of one record, poll by poll.

  python3 -m tools.det.compare A.log B.log [--pages] [--ram A.ram B.ram]
      [--min-polls N] [--windows N] [--json]

A and B are `RECOMP_DEBUG=deterministic,state_hash=<path>` logs of the
same pad record (`pad_script=@file`, `pad_quit`), from one host twice or
from two hosts (online co-op lockstep needs every host to compute the same
guest state). Each log line is `poll vblank vtime_100ns hash pages`; the
`.pages` file beside it holds, per poll, the 64 KB pages whose hash
changed (u32 poll, u32 count, then count x (u32 page, u64 hash)).

Reports the first poll whose hash or vblank differs, then the windows of
polls where the two parted (a divergence that heals, such as a scratch
buffer both rewrite, shows as a closed window). With --pages, the pages
that differ in each window. With --ram, the dwords that differ between two
`state_dump` RAM images of one poll (offset = guest VA).

Exit 0 when the logs agree over every common poll, there are at least
--min-polls of them, neither skips a poll the other logged before its own
last one, and the last polls are within --tail of each other
(after `pad_quit` a host logs a poll or two more while it shuts down,
host-timed and not guest play); 1 otherwise; 2 on
bad input. That makes it the gate: a cross-host replay passes when this
exits 0 on the two hosts' logs.
"""

from __future__ import annotations

import argparse
import json
import mmap
import os
import struct
import sys


def load_log(path):
    """{poll: (vblank, hash)} from a state_hash log; skips comments."""
    out = {}
    with open(path, errors="replace") as f:
        for line in f:
            if line.startswith("#"):
                continue
            fields = line.split()
            if len(fields) < 4 or not fields[0].isdigit():
                continue
            out[int(fields[0])] = (int(fields[1]), fields[3])
    return out


def read_pages(path):
    """Yield (poll, [(page, hash), ...]) from a .pages file."""
    with open(path, "rb") as f:
        while True:
            head = f.read(8)
            if len(head) < 8:
                return
            poll, n = struct.unpack("<II", head)
            body = f.read(12 * n)
            if len(body) < 12 * n:
                return
            yield poll, [struct.unpack_from("<IQ", body, 12 * i) for i in range(n)]


def windows(a, b):
    """[(first, last, vblank_parted)] runs of common polls that differ.
    vblank_parted says whether the vblank (the guest's pace) parted too, not
    only the RAM hash."""
    out, cur = [], None
    for poll in sorted(set(a) & set(b)):
        if a[poll] != b[poll]:
            vb = a[poll][0] != b[poll][0]
            if cur and cur[1] == poll - 1:
                cur[1], cur[2] = poll, cur[2] or vb
            else:
                cur = [poll, poll, vb]
                out.append(cur)
    return [tuple(w) for w in out]


def page_windows(pa, pb, limit):
    """[(first poll, last poll, [VA, ...])]: runs of polls with one set of
    differing pages, up to `limit` changes of the set."""
    ha, hb, out, prev = {}, {}, [], ()
    for (polla, la), (pollb, lb) in zip(read_pages(pa), read_pages(pb)):
        if polla != pollb:
            raise ValueError(f".pages out of step: poll {polla} vs {pollb}")
        for page, h in la:
            ha[page] = h
        for page, h in lb:
            hb[page] = h
        diff = tuple(sorted(p for p in set(ha) | set(hb) if ha.get(p) != hb.get(p)))
        if diff != prev:
            if len(out) >= limit:
                break
            if diff:
                out.append([polla, polla, [p * 0x10000 for p in diff]])
            prev = diff
        elif diff:
            out[-1][1] = polla
    return [tuple(w) for w in out]


def ram_diff(path_a, path_b, limit=200):
    """(count, [(va, a, b), ...]) for dwords that differ in two RAM images."""
    with open(path_a, "rb") as fa, open(path_b, "rb") as fb:
        if os.fstat(fa.fileno()).st_size == 0 or os.fstat(fb.fileno()).st_size == 0:
            raise ValueError("empty RAM image")
        a = mmap.mmap(fa.fileno(), 0, access=mmap.ACCESS_READ)
        b = mmap.mmap(fb.fileno(), 0, access=mmap.ACCESS_READ)
        try:
            n, shown = 0, []
            end = min(len(a), len(b)) & ~3
            for page in range(0, end, 0x10000):
                hi = min(page + 0x10000, end)
                if a[page:hi] == b[page:hi]:
                    continue
                for off in range(page, hi, 4):
                    if a[off : off + 4] != b[off : off + 4]:
                        n += 1
                        if len(shown) < limit:
                            x = struct.unpack_from("<I", a, off)[0]
                            y = struct.unpack_from("<I", b, off)[0]
                            shown.append((off, x, y))
            return n, shown
        finally:
            a.close()
            b.close()


def compare(log_a, log_b, pages=False, nwin=8, min_polls=1, tail=4):
    a, b = load_log(log_a), load_log(log_b)
    common = sorted(set(a) & set(b))
    wins = windows(a, b)
    res = {
        "polls_a": len(a),
        "polls_b": len(b),
        "last_a": max(a) if a else None,
        "last_b": max(b) if b else None,
        "common": len(common),
        "first_diff": wins[0][0] if wins else None,
        "windows": [list(w) for w in wins[:nwin]],
        "windows_total": len(wins),
    }
    # A poll one log has and the other lacks, short of the other's last
    # poll, is a gap (a lost line, a poll the guest never reached), not the
    # shutdown tail --tail allows.
    only_a = [p for p in a if p not in b and b and p <= res["last_b"]]
    only_b = [p for p in b if p not in a and a and p <= res["last_a"]]
    res["gaps"] = len(only_a) + len(only_b)
    res["first_gap"] = min(only_a + only_b) if res["gaps"] else None
    res["match"] = (
        not wins
        and not res["gaps"]
        and len(common) >= max(min_polls, 1)
        and abs(res["last_a"] - res["last_b"]) <= tail
    )
    if pages and wins:
        pa, pb = log_a + ".pages", log_b + ".pages"
        if os.path.exists(pa) and os.path.exists(pb):
            res["page_windows"] = [list(w) for w in page_windows(pa, pb, nwin)]
    return res


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("log_a")
    ap.add_argument("log_b")
    ap.add_argument("--pages", action="store_true", help="list the differing pages")
    ap.add_argument("--ram", nargs=2, metavar=("A.ram", "B.ram"))
    ap.add_argument("--min-polls", type=int, default=1)
    ap.add_argument(
        "--tail", type=int, default=4, help="polls one run may log past the other"
    )
    ap.add_argument("--windows", type=int, default=8)
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)
    try:
        res = compare(
            args.log_a, args.log_b, args.pages, args.windows, args.min_polls, args.tail
        )
        if args.ram:
            n, shown = ram_diff(*args.ram)
            res["ram"] = {"dwords": n, "first": [list(s) for s in shown]}
    except (OSError, ValueError) as e:
        print(f"det-compare: {e}", file=sys.stderr)
        return 2
    if args.json:
        print(json.dumps(res, indent=1))
        return 0 if res["match"] else 1
    print(
        f"A {res['polls_a']} polls (last {res['last_a']}), "
        f"B {res['polls_b']} polls (last {res['last_b']}), {res['common']} common"
    )
    if res["first_diff"] is None:
        print(f"identical over {res['common']} common polls")
    else:
        print(
            f"first diff at poll {res['first_diff']}; {res['windows_total']} window(s) apart:"
        )
        for first, last, vb in res["windows"]:
            print(f"  polls {first}-{last}" + (" (vblank parted)" if vb else ""))
    if res["gaps"]:
        print(f"{res['gaps']} poll(s) in one log only, first {res['first_gap']}")
    for first, last, vas in res.get("page_windows", []):
        shown = " ".join(f"{va:08X}" for va in vas[:16])
        more = f" +{len(vas) - 16}" if len(vas) > 16 else ""
        print(f"  pages polls {first}-{last}: {len(vas)}: {shown}{more}")
    if "ram" in res:
        for va, x, y in res["ram"]["first"][:40]:
            print(f"  {va:08X}: {x:08X} {y:08X}  xor {x ^ y:08X}")
        print(f"  {res['ram']['dwords']} dword(s) differ")
    print("MATCH" if res["match"] else "DIFFER")
    return 0 if res["match"] else 1


if __name__ == "__main__":
    sys.exit(main())
