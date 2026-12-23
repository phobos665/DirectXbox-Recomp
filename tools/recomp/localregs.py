"""Keep a lifted function's guest registers in C locals.

The guest registers are thread-local globals (recomp_cpu.h,
recomp_types_simd.h), because a value made in one lifted function is read in
the next. Between two calls nothing else can see them, but the C compiler
cannot know that, so every `esi = eax` was a load and a store of memory, and a
chain of SSE arithmetic went through memory at each step.

So a lifted function works on locals: it copies the registers it uses out of
the globals on entry, puts them back before anything that may read them (a
call, a guest hook, a return) and copies them out again afterwards.
localize() rewrites the C text of one finished function to do that:

    eax = MEM32(esi);                 l_eax = MEM32(l_esi);
    RECOMP_ABI_CALL(0x..u, sub_X);    rc_call(RECOMP_ABI_CALL(0x..u, sub_X));
    return;                           rc_return;

with rc_call and rc_return defined at the top of each function for the
registers it uses, and undefined at its end.

It only rewrites what it understands. A function that uses any identifier as
a function that is not listed below as one that leaves the registers alone (the
setjmp and C++ catch machinery, pushfd, a service trap...) is returned as it
was, working on the globals; the two kinds mix freely.

A crash report and a watchpoint (RECOMP_WATCH_WRITE) read the globals, so with
this on their registers and guest stack are the ones of the last call rather
than of the instruction. Lift with RECOMP_LOCAL_REGS=0 in the environment to
get them exact. Lifting a single function to look at it is never rewritten.
"""

import os
import re

_INT = ("eax", "ecx", "edx", "esp", "ebx", "esi", "edi")
_XMM = tuple("xmm%d" % i for i in range(8))
REGISTERS = _INT + _XMM

# Macros and functions that neither read nor write a guest register, other
# than the ones named in their arguments.
_PLAIN = re.compile(
    r"(?:S?MEM(?:8|16|32|64|F|D)|XBOX_PTR|CMP_\w+|TEST_\w+|XMM_\w+|MMX_\w+"
    r"|SET_(?:LO8|HI8|LO16)|LO8|HI8|LO16|[SZ]X(?:8|16)|PUSH32|POP32|BSWAP32"
    r"|RO[LR](?:8|16|32)|RC_ROT|fp_(?:push|pop|top|st|st1)"
    r"|RECOMP_(?:BACKEDGE|FP_PC|FCMP|FCMP_CC|PARITY8|DF_STEP|DIV_CHECK"
    r"|IDIV_CHECK|ATOMIC_\w+|UNIMPL|UNLIKELY|ICALL_GUARD_HIT|ICALL_GUARD_MISS)"
    r"|recomp_(?:cvtt?s[sd]2si|fist|frndint|fxam|f80_load|f80_store"
    r"|int3_reached)"
    r"|xbox_ReadTimeStampCounter|memcpy|memset"
    r"|fabs|sqrtf?|sin|cos|tan|atan2?|log2|exp2|pow|fmod|ldexp"
    r"|if|for|while|switch|return|sizeof|u?int(?:8|16|32|64)_t|float|double"
    r"|int|uintptr_t)\Z")

# The ones of those that take no arguments. Any other name with an empty ()
# is a lifted function (they all are void(void)), whatever it is called: a
# guest symbol may well be named like one of the above.
_PLAIN_NO_ARGS = frozenset((
    "fp_pop", "fp_top", "fp_st1", "XMM_ZERO", "MMX_ZERO",
    "RECOMP_BACKEDGE", "RECOMP_ICALL_GUARD_HIT", "RECOMP_ICALL_GUARD_MISS",
    "xbox_ReadTimeStampCounter"))

# Guest code runs here.
_CALL_MACRO = re.compile(
    r"RECOMP_(?:ABI_CALL(?:_POP)?|ICALL(?:_SAFE(?:_AT)?(?:_CC)?)?|ITAIL"
    r"|GUEST_HOOK)\Z")

# Comments and string literals, which are left alone; then identifiers.
_TOKEN = re.compile(r"/\*.*?\*/|\"(?:[^\"\\]|\\.)*\"|(?<![\w.])[A-Za-z_]\w*")
_REG_USE = re.compile(r"\b(?:%s)\b" % "|".join(REGISTERS))
# The globals by their own names. g_esp is the only one the lifter writes
# (_fixup_icall_esp_save); it is the register, so it becomes the local too.
_GLOBAL_USE = re.compile(r"\bg_(?:%s)\b" % "|".join(
    r for r in REGISTERS if r != "esp"))
_STRIP = re.compile(r"/\*.*?\*/|\"(?:[^\"\\]|\\.)*\"")


class _Unknown(Exception):
    """Something in the function this does not know to be safe."""


