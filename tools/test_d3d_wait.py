"""tools.d3d_wait finds the global a D3D-style GPU wait reads through."""

from tools.d3d_wait import find

# Made-up addresses. The wait: device = [G]; seq = [dev+0x2C];
# sem = [dev+0x30]; loop until [sem] == seq.
WAIT = bytes.fromhex(
    "8B3550341200"   # mov esi,[0x00123450]
    "8B462C"         # mov eax,[esi+0x2C]
    "8B7E30"         # mov edi,[esi+0x30]
    "8B0F"           # loop: mov ecx,[edi]
    "3BC1"           # cmp eax,ecx
    "75FA"           # jne loop
    "C3")
# Same shape through another global, but nothing reads its +0x2C.
DECOY = bytes.fromhex(
    "8B1560341200"   # mov edx,[0x00123460]
    "8B4230"         # mov eax,[edx+0x30]
    "8B00"           # mov eax,[eax]
    "C3")
# The register is overwritten before +0x30 is read: not a wait.
CLOBBERED = bytes.fromhex(
    "8B3570341200"   # mov esi,[0x00123470]
    "8B462C"         # mov eax,[esi+0x2C]
    "BE00000000"     # mov esi,0
    "8B7E30"         # mov edi,[esi+0x30]
    "8B0F"           # mov ecx,[edi]
    "C3")


def in_data(va):
    return 0x00123000 <= va < 0x00124000


def test_finds_the_device_global_and_skips_lookalikes():
    code = [(0x00011000, WAIT), (0x00012000, DECOY), (0x00013000, CLOBBERED),
            (0x00014000, WAIT)]
    assert find(code, in_data) == [(0x00123450, 2)]


def test_nothing_found_in_code_without_the_wait():
    assert find([(0x00011000, DECOY + CLOBBERED)], in_data) == []


# A D3D build whose fields sit four bytes later: seq at +0x30, GPU word at +0x34.
SHIFTED = bytes.fromhex(
    "8B3580341200"   # mov esi,[0x00123480]
    "8B4634"         # mov eax,[esi+0x34]
    "8B08"           # mov ecx,[eax]
    "8B4630"         # mov eax,[esi+0x30]
    "C3")


def test_shifted_offsets_found_only_when_asked_for():
    code = [(0x00011000, SHIFTED)]
    assert find(code, in_data) == []
    assert find(code, in_data, 0x30, 0x34) == [(0x00123480, 1)]


def test_switch_value_forms():
    from tools.d3d_wait import switch_value
    assert switch_value(0x00123450, (0x2C, 0x30)) == "0x00123450"
    assert switch_value(0x00123460, (0x30, 0x34)) == "0x00123460:0x30:0x34"


# The device's own code writes the semaphore-release header; a busier wrapper
# global that never does ranks after it.
RELEASER = bytes.fromhex(
    "8B3590341200"   # mov esi,[0x00123490]
    "8B06"           # mov eax,[esi]
    "C74008701D0400" # mov dword [eax+8],0x00041D70
    "C3")
WAIT_90 = WAIT.replace(bytes.fromhex("50341200"), bytes.fromhex("90341200"))


def test_global_near_the_semaphore_release_ranks_first():
    code = [(0x00011000, WAIT), (0x00012000, WAIT), (0x00013000, WAIT_90),
            (0x00014000, RELEASER)]
    assert find(code, in_data) == [(0x00123490, 1), (0x00123450, 2)]
