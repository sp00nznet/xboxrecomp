"""
Cross-check the kernel bridge's ordinal routing against the export table.

Run: py -3 tools/kernel_audit/test_bridge_ordinals.py

src/kernel/kernel_bridge.c maps ordinals to bridge_<Name> wrappers by hand.
Nothing tied those numbers to the real kernel export list, and a block of them
had drifted by one -- so ordinal 24 (ExQueryNonVolatileSetting) dispatched to
ExQueryPoolBlockSize, and 67 (IoCreateSymbolicLink) to IoCreateFile. Both
"worked" in that they returned a plausible value, which is what made it hard
to see: the game got a pool size where it wanted EEPROM settings, and a
file-not-found where it wanted a drive mount.

KERNEL_EXPORTS in tools/xbe_parser is the reference. It is ordinal-indexed and
matches the published Xbox kernel export table.
"""

import os
import re
import sys

ROOT = os.path.join(os.path.dirname(__file__), "..", "..")
sys.path.insert(0, ROOT)

BRIDGE_C = os.path.join(ROOT, "src", "kernel", "kernel_bridge.c")
PARSER_PY = os.path.join(ROOT, "tools", "xbe_parser", "xbe_parser.py")


def load_exports():
    with open(PARSER_PY, encoding="utf-8", errors="replace") as fh:
        src = fh.read()
    m = re.search(r"KERNEL_EXPORTS\s*[:=][^{]*\{(.*?)\n\}", src, re.S)
    assert m, "could not locate KERNEL_EXPORTS in tools/xbe_parser"
    pairs = re.findall(r"(\d+)\s*:\s*[\"']([A-Za-z_][A-Za-z0-9_]*)", m.group(1))
    exports = {int(o): n for o, n in pairs}
    assert len(exports) > 300, f"only parsed {len(exports)} exports"
    return exports


def load_routes():
    with open(BRIDGE_C, encoding="utf-8", errors="replace") as fh:
        src = fh.read()
    routes = re.findall(
        r"case\s+(\d+):\s*return\s+bridge_([A-Za-z_][A-Za-z0-9_]*)\s*;", src)
    assert routes, "no bridge routes found"
    return [(int(o), n) for o, n in routes]


def test_every_route_matches_its_ordinal():
    exports = load_exports()
    bad = []
    for ordinal, name in load_routes():
        expected = exports.get(ordinal)
        if expected is None:
            bad.append(f"ordinal {ordinal} -> bridge_{name}, but no such export")
        elif expected != name:
            bad.append(
                f"ordinal {ordinal} -> bridge_{name}, but ordinal {ordinal} "
                f"is {expected}")

    assert not bad, "misrouted kernel ordinals:\n  " + "\n  ".join(bad)
    print(f"ok  every_route_matches_its_ordinal ({len(load_routes())} routes)")


def test_no_duplicate_ordinals():
    seen, dupes = set(), []
    for ordinal, name in load_routes():
        if ordinal in seen:
            dupes.append(f"ordinal {ordinal} routed twice (last: bridge_{name})")
        seen.add(ordinal)
    assert not dupes, "\n  ".join(dupes)
    print("ok  no_duplicate_ordinals")


def test_no_duplicate_arg_sizes():
    """The same ordinal twice in the arg-size table is a compile error.

    test_no_duplicate_ordinals covers the routing switch only. Argument sizes
    are a second switch over the same values, and a duplicate there is a C2196
    that surfaces only when something rebuilds the kernel library -- which is
    not necessarily the build you are running when you add the entry.
    """
    with open(BRIDGE_C, encoding="utf-8", errors="replace") as fh:
        src = fh.read()
    match = re.search(r"stdcall_args_for_ordinal.*?\n\}", src, re.S)
    assert match, "could not locate stdcall_args_for_ordinal"
    seen, dupes = set(), []
    for ordinal in re.findall(r"case\s+(\d+):\s*return\s+-?\d+;", match.group(0)):
        ordinal = int(ordinal)
        if ordinal in seen:
            dupes.append("ordinal %d has two arg-size entries" % ordinal)
        seen.add(ordinal)
    assert not dupes, "\n  ".join(dupes)
    print("ok  no_duplicate_arg_sizes (%d sized)" % len(seen))


