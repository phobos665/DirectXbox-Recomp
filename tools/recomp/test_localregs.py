"""Lifted functions work on locals (localregs.py): what is rewritten, and
what is left alone.

That the rewritten code still computes what the guest code does is what
tools/conformance checks; it lifts through the same pass.
"""

import os
import unittest
from unittest import mock

from . import localregs


def _function(*body):
    return "\n".join(["/**", " * sub_00011000: eax, esi", " */",
                      "void sub_00011000(void)", "{",
                      *("    " + ln for ln in body), "}", ""])


def _body(code):
    """The lines of the function after the generated macros."""
    lines = code.split("\n")
    at = next(i for i, ln in enumerate(lines) if "#define rc_return" in ln)
    while lines[at].endswith("\\"):
        at += 1
    end = next(i for i, ln in enumerate(lines) if "#undef rc_call" in ln)
    return [ln.strip() for ln in lines[at + 1:end]]


def _macro(code, name):
    lines = code.split("\n")
    at = next(i for i, ln in enumerate(lines) if f"#define {name}" in ln)
    out = []
    while True:
        out.append(lines[at].rstrip("\\").strip())
        if not lines[at].endswith("\\"):
            return " ".join(out)
        at += 1


class LocalRegistersTest(unittest.TestCase):

    def test_registers_become_locals(self):
        out = localregs.localize(_function(
            "PUSH32(esp, esi);", "eax = MEM32(esi + 4);",
            "xmm0 = XMM_SCALAR(MEMF(eax));", "SET_LO8(eax, LO8(ecx));"))
        self.assertEqual(_body(out), [
            "PUSH32(l_esp, l_esi);", "l_eax = MEM32(l_esi + 4);",
            "l_xmm0 = XMM_SCALAR(MEMF(l_eax));",
            "SET_LO8(l_eax, LO8(l_ecx));", "rc_return;"])
        self.assertIn("uint32_t l_eax = g_eax, l_ecx = g_ecx, l_esp = g_esp, "
                      "l_esi = g_esi;", out)
        self.assertIn("RecompXmm l_xmm0 = g_xmm0;", out)

    def test_comments_and_strings_keep_the_guest_names(self):
        out = localregs.localize(_function(
            'eax = 1; /* mov eax, ecx */',
            'RECOMP_UNIMPL("rcpss xmm0, eax", 0x1u); /* TODO: eax */'))
        self.assertEqual(_body(out)[:2], [
            'l_eax = 1; /* mov eax, ecx */',
            'RECOMP_UNIMPL("rcpss xmm0, eax", 0x1u); /* TODO: eax */'])
        self.assertNotIn("l_ecx", out)

    def test_a_call_puts_the_registers_back_and_takes_them_again(self):
        out = localregs.localize(_function(
            "eax = esi;",
            "PUSH32(esp, 0x5u); RECOMP_ABI_CALL_POP(0x1u, sub_00012000, 4u);"
            " /* call */"))
        self.assertEqual(_body(out)[1],
                         "PUSH32(l_esp, 0x5u); rc_call(RECOMP_ABI_CALL_POP("
                         "0x1u, sub_00012000, 4u)); /* call */")
        self.assertEqual(
            _macro(out, "rc_call"),
            "#define rc_call(...) do { g_eax = l_eax; g_esp = l_esp; "
            "__VA_ARGS__; l_eax = g_eax; l_esp = g_esp; l_esi = g_esi; "
            "} while (0)")

    def test_every_call_on_a_line(self):
        # What a guarded indirect call site looks like, and a hook.
        out = localregs.localize(_function(
            "{ uint32_t _icall_esp = g_esp;",
            "if (_t == 0x1u) { RECOMP_ICALL_GUARD_HIT(); RECOMP_ABI_CALL(0x1u,"
            " sub_A); } else { RECOMP_ICALL_GUARD_MISS(); "
            "RECOMP_ICALL_SAFE_AT(_t, _icall_esp, 0x2u); } }",
            "g_ebp = ebp; RECOMP_GUEST_HOOK(0x3u); ebp = g_ebp;"))
        self.assertEqual(_body(out)[:3], [
            "{ uint32_t _icall_esp = l_esp;",
            "if (_t == 0x1u) { RECOMP_ICALL_GUARD_HIT(); rc_call("
            "RECOMP_ABI_CALL(0x1u, sub_A)); } else { RECOMP_ICALL_GUARD_MISS();"
            " rc_call(RECOMP_ICALL_SAFE_AT(_t, _icall_esp, 0x2u)); } }",
            "g_ebp = ebp; rc_call(RECOMP_GUEST_HOOK(0x3u)); ebp = g_ebp;"])

    def test_a_tail_call_returns_with_what_its_callee_left(self):
        out = localregs.localize(_function(
            "if (eax) { g_seh_ebp = ebp; sub_00012000(); return; }",
            "RECOMP_ITAIL(MEM32(eax + 8)); return;", "esp += 4; return;"))
        self.assertEqual(_body(out)[:3], [
            "if (l_eax) { g_seh_ebp = ebp; rc_call(sub_00012000()); return; }",
            "rc_call(RECOMP_ITAIL(MEM32(l_eax + 8))); return;",
            "l_esp += 4; rc_return;"])

    def test_a_guest_function_named_like_a_helper_is_a_call(self):
        for name in ("CMP_guest", "XMM_load", "memcpy", "fabs"):
            out = localregs.localize(_function(
                f"eax = 1; g_seh_ebp = ebp; {name}(); return;"))
            self.assertEqual(
                _body(out)[0], "l_eax = 1; g_seh_ebp = ebp; "
                f"rc_call({name}()); return;")
        out = localregs.localize(_function(
            "fp_top() = eax; fp_pop(); RECOMP_BACKEDGE();"))
        self.assertEqual(_body(out)[0],
                         "fp_top() = l_eax; fp_pop(); RECOMP_BACKEDGE();")

    def test_a_function_it_does_not_understand_is_left_alone(self):
        for line in ("int _v = setjmp(*recomp_setjmp_slot(MEM32(esp)));",
                     "PUSH32(esp, recomp_eflags_push());",
                     "recomp_debug_service(0x1u); eax = 0;",
                     "if (RECOMP_CXX_SETJMP(_cxf->jb)) { eax = 0; }",
                     "g_eax = 0; eax = 1;"):
            code = _function(line, "return;")
            self.assertEqual(localregs.localize(code), code)
        # Two functions in one text: a try block's body and its wrapper.
        code = _function("eax = 0;") + _function("eax = 1;")
        self.assertEqual(localregs.localize(code), code)
        # No register at all.
        code = _function("return;")
        self.assertEqual(localregs.localize(code), code)

    def test_what_counts_as_written(self):
        for text in ("eax = 1;", "eax += 2;", "eax <<= 3;", "eax++;", "--eax;",
                     "POP32(esp, eax);", "SET_LO8(eax, 1);", "f(&eax);",
                     "eax.f[0] = 1;", "XMM_LOAD_LOW(eax, 4);",
                     "POP32(esp, (eax));"):
            self.assertTrue(localregs._written("eax", text), text)
        for text in ("ecx = eax;", "if (eax == 1) ;", "if (eax <= ecx) ;",
                     "PUSH32(esp, MEM32(eax + 4));", "ecx = eax.u[0];"):
            self.assertFalse(localregs._written("eax", text), text)

    def test_the_x87_macros_are_left_alone(self):
        macro = ["#define fp_push(v) do { double _v = (v); \\",
                 "    g_fp_top = 1; } while (0)"]
        out = localregs.localize(_function(
            *macro, "fp_push(MEMF(eax));", "#undef fp_push"))
        self.assertEqual(_body(out), [
            macro[0], macro[1].strip(), "fp_push(MEMF(l_eax));",
            "#undef fp_push", "rc_return;"])

    def test_it_can_be_switched_off(self):
        code = _function("eax = 1;")
        with mock.patch.dict(os.environ, {"RECOMP_LOCAL_REGS": "0"}):
            self.assertEqual(localregs.finish(code), code)
        with mock.patch.dict(os.environ, clear=True):
            self.assertIn("l_eax = 1;", localregs.finish(code))
        self.assertIsNone(localregs.finish(None))


if __name__ == "__main__":
    unittest.main()
