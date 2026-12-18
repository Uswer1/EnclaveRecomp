"""Shared definitions for the x86 translator modules (avoids import cycles)."""

REG32 = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]


class Unsupported(Exception):
    """Raised when an instruction has no translation (recorded in coverage)."""


def g(reg_index):
    return "cpu->" + REG32[reg_index]