def test_arg_size_comments_match_their_ordinal():
    """The stdcall arg table names each function in a comment; check it.

    Routing and argument sizes are two separate tables, and fixing one does not
    fix the other. Ordinal 67 was routed correctly to IoCreateSymbolicLink while
    its arg entry still said `40; /* IoCreateFile(10) */` - so every call popped
    40 bytes instead of 8 and walked esp 32 bytes off. That does not fail where
    it happens: it surfaces later as a function returning with ebx/esi/edi
    restored from the wrong stack slots, which is about as far from "wrong
    stdcall size" as a symptom can look.
    """
    exports = load_exports()
    with open(BRIDGE_C, encoding="utf-8", errors="replace") as fh:
        src = fh.read()
    m = re.search(r"static int stdcall_args_for_ordinal.*?\n\}", src, re.S)
    assert m, "could not locate stdcall_args_for_ordinal"

    bad = []
    for ordinal, _bytes, named in re.findall(
            r"case\s+(\d+):\s*return\s+(\d+);\s*/\*\s*([A-Za-z_][A-Za-z0-9_]*)",
            m.group(0)):
        ordinal = int(ordinal)
        expected = exports.get(ordinal)
        if expected and expected != named:
            bad.append(f"ordinal {ordinal} arg entry is commented {named}, "
                       f"but ordinal {ordinal} is {expected}")

    assert not bad, "arg-size table disagrees with the export table:\n  " + \
                    "\n  ".join(bad)
    print("ok  arg_size_comments_match_their_ordinal")


def test_every_routed_ordinal_has_an_arg_size():
    """A bridged ordinal with no arg entry falls through to `default: return 0`.

    The comment-matching test above cannot see this: there is no entry, so
    there is no comment to disagree with. Adding a bridge and forgetting the
    arg size is one edit, and it leaks the whole argument list on every call.

    Ordinal 47 (HalRegisterShutdownNotification, 2 args) was added this way.
    D3D's CMiniport::InitHardware calls it once, so esp came back 8 bytes low
    and the epilogue's pop edi/esi/ebx each read one slot too far down: `this`
    for the next call became 1, the DMA channel was initialised against
    garbage, and the title hung in a push-buffer wait several calls later with
    nothing to connect it back to a missing stdcall size.

    An ordinal that genuinely takes no arguments needs an explicit `return 0;`
    entry, so that "zero" is a decision on the record rather than a fallthrough.
    """
    exports = load_exports()
    with open(BRIDGE_C, encoding="utf-8", errors="replace") as fh:
        src = fh.read()
    m = re.search(r"static int stdcall_args_for_ordinal.*?\n\}", src, re.S)
    assert m, "could not locate stdcall_args_for_ordinal"
    sized = {int(o) for o in
             re.findall(r"case\s+(\d+):\s*return\s+\d+;", m.group(0))}

    missing = [
        f"ordinal {o} routes to bridge_{n} but has no arg-size entry "
        f"({exports.get(o, '?')})"
        for o, n in load_routes() if o not in sized
    ]
    assert not missing, ("bridged ordinals fall through to `default: return 0` "
                         "and leak their args:\n  " + "\n  ".join(missing))
    print(f"ok  every_routed_ordinal_has_an_arg_size ({len(sized)} sized)")


def test_arg_sizes_are_dword_multiples():
    """stdcall cleanup pops whole dwords; an odd size corrupts the stack."""
    with open(BRIDGE_C, encoding="utf-8", errors="replace") as fh:
        src = fh.read()
    m = re.search(r"static int stdcall_args_for_ordinal.*?\n\}", src, re.S)
    assert m, "could not locate stdcall_args_for_ordinal"
    bad = [
        f"ordinal {o} pops {b} bytes"
        for o, b in re.findall(r"case\s+(\d+):\s*return\s+(\d+);", m.group(0))
        if int(b) % 4
    ]
    assert not bad, "\n  ".join(bad)
    print("ok  arg_sizes_are_dword_multiples")


