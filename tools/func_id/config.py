"""
Configuration constants for the function identification tool.

Defines section address ranges, CRT byte-level signatures, and
confidence thresholds for each identification method.

The section address ranges are empty until configure_from_xbe() reads them from
the XBE being analyzed. They are never another title's: with somebody else's
ranges the tool still answers, and the answers are wrong.
"""

from typing import List, Optional, Tuple

# ============================================================
# Section Address Ranges (empty until configure_from_xbe())
# ============================================================

# .text section: game code, CRT and middleware
TEXT_VA_START = TEXT_VA_SIZE = TEXT_VA_END = TEXT_RAW_ADDR = 0

# .rdata section: read-only data (strings, vtables, constants)
RDATA_VA_START = RDATA_VA_SIZE = RDATA_VA_END = RDATA_RAW_ADDR = 0

# .data section
DATA_VA_START = DATA_VA_SIZE = DATA_VA_END = DATA_RAW_ADDR = 0

# XBE base address (all Xbox XBEs link at 0x00010000)
XBE_BASE_ADDRESS = 0x00010000

# ============================================================
# VA-to-file-offset helpers
# ============================================================

SECTIONS = []  # (name, va_start, va_size, raw_addr)


def va_to_file_offset(va):
    """Convert a virtual address to a file offset in the XBE."""
    for name, sec_va, sec_size, sec_raw in SECTIONS:
        if sec_va <= va < sec_va + sec_size:
            return va - sec_va + sec_raw
    return None


# ============================================================
# XDK Library Section Ranges (statically linked Xbox SDK libs)
# ============================================================
# Section NAME -> category. The VAs must come from the XBE being analysed, not
# from here: these sections sit at completely different addresses in every
# title. This table used to carry Burnout 3's VAs, which meant every other
# title had its own .text misclassified wherever it happened to overlap them --
# on Half-Life 2 all eight ranges landed inside .text, mislabelling 4,498
# functions including 2,697 as "game_audio" and 884 as "game_video" in a title
# that has no video section at all.
XDK_SECTION_CATEGORIES = {
    "D3D":     "game_render",
    "D3DX":    "game_render",
    "XGRPH":   "game_render",
    "DSOUND":  "game_audio",
    "WMADEC":  "game_audio",
    "WMADECXM": "game_audio",
    "DOLBY":   "game_audio",
    "XACTENG": "game_audio",
    "XMV":     "game_video",
    "WMVDEC":  "game_video",
    "XONLINE": "game_network",
    "XNET":    "game_network",
    "XPP":     "game_input",
}

_configured_from: Optional[str] = None


def configured_from() -> Optional[str]:
    """Path of the XBE this layout was derived from, or None before that."""
    return _configured_from


def _install(sections: List[Tuple[str, int, int, int]], origin: str) -> None:
    """Install a derived layout. sections is (name, va_start, va_size, raw_addr)."""
    global SECTIONS, TEXT_VA_START, TEXT_VA_SIZE, TEXT_VA_END, TEXT_RAW_ADDR
    global RDATA_VA_START, RDATA_VA_SIZE, RDATA_VA_END, RDATA_RAW_ADDR
    global DATA_VA_START, DATA_VA_SIZE, DATA_VA_END, DATA_RAW_ADDR
    global _configured_from

    SECTIONS = sorted(sections, key=lambda s: s[1])
    _configured_from = origin

    by_name = {name: (va, size, raw) for name, va, size, raw in SECTIONS}

    text = by_name.get(".text")
    rdata = by_name.get(".rdata")
    data = by_name.get(".data")
    # Some titles ship no .rdata; .data then stands in for the read-only range.
    rdata = rdata or data
    data = data or rdata

    if text:
        va, size, raw = text
        TEXT_VA_START, TEXT_VA_SIZE, TEXT_RAW_ADDR = va, size, raw
        TEXT_VA_END = va + size
    if rdata:
        va, size, raw = rdata
        RDATA_VA_START, RDATA_VA_SIZE, RDATA_RAW_ADDR = va, size, raw
        RDATA_VA_END = va + size
    if data:
        va, size, raw = data
        DATA_VA_START, DATA_VA_SIZE, DATA_RAW_ADDR = va, size, raw
        DATA_VA_END = va + size


def configure_from_xbe(xbe_path: str) -> None:
    """Read the address layout from the XBE being analyzed. Call this first."""
    from tools.xbe_parser.xbe_parser import XBEParser

    xbe = XBEParser(xbe_path).parse()
    has_size = [s for s in xbe.sections if s.raw_size > 0]
    if not has_size:
        raise ValueError(f"XBE has no non-empty sections: {xbe_path}")

    sections = [
        (s.name, s.virtual_addr, s.virtual_size, s.raw_addr)
        for s in has_size
    ]
    _install(sections, xbe_path)