def enabled():
    return os.environ.get("RECOMP_LOCAL_REGS", "1") != "0"


def finish(code):
    """A lifted function's C text (or None) as the build gets it."""
    return localize(code) if code and enabled() else code


def _close_paren(text, i):
    """Index of the ')' that closes the '(' at text[i]."""
    depth = 0
    for k in range(i, len(text)):
        if text[k] == "(":
            depth += 1
        elif text[k] == ")":
            depth -= 1
            if depth == 0:
                return k
    raise _Unknown(text)


def _written(reg, text):
    """Whether `text` may assign `reg`. Errs toward yes, which only costs a
    store: any first or last macro argument counts as assigned."""
    r = r"\b%s\b(?:\.\w+\[[^\]]*\])?" % reg
    return re.search(
        r + r"\s*(?:=(?!=)|[-+*/%&|^]=|<<=|>>=|\+\+|--)"
        r"|(?:\+\+|--|&)\s*\(?\s*" + r +
        r"|\w\(\s*\(?\s*" + r + r"\s*\)?\s*,"
        r"|,\s*\(?\s*" + r + r"\s*\)", text) is not None


def _rewrite(line):
    """One line of a function body, with locals for registers and its calls
    and returns wrapped."""
    out, pos = [], 0
    while True:
        m = _TOKEN.search(line, pos)
        if not m:
            out.append(line[pos:])
            return "".join(out)
        out.append(line[pos:m.start()])
        tok, pos = m.group(), m.end()
        if tok[0] in "/\"":
            out.append(tok)
            continue
        if tok in REGISTERS or tok == "g_esp":
            out.append("l_" + (tok[2:] if tok == "g_esp" else tok))
            continue
        if tok == "return" and line[pos:pos + 1] == ";":
            out.append("rc_return")
            continue
        if line[pos:pos + 1] != "(":
            out.append(tok)
            continue
        no_args = line[pos:pos + 2] == "()"
        if _CALL_MACRO.match(tok) or (no_args and tok not in _PLAIN_NO_ARGS):
            end = _close_paren(line, pos)
            if line[end + 1:end + 2] != ";":
                raise _Unknown(line)
            call = tok + _rewrite(line[pos:end + 1])
            out.append("rc_call(" + call + ")")
            pos = end + 1
            # A tail call leaves the registers as its callee did.
            if line.startswith("; return;", pos):
                out.append("; return;")
                pos += len("; return;")
            continue
        if not _PLAIN.match(tok):
            raise _Unknown(tok)
        out.append(tok)


def _macro(head, parts):
    """`#define head do { parts } while (0)`, wrapped at 78 columns."""
    lines, cur = [], "    #define %s do {" % head
    for part in list(parts) + ["} while (0)"]:
        if len(cur) + 1 + len(part) > 76:
            lines.append(cur + " \\")
            cur = "        " + part
        else:
            cur += " " + part
    lines.append(cur)
    return lines


def localize(code):
    """`code` (the C text of one lifted function) working on locals, or
    unchanged where that is not known to be safe."""
    lines = code.split("\n")
    opens = [i for i, ln in enumerate(lines) if ln == "{"]
    closes = [i for i, ln in enumerate(lines) if ln == "}"]
    if len(opens) != 1 or len(closes) != 1 or closes[0] < opens[0]:
        return code
    start, stop = opens[0] + 1, closes[0]
    body = lines[start:stop]
    text = _STRIP.sub(" ", "\n".join(body))
    if _GLOBAL_USE.search(text):
        return code
    found = set(_REG_USE.findall(text))
    if re.search(r"\bg_esp\b", text):
        found.add("esp")
    used = [r for r in REGISTERS if r in found]
    if not used:
        return code
    try:
        # A preprocessor line is one of the x87 stack macros' (which name no
        # register); their continuation lines go through like any other.
        new = [ln if ln.lstrip().startswith("#") or ln.endswith("\\")
               else _rewrite(ln) for ln in body]
    except _Unknown:
        return code

    put = ["g_%s = l_%s;" % (r, r) for r in used
           if r == "esp" or _written(r, text)]
    get = ["l_%s = g_%s;" % (r, r) for r in used]
    ints = [r for r in used if r in _INT]
    xmms = [r for r in used if r in _XMM]
    head = []
    if ints:
        head.append("    uint32_t %s;" % ", ".join(
            "l_%s = g_%s" % (r, r) for r in ints))
    if xmms:
        head.append("    RecompXmm %s;" % ", ".join(
            "l_%s = g_%s" % (r, r) for r in xmms))
    head += _macro("rc_call(...)", put + ["__VA_ARGS__;"] + get)
    head += _macro("rc_return", put + ["return;"])
    tail = ["    rc_return;", "    #undef rc_call", "    #undef rc_return"]
    return "\n".join(lines[:start] + head + new + tail + lines[stop:])
