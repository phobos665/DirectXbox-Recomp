"""A compare must survive what writes no flag, and a carry must be declared.

An instruction missing from _EFLAGS_PRESERVE made the tracker forget the
compare before it. The branch after it then read `_flags`, which nothing
assigns, so `cmp eax, ecx; rdtsc; jl` never jumped.

And a carry that reaches its reader along a jump came out as `_cf` used but not
declared: that file did not compile.

tools/conformance checks the values against the processor; these are the parts
it cannot see, because it lifts one straight-line snippet at a time.
"""
import shutil
import subprocess
import sys

import pytest

from tools.recomp import config
from tools.recomp.disasm import BasicBlock, Disassembler
from tools.recomp.lifter import Lifter, lift_basic_block
from tools.recomp.translator import FunctionTranslator

BASE = 0x10000


def _translate(code):
    image = bytes.fromhex(code)
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="flag-tracking")
    db = {BASE: {"start": hex(BASE), "end": BASE + len(image), "_addr": BASE,
                 "size": len(image)}}
    return FunctionTranslator(image, db).translate_function(BASE, db[BASE])


def _insns(code):
    raw = bytes.fromhex(code)
    return Disassembler().disassemble_function(raw, BASE, BASE + len(raw))


@pytest.mark.parametrize("name, code", [
    ("rdtsc", "0f31"), ("cpuid", "0fa2"), ("xlatb", "d7"),
    ("in al, dx", "ec"), ("out dx, al", "ee"),
    ("lfence", "0faee8"), ("mfence", "0faef0"), ("sfence", "0faef8"),
    ("prefetchnta [eax]", "0f1800"), ("movntps [eax], xmm0", "0f2b00"),
    ("cvtpi2ps xmm0, mm0", "0f2ac0"), ("xorpd xmm0, xmm1", "660f57c1"),
])
def test_an_instruction_that_writes_no_flag_keeps_the_compare(name, code):
    # cmp eax, ecx; <name>; jl +1; ret; ret
    text = _translate("39c8" + code + "7c01c3c3")
    assert "CMP_L(_fas, _fbs)" in text, text


@pytest.mark.parametrize("first, reader", [
    ("01c8", "72f3"),       # add eax, ecx ... jb
    ("d1e0", "7cf3"),       # shl eax, 1 ... jl
    ("a690", "72f3"),       # cmpsb; nop ... jb
])
def test_a_carry_that_arrives_along_a_jump_is_declared(first, reader):
    # <first>; jmp L; M: cmp edx, 5; je E; mov edx, 1; ret; L: <reader> M; E: ret
    text = _translate(first + "eb0b" "83fa05" "7408" "ba01000000" "c3" + reader + "c3")
    assert text.count("int _cf =") == 1, text
    assert text.count("_cf =") >= 2, text       # and written, not only declared


def test_a_carry_only_instruction_keeps_the_compare_across_a_block():
    # cmp eax, ecx; stc; jmp +0; jbe +1; ret; ret
    text = _translate("39c8" "f9" "eb00" "7601" "c3" "c3")
    assert "_cf = 1" in text, text
    assert "(_cf || " in text and "_fa" in text.split("(_cf || ")[1][:30], text


def test_a_join_of_two_carry_only_edges_reads_no_placeholder():
    # test edx, edx; je B; cmp eax, ecx; bt esi, 3; jmp J;
    # B: cmp eax, ebx; bt edi, 5;  J: jb +1; ret; ret
    text = _translate("85d2" "7408" "39c8" "0fbae603" "eb06"
                      "39d8" "0fbae705" "7201" "c3" "c3")
    assert "if (_flags" not in text, text
    assert text.count("CF = bit") == 2, text


def test_a_rotate_does_not_answer_a_signed_condition():
    # A rotate by one changes OF, which nothing models: cmp; rol eax, 1; jl.
    lifter = Lifter()
    lifter.needs_cf = True
    out, state = lift_basic_block(
        lifter, BasicBlock(start=BASE, instructions=_insns("39c8" "d1c0" "7c00")))
    assert state[0] == "__cf_of"
    assert "CMP_L" not in "\n".join(out)


