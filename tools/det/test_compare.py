import struct

from tools.det import compare


def write_log(path, rows):
    with open(path, "w") as f:
        f.write("# poll vblank vtime_100ns hash pages_changed\n")
        f.writelines(f"{poll} {vb} {vb * 166666} {h:016x} 1\n" for poll, vb, h in rows)


def write_pages(path, polls):
    with open(path, "wb") as f:
        for poll, pages in polls:
            f.write(struct.pack("<II", poll, len(pages)))
            f.writelines(struct.pack("<IQ", page, h) for page, h in pages)


def test_identical_logs_match(tmp_path):
    rows = [(i, 80 + 2 * i, i * 7) for i in range(10)]
    write_log(tmp_path / "a.log", rows)
    write_log(tmp_path / "b.log", rows)
    assert compare.main([str(tmp_path / "a.log"), str(tmp_path / "b.log")]) == 0


def test_windows_heal_and_vblank(tmp_path):
    a = [(i, 80 + 2 * i, i) for i in range(10)]
    b = list(a)
    b[3] = (3, 86, 999)  # hash only, heals at 4
    b[6] = (6, 93, 998)  # vblank too
    b[7] = (7, 95, 997)
    write_log(tmp_path / "a.log", a)
    write_log(tmp_path / "b.log", b)
    res = compare.compare(str(tmp_path / "a.log"), str(tmp_path / "b.log"))
    assert res["first_diff"] == 3 and not res["match"]
    assert res["windows"] == [[3, 3, False], [6, 7, True]]


def test_tail_and_min_polls(tmp_path):
    rows = [(i, 80 + 2 * i, i) for i in range(10)]
    write_log(tmp_path / "a.log", rows)
    write_log(tmp_path / "b.log", rows[:8])
    assert compare.main([str(tmp_path / "a.log"), str(tmp_path / "b.log")]) == 0
    assert (
        compare.main([str(tmp_path / "a.log"), str(tmp_path / "b.log"), "--tail", "1"])
        == 1
    )
    assert (
        compare.main(
            [str(tmp_path / "a.log"), str(tmp_path / "a.log"), "--min-polls", "11"]
        )
        == 1
    )


def test_page_windows(tmp_path):
    write_pages(
        tmp_path / "a.log.pages", [(0, [(1, 5), (2, 6)]), (1, [(3, 7)]), (2, [(3, 8)])]
    )
    write_pages(
        tmp_path / "b.log.pages", [(0, [(1, 5), (2, 6)]), (1, [(3, 9)]), (2, [(3, 8)])]
    )
    wins = compare.page_windows(
        str(tmp_path / "a.log.pages"), str(tmp_path / "b.log.pages"), 8
    )
    assert wins == [(1, 1, [0x30000])]


def test_ram_diff(tmp_path):
    a = bytearray(0x20000)
    b = bytearray(a)
    struct.pack_into("<I", a, 0x1F930, 0xAEB)
    struct.pack_into("<I", b, 0x1F930, 0xAEC)
    (tmp_path / "a.ram").write_bytes(a)
    (tmp_path / "b.ram").write_bytes(b)
    n, shown = compare.ram_diff(str(tmp_path / "a.ram"), str(tmp_path / "b.ram"))
    assert n == 1 and shown == [(0x1F930, 0xAEB, 0xAEC)]


def test_bad_input_is_2(tmp_path):
    assert compare.main([str(tmp_path / "missing.log"), str(tmp_path / "x.log")]) == 2


def test_gap_inside_the_common_range(tmp_path):
    rows = [(i, 80 + 2 * i, i) for i in range(10)]
    write_log(tmp_path / "a.log", rows)
    write_log(tmp_path / "b.log", rows[:4] + rows[5:])
    res = compare.compare(str(tmp_path / "a.log"), str(tmp_path / "b.log"))
    assert res["gaps"] == 1 and res["first_gap"] == 4 and not res["match"]
    # Polls past the other's last one are the tail, not a gap.
    write_log(tmp_path / "c.log", rows[:8])
    res = compare.compare(str(tmp_path / "a.log"), str(tmp_path / "c.log"))
    assert res["gaps"] == 0 and res["match"]
