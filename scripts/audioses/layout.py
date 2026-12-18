"""Compare the four object fields used by ArcRecovery. Never execute the input."""

from collections import deque
from dataclasses import dataclass
import struct

from iced_x86 import (Decoder, FlowControl as Flow, InstructionInfoFactory,
                      MemorySizeExt, Mnemonic as M, OpAccess, OpKind as K,
                      Register as R, RegisterExt)

from symbols import method


@dataclass(frozen=True)
class Layout:
    parent: int
    format: int
    share_mode: int
    activity: int | None


_VOLATILE = (R.RAX, R.RCX, R.RDX, R.R8, R.R9, R.R10, R.R11)
_WRITES = (OpAccess.WRITE, OpAccess.COND_WRITE, OpAccess.READ_WRITE, OpAccess.READ_COND_WRITE)
_CALLS = (Flow.CALL, Flow.INDIRECT_CALL)


def _path(i, state):
    # A tuple is a field path rooted at the render interface. The final
    # displacement is still an address, e.g. (parent, mode) for a comparison.
    base = state.get(i.memory_base)
    if base and not i.memory_index and i.memory_displacement < 4096:
        return (*base[:-1], base[-1] + i.memory_displacement)
    return ()


def _aliases(ins):
    """Propagate only unambiguous aliases of the x64 'this' argument."""
    factory = InstructionInfoFactory()
    by_ip = {i.ip: i for i in ins}
    work = deque([ins[0].ip])
    states = {ins[0].ip: {R.RCX: (0,)}}
    while work:
        ip = work.popleft()
        i, before = by_ip[ip], states[ip]
        after = before.copy()
        for reg in factory.info(i).used_registers():
            if reg.access in _WRITES and RegisterExt.is_gpr(reg.register):
                after.pop(RegisterExt.full_register(reg.register), None)
        if i.flow_control in _CALLS:
            for reg in _VOLATILE:
                after.pop(reg, None)
        if i.op0_kind == K.REGISTER and RegisterExt.is_gpr64(i.op0_register):
            path = ()
            if i.mnemonic == M.MOV and i.op1_kind == K.REGISTER:
                path = before.get(i.op1_register, ())
            elif i.op1_kind == K.MEMORY and i.mnemonic in (M.MOV, M.LEA):
                path = _path(i, before)
                if path and i.mnemonic == M.MOV:
                    path = (*path, 0)
            if path and len(path) <= 3:
                after[i.op0_register] = path

        successors = []
        if i.flow_control in (Flow.NEXT, Flow.CONDITIONAL_BRANCH, *_CALLS):
            successors.append(i.next_ip)
        if i.flow_control in (Flow.CONDITIONAL_BRANCH, Flow.UNCONDITIONAL_BRANCH):
            successors.append(i.near_branch_target)
        for dest in successors:
            if dest not in by_ip:
                continue
            old = states.get(dest)
            common = after if old is None else {k: v for k, v in old.items() if after.get(k) == v}
            if common != old:
                states[dest] = common
                work.append(dest)
    return states


def _multiplies(ins, pos):
    dest = ins[pos].op0_register
    for i in ins[pos + 1:pos + 3]:
        if i.mnemonic == M.IMUL:
            return i.op_count == 2 and i.op0_register == dest
        if (i.mnemonic != M.MOV or i.op0_kind != K.REGISTER
                or RegisterExt.full_register(i.op0_register) == RegisterExt.full_register(dest)):
            break
    return False


