"""Rewrites of a function's finished C."""
import re

STACK_ACCESS = re.compile(r'\b(rd|wr)(8|16|32|64|f|d|x)\(\(uint32_t\)\(C\.e(sp|bp)\b')


def plain_stack_accesses(body):
    """Stack accesses (esp or ebp based) are thread-private: they use the plain accessors (rds*/wrs*). Everything
    else uses the x86-ordered ones of rt.h (with RT_TSO)."""
    return STACK_ACCESS.sub(r'\1s\2((uint32_t)(C.e\3', body)
