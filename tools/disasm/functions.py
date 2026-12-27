"""
Function boundary detection for the disassembler.

Implements multi-pass function detection with confidence scoring:
1. Known addresses (entry point)
2. Standard prologues (push ebp; mov ebp, esp)
3. CC padding boundaries (CC run after ret)
4. Call targets (destinations of call instructions)
5. Cross-validation and overlap resolution
"""

import bisect
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Set, Tuple

from . import config
from .engine import DisasmEngine, Instruction
from .loader import DATA_SECTION_NAMES, MAX_INSN_LEN, BinaryImage, SectionInfo
from .xrefs import XRefTracker
from .labels import LabelManager, Label, LabelType


@dataclass
class Function:
    """A detected function with boundaries and metadata."""
    start: int
    end: int           # Address after last instruction
    name: str
    section: str = ""
    confidence: float = 0.0
    detection_method: str = ""

    # Call graph data
    calls_to: List[int] = field(default_factory=list)     # Functions this calls
    called_by: List[int] = field(default_factory=list)     # Functions that call this

    # Instruction stats
    num_instructions: int = 0
    has_prologue: bool = False

    @property
    def size(self) -> int:
        return self.end - self.start

    def to_dict(self) -> dict:
        return {
            "start": f"0x{self.start:08X}",
            "end": f"0x{self.end:08X}",
            "size": self.size,
            "name": self.name,
            "section": self.section,
            "confidence": self.confidence,
            "detection_method": self.detection_method,
            "num_instructions": self.num_instructions,
            "has_prologue": self.has_prologue,
            "calls_to": [f"0x{a:08X}" for a in self.calls_to],
            "called_by": [f"0x{a:08X}" for a in self.called_by],
        }


class _Proven:
    """Known functions, alias entries and the entries one probe proves, for
    `in` only: a copy of every known start per probe cost more than the
    probe."""

    def __init__(self, *known):
        self._known = known
        self._added = set()

    def add(self, addr):
        self._added.add(addr)

    def __contains__(self, addr):
        return addr in self._added or any(addr in k for k in self._known)