# Bytes each function export takes from the caller's stack, from the public
# export list (the @N of the decorated names in nxdk's xboxkrnl.exe.def). A
# fastcall export gets its first two arguments in ecx and edx, so only what is
# left counts; the varargs exports are cdecl and pop nothing.
EXPORT_STACK_BYTES = {
    1: 0, 2: 16, 3: 24, 4: 4, 5: 0, 6: 4, 7: 12, 8: 0, 9: 8, 10: 12, 11: 12,
    12: 4, 13: 4, 14: 4, 15: 8, 17: 4, 18: 4, 19: 16, 20: 0, 21: 4, 23: 4,
    24: 20, 25: 12, 26: 4, 27: 4, 28: 4, 29: 16, 32: 0, 33: 0, 34: 0, 35: 0,
    36: 0, 37: 4, 38: 0, 39: 4, 43: 8, 44: 8, 45: 16, 46: 24, 47: 8, 48: 0,
    49: 4, 50: 16, 51: 4, 52: 0, 53: 0, 54: 0, 55: 0, 56: 0, 57: 0, 58: 0,
    59: 4, 60: 24, 61: 36, 62: 28, 63: 20, 65: 24, 66: 40, 67: 8, 68: 4, 69: 4,
    72: 4, 73: 12, 74: 8, 75: 20, 76: 20, 77: 4, 78: 8, 79: 20, 80: 16, 81: 4,
    82: 8, 83: 12, 84: 32, 85: 20, 86: 0, 87: 0, 90: 4, 91: 4, 92: 4, 93: 8,
    94: 8, 95: 4, 96: 20, 97: 4, 98: 4, 99: 12, 100: 4, 101: 0, 103: 0, 104: 0,
    105: 28, 106: 4, 107: 12, 108: 12, 109: 28, 110: 8, 111: 8, 112: 12,
    113: 8, 114: 12, 115: 8, 116: 8, 117: 8, 118: 16, 119: 12, 121: 0, 122: 0,
    123: 12, 124: 4, 125: 0, 126: 0, 127: 0, 128: 4, 129: 0, 130: 0, 131: 16,
    132: 16, 133: 8, 134: 4, 135: 8, 136: 12, 137: 4, 138: 4, 139: 4, 140: 4,
    141: 4, 142: 4, 143: 8, 144: 8, 145: 12, 146: 8, 147: 8, 148: 8, 149: 16,
    150: 20, 151: 4, 152: 4, 153: 12, 155: 4, 158: 32, 159: 20, 160: 0, 161: 0,
    163: 0, 165: 4, 166: 20, 167: 8, 168: 8, 169: 8, 170: 8, 171: 4, 172: 8,
    173: 4, 174: 4, 175: 12, 176: 8, 177: 12, 178: 12, 179: 4, 180: 4, 181: 4,
    182: 12, 183: 8, 184: 20, 185: 8, 186: 4, 187: 4, 188: 8, 189: 16, 190: 36,
    191: 16, 192: 12, 193: 16, 194: 12, 195: 4, 196: 40, 197: 12, 198: 8,
    199: 12, 200: 40, 201: 8, 202: 24, 203: 8, 204: 16, 205: 8, 206: 20,
    207: 40, 208: 24, 209: 8, 210: 8, 211: 20, 212: 8, 213: 8, 214: 8, 215: 12,
    216: 8, 217: 8, 218: 20, 219: 32, 220: 32, 221: 8, 222: 12, 223: 20,
    224: 8, 225: 8, 226: 20, 227: 20, 228: 8, 229: 32, 230: 20, 231: 8,
    232: 12, 233: 12, 234: 16, 235: 24, 236: 32, 237: 32, 238: 0, 239: 16,
    241: 16, 242: 4, 243: 16, 244: 12, 246: 12, 247: 20, 248: 8, 250: 0,
    251: 0, 252: 4, 253: 8, 254: 20, 255: 40, 256: 4, 257: 4, 258: 4, 260: 12,
    261: 8, 262: 8, 263: 8, 264: 16, 265: 4, 266: 16, 267: 12, 268: 12,
    269: 12, 270: 12, 271: 12, 272: 8, 273: 8, 274: 8, 275: 4, 276: 12, 277: 4,
    278: 4, 279: 12, 280: 12, 281: 12, 282: 16, 283: 20, 284: 12, 285: 12,
    286: 4, 287: 4, 288: 8, 289: 8, 290: 8, 291: 4, 292: 16, 293: 12, 294: 4,
    295: 4, 296: 4, 297: 8, 298: 12, 299: 20, 300: 12, 301: 4, 302: 4, 303: 4,
    304: 8, 305: 8, 306: 4, 307: 0, 308: 12, 309: 12, 310: 20, 311: 12,
    312: 16, 313: 4, 314: 12, 315: 20, 316: 4, 317: 8, 318: 0, 319: 12, 320: 8,
    327: 4, 328: 4, 329: 12, 330: 12, 331: 12, 332: 12, 333: 12, 334: 12,
    335: 4, 336: 12, 337: 8, 338: 12, 339: 12, 340: 28, 341: 12, 342: 12,
    343: 4, 344: 12, 345: 20, 346: 8, 347: 12, 348: 20, 349: 28, 350: 8,
    351: 8, 352: 12, 358: 0, 359: 4, 360: 0, 361: 0, 362: 0, 363: 0, 364: 0,
    365: 0, 366: 4, 374: 8, 375: 8, 376: 0, 377: 8, 378: 8,
}