def test_a_rotate_by_zero_writes_no_flag():
    _, state = lift_basic_block(
        Lifter(), BasicBlock(start=BASE, instructions=_insns("39c8" "c1c000")))
    assert state[0] == "cmp"


def test_an_f3_prefix_is_ignored_as_on_the_pentium_iii():
    # rep bsf eax, ecx; rep bsr eax, ecx; rep nop: tzcnt, lzcnt and pause to a
    # newer CPU.
    assert [i.mnemonic for i in _insns("f30fbcc1" "f30fbdc1" "f390")] == [
        "bsf", "bsr", "nop"]


def test_a_word_immediate_push_moves_esp_by_two():
    # push word 5; push word 1234h; push 5
    insns = _insns("666a05" "66683412" "6a05")
    out = ["\n".join(Lifter().lift_instruction(i)) for i in insns]
    assert "esp -= 2" in out[0] and "esp -= 2" in out[1], out
    assert "PUSH32" in out[2], out


@pytest.mark.parametrize("code, name", [("f36d", "rep insd"), ("f36e", "rep outsb")])
def test_repeated_port_strings_are_reported(code, name):
    lifter = Lifter()
    out = "\n".join(lifter.lift_instruction(_insns(code)[0]))
    assert "RECOMP_UNIMPL" in out
    assert name in lifter.unimplemented


THREADS = r"""
#include "recomp_types.h"
#include <pthread.h>
#include <stdio.h>

ptrdiff_t g_xbox_mem_offset;
static _Alignas(16) uint8_t g_guest[64];

static void *worker(void *arg)
{
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0, _fa = 0, _fb = 0;
    int32_t _fas = 0, _fbs = 0;
    int _cf = 0;
    for (int n = 0; n < 50001; n++) {
%s
    }
    (void)_fa; (void)_fb; (void)_fas; (void)_fbs; (void)_cf;
    (void)eax; (void)ebx; (void)edx;
    return arg;
}

int main(void)
{
    pthread_t t[4];
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)g_guest;
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, worker, NULL);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    printf("%%u %%u %%u %%u %%u\n", MEM32(0), MEM16(4), MEM8(8), MEM32(12), MEM32(16));
    return 0;
}
"""


@pytest.mark.skipif(sys.platform == "win32", reason="the program uses pthreads")
@pytest.mark.skipif(not (shutil.which("cc") or shutil.which("gcc")),
                    reason="no C compiler")
def test_no_locked_update_is_lost_between_threads(tmp_path):
    from pathlib import Path
    # clc; lock adc [ecx], 1; mov eax, 3; lock xadd [ecx+4], ax;
    # mov dl, 5; lock xadd [ecx+8], dl; lock btc [ecx+12], 5;
    # lock not dword [ecx+16]
    code = ("f8" "f0831101" "b803000000" "f0660fc14104"
            "b205" "f00fc05108" "f00fba790c05" "f0f75110")
    lifter = Lifter()
    lifter.needs_cf = True
    body = "\n".join(s for i in _insns(code) for s in lifter.lift_instruction(i))
    assert lifter.unimplemented == {}
    src, exe = tmp_path / "t.c", tmp_path / "t"
    src.write_text(THREADS % body, encoding="utf-8")
    subprocess.run([shutil.which("cc") or shutil.which("gcc"), "-O1", "-w",
                    "-I", str(Path(__file__).parents[2] / "templates" / "runtime"),
                    "-o", str(exe), str(src), "-pthread", "-lm"], check=True)
    out = subprocess.run([str(exe)], check=True, capture_output=True,
                         text=True, timeout=120).stdout
    # Four threads, 50001 rounds each; an even number of flips each way.
    assert out.split() == ["200004", str(600012 & 0xFFFF), str(1000020 & 0xFF),
                           "0", "0"]