# ============================================================
# CRT Byte Signatures
# ============================================================
# Each entry: (name, pattern_bytes, mask_bytes_or_None, max_func_size)
# mask: 0xFF = must match, 0x00 = wildcard
# max_func_size: upper bound on expected function size (0 = no check)

CRT_SIGNATURES = [
    # memcpy - push ebp; mov ebp,esp; push edi; push esi; mov esi,[ebp+0C]; mov edi,[ebp+08]; mov ecx,[ebp+10]
    ("memcpy",
     bytes([0x55, 0x8B, 0xEC, 0x57, 0x56, 0x8B, 0x75, 0x0C, 0x8B, 0x7D, 0x08, 0x8B, 0x4D, 0x10]),
     None, 512),

    # memset - push ebp; mov ebp,esp; push edi; mov edi,[ebp+08]; mov eax,[ebp+0C]; mov ecx,[ebp+10]
    ("memset",
     bytes([0x55, 0x8B, 0xEC, 0x57, 0x8B, 0x7D, 0x08, 0x8B, 0x45, 0x0C, 0x8B, 0x4D, 0x10]),
     None, 256),

    # strlen - mov ecx,[esp+04]; test ecx,03
    ("strlen",
     bytes([0x8B, 0x4C, 0x24, 0x04, 0xF7, 0xC1, 0x03, 0x00, 0x00, 0x00]),
     None, 256),

    # strcmp - push esi; mov esi,[esp+08]; push edi; mov edi,[esp+10]
    ("strcmp",
     bytes([0x56, 0x8B, 0x74, 0x24, 0x08, 0x57, 0x8B, 0x7C, 0x24, 0x10]),
     None, 256),

    # strncmp - push edi; push esi; mov edi,[esp+10]; mov esi,[esp+0C]; mov ecx,[esp+14]
    ("strncmp",
     bytes([0x57, 0x56, 0x8B, 0x7C, 0x24, 0x10, 0x8B, 0x74, 0x24, 0x0C, 0x8B, 0x4C, 0x24, 0x14]),
     None, 256),

    # strcpy - push esi; mov esi,[esp+0C]; push edi; mov edi,[esp+0C]
    ("strcpy",
     bytes([0x56, 0x8B, 0x74, 0x24, 0x0C, 0x57, 0x8B, 0x7C, 0x24, 0x0C]),
     None, 256),

    # _ftol - MSVC float-to-long: fnstcw [esp-2]; ...
    ("_ftol",
     bytes([0xD9, 0x44, 0x24, 0x00]),
     bytes([0xFF, 0xFF, 0xFF, 0x00]),
     64),

    # _ftol2 - push ebp; mov ebp,esp; sub esp,20; and esp,F0
    ("_ftol2",
     bytes([0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x20, 0x83, 0xE4, 0xF0]),
     None, 128),

    # _chkstk - push ecx; cmp eax,1000
    ("_chkstk",
     bytes([0x51, 0x3D, 0x00, 0x10, 0x00, 0x00]),
     None, 64),

    # _alloca_probe - push ecx; cmp eax,1000  (same as _chkstk on Xbox)
    ("_alloca_probe",
     bytes([0x51, 0x3D, 0x00, 0x10, 0x00, 0x00]),
     None, 64),

    # _allmul - 64-bit multiply: mov eax,[esp+08]; mov ecx,[esp+10]
    ("_allmul",
     bytes([0x8B, 0x44, 0x24, 0x08, 0x8B, 0x4C, 0x24, 0x10]),
     None, 128),

    # _alldiv - 64-bit divide: push edi; push esi; push ebx
    ("_alldiv",
     bytes([0x57, 0x56, 0x53, 0x33, 0xFF, 0x8B, 0x44, 0x24, 0x14]),
     None, 256),

    # _allrem - 64-bit remainder: push edi; push esi; push ebx
    ("_allrem",
     bytes([0x57, 0x56, 0x53, 0x33, 0xFF, 0x8B, 0x4C, 0x24, 0x18]),
     None, 256),

    # _aullshr - 64-bit unsigned shift right: cmp cl,40
    ("_aullshr",
     bytes([0x80, 0xF9, 0x40, 0x73]),
     None, 48),

    # _allshr - 64-bit signed shift right: cmp cl,40
    ("_allshr",
     bytes([0x80, 0xF9, 0x40, 0x73]),
     None, 48),

    # _allshl - 64-bit shift left: cmp cl,40
    ("_allshl",
     bytes([0x80, 0xF9, 0x40, 0x73]),
     None, 48),

    # _purecall - push ... ; call ... (typically just calls an error handler)
    # push 0x19 (STATUS_NOT_IMPLEMENTED); call RtlRaiseStatus
    ("_purecall",
     bytes([0x6A, 0x19]),
     None, 16),

    # memmove - push ebp; mov ebp,esp; push edi; push esi; mov esi,[ebp+0C]; mov ecx,[ebp+10]; mov edi,[ebp+08]
    ("memmove",
     bytes([0x55, 0x8B, 0xEC, 0x57, 0x56, 0x8B, 0x75, 0x0C, 0x8B, 0x4D, 0x10, 0x8B, 0x7D, 0x08]),
     None, 512),

    # memcmp - push ebp; mov ebp,esp; push esi; push edi; mov esi,[ebp+08]; mov edi,[ebp+0C]; mov ecx,[ebp+10]
    ("memcmp",
     bytes([0x55, 0x8B, 0xEC, 0x56, 0x57, 0x8B, 0x75, 0x08, 0x8B, 0x7D, 0x0C, 0x8B, 0x4D, 0x10]),
     None, 256),

    # strcat - mov ecx,[esp+04]; push edi; test ecx,03
    ("strcat",
     bytes([0x8B, 0x4C, 0x24, 0x04, 0x57, 0xF7, 0xC1, 0x03, 0x00, 0x00, 0x00]),
     None, 256),

    # _CIcos - fcos; ret
    ("_CIcos",
     bytes([0xD9, 0xFF, 0xC3]),
     None, 8),

    # _CIsin - fsin; ret
    ("_CIsin",
     bytes([0xD9, 0xFE, 0xC3]),
     None, 8),

    # _CIsqrt - fsqrt; ret
    ("_CIsqrt",
     bytes([0xD9, 0xFA, 0xC3]),
     None, 8),

    # _fmod - MSVC fmod: push ebp; mov ebp,esp; sub esp,0C
    ("fmod",
     bytes([0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C]),
     None, 256),

    # sprintf / _sprintf - push ebp; mov ebp,esp; lea eax,[ebp+10]
    ("sprintf",
     bytes([0x55, 0x8B, 0xEC, 0x8D, 0x45, 0x10]),
     None, 128),
]