def test_arg_sizes_match_the_export_list():
    """What a stub pops has to be what the title pushed.

    A wrong size shifts the caller's stack by the difference, on every call,
    and its saved registers come back from the wrong slots. Thirty-eight
    entries were off: fastcall exports counted as stdcall, NT signatures with
    more arguments than the console's, and the reverse.
    """
    with open(BRIDGE_C, encoding="utf-8", errors="replace") as fh:
        src = fh.read()
    m = re.search(r"static int stdcall_args_for_ordinal.*?\n\}", src, re.S)
    assert m, "could not locate stdcall_args_for_ordinal"
    exports = load_exports()
    bad = [
        f"ordinal {o} ({exports.get(int(o), '?')}) pops {b} bytes, "
        f"the export takes {EXPORT_STACK_BYTES[int(o)]}"
        for o, b in re.findall(r"case\s+(\d+):\s*return\s+(\d+);", m.group(0))
        if int(b) != EXPORT_STACK_BYTES.get(int(o), int(b))
    ]
    assert not bad, "wrong arg sizes:\n  " + "\n  ".join(bad)
    print("ok  arg_sizes_match_the_export_list")


def load_data_exports():
    """(ordinal, KDATA slot) for every entry in kernel_data_va_for_ordinal."""
    src = open(BRIDGE_C, encoding="utf-8", errors="replace").read()
    m = re.search(r"kernel_data_va_for_ordinal.*?\n\}", src, re.S)
    assert m, "could not locate kernel_data_va_for_ordinal"
    return [(int(o), k) for o, k in re.findall(
        r"case\s+(\d+):\s*return\s+XBOX_KERNEL_DATA_BASE\s*\+\s*(KDATA_[A-Z_0-9]+)",
        m.group(0))]