def evidence(ins, activity_imports):
    if not ins or any(i.is_invalid for i in ins):
        raise ValueError("invalid method body")
    states = _aliases(ins)
    formats, comparisons, exclusive, activity = set(), set(), set(), set()
    for pos, i in enumerate(ins):
        if i.ip not in states:
            continue
        path = _path(i, states[i.ip])
        if len(path) != 2:
            continue
        size = MemorySizeExt.size(i.memory_size)
        # Bytes needed = frames * WAVEFORMATEX::nBlockAlign.
        if (i.mnemonic == M.MOVZX and i.op1_kind == K.MEMORY and size == 2 and path[1] == 12
                and _multiplies(ins, pos)):
            formats.add(path[0])
        # AUDCLNT_SHAREMODE_EXCLUSIVE == 1. One method can keep 1 in a register.
        if i.mnemonic == M.CMP and i.op0_kind == K.MEMORY and size == 4:
            if i.op1_kind in (K.IMMEDIATE8TO32, K.IMMEDIATE32) and i.immediate(1) == 1:
                exclusive.add(path)
                comparisons.add(path)
            elif i.op1_kind == K.REGISTER:
                comparisons.add(path)
        # GUID copied from the client immediately before EventActivityIdControl.
        if i.op1_kind == K.MEMORY and size == 16 and i.mnemonic in (M.MOVUPS, M.MOVDQU, M.MOVAPS):
            for j in ins[pos + 1:pos + 13]:
                if j.flow_control != Flow.NEXT:
                    if (j.flow_control == Flow.INDIRECT_CALL and j.is_ip_rel_memory_operand
                            and j.ip_rel_memory_address in activity_imports):
                        activity.add(path)
                    break
    return formats, comparisons, exclusive, activity


def _one(options, label):
    if len(options) != 1:
        raise ValueError(f"{label}: expected one candidate, found {len(options)}")
    return next(iter(options))


def combine(get, release):
    gf, gc, ge, ga = get
    rf, rc, re, ra = release
    fmt = _one(gf, "GetBuffer format")
    if fmt != _one(rf, "ReleaseBuffer format"):
        raise ValueError("format disagreement")
    parent, mode = _one((gc & rc) & (ge | re), "parent and share mode")
    if ge and re and ge != re:
        raise ValueError("share mode disagreement")
    activity = None
    if ga or ra:
        if ga != ra:
            raise ValueError("activity disagreement")
        owner, activity = _one(ga, "activity")
        if owner != parent:
            raise ValueError("activity owner disagreement")
    if (not parent or not fmt or not mode or parent == fmt or parent % 8 or fmt % 8 or mode % 4
            or activity is not None and (not activity or activity < mode + 4 and mode < activity + 16)):
        raise ValueError("invalid or overlapping candidate fields")
    return Layout(parent, fmt, mode, activity)


def analyze_build(pe, symbols):
    imports = symbols.get(b"__imp_EventActivityIdControl", set())
    methods = []
    for name in (b"GetBuffer", b"ReleaseBuffer"):
        prefix = b"?" + name + b"@CAudioRenderClient@@"
        methods.append(_one({r for s, values in symbols.items() if s.startswith(prefix)
                             for r in values}, name.decode()))

    # Public PDBs for older versions can omit the vtable names. Cross-check
    # the consecutive methods in the image regardless of symbol availability.
    pair = struct.pack("<QQ", *(pe.OPTIONAL_HEADER.ImageBase + r for r in methods))
    tables = set()
    for section in pe.sections:
        if section.Name.rstrip(b"\0") == b".rdata" and not section.IMAGE_SCN_MEM_WRITE:
            data = section.get_data()
            pos = data.find(pair, 24)
            while pos >= 0:
                if pos % 8 == 0:
                    tables.add(section.VirtualAddress + pos - 24)
                pos = data.find(pair, pos + 1)
    table = _one(tables, "render method pair")
    named = symbols.get(b"??_7CAudioRenderClient@@6BIAudioRenderClient@@@")
    if named and named != {table}:
        raise ValueError("render vtable disagreement")
    layout = combine(*(evidence(list(Decoder(64, method(pe, r), ip=r)), imports) for r in methods))
    return layout, methods, table


def analyze(pe, symbols):
    return analyze_build(pe, symbols)[0]


def table_symbols(symbols):
    return {
        "render": symbols.get(b"??_7CAudioRenderClient@@6BIAudioRenderClient@@@", set()),
        "inspectable": symbols.get(b"??_7CAudioClient@@6BIInspectable@@@", set()),
        "client": {r for name, values in symbols.items() if name.startswith(b"??_7CAudioClient@@")
                   and b"UIAudioClient3@@UIAudioClient2@@UIAudioClient@@" in name for r in values},
    }


def named_tables(symbols):
    """Track name availability separately from field layout, never infer missing names."""
    return [name for name, values in table_symbols(symbols).items() if values]