class FunctionDetector:
    """
    Multi-pass function boundary detector.

    Identifies function start addresses through multiple heuristics,
    then determines function boundaries by following instruction flow
    until the next function or a terminal instruction.
    """

    def __init__(self, engine: DisasmEngine, image: BinaryImage,
                 xrefs: XRefTracker, labels: LabelManager,
                 skip_library_immediates: bool = False):
        self.engine = engine
        # Off by default. See _pass_imm_ref_targets.
        self.skip_library_immediates = skip_library_immediates
        self.image = image
        self.xrefs = xrefs
        self.labels = labels

        # Candidate function starts: address -> (confidence, method)
        self._candidates: Dict[int, Tuple[float, str]] = {}
        # Never function starts ("not_function" seed entries).
        self.not_functions: Set[int] = set()

        # Final function list
        self.functions: Dict[int, Function] = {}

        # Tail-jump targets landing inside another function: addr -> that
        # function's end. Kept out of self._candidates so they cannot truncate
        # the function they land in.
        self._alias_entries: Dict[int, int] = {}
        self._callback_code: Set[int] = set()

        # Weak starts refused because they sit inside an instruction of the
        # function in front of them; see _build_functions. Kept so a later
        # pass cannot re-add them from the same evidence.
        self.mid_instruction_starts: Dict[int, int] = {}
        # Set by _find_function_end: the instruction of the body that runs
        # across the next start, when the walk reached it as code.
        self._code_straddle: Optional[int] = None
        self._code_refs: Optional[Dict[int, List[int]]] = None

    def detect_all(self, sections: Optional[List[SectionInfo]] = None) -> int:
        """
        Run all detection passes and build the function database.

        Args:
            sections: Sections to analyze. If None, uses all executable sections.

        Returns:
            Number of functions detected.
        """
        if sections is None:
            sections = self.image.get_code_sections()

        # Pass 1: Known addresses
        self._pass_known_addresses()

        # Pass 2: Prologue patterns
        for sec in sections:
            self._pass_prologues(sec)

        # Pass 3: CC padding boundaries
        for sec in sections:
            self._pass_cc_boundaries(sec)

        # Pass 4: Call targets
        self._pass_call_targets(sections)

        # Pass 4b: Function addresses installed into indirect-call slots
        self._pass_indirect_call_slots()

        # Pass 5: Build functions from candidates
        self._build_functions(sections)

        # Pass 6: Tail-jump targets. A function reached only by "jmp" and never
        # by "call" is invisible to every pass above, so it is emitted as a stub
        # that returns without unwinding the frame its jumping caller built --
        # silently corrupting the simulated stack for everything upstream. Halo
        # had 127 of these; one of them (the CRT two-arg error handler) leaked
        # 0x24 bytes per call and turned a 6-iteration init loop into 21,938
        # allocations that exhausted the heap.
        #
        # Needs the bodies from pass 5 to tell a tail jump from an ordinary
        # intra-function branch, so it runs after and rebuilds. Iterate: a newly
        # found function can itself tail-jump somewhere new.
        self._close_tail_jump_targets(sections)

        # Establish table callback ownership before weak immediates can split
        # a long body at a constant that happens to name an instruction suffix.
        self._pass_data_ptr_targets(sections)

        # Function addresses taken as an immediate. Runs once, after the
        # bodies exist: the test is whether the target lands in a gap, which
        # needs the gaps to be known. One rebuild picks up what it finds.
        if self._pass_imm_ref_targets(sections):
            self.functions.clear()
            self._build_functions(sections)

        # A function that begins immediately after an embedded switch table.
        if self._pass_jump_table_followers(sections):
            self.functions.clear()
            self._build_functions(sections)

        # A function that begins immediately after a ret, with no padding.
        if self._pass_gap_prologues(sections):
            self.functions.clear()
            self._build_functions(sections)

        # Then the same for addresses that only ever exist as table entries.
        # After the immediate pass, so its results narrow the gaps first. These
        # become aliases rather than function starts, so no rebuild: aliases are
        # materialised by _build_alias_entries once boundaries are final.
        self._pass_data_ptr_targets(sections)

        # Seeds that landed inside a function rather than on its start.
        self._pass_seed_aliases()

        # Late discoveries can introduce new tail chains, including jumps
        # from table/seed aliases that were absent from the earlier bodies.
        self._close_tail_jump_targets(sections)

        # Branches out of alias bodies into unclaimed bytes. Runs last, once
        # every alias is known, because those bodies exist only from here on.
        self._pass_alias_branch_orphans()

        # Branches that leave an alias, or jump into the middle of another
        # function, need an entry at the place they land. After the orphan
        # pass, which handles targets in gaps; this one handles targets
        # inside bodies.
        self._pass_branch_alias_closure()

        self._build_alias_entries()

        # Populate call graph
        self._build_call_graph()

        return len(self.functions)

    def _close_tail_jump_targets(self, sections: List[SectionInfo]) -> None:
        """Follow tail jumps from every entry until no new entry is found."""
        while True:
            self._build_alias_entries()
            before = len(self._candidates)
            if not self._pass_tail_jump_targets(sections):
                return
            # A realigned tail can hold direct calls the first pass never saw.
            self._pass_call_targets(sections)
            print(f"  tail-jump pass: "
                  f"+{len(self._candidates) - before} standalone, "
                  f"{len(self._alias_entries)} aliases")
            self.functions.clear()
            self._build_functions(sections)

    # MSVC's alignment fillers: int3, nop, `mov edi, edi`, and `lea r, [r]`
    # in its 3-, 4-, 6- and 7-byte encodings.
    _PADDING = (bytes.fromhex("8da42400000000"), bytes.fromhex("8d9b00000000"),
                bytes.fromhex("8d642400"), bytes.fromhex("8d4900"),
                bytes.fromhex("8bff"), b"\xcc", b"\x90")

    def _skip_padding(self, addr: int, limit: int = 16) -> int:
        """First address at or after `addr` that is not alignment padding.

        Reads bytes rather than decoded instructions: after a table the
        sweep's decode is often out of phase, and an instruction that starts
        inside the table can swallow the padding."""
        data = self.image.read_bytes_at_va(addr, limit + 7) or b""
        off = 0
        while off < limit:
            for pad in self._PADDING:
                # `mov edi, edi` is also the first instruction of a hot-patch
                # function. As table padding it fills exactly two bytes up to
                # a dword boundary, so it only sits 2 bytes past one. A
                # function start is aligned, so the two never coincide.
                if pad == b"\x8b\xff" and (addr + off) % 4 != 2:
                    continue
                if data.startswith(pad, off):
                    off += len(pad)
                    break
            else:
                break
        return addr + off

    # Frame setups that end an index-table walk early: `push ebp; mov ebp,
    # esp`, with or without the hot-patch pad in front.
    _FRAME_STARTS = (bytes.fromhex("558bec"), bytes.fromhex("8bff558bec"))

    def _index_table_end(self, addr: int, arms: int) -> Optional[int]:
        """End of the byte index table at `addr` feeding `arms` dword entries,
        or None when it cannot be sized safely.

        The bound check in front of the load gives the length exactly; see
        engine.index_table_length. Without it, the entries are known only to
        be below `arms`, and the first byte that is not marks the end. That is
        safe only when no opcode that starts a function is below `arms`. For a
        switch of 16 arms or fewer it is: such bytes are `add` and `or`. For a
        larger one a walk can run into the next function. A 96-arm switch
        walks over `push ebp` (0x55) and starts the function one byte late,
        without its frame. So a large walk also stops at a frame setup or a
        known start, and otherwise is trusted only when padding or another
        dword table follows it.
        """
        data = self.image.read_bytes_at_va(addr, 1024) or b""
        length = self.engine.index_table_length(addr)
        if length is not None:
            if length == 0 or length > len(data):
                return None
            if any(b >= arms for b in data[:length]):
                return None                 # not the table the bound guards
            return addr + length
        off = 0
        stopped = False
        while off < len(data) and data[off] < arms:
            if arms > 0x0F and off and (
                    any(data.startswith(f, off) for f in self._FRAME_STARTS)
                    or addr + off in self._candidates):
                stopped = True
                break
            off += 1
        if off == 0:
            return None
        end = addr + off
        if arms <= 0x0F or stopped:
            return end
        if self._skip_padding(end) != end:
            return end
        if end % 4 == 0 and (end in self.engine.jump_tables
                             or self.engine.is_jump_table_ref(end)):
            return end
        return None

    def _past_switch_data(self, addr: int, arms: int) -> Optional[int]:
        """Skip the padding and switch tables that follow a measured table.

        The tables of several switches in one function sit together after
        its last ret. Each dword table may have a byte index table after it,
        and padding goes between them. Some dword tables have fewer than 3
        entries, so resync_jump_tables did not measure them, but a
        `jmp [reg*4 + disp]` still names them. Returns the first address past
        all of that, or None when the bytes cannot be sized.
        """
        for _ in range(16):
            addr = self._skip_padding(addr)
            if addr in self.engine.jump_tables:
                end = self.engine.jump_tables[addr]
                arms = (end - addr) // 4
                addr = end
                continue
            if self.engine.is_jump_table_ref(addr):
                section = self.image.get_section_at_va(addr)
                if section is None:
                    return None
                lo = section.virtual_addr
                hi = lo + section.virtual_size
                arms = 0
                while arms < 512:
                    value = self.image.read_u32_at_va(addr + arms * 4)
                    if value is None or not (lo <= value < hi):
                        break
                    arms += 1
                if arms == 0:
                    return None
                addr += arms * 4
                continue
            data = self.image.read_bytes_at_va(addr, 2) or b""
            # An index table: one a load names, or two bytes below `arms`
            # when nothing does. Those are a table even when no instruction
            # names them: a switch whose lowest case is not 0 folds
            # the bias into the displacement, so the reference points a few
            # bytes before the table instead of at it.
            #
            # Only for a small switch, though: a byte below `arms` has to be
            # implausible as the start of a function, and 0x0F and 0x33
            # (`movzx`, `xor eax, eax`) are not.
            if addr in self.engine.byte_tables or (
                    arms <= 0x0F and len(data) >= 2
                    and data[0] < arms and data[1] < arms):
                end = self._index_table_end(addr, arms)
                if end is None:
                    return None
                addr = end
                continue
            return addr
        return None

    def _tail_calls_known_function(self, addr: int) -> bool:
        """Does the straight-line body at `addr` end in a direct jmp to the
        exact start of a function already built?"""
        target = self.engine.probe_tail_call(addr)
        return (target is not None and target != addr
                and target in self.functions)

    def _pass_jump_table_followers(self, sections: List[SectionInfo]) -> bool:
        """A function that starts right after an embedded switch table.

        MSVC parks a function's jump table after its last ret, aligned with
        int3 or `mov edi, edi`, and the linker packs the next function straight
        after the table. Nothing marks that start. _pass_cc_boundaries wants
        a ret or jmp in front of an int3 run, and finds a table instead;
        _pass_gap_prologues looks only after a ret. A function whose address
        is only ever stored into a callback slot is reached by no call or jmp
        either. A frameless callback packed after a four-entry table is that
        shape, and it needed a hand seed before this pass.

        The address is the first byte past the table and anything packed
        after it: padding, further dword tables, and byte index tables. It
        becomes a start when it is in a gap, is not a switch arm, and decodes
        to a terminator, the same test a realigned call target gets. The gap
        is the important test. A table in the middle of a function is followed
        by more of that function, and that function's body already covers the
        address. The data is the main risk: index tables decode as `add` and
        reach a `retf` soon enough. They are stepped over or refused, never
        probed.

        On one title this finds 37 starts. 35 were reachable before only as
        aliases inside a false function that _pass_gap_prologues had started
        on the `mov edi, edi` in front of a table.

        Returns whether anything was added, so the caller can rebuild.
        """
        if not self.engine.jump_tables:
            return False
        bounds = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bounds]
        code_ranges = [(sec.virtual_addr, sec.virtual_addr + sec.virtual_size)
                       for sec in sections]

        def in_a_gap(addr: int) -> bool:
            i = bisect.bisect_right(starts, addr) - 1
            return not (i >= 0 and addr < bounds[i][1])

        arms = self._switch_arms()

        found = 0
        for tbl, end in sorted(self.engine.jump_tables.items()):
            addr = self._past_switch_data(end, (end - tbl) // 4)
            if addr is None or addr in arms:
                continue
            # Opcodes 0x00-0x0E are `add`, `or` and segment pushes. No function
            # starts with one, but every index table does, because its bytes
            # are small arm numbers. This catches the ones the walk above could
            # not size.
            first = self.image.read_bytes_at_va(addr, 1)
            if not first or first[0] < 0x0F:
                continue
            if addr in self._candidates or addr in self.functions:
                continue
            if not any(lo <= addr < hi for lo, hi in code_ranges):
                continue
            if not in_a_gap(addr):
                continue
            # The sweep may have decoded the tables as code and run across
            # this address. A decode that starts inside the tables says
            # nothing. One that starts before them does, as it does for an
            # immediate.
            covering = self.engine.instruction_covering(addr)
            if (covering is not None and covering.address < tbl
                    and not self.engine.probes_as_prologue(addr)):
                continue
            if not self.engine.probes_as_function_body(addr):
                continue
            if addr not in self.engine.instructions \
                    and not self.engine.decode_at(addr):
                continue
            self._add_candidate(addr, config.CONFIDENCE_CC_BOUNDARY,
                                "jump_table_follower")
            found += 1

        if found:
            print(f"  {found} function(s) found right after a switch table")
        return found > 0

    def _switch_arms(self) -> Set[int]:
        """Every code address a known jump table points at.

        A switch arm is code of the function that dispatches to it, and
        MSVC's memcpy keeps arms straight after a table. A start there clamps
        the function it belongs to, so neither the follower pass nor the gap
        sweep starts one on an arm.
        """
        arms = set()
        for tbl in self.engine.jump_tables:
            arms.update(self.engine.jump_table_entries(tbl))
        return arms

    def _pass_gap_prologues(self, sections: List[SectionInfo]) -> bool:
        """A function that starts right after a ret, with no padding between.

        _pass_cc_boundaries only recognises a boundary when the compiler left
        int3 padding to the next alignment. It usually does -- but not when the
        next function happens to start on the boundary already, and then a
        clean prologue sits immediately after the previous function's ret with
        nothing to mark it.

        Nothing else covers that case either. Such a function is not a call
        target if it is only ever reached through a vtable, and the prologue
        pass looks for "push ebp; mov ebp, esp", which an FPO function like
        "sub esp, 0x18" does not have.

        Restricted to addresses in an unclaimed gap, which makes it safe by
        construction rather than by judgement: MSVC parks out-of-line tails
        after a ret too, and those look identical from here. The difference is
        that a tail belongs to the function above it, so _find_function_end has
        already walked over it and it is not in a gap. Half-Life 2 has 20 of
        these; 12 are in gaps and 8 are tails, and the gap test separates them.

        The one that mattered was 0x00476EB0, a material-system method reached
        only through a shader's vtable. Unresolved, the call was skipped rather
        than made, so eax kept a stale value that the caller then used as a
        string pointer.
        """
        # Past nop padding first, then straight after a ret, with the bodies
        # rebuilt in between. _pass_cc_boundaries knows only int3, and Panzer
        # Dragoon Orta pads with nop, so its vtable-only COM forwarders sat in
        # gaps unfound. Found in one sweep with the ret case, a forwarder's own
        # `mov eax, 0x80070057; ret 0xc` error return still looked like a gap
        # and was split off as a constant stub, orphaning the branch past it:
        # that became an unresolved stub, and the forwarder's caller lost 12
        # bytes of stack.
        added = self._gap_prologue_sweep(past_padding_only=True)
        if added:
            self.functions.clear()
            self._build_functions(sections)
        if self._gap_prologue_sweep(past_padding_only=False):
            added = True
        if added:
            print("  functions recovered that follow a ret with no padding")
        return added

    def _gap_prologue_sweep(self, past_padding_only: bool) -> bool:
        bodies = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bodies]
        covered = self._merged_ranges(bodies + self._gap_alias_bodies(bodies))
        covered_starts = [r[0] for r in covered]

        def in_a_gap(addr: int) -> bool:
            i = bisect.bisect_right(covered_starts, addr) - 1
            return not (i >= 0 and addr < covered[i][1])

        # SSX 3's memcpy ends a copy arm with a ret, pads, and starts the
        # next arm (0x00213BF0) on a 16-byte boundary, where it probes as a
        # closed body. Split off there, its own arm became a function and
        # the next one (0x00213C04) belonged to nothing: the switch jumped to
        # an unresolved address mid-copy and the run crashed.
        arms = self._switch_arms()
        added = False
        for insn in list(self.engine.instructions.values()):
            if not insn.is_ret:
                continue
            nxt = insn.end_address
            # A start past padding is aligned.
            past_padding = False
            if past_padding_only:
                padded = self._skip_padding(nxt)
                if padded == nxt or padded % 16:
                    continue
                nxt, past_padding = padded, True
            if (nxt in self._candidates or nxt in self.functions
                    or nxt in self._alias_entries or nxt in arms):
                continue
            section = self.image.get_section_at_va(nxt)
            if section is None or not section.executable:
                continue
            if not in_a_gap(nxt):
                continue                    # an out-of-line tail, not a start
            first = self.engine.get_instruction(nxt)
            if first and (first.end_address in self.engine.jump_tables
                          or self._owner_dispatches_through(
                              first.end_address, insn.address, nxt, bodies)):
                continue                    # alignment before a table, not a prologue
            # A prologue, or a whole small function.
            #
            # MSVC packs runs of constant-returning accessors -- "mov eax,
            # <address>; ret", six bytes each -- back to back with no padding,
            # and they are reached only through vtables. There is no prologue
            # to recognise because there is no frame; the entire function is
            # two instructions. Half-Life 2 has 3,147 of that exact shape, of
            # which 19 land in a gap and are found by nothing else.
            #
            # The gap restriction is what makes this safe. The same two
            # instructions appear 795 times *inside* larger functions as a
            # return path, and splitting one of those would cut a function in
            # half -- but those are covered, so they are not in a gap.
            if not (self.engine.probes_as_prologue(nxt)
                    or self.engine.probes_as_constant_stub(nxt)
                    or (past_padding and self._closed_body_in_gap(nxt, starts))):
                continue
            self._add_candidate(nxt, config.CONFIDENCE_CC_BOUNDARY,
                                "gap_prologue")
            added = True
        return added

    def _owner_dispatches_through(self, tbl: int, ret: int, nxt: int,
                                  bodies) -> bool:
        """Is `tbl` an unmeasured switch table of the body that ends at
        the ret at `ret`, parked right after that ret?

        A table of one or two arms (MSVC's two-level switch on a flag byte)
        is too short for resync_jump_tables to measure, but the `mov edi,
        edi` filler in front of one probes as a hot-patch prologue: BLiNX 2
        had eight such runs of switch tables lifted as functions, three of
        them full of opcodes only data decodes to.

        Any `jmp [reg*4 + disp]` the sweep decoded names a candidate table,
        noise from data and out-of-phase decodes included, and the gap
        starts this would veto are found by nothing else. So the table must
        be the owner's own: one of its dispatches lies in the body holding
        the ret, and its first slot points back into that body."""
        sites = self.engine.jump_table_sites(tbl)
        if not sites:
            return False
        i = bisect.bisect_right(bodies, (ret, float("inf"))) - 1
        if i < 0 or not (bodies[i][0] <= ret < bodies[i][1]):
            return False
        lo = bodies[i][0]
        if not any(lo <= a < nxt for a, _ in sites):
            return False
        slot = self.image.read_u32_at_va(tbl)
        return slot is not None and lo <= slot < nxt

    def _gap_alias_bodies(self, bodies) -> List[Tuple[int, int]]:
        """The code each alias in a gap owns, measured as its own body.

        A method reached only through a table is an alias here, not a
        function, so its bytes look like a gap. Swept as a start, a title's
        vtable method that opens with `sub esp` after a ret and padding was
        then cut at a weak immediate-reference start on one of its own
        switch arms: three of its four arms fell outside the body, the
        dispatch became an indirect tail jump that missed at run time, and
        the method returned with its frame still on the stack. Out-of-line
        tails that only an alias reaches by a jcc were split off the same
        way, so each jcc became a call.

        An alias's measured body counts as covered. It is measured to its
        own ret, not to the next start, so a real function past the alias's
        padding is still found. A gap alias that tail jumps forward within
        its gap covers the target too: the sweep leaves that target to be
        lifted inline through the alias, as before the sweep existed, and
        any call, table word or immediate naming it still makes it a start.
        """
        body_starts = [b[0] for b in bodies]
        out = []
        for addr, end in self._alias_entries.items():
            if addr in self.functions:
                continue
            i = bisect.bisect_right(body_starts, addr) - 1
            if i >= 0 and addr < bodies[i][1]:
                continue                    # inside a body: already covered
            j = bisect.bisect_right(body_starts, addr)
            if j < len(body_starts):
                end = min(end, body_starts[j])
            out.append((addr, self._find_function_end(addr, end, end)))
        return out

    @staticmethod
    def _merged_ranges(ranges) -> List[Tuple[int, int]]:
        merged: List[Tuple[int, int]] = []
        for lo, hi in sorted(ranges):
            if merged and lo < merged[-1][1]:
                merged[-1] = (merged[-1][0], max(merged[-1][1], hi))
            else:
                merged.append((lo, hi))
        return merged

    def _closed_body_in_gap(self, addr: int, starts) -> bool:
        """ret, padding, then a closed CFG: the evidence _pass_cc_boundaries
        takes after int3. A forwarder ending `jmp [ecx+0x18]` has no prologue."""
        i = bisect.bisect_right(starts, addr)
        section = self.image.get_section_at_va(addr)
        upper = starts[i] if i < len(starts) else (section.virtual_addr + section.virtual_size)
        return self.engine.probes_as_callback_body(
            addr, upper, tail_targets=self._candidates, allow_indirect_tails=True)

    def _pass_seed_aliases(self) -> None:
        """
        Turn seeded addresses that fell inside a function into alias entries.

        A seed is usually a function start the detector could not reach, but an
        indirect-branch target need not be one: Wreckless's D3DX calls
        0x0010E9C3 and 0x0010EA2D, each in the middle of a function, as
        alternate entry points that share the tail.

        Splitting the enclosing function is not an option -- that truncates the
        code the call wanted to reach. Neither is dropping it, which leaves the
        ICALL unresolved and its stub returning without the epilogue, walking
        esp off by the callee's argument bytes. An alias body, exactly as the
        tail-jump pass builds for the same shape, is callable and keeps the
        original intact.

        Runs after the bodies exist, since "inside a function" is not knowable
        before that.
        """
        seeded = sorted(addr for addr, (_conf, method) in self._candidates.items()
                        if method == "seed_vtable_thunk")
        if not seeded:
            return
        bodies = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bodies]
        for addr in seeded:
            if addr in self.functions:
                continue
            i = bisect.bisect_right(starts, addr) - 1
            if i < 0:
                continue
            body_start, body_end = bodies[i]
            if not (body_start < addr < body_end):
                continue
            if addr not in self._alias_entries:
                self._set_alias(addr, body_end)

    # Evidence strong enough to keep a start even inside an instruction of
    # the function before it: the bytes there decode as an entry, or a human
    # or the runtime named the address.
    _STRONG_STARTS = ("entry_point", "seed_vtable_thunk", "prologue",
                      "prologue_alt", "gap_prologue")

    def _set_alias(self, addr: int, end: int) -> bool:
        """Record an alias entry unless a "not_function" seed names `addr`.

        Every alias pass goes through here. The passes take targets from
        branches the sweep decoded, and in a data blob those are noise: an
        alias added mid-analysis at a seeded data address would have its
        body walked by the orphan and closure passes, bringing back what
        the seed exists to keep out."""
        if addr in self.not_functions:
            return False
        self._alias_entries[addr] = end
        return True

    def _add_candidate(self, addr: int, confidence: float, method: str) -> None:
        """Add a function start candidate, keeping highest confidence."""
        if addr in self.not_functions:
            return
        if (addr in self.mid_instruction_starts
                and method not in self._STRONG_STARTS):
            return
        existing = self._candidates.get(addr)
        if existing is None or confidence > existing[0]:
            self._candidates[addr] = (confidence, method)

    def _pass_known_addresses(self) -> None:
        """Pass 1: Add known function addresses."""
        # Entry point
        self._add_candidate(
            self.image.entry_point,
            config.CONFIDENCE_KNOWN,
            "entry_point"
        )

    def _pass_prologues(self, section: SectionInfo) -> None:
        """
        Pass 2: Scan for standard function prologues.

        Looks for: push ebp (0x55); mov ebp, esp (0x8BEC or 0x89E5)
        """
        data = self.image.get_section_data(section)
        if not data:
            return

        va_start = section.virtual_addr
        i = 0
        while i < len(data) - 2:
            # Check for push ebp; mov ebp, esp
            if data[i] == 0x55:
                if (i + 2 < len(data) and
                        data[i + 1] == 0x8B and data[i + 2] == 0xEC):
                    addr = va_start + i
                    # Verify this address has a decoded instruction
                    if addr in self.engine.instructions:
                        self._add_candidate(
                            addr,
                            config.CONFIDENCE_PROLOGUE,
                            "prologue"
                        )
                    i += 3
                    continue
                elif (i + 2 < len(data) and
                      data[i + 1] == 0x89 and data[i + 2] == 0xE5):
                    addr = va_start + i
                    if addr in self.engine.instructions:
                        self._add_candidate(
                            addr,
                            config.CONFIDENCE_PROLOGUE,
                            "prologue_alt"
                        )
                    i += 3
                    continue
            i += 1

    def _pass_cc_boundaries(self, section: SectionInfo) -> None:
        """
        Pass 3: Find function boundaries at CC padding.

        Pattern: ret instruction, followed by one or more 0xCC bytes,
        followed by the start of the next function.
        """
        data = self.image.get_section_data(section)
        if not data:
            return

        va_start = section.virtual_addr
        i = 0

        while i < len(data):
            # Look for CC padding runs
            if data[i] == config.CC_PADDING:
                cc_start = i
                while i < len(data) and data[i] == config.CC_PADDING:
                    i += 1

                cc_run_length = i - cc_start

                if cc_run_length >= config.MIN_CC_RUN and i < len(data):
                    # Check what the CC run interrupts.
                    #
                    # A `ret` is the obvious terminator, but a tail call ends a
                    # function just as completely: MSVC turns "return f(x)" into
                    # a bare `jmp f` and pads to the next boundary exactly as it
                    # would after a `ret`. Only accepting `ret` left the
                    # function before such a jmp running on through the padding
                    # and swallowing the next function whole -- and a vtable
                    # slot pointing into the middle of that merged range then
                    # has no function to resolve to, so the indirect call is
                    # skipped at runtime rather than made.
                    #
                    # The back-scan has to reach 5 bytes for `jmp rel32`; at 3
                    # it could not have seen one even if it had looked. Only
                    # instructions the sweep actually decoded at that address
                    # are considered, so this cannot invent a misaligned one.
                    before_addr = va_start + cc_start
                    found_ret = False
                    for check_offset in range(1, 8):
                        check_addr = before_addr - check_offset
                        insn = self.engine.get_instruction(check_addr)
                        if (insn and insn.end_address == before_addr
                                and (insn.is_ret or insn.is_jump)):
                            found_ret = True
                            break

                    if found_ret:
                        next_addr = va_start + i
                        if (next_addr in self.engine.instructions
                                and (self.engine.probes_as_prologue(next_addr)
                                     or self.engine.probes_as_callback_body(
                                         next_addr, va_start + len(data),
                                         tail_targets=self._candidates,
                                         allow_indirect_tails=True))):
                            self._add_candidate(
                                next_addr,
                                config.CONFIDENCE_CC_BOUNDARY,
                                "cc_boundary"
                            )
            else:
                i += 1

    def _pass_call_targets(self, sections: List[SectionInfo]) -> None:
        """
        Pass 4: Add destinations of direct call instructions as function starts.
        """
        # Build set of valid code ranges
        code_ranges = set()
        for sec in sections:
            for addr in range(sec.virtual_addr,
                              sec.virtual_addr + sec.virtual_size):
                code_ranges.add(addr)

        call_targets = self.engine.get_call_targets()
        realigned = unaligned = 0
        swept = {sec.name for sec in sections}
        unswept: Dict[str, List[int]] = {}
        for target in call_targets:
            section = self.image.get_section_at_va(target)
            if not (section and section.executable):
                continue
            # A call into a code section the sweep skipped (an XDK library
            # under --text-only without --extra-sections) still becomes a
            # function below, but only down to decode_at's first terminator,
            # and the calls inside it are never collected: every callee is a
            # stub that returns without running. Spartan's XGAssembleShader
            # was one, and its caller crashed on the out-buffer it never
            # wrote. Nothing else reports the gap, so count it.
            # Mirrors loader.get_code_sections(); keep the two in step.
            if (section.name not in swept and section.raw_size > 0
                    and section.name not in DATA_SECTION_NAMES):
                unswept.setdefault(section.name, []).append(target)
            # A direct call to an executable address is the strongest evidence
            # of a function start there is -- stronger than a prologue match,
            # which is a guess about bytes. It used to be discarded whenever the
            # linear sweep had stepped over that exact address, which happens
            # wherever the sweep passes through data and comes out of phase.
            # Decode there instead of dropping the candidate; see
            # Engine.decode_at. On Halo 2276 this is 46 functions that were
            # becoming `g_esp += 4` no-op stubs.
            if target not in self.engine.instructions:
                # Manufacturing an instruction here is creating evidence, not
                # reading it, so require corroboration: the bytes there have to
                # decode as a function body, reaching a ret or a tail jump
                # without hitting something undecodable. A call operand read
                # out of data usually does not.
                #
                # Alignment used to be the corroboration. It is a weaker test
                # in both directions, and it silently dropped Wreckless's
                # _mtinitlocks at 0x000F211A -- a CRT function packed right
                # after a jump table at no alignment at all. Stubbed out, it
                # left the lock table all zeroes, and _lock(_LOCKTAB_LOCK)
                # recursed into _mtinitlocknum until the stack overflowed.
                # Targets that already decoded are untouched -- pre-existing
                # behaviour.
                if not self.engine.probes_as_function_body(target):
                    unaligned += 1
                    continue
                if self.engine.decode_at(target):
                    realigned += 1
                else:
                    continue  # genuinely undecodable: not code
            self._add_candidate(
                target,
                config.CONFIDENCE_CALL_TARGET,
                "call_target"
            )
        if realigned or unaligned:
            print(f"  Realigned {realigned} call targets the sweep stepped over"
                  f" ({unaligned} rejected: bytes do not decode as a function)")
        for name, targets in sorted(unswept.items()):
            print(f"  Warning: {len(targets)} call target(s) into unswept code"
                  f" section {name} (e.g. 0x{min(targets):08X}); their callees"
                  f" will be stubs. Add it with --extra-sections {name}.")

    def _pass_indirect_call_slots(self) -> None:
        """
        Pass 4b: An immediate written into a memory slot that is elsewhere the
        operand of an indirect call is a function address.

        A function whose address is only ever taken -- never the operand of a
        direct call, never the target of a jump -- is invisible to every other
        pass. It gets no dispatch entry, and every indirect call to it lands on
        a target the recompiler cannot resolve.

        Only immediates stored into a slot something actually calls through
        count. That is the whole of the evidence: the value is provably used as
        a call target. Promoting every in-image immediate would drag in string
        and table addresses, and a spurious start inside a real function
        truncates it, which is worse than missing one.

        Wreckless: `mov dword ptr [0x1D1938], 0xF643B` installs the
        InitializeCriticalSectionAndSpinCount fallback thunk, which
        `call dword ptr [0x1D1938]` six instructions later invokes. Unresolved,
        the call returned 0, _mtinitlocks read that as failure and bailed after
        lock 0, and _lock(_LOCKTAB_LOCK) then recursed through _mtinitlocknum
        until the stack overflowed.
        """
        slots = set(self.engine.get_indirect_call_refs())
        if not slots:
            return
        found = 0
        for insn in list(self.engine.instructions.values()):
            if insn.memory_ref not in slots or insn.imm_ref is None:
                continue
            target = insn.imm_ref
            section = self.image.get_section_at_va(target)
            if not (section and section.executable):
                continue
            if target not in self.engine.instructions:
                if not self.engine.probes_as_function_body(target):
                    continue
                if not self.engine.decode_at(target):
                    continue
            self._add_candidate(
                target,
                config.CONFIDENCE_CALL_TARGET,
                "indirect_call_slot"
            )
            found += 1
        if found:
            print(f"  {found} function address(es) installed into"
                  f" indirect-call slots")

    def _is_byte_table(self, addr: int) -> bool:
        """Is the word at `addr` a byte index table, not code?

        MSVC's two-level switch maps a sparse case value to a dense arm
        number through a byte table, `movzx eax, byte ptr [eax + table]`,
        parked right after the dword table. Its bytes are small arm numbers,
        and they decode: `00 02 02 00` is `add [edx], al ; add al, [edx] ;
        ...`, a run of adds that can wander into a proven exit. Two signs
        say data. A movzx names the address as a byte table, which the
        sweep recorded. And the first byte is below 0x0F: `add`, `or` and
        the segment pushes, which no function starts with (the rule
        _pass_jump_table_followers uses).

        The word that names such a table is the movzx's own displacement,
        scanned as a table word while the function holding it is still an
        unclaimed gap. Jet Set Radio Future had eleven of these accepted as
        entries once indirect tails could close a body, and v0.15.0 itself
        accepts eight.
        """
        if addr in self.engine.byte_tables:
            return True
        first = self.image.read_bytes_at_va(addr, 1)
        return bool(first) and first[0] < 0x0F

    def _is_trap_pad(self, addr: int, starts) -> bool:
        """`addr` is int3 padding that runs straight into a known start.

        A jump there traps, as the original does: BLiNX 1's 0x5E540 jumps to
        0x5AB30, the int3 just before the function at 0x5AB31, on a path the
        game never takes. The jump is an exit, not a body to prove.
        """
        data = self.image.read_bytes_at_va(addr, 16) or b""
        run = len(data) - len(data.lstrip(b"\xcc"))
        return 0 < run < len(data) and addr + run in starts

    def _probes_as_escaping_body(self, target, starts, bounds, sections,
                                 tails, depth: int = 8, indirect="mem") -> bool:
        """A table word's body that closes only through code outside its gap.

        A virtual method compiled as `test eax, eax; je done; ...; jmp [eax+N]`
        (a guarded vcall tail) or `mov eax, [ecx+N]; jmp [eax*4+table]` (a
        dispatcher whose arms are other methods) never reaches a ret inside
        its own gap, and a method whose error path is a direct `jmp` to a
        helper nobody has found yet leaves the gap by a branch. Jet Set Radio
        Future's vtables name 103 such methods, every one 16-byte aligned
        behind padding; three of them stopped its attract demo. They are
        proven as a closed CFG whose exits are indirect tails through memory,
        proven entries, or direct destinations that are themselves proven
        the same way, in their own gaps, to a bounded depth. A destination
        inside a known body is not this shape and refuses.

        indirect: the indirect tails taken, as probes_as_callback_body's
        allow_indirect_tails ("index" for a handler only a field store
        names).
        """
        proven = set()
        pending = [target]
        while pending:
            entry = pending.pop()
            if entry in proven or entry in tails:
                continue
            if depth <= 0:
                return False
            depth -= 1
            if entry != target and self._is_trap_pad(entry, tails):
                proven.add(entry)
                continue
            section = next((sec for sec in sections if sec.virtual_addr <= entry
                            < sec.virtual_addr + sec.virtual_size), None)
            if section is None or entry not in self.engine.instructions:
                return False
            if self._is_byte_table(entry):
                return False
            j = bisect.bisect_right(starts, entry) - 1
            if j >= 0 and bounds[j][0] < entry < bounds[j][1]:
                return False        # inside a body: not this shape
            upper = section.virtual_addr + section.virtual_size
            i = bisect.bisect_right(starts, entry)
            if i < len(starts):
                upper = min(upper, starts[i])
            lower = bounds[j][1] if j >= 0 else section.virtual_addr
            escapes = set()
            if not self.engine.probes_as_callback_body(
                    entry, upper, lower, tail_targets=tails | proven,
                    allow_indirect_tails=indirect, escapes=escapes):
                return False
            proven.add(entry)
            pending.extend(escapes - proven)
        return target in proven

    def _probes_as_tail_body(self, target, starts, sections, *, entry_frame=False,
                             memo=None) -> bool:
        """Prove a callback's direct tail dependencies in their bounded gaps.

        `memo` caches each proof by its exact inputs. The caller owns it and
        must clear it whenever it adds a function or alias, since those are
        the tail targets every proof is measured against.
        """
        proven = _Proven(self.functions, self._alias_entries)
        local = set()      # entries this walk proved, on top of `proven`
        pending = [target]
        visiting = set()
        while pending:
            entry = pending[-1]
            if entry in proven:
                pending.pop()
                continue
            section = next((sec for sec in sections if sec.virtual_addr <= entry
                            < sec.virtual_addr + sec.virtual_size), None)
            if section is None:
                return False
            upper = section.virtual_addr + section.virtual_size
            index = bisect.bisect_right(starts, entry)
            if index < len(starts):
                upper = min(upper, starts[index])
            frame = entry_frame and entry == target
            key = (entry, upper, frame, frozenset(local))
            ok = memo.get(key) if memo is not None else None
            if ok is None:
                ok = self.engine.probes_as_callback_body(
                    entry, upper, tail_targets=proven,
                    require_entry_frame=frame)
                if memo is not None:
                    memo[key] = ok
            if ok:
                proven.add(entry)
                local.add(entry)
                pending.pop()
                continue
            if entry in visiting:
                return False
            visiting.add(entry)
            tail = self.engine.block_tail_jump(entry, max_insns=upper - entry)
            if tail is None or tail in visiting or tail in proven:
                return False
            pending.append(tail)
        return target in proven

    def _pass_imm_ref_targets(self, sections: List[SectionInfo]) -> bool:
        """
        An immediate that points into unclaimed executable bytes and decodes as
        a whole function body is a function whose address was taken.

        _pass_indirect_call_slots already promotes an immediate stored into a
        slot that something calls through by name. That is the strong evidence,
        and it misses the ordinary C++ case entirely: a function pointer written
        into an object field and later invoked as `call dword ptr [reg]` has no
        fixed slot to match against.

        Half-Life 2's CUtlRBTree constructor does exactly that --
        `mov dword ptr [esi], 1D0F8h` installs the comparator, and the tree
        calls it through `this`. Both of its comparators sat in a 42-byte hole
        between two detected functions, so neither existed. Every tree search
        called an address the recompiler could not resolve, got 0 back, and
        descended into a node that was never there.

        The evidence here is weaker than a named slot, so the filter carries the
        weight, and it is the *gap* that does most of the work: the target has
        to land in executable bytes that no function already covers, and decode
        from there to a ret or a tail jump without hitting anything invalid. A
        string or table address fails the decode; an offset into a real function
        fails the gap. A spurious start inside a function would truncate it,
        which is worse than missing one -- hence testing coverage rather than
        just membership.

        Runs after _build_functions for that reason, and returns whether it
        added anything so the caller can rebuild.
        """
        bounds = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bounds]
        claimed = set(self._callback_code)
        for entry, end in self._alias_entries.items():
            claimed.update(self.engine.recursive_descent([entry], [(entry, end)]))

        def inside_a_function(addr: int) -> bool:
            i = bisect.bisect_right(starts, addr) - 1
            return i >= 0 and addr < bounds[i][1]

        # Collect distinct targets first. The instruction dict holds millions of
        # entries and the same address is taken over and over, so probing per
        # instruction rather than per address is the difference between seconds
        # and not finishing.
        # Only the sections actually being analysed as code. An XBE marks
        # .rdata and .data executable, so `section.executable` alone lets a
        # string or a vtable through -- and .rdata disassembles happily into
        # bound/popal/arpl, which then fails to compile. The caller's section
        # list is the real answer to "is this code".
        code_ranges = [(sec.virtual_addr, sec.virtual_addr + sec.virtual_size)
                       for sec in sections]

        def in_code_section(addr: int) -> bool:
            return any(lo <= addr < hi for lo, hi in code_ranges)

        # Optional (skip_library_immediates): an immediate that sits in a
        # library section (D3D, DSOUND, XPP...) never names a function of the
        # title's own .text. The XDK's D3D code is full of NV2A register
        # constants that happen to equal .text addresses. Each one becomes a
        # function start and cuts the real function it lands in (NFSU1: two D3D
        # immediates start a function at 0x100A20 inside sub_001009C0, a
        # jump-table switch, and the alias passes then add two more starts).
        # Library to library references stay, as DSOUND storing a DOLBY
        # function pointer.
        def section_name(addr: int) -> str:
            for sec in sections:
                if sec.virtual_addr <= addr < sec.virtual_addr + sec.virtual_size:
                    return sec.name
            return ""

        targets = set()
        # Targets some `mov dword ptr [mem], imm` installs: a function pointer
        # stored in a field, which is how an object gets its handler.
        field_stores = set()
        for insn in self.engine.instructions.values():
            target = insn.imm_ref
            if target is None or target in self.functions:
                continue
            if (target in claimed or target in self._alias_entries
                    or inside_a_function(target) or not in_code_section(target)):
                continue
            if (self.skip_library_immediates
                    and section_name(target) == ".text"
                    and section_name(insn.address) != ".text"):
                continue
            targets.add(target)
            if insn.mnemonic == "mov" and insn.op_str.startswith("dword ptr ["):
                field_stores.add(target)
        tails = set(self.functions) | set(self._alias_entries)

        found = 0
        for target in sorted(targets):
            if target in claimed:
                continue
            # An immediate alone cannot justify splitting an instruction the
            # sweep already decoded. It may be an integer constant that happens
            # to fall in an as-yet unclaimed code gap. Keep the same prologue
            # exceptions for recognized entry shapes to recover a drifted sweep.
            if (self.engine.instruction_covering(target) is not None
                    and not (self.engine.probes_as_prologue(target)
                             or self.engine.probes_as_constant_stub(target)
                             or self.engine.probes_as_vcall_thunk(target))):
                continue
            # Weak references must close their CFG within the unclaimed gap.
            # ...or a virtual-call thunk, which never reaches a ret: it
            # dispatches through the vtable and is gone. Those are taken by
            # address and passed around as values, so an immediate is exactly
            # how they show up.
            #
            # ...or a body that ends by tail-jumping to the exact start of a
            # known function when its first instruction is not the jmp:
            # every C++ EH handler thunk, `mov eax, <FuncInfo>; jmp
            # __CxxFrameHandler`, whose address the function's SEH prologue
            # pushes as an immediate. A stray jmp decoded out of data almost
            # never lands precisely on a function start, so the destination is
            # the corroboration the missing ret would have been. One title lost
            # three such thunks this way.
            # An address-taken direct thunk is also callable when its
            # destination supplies the return; tail closure finds that body.
            section = self.image.get_section_at_va(target)
            i = bisect.bisect_right(starts, target)
            upper = section.virtual_addr + section.virtual_size
            if i < len(starts):
                upper = min(upper, starts[i])
            # ...or, for a pointer stored into a field, a body that closes
            # through a dispatch the probe cannot measure. BLiNX 1 installs
            # two state handlers with `mov [eax+6Ch], imm` (0xB1400,
            # 0xB8740), each `movzx ecx, byte [eax+60h]; jmp [ecx*4+T]` into
            # a table in .data. A field store is the evidence a bare
            # integer constant lacks, so that indirect exit is taken there
            # and only there, and only as a `jmp [reg*4+T]` dispatch: Quantum
            # Redshift stores a WMA float table (0x16BDD0) the same way, and
            # its bytes decode as `aad; leave; ...; jmp ptr [edi]`. Nor
            # does it start on alignment padding: its D3D code stores the
            # pushbuffer method header 0x00040294, whose nops slide into a
            # thunk at 0x402A0.
            if not (self.engine.probes_as_callback_body(target, upper)
                    or self.engine.probes_as_vcall_thunk(target)
                    or (self.engine.get_instruction(target) is not None
                        and self.engine.get_instruction(target).is_jump
                        and self._probes_as_tail_body(target, starts, sections))
                    or self._tail_calls_known_function(target)
                    or (target in field_stores
                        and self._skip_padding(target) == target
                        and self._probes_as_escaping_body(
                            target, starts, bounds, sections, tails,
                            indirect="index"))):
                continue
            if target not in self.engine.instructions:
                if not self.engine.decode_at(target):
                    continue
            self._add_candidate(target, config.CONFIDENCE_IMM_REF,
                                "imm_ref_target")
            # Later immediates in this same pass must not split this body,
            # including at operand bytes that also decode as a prologue.
            # Bounded by the body's measured end, not just the gap: descent
            # walks on past `call <no-return>; int3`, and BLiNX 1's 0xF9820
            # claimed its two neighbours 0xF9860 and 0xF98D0 that way.
            claim_end = min(upper, self._find_function_end(target, upper, upper))
            for address in self.engine.recursive_descent(
                    [target], [(target, claim_end)]):
                insn = self.engine.get_instruction(address)
                claimed.update(range(address, insn.end_address))
            found += 1

        if found:
            print(f"  {found} function address(es) taken as an immediate")
        return found > 0

    def _pass_tail_jump_targets(self, sections: List[SectionInfo]) -> bool:
        """
        Pass 6: Add the target of every unconditional jmp that leaves the body
        of the function containing it.

        Deliberately NOT conditional branches. A jcc is not a terminator, so a
        jcc target past the end of its own function almost always means the
        body was measured short, not that a function starts there -- and
        registering it splits the function instead of extending it. Tried on
        Halo 2276: +15 functions, but two of them landed inside an existing
        body and a third function lost 0xA0 bytes off its end.

                Returns True if any new candidate was added.
        """
        bodies = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bodies]
        # Measured ranges can include padding and inline data. Only follow
        # branches reachable from an entry or a decoded switch-table arm.
        entries = list(self.functions)
        for table in self.engine.jump_tables:
            entries.extend(self.engine.jump_table_entries(table))
        reachable = self.engine.recursive_descent(entries, [
            (sec.virtual_addr, sec.virtual_addr + sec.virtual_size)
            for sec in sections])
        added = False

        for insn in list(self.engine.instructions.values()):
            if insn.address not in reachable:
                continue
            if not insn.is_jump or insn.is_cond_jump:
                continue
            target = insn.jump_target
            if (target is None or target in self._candidates
                    or target in self._alias_entries):
                continue

            # The jump is a tail jump only if it leaves its own function.
            i = bisect.bisect_right(starts, insn.address) - 1
            if i < 0:
                continue
            body_start, body_end = bodies[i]
            if insn.address >= body_end:
                continue            # not inside any known function
            if body_start <= target < body_end:
                continue            # ordinary intra-function branch

            section = self.image.get_section_at_va(target)
            if section is None or not section.executable:
                continue

            # Does the target land inside some *other* function? The CRT does
            # this constantly -- _startOneArgErrorHandling jumps into the middle
            # of _startTwoArgErrorHandling to share its tail. Registering that
            # address as an ordinary candidate would truncate the function it
            # lands in, breaking the very code it wanted to reach. Record it as
            # an alias entry instead: same end address, translated separately.
            j = bisect.bisect_right(starts, target) - 1
            if j >= 0 and bodies[j][0] < target < bodies[j][1]:
                if target not in self.engine.instructions:
                    continue
                if target not in self._alias_entries:
                    if self._set_alias(target, bodies[j][1]):
                        added = True
                continue

            # A reachable tail is strong evidence, but only unclaimed bytes
            # may replace a drifted sweep. Never realign inside another body.
            if target not in self.engine.instructions:
                if not self.engine.probes_as_function_body(target):
                    continue
                if not self.engine.decode_at(target, replace_overlaps=True):
                    continue

            self._add_candidate(target, config.CONFIDENCE_TAIL_JUMP,
                                "tail_jump_target")
            added = True

        added = self._pass_cond_branch_orphans(bodies, starts, reachable) or added
        return added

    def _pass_data_ptr_targets(self, sections: List[SectionInfo]) -> bool:
        """
        A code pointer stored in a data section is a function whose address is
        only ever taken at run time.

        _pass_imm_ref_targets catches an address that appears as an immediate in
        code. It cannot catch one that only ever exists as a *value in a table*
        -- a vtable the compiler emitted into .rdata, a callback array, a
        dispatch table. RTTI recovery covers vtables belonging to polymorphic
        classes; nothing covers the rest.

        Half-Life 2 shows why that matters. Its boot reached module loading and
        then stopped on one unresolved indirect call after another --
        0x00427F80, 0x005AC780, 0x00581CC0 -- each a clean function reached
        through a table, each found only by running the title and reading the
        indirect-call feedback. There are 4,892 of them in this binary.

        Same filter as the immediate pass, and the gap does the same work: the
        target must land in executable bytes no function already covers, and
        must decode to a ret. A data word that happens to fall in a code
        section's range fails the decode; an offset into a real function fails
        the gap.
        """
        code_ranges = [(sec.virtual_addr, sec.virtual_addr + sec.virtual_size)
                       for sec in sections]
        code_names = {sec.name for sec in sections}

        def in_code_section(addr: int) -> bool:
            return any(lo <= addr < hi for lo, hi in code_ranges)

        bounds = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bounds]

        def inside_a_function(addr: int) -> bool:
            i = bisect.bisect_right(starts, addr) - 1
            return i >= 0 and addr < bounds[i][1]

        # Deliberately NOT filtering out targets inside a function. That guard
        # belongs to the immediate pass, which creates function *starts* and
        # would split whatever it landed in. This pass creates aliases, and
        # inside-a-function is precisely what an alias is for: an alternate
        # entry point sharing the enclosing body.
        #
        # It matters. MSVC merges runs of tiny C++ constructor thunks into one
        # body -- sub_005C10D6 covers 2,246 bytes of them -- so 45 of Half-Life
        # 2's static initialisers are addresses inside another function and
        # nowhere else. Excluding them left those constructors with no body at
        # all, and _initterm silently skipped every one.
        # Code sections are scanned too, but only the words no function body
        # covers. XDK libraries link their data into their own executable
        # section: Fallout: Brotherhood of Steel's D3D keeps its 30-entry
        # render-state handler table at 0x000B39F0, inside D3D, between two
        # functions. Three of those handlers have no direct caller, so
        # skipping code sections left them with no body and every SetRenderState
        # that deferred to one was an unresolved indirect call. Inside a body
        # a word is an operand or an instruction, not a table.
        # A switch's jump table also sits between functions, right after its
        # own; its words are case labels, not callables.
        tables = sorted(self.engine.jump_tables.items())
        table_starts = [t for t, _ in tables]

        def in_jump_table(addr: int) -> bool:
            i = bisect.bisect_right(table_starts, addr) - 1
            return i >= 0 and addr < tables[i][1]

        # The code behind a switch table that no body covers yet is, as a
        # rule, the next function: _pass_jump_table_followers names it later,
        # and until then its immediates and displacements read as table
        # words. Once the end walk stopped at its tables, Breakdown grew
        # aliases inside real code that way (0x2C91C, an immediate in
        # 0xD5300). The bytes that code reaches are not a table. Nor are
        # the functions after it in the same gap, which the end walk used
        # to swallow with the table's owner: Breakdown's 0xD0AE0 now stops
        # at its table, and `call` displacements in 0xD0CD0, 0xD0FB0 and on
        # (0x30ADC at 0xD10C0) became aliases. So each next function
        # behind padding, on a prologue, is walked too, up to the next start.
        behind = set()
        for tbl, end in tables:
            addr = self._past_switch_data(end, (end - tbl) // 4)
            if addr is None or inside_a_function(addr):
                continue
            i = bisect.bisect_right(starts, addr)
            limit = starts[i] if i < len(starts) else max(
                (hi for lo, hi in code_ranges if lo <= addr < hi), default=addr)
            while addr is not None and addr < limit:
                # Through its switches too: the descent stops at `jmp
                # [reg*4+T]`, and 0xD10C0 is in an arm of 0xD0FB0's.
                roots, reached = {addr}, set()
                while True:
                    reached = set(self.engine.recursive_descent(
                        sorted(roots), [(addr, limit)]))
                    more = set()
                    for address in reached:
                        tbl = self.engine.get_instruction(address).jump_table
                        if tbl is not None:
                            more.update(t for t in self.engine.jump_table_entries(tbl)
                                        if addr <= t < limit)
                    if more <= roots:
                        break
                    roots |= more
                if not reached:
                    break
                hi = addr
                for address in reached:
                    insn_end = self.engine.get_instruction(address).end_address
                    behind.update(range(address, insn_end))
                    hi = max(hi, insn_end)
                addr = self._past_switch_data(hi, 0)
                if (addr is None or addr <= hi - 1
                        or not self.engine.probes_as_prologue(addr)):
                    break
        # Except a table some dispatch names: the measure stops at three
        # entries, and the bytes after a two-level switch can be the next
        # function's two-entry table into this one's tail. Every game's D3D
        # has one (BLiNX 2 0x2E9804, arms 0x2E97A1 and 0x2E97B5).
        for tbl in self.engine._jt_candidates:
            n = 0
            while n < 512 and tbl + 4 * n not in self.engine.byte_tables:
                word = self.image.read_u32_at_va(tbl + 4 * n)
                if word is None or not in_code_section(word):
                    break
                behind.difference_update(range(tbl + 4 * n, tbl + 4 * n + 4))
                n += 1

        targets = set()
        for sec in self.image.sections:
            data = self.image.get_section_data(sec)
            if not data:
                continue
            is_code = sec.name in code_names
            for off in range(0, len(data) - 3, 4):
                va = sec.virtual_addr + off
                if is_code and (inside_a_function(va) or
                                inside_a_function(va + 3) or in_jump_table(va)
                                or va in behind or va + 3 in behind):
                    continue
                value = int.from_bytes(data[off:off + 4], "little")
                if in_code_section(value):
                    targets.add(value)

        # Alias entries, not candidates.
        #
        # Registering these as function starts measurably hurt: Half-Life 2
        # went from 5,305 constructors to 5,260 and from 1 clobbered
        # callee-saved register to 13, and the generated code shrank by 70%.
        # A start inside a gap does not truncate an already-measured body, but
        # it does stop its neighbour *extending* into that gap on the rebuild,
        # and plenty of bodies legitimately reach past their first measurement
        # via an out-of-line tail.
        #
        # An alias is the whole point: a callable entry that shares the
        # enclosing extent, built after every boundary is fixed, so it cannot
        # clamp anyone. Exactly what the tail-jump pass does for the same shape.
        section_end = {}
        for sec in sections:
            section_end[sec.name] = sec.virtual_addr + sec.virtual_size

        # Preserve shared tails into already-proven callback aliases. Only
        # reachable instruction boundaries count as destinations.
        tails = set(self.functions)
        for entry, alias_end in self._alias_entries.items():
            tails.update(self.engine.recursive_descent(
                [entry], [(entry, alias_end)]))
        claimed = self._callback_code
        # The tail proofs below decode up to the next function start, and a
        # table of suffixes into one long body re-proves the same tail entries
        # for every word. BLiNX 2 has a run of them into a 90 KB body
        # (0x176150), about 5 s each: its disassembly went from 30 s to hours.
        # Each proof depends only on its inputs and on the known entries, so
        # cache it until the next alias.
        memo = {}
        found = 0
        for target in sorted(targets):
            if target in self.functions or target in self._alias_entries:
                continue
            # Inside a body only an instruction boundary can become an alias
            # (the check below), so test that before the proof. The proof
            # decodes up to the next function start, and most data words that
            # land in code are not boundaries: BLiNX 2 has 52,789 such words
            # inside bodies, 14,968 of them on a boundary, and proving all of
            # them kept its disassembly running past 35 minutes (30 s before).
            if inside_a_function(target) and target not in self.engine.instructions:
                continue
            # A table word can name an instruction suffix in any known body.
            # Require the same callable-entry proof as for recovered callbacks;
            # an instruction boundary alone does not establish an entry.
            if ((target in claimed or inside_a_function(target))
                    and not self._probes_as_tail_body(
                    target, starts, sections, entry_frame=True, memo=memo)):
                continue
            j = bisect.bisect_right(starts, target) - 1
            if j >= 0 and bounds[j][0] < target < bounds[j][1]:
                # The entry proof above permits shared bodies and constructor
                # tail thunks. Keep the enclosing function's extent intact.
                if target not in self.engine.instructions:
                    continue
                end = bounds[j][1]
            else:
                # In a gap there is no enclosing body vouching for the bytes,
                # so require two things instead of one: the address is an
                # instruction boundary the sweep already found, and the stream
                # from it reaches a ret *or* a tail jump.
                #
                # Insisting on a ret was too strict. MSVC emits C++ constructor
                # thunks as `mov ecx, <this>; jmp <ctor>`, and a whole run of
                # them can sit between two detected functions -- 45 of Half-Life
                # 2's static initialisers are exactly that, in the gap after
                # sub_005C0FB0. Their `push .. call .. ret` siblings passed the
                # strict probe and they did not, which is a distinction with no
                # meaning: both are entry points named by the same table.
                #
                # Padding is what the boundary check buys: a run of int3 is not
                # an instruction the sweep records a start for, and a table does
                # not point into it anyway.
                i = bisect.bisect_right(starts, target)
                sec = self.image.get_section_at_va(target)
                end = section_end.get(
                    sec.name if sec else "", target + 4)
                if i < len(starts):
                    end = min(end, starts[i])
                lower = bounds[j][1] if j >= 0 else sec.virtual_addr
                if (target not in self.engine.instructions
                        and not self._realigns_gap_entry(
                            target, end, lower, tails, claimed)):
                    continue
                first = self.engine.instructions[target]
                if first.mnemonic.lower() in ("int3", "nop"):
                    continue
                if self._is_byte_table(target):
                    continue
                if not (self.engine.probes_as_callback_body(
                            target, end, lower, tail_targets=tails)
                        or self.engine.probes_as_vcall_thunk(target)
                        or self._probes_as_escaping_body(
                            target, starts, bounds, sections, tails)):
                    if not self._probes_as_tail_body(target, starts, sections,
                                                     memo=memo):
                        # A CRT x87 helper that falls into a shared tail:
                        # `fstp st(0)` then the `fstp; fldz; ret` the other
                        # helpers jump to, which is already a function. The
                        # entry shares that function's body.
                        shared = self._falls_into_next_start(
                            target, i, starts, bounds, lower, tails)
                        if shared is None:
                            continue
                        end = shared
            if end <= target:
                continue
            seeded_data = not self._set_alias(target, end)
            memo.clear()
            reachable = self.engine.recursive_descent([target], [(target, end)])
            # Every byte, as for immediate callbacks: a later immediate into
            # an operand byte must not split this body. A "not_function"
            # seed is no entry, but what its decode reaches is the same data
            # blob, claimed all the same: unclaimed, the next stray word
            # into it became the alias instead (BLiNX 2's 0x00310604, inside
            # libjpeg's aanscales, once 0x003105ED was refused).
            for address in reachable:
                claimed.update(range(address, self.engine.get_instruction(address).end_address))
            if seeded_data:
                continue
            tails.update(reachable)
            found += 1

        if found:
            print(f"  {found} function address(es) found in data tables")
        return found > 0

    def _realigns_gap_entry(self, target, end, lower, tails, claimed) -> bool:
        """Decode a table word's target the sweep stepped over, in a gap.

        XDK libraries keep their tables in their own code section, and the
        sweep walks through them as instructions, so it can come out of a
        table out of phase with the function behind it: the XPP class-driver
        methods at BLiNX 2 0x366CBC, Burnout 3 0x362D64 and Shadow 0x423B38
        were each covered by an instruction starting a byte earlier. A table
        word alone cannot overrule the sweep, so the target must open with a
        prologue and close its CFG in the gap, and only unclaimed bytes are
        replaced.
        """
        if target in claimed or self.engine.instruction_covering(target) is None:
            return False
        if not (self.engine.probes_as_prologue(target)
                and self.engine.probes_as_callback_body(
                    target, end, lower, tail_targets=tails)):
            return False
        return bool(self.engine.decode_at(target, replace_overlaps=True))

    def _falls_into_next_start(self, target, i, starts, bounds, lower,
                               tails) -> Optional[int]:
        """End of the next function when `target` runs straight into it.

        The gap probe stops at the next start, so a body that falls through
        into it never closes. When the next function is a ret-closed body
        and the straight line from `target` reaches its start exactly, the
        entry is that body with a prefix: qrs 0xFFFA0 and BLiNX 2 0x2DA624,
        both `fstp st(0)` in front of a shared `fstp; fldz; ret` tail.
        """
        if i >= len(starts):
            return None
        nxt, nxt_end = bounds[i]
        addr = target
        while addr < nxt:
            insn = self.engine.get_instruction(addr)
            if (insn is None or insn.is_branch or insn.is_ret or insn.is_call
                    or insn.mnemonic in ("int3", "nop")):
                return None
            addr = insn.end_address
        if addr != nxt:
            return None
        if not self.engine.probes_as_callback_body(
                target, nxt_end, lower, tail_targets=tails - {nxt}):
            return None
        return nxt_end

    def _pass_cond_branch_orphans(self, bodies, starts, reachable) -> bool:
        """
        A conditional branch out of its function into unclaimed bytes.

        The pass above excludes jcc for a good reason -- a jcc target past the
        end of its own function usually means the body was measured short, and
        registering a function start there splits it instead of extending it.
        But the code still has to exist somewhere, and when it does not, the
        branch is lifted as a call to a stub that pops a return address and
        returns.

        That is not a small loss. MSVC parks an out-of-line block of realloc
        (sub_005B2C88) at 0x005B2D38 and reaches it with `jne`. Half-Life 2's
        realloc was truncated at 0x005B2D2A because a helper at 0x005B2D2F is
        separately called, so the block became orphaned and the branch went to
        a stub -- meaning the *common* path of realloc never ran its SEH
        epilogue. esp came back unrestored and ebx/esi/edi were never popped,
        so every CUtlMemory::Grow got a garbage buffer and every growable
        container in the game was quietly corrupt.

        Registering an alias rather than a candidate is what makes this safe:
        aliases are built after the bodies are measured, so they cannot clamp
        anyone's end, which is precisely the failure the jcc exclusion was
        protecting against. A target inside another function shares its end.
        A target in a gap must decode to a ret or a tail jump before it can
        become an alias.
        """
        added = False
        for insn in self.engine.instructions.values():
            if insn.address not in reachable:
                continue
            if not insn.is_cond_jump:
                continue
            target = insn.jump_target
            if target is None or target in self._alias_entries:
                continue
            if target in self._candidates or target in self.functions:
                continue

            i = bisect.bisect_right(starts, insn.address) - 1
            if i < 0:
                continue
            body_start, body_end = bodies[i]
            if insn.address >= body_end:
                continue                    # not inside any known function
            if body_start <= target < body_end:
                continue                    # ordinary intra-function branch

            j = bisect.bisect_right(starts, target) - 1
            if j >= 0 and bodies[j][0] <= target < bodies[j][1]:
                # A conditional tail can share another body's return just as
                # an unconditional tail can. Keep the enclosing body intact.
                if target in self.engine.instructions:
                    if self._set_alias(target, bodies[j][1]):
                        added = True
                continue

            section = self.image.get_section_at_va(target)
            if section is None or not section.executable:
                continue
            # A block that ends in an unconditional jmp instead of a ret is
            # the other half of this shape, and rejecting it left the branch
            # pointing at a stub just the same. Half-Life 2's _lock helper
            # (sub_005BE146) exits its scan loop into two such blocks at
            # 0x005BE244 and 0x005BE250; both were emitted as stubs that
            # returned without running the function's __finally, so _unlock
            # never ran. The CRT lock was taken 15 times and released none,
            # and the next thread to want it waited forever -- a level load
            # that deadlocked two thirds of the way in, with nothing in the
            # log to connect it to a missed function boundary.
            tail = self.engine.block_tail_jump(target)
            if not (self.engine.probes_as_returning_body(target, max_insns=256)
                    or self.engine.probes_as_vcall_thunk(target)
                    or tail is not None):
                continue

            # Run to the next known function start, or the section end.
            k = bisect.bisect_right(starts, target)
            end = starts[k] if k < len(starts) else (section.virtual_addr
                                                    + section.virtual_size)
            if self._set_alias(target, end):
                added = True

            # Where that jump lands has to be addressable too, or the block we
            # just recovered ends in a call to a stub and nothing is gained.
            # Landing inside a function is the ordinary case -- it is the rest
            # of the loop -- and the alias mechanism already exists for it.
            if tail is not None and tail not in self._alias_entries                     and tail not in self._candidates and tail not in self.functions:
                m = bisect.bisect_right(starts, tail) - 1
                if m >= 0 and bodies[m][0] < tail < bodies[m][1]:
                    self._set_alias(tail, bodies[m][1])

        if added:
            print("  conditional-branch orphans recovered as alias entries")
        return added

    def _pass_branch_alias_closure(self, max_rounds: int = 16) -> int:
        """
        Give every direct branch that leaves its lifted body somewhere to land.

        The translator lifts each function and each alias as its own C body,
        covering [start, end). A jmp or jcc whose target is outside that range
        becomes a tail call to sub_<target>. When nothing starts there, the
        call goes to an unresolved stub, and the stub behaves like a `ret` that
        the guest never executed. The native call chain unwinds while the guest
        stack does not: the frame the function built is leaked, and ebx, esi
        and edi come back holding whatever was in the frame.

        The passes above miss two shapes:

        - A jcc into the middle of another function. The tail-jump pass only
          looks at unconditional jumps, and the orphan pass only looks at
          gaps.
        - Any branch from an alias body. The other passes test "leaves its
          function" against the primary bodies. An alias starts partway into
          its primary, so a branch back to a label before the alias start
          looks intra-function to them. It still leaves the alias's own
          lifted body.

        A function split at a lone int3 (a switch default that lands on a CC
        boundary) can have both: the two halves and their aliases branch into
        each other's interiors, and every such target was a stub. In one title
        the common path left its frame on the guest stack and returned a
        zeroed register, so its caller re-walked a tree from a stale pointer
        until the native stack overflowed.

        Each target found here becomes an alias that runs to the end of the
        function it lands in, as the tail-jump pass does. New aliases can
        branch out in turn, so this repeats until nothing new turns up.
        Targets in gaps are left to the orphan pass, which probes them first.
        """
        bodies = sorted((f.start, f.end) for f in self.functions.values())
        starts = [b[0] for b in bodies]
        if not bodies:
            return 0

        def containing_end(addr: int):
            j = bisect.bisect_right(starts, addr) - 1
            if j >= 0 and bodies[j][0] < addr < bodies[j][1]:
                return bodies[j][1]
            return None

        ranges = list(bodies) + list(self._alias_entries.items())
        scanned = set()
        total = 0
        for _round in range(max_rounds):
            new = {}
            for lo, hi in ranges:
                if (lo, hi) in scanned:
                    continue
                scanned.add((lo, hi))
                for insn in self.engine.get_instructions_in_range(lo, hi):
                    if not (insn.is_jump or insn.is_cond_jump):
                        continue
                    target = insn.jump_target
                    if target is None or lo <= target < hi:
                        continue
                    if (target in self.functions
                            or target in self._alias_entries
                            or target in new):
                        continue
                    if target not in self.engine.instructions:
                        continue
                    end = containing_end(target)
                    if end is None:
                        continue
                    new[target] = end
            if not new:
                break
            self._alias_entries.update(new)
            total += len(new)
            ranges = list(new.items())
        if total:
            print(f"  {total} branch target(s) inside other bodies "
                  f"recovered as alias entries")
        return total

    def _pass_alias_branch_orphans(self) -> bool:
        """
        A jump out of an alias body into bytes no body claims.

        _pass_cond_branch_orphans does this for function bodies, but alias
        bodies are only known after the passes that register them, so their
        own branches were never looked at. When such a branch leaves the alias
        for a block in a gap, the translator lowers it to a call to an
        unresolved-target stub that pops only a return address -- the block
        never runs and esp comes back short by whatever the block's own ret N
        would have removed.

        The shape that exposed it: a dispatcher reached only through a vtable
        (so it became a tail-jump alias) that branches on its argument to two
        blocks after its own `ret 0xc`. _pass_gap_prologues had already made
        the first of them a function, which cut the alias short, and the
        second fell in the gap between. Jet Set Radio Future's graphics device
        wrapper (0x00154D70 -> 0x00154DAA) took exactly that path on every
        Init, came back 12 bytes low, and the imbalance travelled up through
        every lifted caller until a constructor wrote its result to the wrong
        stack slot.

        Same acceptance test as the function-body pass: the target must be
        executable, in no body, and decode to a returning body or a block that
        ends in a tail jump. Repeats until nothing new turns up, since a new
        alias can branch onward itself.
        """
        added_any = False
        while True:
            bodies = sorted((f.start, f.end) for f in self.functions.values())
            starts = [b[0] for b in bodies]
            all_starts = sorted(set(starts) | set(self._alias_entries))

            def claimed(addr: int) -> bool:
                i = bisect.bisect_right(starts, addr) - 1
                return i >= 0 and addr < bodies[i][1]

            added = False
            for alias, end in sorted(self._alias_entries.items()):
                if alias in self.functions:
                    continue
                for insn in self.engine.get_instructions_in_range(alias, end):
                    if not (insn.is_cond_jump or insn.is_jump):
                        continue
                    target = insn.jump_target
                    if target is None or alias <= target < end:
                        continue
                    if (target in self._alias_entries or target in self.functions
                            or target in self._candidates or claimed(target)):
                        continue
                    section = self.image.get_section_at_va(target)
                    if section is None or not section.executable:
                        continue
                    if not (self.engine.probes_as_returning_body(target, max_insns=256)
                            or self.engine.block_tail_jump(target) is not None):
                        continue
                    k = bisect.bisect_right(all_starts, target)
                    stop = all_starts[k] if k < len(all_starts) else (section.virtual_addr
                                                                     + section.virtual_size)
                    if self._set_alias(target, stop):
                        added = True
            if not added:
                break
            added_any = True
        if added_any:
            print("  blocks recovered that alias bodies branch to")
        return added_any

    def _build_alias_entries(self) -> None:
        """
        Emit a Function for each tail-jump target that lands inside another
        function, running from the target to that function's end.

        The overlap is deliberate: the translator produces a second body for the
        shared tail, which costs a little code size and makes the entry point
        callable. The alternative -- a stub that returns immediately -- silently
        skips the epilogue and leaks the caller's frame.

        An alias in a gap has no enclosing body; its end was "the next known
        function start", measured before the other aliases existed. A run of
        gap aliases -- DOA3's C++ dynamic initialisers -- then each spanned the
        whole run, ~100 KB lifted 25 times, and one alias ran past its section
        end into data. Measure each one as its own body, then run on to the
        next function or alias start past that, within its section. Measuring
        alone stops short at an inline jump table it does not recognise (the
        CRT's backward memmove); cutting at the very next alias start splits a
        real gap function at a data-table hit inside it, turning its own
        branches into calls to stubs.
        """
        # A "not_function" seed holds for aliases too. The alias passes
        # take targets from branches the sweep decoded, and in a data blob
        # those are noise: BLiNX 2's D3DX image-decoder tables (after
        # zlib's CRC table) became three aliases, each lifted as a body.
        # Dropped here, before the orphan and closure passes walk their
        # bodies, nothing reached only through them comes back either.
        for addr in self.not_functions:
            self._alias_entries.pop(addr, None)
        bodies = sorted((f.start, f.end) for f in self.functions.values())
        body_starts = [b[0] for b in bodies]
        starts = sorted(set(body_starts) | set(self._alias_entries))
        for addr, end in sorted(self._alias_entries.items()):
            if addr in self.functions:
                continue
            if addr in self.mid_instruction_starts:
                # Refused as a start in _build_functions; the same phantom
                # call or jump reaches the alias passes as a target inside
                # the body and would bring it back as a misdecoded alias.
                continue
            section = self.image.get_section_at_va(addr)
            i = bisect.bisect_right(body_starts, addr) - 1
            if not (i >= 0 and addr < bodies[i][1]) and section is not None:
                # Only the backed bytes are code; a virtual tail past them
                # is zero-filled, and reading on reaches the next section.
                # The section data carries just enough of that fill to finish
                # an instruction cut by raw_size (Spartan's D3DX `ret 0x10`),
                # and none starts in it, so its length is the bound.
                # The file bytes that are also inside the virtual range.
                backed_end = section.virtual_addr + min(section.virtual_size,
                                                        section.raw_size)
                end = min(end, section.virtual_addr
                          + len(self.image.get_section_data(section)))
                body_end = self._find_function_end(addr, end, end)
                k = bisect.bisect_left(starts, max(body_end, addr + 1))
                if k < len(starts):
                    end = min(end, starts[k])
                # An alias that runs to the section bound owns the fill only
                # as far as the instruction it finishes, not all 14 bytes.
                # Only an instruction starting within one instruction length
                # of the cut can cross it.
                if end > backed_end:
                    lo = max(addr, backed_end - (MAX_INSN_LEN - 1))
                    end = min(end, max([backed_end] + [
                        insn.end_address for insn in
                        self.engine.get_instructions_in_range(lo, backed_end)]))
            insns = self.engine.get_instructions_in_range(addr, end)
            if not insns:
                continue
            sec_name = section.name if section else ""
            label = self.labels.get(addr)
            name = label.name if label else f"sub_{addr:08X}"
            if not label:
                self.labels.auto_name_function(
                    addr, sec_name, config.CONFIDENCE_TAIL_JUMP)
            self.functions[addr] = Function(
                start=addr,
                end=end,
                name=name,
                section=sec_name,
                confidence=config.CONFIDENCE_TAIL_JUMP,
                detection_method="tail_jump_alias",
                num_instructions=len(insns),
                has_prologue=False,
            )

    def _build_functions(self, sections: List[SectionInfo]) -> None:
        """
        Pass 5: Build Function objects from candidates.

        Determines function boundaries by finding the extent of each
        function (up to the next function start or unreachable point).
        """
        # Sort candidates by address
        sorted_starts = sorted(self._candidates.keys())
        if not sorted_starts:
            return

        # Build section boundary lookup
        sec_ranges = {}
        for sec in sections:
            sec_ranges[sec.name] = (sec.virtual_addr,
                                    sec.virtual_addr + sec.virtual_size)

        self._code_refs = None  # built on first use, per build

        # Create functions
        for idx, start_addr in enumerate(sorted_starts):
            if start_addr not in self._candidates:
                continue  # refused below as a mid-instruction start
            confidence, method = self._candidates[start_addr]

            # Determine section
            section = self.image.get_section_at_va(start_addr)
            sec_name = section.name if section else ""

            # Determine end address:
            # Walk instructions until we hit the next function start,
            # leave the section, or reach an unconditional terminator
            # with no fall-through.
            following = (s for s in sorted_starts[idx + 1:]
                         if s in self._candidates)
            next_func = next(following, None)

            # Section end boundary
            sec_end = None
            if section:
                sec_end = section.virtual_addr + section.virtual_size

            end_addr = self._find_function_end(start_addr, next_func, sec_end)
            # A start inside an instruction of this body's own code is a
            # misread, not a function: the body decodes straight across it.
            # BLiNX 2's sub_001CFCA0 ran into "sub_001CFCE8", a call target
            # read out of a two-entry jump table elsewhere, which sits in the
            # immediate of `mov dword [0xEC5340], 2`. Cut there, the lifted
            # body ended after that store and fell off its own end without
            # the rest of its code or its ret, leaving the caller's esp four
            # bytes low until the main loop popped a return address into edi.
            # Drop the weak start and measure again; a start the bytes or a
            # seed vouch for stays, and so does one the walk only reached
            # through data (a byte index table after a switch). Either decode
            # can be the wrong one, so the crossed start also stays when the
            # body crossing it rests on weaker evidence and real code calls or
            # jumps to it: an FPO function behind a cc_boundary misread.
            while (next_func is not None and self._code_straddle is not None
                    and self._candidates[next_func][1]
                    not in self._STRONG_STARTS
                    and not self.engine.probes_as_prologue(next_func)
                    and (self._start_strength(start_addr)
                         >= self._candidates[next_func][0]
                         or not self._called_from_code(next_func, sections))):
                self.mid_instruction_starts[next_func] = self._code_straddle
                del self._candidates[next_func]
                next_func = next(following, None)
                end_addr = self._find_function_end(start_addr, next_func,
                                                   sec_end)

            # Count instructions
            insns = self.engine.get_instructions_in_range(start_addr, end_addr)
            num_insns = len(insns)

            if num_insns == 0:
                continue

            # Check for prologue
            first_insn = self.engine.get_instruction(start_addr)
            has_prologue = (first_insn is not None and
                            first_insn.mnemonic == "push" and
                            first_insn.op_str == "ebp")

            # Get or create name
            label = self.labels.get(start_addr)
            if label:
                name = label.name
            else:
                name = f"sub_{start_addr:08X}"
                self.labels.auto_name_function(
                    start_addr, sec_name, confidence)

            func = Function(
                start=start_addr,
                end=end_addr,
                name=name,
                section=sec_name,
                confidence=confidence,
                detection_method=method,
                num_instructions=num_insns,
                has_prologue=has_prologue,
            )
            self.functions[start_addr] = func

    def _start_strength(self, addr: int) -> float:
        """Confidence of a candidate start; strong methods outrank any score."""
        confidence, method = self._candidates[addr]
        if method in self._STRONG_STARTS:
            return float("inf")
        return confidence

    def _direct_refs(self, entries: List[int],
                     sections: List[SectionInfo]) -> Dict[int, List[int]]:
        """Direct call and jump targets of code reachable from `entries`.

        Descent stops at terminators and indirect jumps, so bytes the sweep
        decoded out of a table or past a ret never get here: those decodes
        are exactly what this check must not trust.
        """
        entries = list(entries)
        for table in self.engine.jump_tables:
            entries.extend(self.engine.jump_table_entries(table))
        reachable = self.engine.recursive_descent(entries, [
            (sec.virtual_addr, sec.virtual_addr + sec.virtual_size)
            for sec in sections])
        refs: Dict[int, List[int]] = {}
        for addr in reachable:
            insn = self.engine.get_instruction(addr)
            if insn is None:
                continue
            if insn.is_call and insn.call_target is not None:
                refs.setdefault(insn.call_target, []).append(addr)
            elif insn.is_branch and insn.jump_target is not None:
                refs.setdefault(insn.jump_target, []).append(addr)
        return refs

    def _called_from_code(self, addr: int,
                          sections: List[SectionInfo]) -> bool:
        """Whether code reachable from another start calls or jumps to addr.

        A source in addr's own decode (up to the next start) does not count:
        a misread start's phantom body can branch back to itself.
        """
        if self._code_refs is None:
            self._code_refs = self._direct_refs(list(self._candidates),
                                                sections)
        starts = sorted(self._candidates)
        i = bisect.bisect_right(starts, addr)
        own_end = starts[i] if i < len(starts) else None
        return any(not (addr <= src and (own_end is None or src < own_end))
                   for src in self._code_refs.get(addr, ()))

    def refused_start_callers(self, sections: List[SectionInfo]
                              ) -> Dict[int, List[Tuple[int, int]]]:
        """For each refused start, the (function, site) pairs that reach it.

        Only sites in reachable code inside a detected body count. A refused
        start that real code still calls is worth a look: either the refusal
        or the body that crossed it is wrong.
        """
        if not self.mid_instruction_starts:
            return {}
        refs = self._direct_refs(list(self.functions), sections)
        found: Dict[int, List[Tuple[int, int]]] = {}
        for addr in sorted(self.mid_instruction_starts):
            for src in sorted(refs.get(addr, ())):
                func = self.get_function_at(src)
                if func is not None:
                    found.setdefault(addr, []).append((func.start, src))
        return found

    def _find_function_end(self, start: int, next_func: Optional[int],
                           sec_end: Optional[int]) -> int:
        """
        Determine where a function ends.

        Walks forward from start, tracking the furthest reachable point
        through fall-through and internal jumps.
        """
        max_addr = start   # exclusive end of the code decoded so far
        max_target = start  # highest branch target that must be *inside* it
        addr = start
        # Branch targets inside the body, and whether the walk is in bytes
        # it only reached by stepping past a table or a terminator. Those can
        # be data that happens to decode, so an instruction there running
        # across the next start says nothing about that start.
        targets: Set[int] = set()
        suspect = False
        call_end = None
        self._code_straddle = None

        # Upper bound
        upper = sec_end if sec_end else start + 0x100000
        if next_func and next_func < upper:
            upper = next_func

        while addr < upper:
            # An embedded switch table is data sitting on the fall-through
            # path. engine.resync_jump_tables() removed the instructions the
            # sweep hallucinated over it, so there is nothing to decode here --
            # step over the table and carry on with the real code after it.
            # Without this the function ends at its own switch and loses the
            # epilogue, which is how callers of memcpy lost esi/edi.
            tbl_end = self.engine.jump_tables.get(addr)
            if tbl_end is not None and tbl_end <= upper:
                if tbl_end > max_addr:
                    max_addr = tbl_end
                # A table no branch reaches past is the body's last bytes.
                # What follows is padding and the next function, which the
                # walk would otherwise swallow up to the next known start:
                # Breakdown's 0x11CB30 sat after 0x11CA70's switch table and
                # was taken for the switch's own code.
                if tbl_end > max_target:
                    break
                addr = tbl_end
                suspect = True
                continue

            insn = self.engine.get_instruction(addr)
            if insn is None:
                break

            if addr in targets:
                suspect = False
            # `call <no-return>; int3`: MSVC pads straight after a call that
            # never comes back (exit, the CRT's error handlers, a thread's
            # ExitThread), so nothing past it belongs to this body unless a
            # branch says so. Walking on swallowed the next function up to
            # the next known start: BLiNX 1's thread entry 0xF9860, after
            # 0xF9820's `call ExitThread; int3; nop...`, was refused as an
            # address inside a function. The probe in
            # probes_as_callback_body reads the same shape as a no-return
            # exit.
            if (addr == call_end and insn.mnemonic == "int3"
                    and addr > max_target and not suspect):
                break
            # `call <no-return>; pop esi; int3` too: the compiler restored a
            # register after a call it did not know was final (BLiNX 2's
            # main loop 0x5E410, whose call is exit()).
            if getattr(insn, "is_call", False):
                call_end = insn.end_address
            elif not (addr == call_end and insn.mnemonic == "pop"):
                call_end = None
            else:
                call_end = insn.end_address
            end = insn.end_address
            if end > max_addr:
                max_addr = end
            if (next_func is not None and end > next_func and not suspect
                    and insn.address < next_func):
                self._code_straddle = insn.address

            # Track internal forward jumps to extend function bounds.
            #
            # Unconditional jumps count too, not just conditional ones. A body
            # ending in "jmp <forward>" - the tail of an if/else, or a jump
            # over an interleaved block - otherwise hit the break below with
            # max_addr still short of the target, truncating the function
            # mid-body. Everything past the cut then looked like separate code,
            # and the function's own jump targets became calls to empty stubs.
            #
            # `upper` is already clamped to the next known function start, so a
            # target inside these bounds is internal rather than a tail call.
            # is_jump and is_cond_jump are mutually exclusive; is_branch is both.
            if insn.is_branch and insn.jump_target is not None:
                target = insn.jump_target
                # Only code the walk trusts can vouch for a target: a branch
                # decoded out of table bytes would otherwise clear `suspect`
                # wherever it happens to point.
                if start <= target < upper and not suspect:
                    targets.add(target)
                if start <= target < upper and target > max_target:
                    # This jump goes forward within bounds, extend
                    max_target = target

            # A switch dispatch's case bodies are jump targets too, they are
            # just held in a table rather than encoded in the instruction.
            # Without them the terminator check below ends the function on the
            # dispatch itself, dropping every case and the shared epilogue --
            # MSVC's memcpy loses its "pop edi / pop esi", so every caller is
            # left with those registers clobbered.
            if insn.jump_table is not None:
                for target in self.engine.jump_table_entries(insn.jump_table):
                    if start <= target < upper and not suspect:
                        targets.add(target)
                    if start <= target < upper and target > max_target:
                        max_target = target

            # A switch dispatch is an unconditional jump, so the terminator
            # check below would end the function on it -- but the table it
            # reads is parked immediately after, and the case bodies and the
            # epilogue follow that. Step over the table instead of stopping.
            if insn.is_jump and not insn.is_cond_jump:
                skipped = self._table_after(insn.end_address, upper)
                if skipped is not None:
                    if skipped > max_addr:
                        max_addr = skipped
                    # Same as a table met on the fall-through path: with no
                    # branch past it, the table closes the body.
                    if skipped > max_target:
                        break
                    addr = skipped
                    suspect = True
                    continue

            if insn.is_ret or (insn.is_jump and not insn.is_cond_jump):
                # Stop only once we have decoded *past* every internal branch
                # target. A target is an address that must be inside the
                # function, so landing exactly on it is not coverage -- the
                # instruction there still has to be decoded. Using the target
                # as an exclusive end cut functions off at their own
                # out-of-line tail: MSVC routinely emits "jmp <backward>" and
                # then parks a conditional branch's target after it. Halo's
                # get_edge_vertex ended at the branch target, so the tail was
                # lifted as a separate function and the jump to it became a
                # tail call that returned without running the epilogue --
                # leaking the whole 28-byte frame on every call.
                if insn.end_address > max_target:
                    break
                # There might be more code after (jumped over)
                addr = insn.end_address
                suspect = True
                continue

            addr = insn.end_address

        return max_addr

    def _table_after(self, addr: int, upper: int) -> Optional[int]:
        """End of an embedded jump table starting at or just after `addr`.

        MSVC usually parks the table directly after the dispatching jump, but
        it may align first, so allow a few padding bytes -- and only padding.
        A table a few bytes further on, past real code, belongs to whatever
        follows: Breakdown's 0xB7F90 ends `jmp <tail>; pop esi; ret; nop`
        with an unrelated switch table behind it, and stepping over that
        table took in the next function, 0xB8000.
        """
        for start in range(addr, addr + 16):
            end = self.engine.jump_tables.get(start)
            if end is not None and end <= upper:
                if (start > addr and
                        self._skip_padding(addr, limit=start - addr) < start):
                    return None
                return end
        return None

    def _build_call_graph(self) -> None:
        """Populate calls_to and called_by for all functions."""
        func_starts = set(self.functions.keys())

        for func in self.functions.values():
            insns = self.engine.get_instructions_in_range(func.start, func.end)
            callees = set()
            for insn in insns:
                if insn.call_target is not None:
                    callees.add(insn.call_target)

            func.calls_to = sorted(callees)

            for callee_addr in callees:
                callee = self.functions.get(callee_addr)
                if callee is not None:
                    callee.called_by.append(func.start)

        # Sort called_by lists
        for func in self.functions.values():
            func.called_by = sorted(set(func.called_by))

    def get_function_at(self, addr: int) -> Optional[Function]:
        """Get the function containing an address."""
        # First check direct match
        if addr in self.functions:
            return self.functions[addr]
        # Search for containing function
        for func in self.functions.values():
            if func.start <= addr < func.end:
                return func
        return None

    def get_functions_in_section(self, section_name: str) -> List[Function]:
        """Get all functions in a section, sorted by address."""
        return sorted(
            [f for f in self.functions.values() if f.section == section_name],
            key=lambda f: f.start
        )

    def summary(self) -> dict:
        """Return summary statistics."""
        by_method: Dict[str, int] = {}
        by_section: Dict[str, int] = {}
        total_insns = 0
        with_prologue = 0

        for func in self.functions.values():
            by_method[func.detection_method] = by_method.get(
                func.detection_method, 0) + 1
            by_section[func.section] = by_section.get(func.section, 0) + 1
            total_insns += func.num_instructions
            if func.has_prologue:
                with_prologue += 1

        return {
            "total_functions": len(self.functions),
            "total_instructions_in_functions": total_insns,
            "with_prologue": with_prologue,
            "by_detection_method": by_method,
            "by_section": by_section,
        }