# Which export each KDATA slot is the storage for. The slot names are ours, so
# the mapping cannot be derived from the export table and has to be stated.
KDATA_OWNER = {
    "KDATA_EVENT_OBJ_TYPE": "ExEventObjectType",
    "KDATA_MUTANT_OBJ_TYPE": "ExMutantObjectType",
    "KDATA_SEMAPHORE_OBJ_TYPE": "ExSemaphoreObjectType",
    "KDATA_TIMER_OBJ_TYPE": "ExTimerObjectType",
    "KDATA_DISK_MODEL_STR": "HalDiskModelNumber",
    "KDATA_DISK_SERIAL_STR": "HalDiskSerialNumber",
    "KDATA_DISK_CACHE_PARTS": "HalDiskCachePartitionCount",
    "KDATA_IO_COMPLETION_TYPE": "IoCompletionObjectType",
    "KDATA_IO_DEVICE_TYPE": "IoDeviceObjectType",
    "KDATA_FILE_OBJ_TYPE": "IoFileObjectType",
    "KDATA_TICK_COUNT": "KeTickCount",
    "KDATA_TIME_INCREMENT": "KeTimeIncrement",
    "KDATA_LAUNCH_DATA_PAGE": "LaunchDataPage",
    "KDATA_THREAD_OBJ_TYPE": "PsThreadObjectType",
    "KDATA_HARDWARE_INFO": "XboxHardwareInfo",
    "KDATA_HD_KEY": "XboxHDKey",
    "KDATA_KRNL_VERSION": "XboxKrnlVersion",
    "KDATA_SIGNATURE_KEY": "XboxSignatureKey",
    "KDATA_XE_IMAGE_FILENAME": "XeImageFileName",
    "KDATA_LAN_KEY": "XboxLANKey",
    "KDATA_ALT_SIGNATURE_KEYS": "XboxAlternateSignatureKeys",
    "KDATA_XE_PUBLIC_KEY": "XePublicKeyData",
    "KDATA_BOOT_SMC_VIDEO": "HalBootSMCVideoMode",
    "KDATA_IDEX_CHANNEL": "IdexChannelObject",
}


def test_data_exports_match_their_ordinal():
    """kernel_data_va_for_ordinal is consulted BEFORE function routing, so a
    wrong ordinal here does not merely mis-read a variable -- it hands the title
    a data address for a real kernel function, which it then calls. A whole
    block of this table had shifted: 17 (ExFreePool), 65 (IoCreateDevice), 327
    (XeLoadSection) and 328 (XeUnloadSection) were all being turned into data
    pointers, and the real exports at 16/353/354/355/356/357 got no thunk."""
    exports = load_exports()
    entries = load_data_exports()
    assert entries, "no data-export entries found"
    bad = []
    for ordinal, slot in entries:
        actual = exports.get(ordinal)
        owner = KDATA_OWNER.get(slot)
        if actual is None:
            bad.append(f"ordinal {ordinal} -> {slot}, but no such export")
        elif owner is None:
            bad.append(f"{slot} has no entry in KDATA_OWNER (add one)")
        elif owner != actual:
            bad.append(f"ordinal {ordinal} -> {slot} ({owner}), but ordinal "
                       f"{ordinal} is {actual}")
    assert not bad, "misrouted kernel data exports:\n  " + "\n  ".join(bad)
    print(f"ok  data_exports_match_their_ordinal ({len(entries)} exports)")


def test_no_data_export_ordinal_is_also_a_function_route():
    """The two tables must not overlap: data wins at thunk-build time, so an
    ordinal in both is a function the title can never actually call."""
    data = {o for o, _ in load_data_exports()}
    both = sorted(data & {o for o, _ in load_routes()})
    assert not both, ("ordinals routed as BOTH data and function: %s" % both)
    print("ok  no_data_export_ordinal_is_also_a_function_route")

if __name__ == "__main__":
    # Discovered rather than listed: this file has been appended to before, and
    # a test defined after a hand-written call list is silently never run.
    _tests = [v for k, v in sorted(globals().items())
              if k.startswith("test_") and callable(v)]
    for _t in _tests:
        _t()
    print("all passed (%d checks)" % len(_tests))