# ============================================================
# Confidence Thresholds
# ============================================================

CONFIDENCE_RW_STRING_REF = 0.95    # Function directly references an RW ID string
CONFIDENCE_RW_ZONE = 0.85          # Function references data in an RW .rdata zone
CONFIDENCE_CRT_SIGNATURE = 0.90    # CRT byte-pattern match
CONFIDENCE_CLUSTER_CALL = 0.75     # Label propagation via call graph
CONFIDENCE_CLUSTER_PROXIMITY = 0.65  # Label propagation via address proximity

# Maximum address gap for proximity clustering
PROXIMITY_GAP = 0x1000

# Maximum clustering iterations
MAX_CLUSTER_ITERATIONS = 10

# ============================================================
# RenderWare Module Categories
# ============================================================

RW_CATEGORIES = {
    "src/plcore/":       "rw_plcore",
    "src/pipe/p2/xbox/": "rw_pipe_xbox",
    "src/pipe/p2/":      "rw_pipe",
    "driver/xbox/":      "rw_driver_xbox",
    "driver/common/":    "rw_driver_common",
    "os/xbox/":          "rw_os_xbox",
    "world/pipe/p2/xbox/": "rw_world_pipe_xbox",
    "world/pipe/p2/":    "rw_world_pipe",
    "world/":            "rw_world",
    "src/":              "rw_core",
}

# ============================================================
# Game Sub-classification Keywords
# ============================================================

GAME_SUBCATEGORIES = {
    "vehicle":  ["vehicle", "car ", "wheel", "engine", "gear", "throttle", "brake",
                 "steer", "turbo", "boost", "rpm", "speed", "crash", "takedown",
                 "jolt", "wreck", "drift"],
    "audio":    ["sound", "audio", "music", "sfx", "voice", "wma", "dsp",
                 "volume", "pitch", "reverb", "impulse", "speaker", "channel"],
    "camera":   ["camera", "cam_", "look back", "bumper", "follow"],
    "physics":  ["collid", "collisi", "physics", "rigid", "force", "velocity",
                 "mass", "angular", "gravity", "friction", "momentum"],
    "ui":       ["menu", "hud", "font", "screen", "button", "press", "select",
                 "gamertag", "profile"],
    "network":  ["online", "xbox live", "session", "host", "join", "rank",
                 "sign in", "sign out", "matchmak"],
    "io":       ["save", "load", "partition", "device\\", "\\tdata", "content",
                 "savemeta", "saveimage"],
    "render":   ["render", "draw", "shader", "vertex", "texture", "material",
                 "d3d", "pixel"],
    "debug":    ["assert", "error", "warning", "debug"],
}

# ============================================================
# Default Paths
# ============================================================

DEFAULT_FUNCTIONS_JSON = "tools/disasm/output/functions.json"
DEFAULT_STRINGS_JSON = "tools/disasm/output/strings.json"
DEFAULT_XREFS_JSON = "tools/disasm/output/xrefs.json"
DEFAULT_OUTPUT_DIR = "tools/func_id/output"
