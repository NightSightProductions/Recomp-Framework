"""IR -> C. An instruction's statements become one C block: { uint32_t a = ...; ... }; an If, a While and a Break
become C's if, while and break.

How the guest state is spelled is the target's business. A target is an object with:
  register_value(register)            the C value of a Register
  register_store(register, value)     a statement storing the C value in it (8/16-bit parts keep the rest)
  address(address, with_segment)      the C value of an Address (with_segment=False: lea)
  memory_load(memory, address)        the C value of a Memory (of its kind) at the C address
  memory_store(memory, address, value)
  xmm(number)                         the C lvalue of an XMM register (an XMM union)
  mm(number)                          the C lvalue (a uint64_t) of an MMX register
  mxcsr()                             the C lvalue of MXCSR
  x87_register(index)                 the C lvalue (a double) of ST(index)
  x87_state(part)                     the C lvalue of a part of the x87 state (nodes.X87_STATE)
  x87_push(value), x87_pop()          statements pushing a double on the x87 register stack, and popping it
  x87_round(value)                    the C double of a double rounded as the x87 control word says
  float_to_int32(value, truncated)    the C uint32_t of a float or double converted to a 32-bit integer
  float_to_int64_truncated(value)     the C uint64_t of a double converted to a 64-bit integer, towards 0
  vector_select(mask, a, b)           a's lanes where mask's are all ones, b's where they're zero
  vector_float_to_int32_truncated(value)   the v4i of a v4f converted as cvttps2dq does
  flag_value(name)                    the C value of a flag (0 or 1)
  constant_flag(name)                 0 or 1 for a flag the runtime fixes (no direction flag: always 0), else None
  flag_store(name, value)             a statement setting cf, of, zf or sf
  parity_store(result)                a statement recording the result whose low byte gives PF
  copy(destination, source, count, size), fill(destination, value, count)
                                      statements doing a Copy and a Fill, given the C values of their fields
  atomic_pointer(memory, address)     the C host pointer, to memory's unsigned type, of a Memory at the C address,
                                      for the compiler's __atomic builtins
"""
from .nodes import (AddressOf, AtomicCompareExchange, AtomicUpdate, Break, Const, Copy, Field, Fill, Flag, FloatConst,
                    ForLanes, If, Memory, Mm, Op, Parity, Read, Register, Temp, Shuffle, While, Write, Xmm, Mxcsr,
                    X87Pop, X87Push, X87Register, X87State)
from .nodes import VECTOR_KINDS

UNSIGNED = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
SIGNED = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}
ARITHMETIC = ("+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>")
SIGNED_DIVISION = {"sdiv": "/", "srem": "%"}
# a 128-bit dividend (operands: its high and low halves, then the divisor) -> the C operator, whether it's signed
WIDE_DIVISION = {"div_wide": ("/", False), "rem_wide": ("%", False), "sdiv_wide": ("/", True),
                 "srem_wide": ("%", True)}
CONDITIONS = {"<": "<", "<=": "<=", "==": "==", "!=": "!=", "&&": "&&", "||": "||"}
# the C types of temps that aren't unsigned integers (see nodes.py for the kinds)
C_TYPES = {"f": "float", "d": "double", "x": "XMM"}
SQUARE_ROOT = {"f": "sqrtf", "d": "sqrt"}
# the double functions round floats too (exactly)
ROUNDINGS = ("nearbyint", "floor", "ceil", "trunc")
# operators on doubles that are C's math functions
DOUBLE_FUNCTIONS = {"abs": "fabs", "sin": "sin", "cos": "cos", "tan": "tan", "exp2": "exp2", "log2": "log2",
                    "atan2": "atan2", "fmod": "fmod", "remainder": "remainder"}
FLOAT_TESTS = ("signbit", "isinf")
# bit operators -> the compiler builtins for a 32-bit and a 64-bit operand (ctz and clz of 0 are undefined)
BIT_BUILTINS = {"ctz": {4: "__builtin_ctz", 8: "__builtin_ctzll"},
                "clz": {4: "__builtin_clz", 8: "__builtin_clzll"},
                "popcount": {4: "__builtin_popcount", 8: "__builtin_popcountll"},
                "bswap": {4: "__builtin_bswap32", 8: "__builtin_bswap64"}}
# AtomicUpdate's operators -> the compiler's builtin; all are sequentially consistent, like a locked x86 access
ATOMIC_BUILTINS = {"+": "__atomic_fetch_add", "-": "__atomic_fetch_sub", "&": "__atomic_fetch_and",
                   "|": "__atomic_fetch_or", "^": "__atomic_fetch_xor", "exchange": "__atomic_exchange_n"}
# cpu32.h's vector types
VECTOR_TYPES = {"vb": "v16b", "vw": "v8w", "vu": "v4u", "vq": "v2q", "vc": "v16c", "vh": "v8h", "vi": "v4i",
                "vl": "v2l", "vf": "v4f", "vd": "v2d"}


class CEmitter:
    def __init__(self, target):
        self.target = target

    def block(self, statements):
        """The C of one instruction's statements."""
        return "{ " + self.statements(statements, set()) + " }"

    def statements(self, statements, declared):
        """declared: the temps declared so far in this C block."""
        return " ".join(self.statement(statement, declared) for statement in statements)

    def statement(self, write, declared):
        # temps first written in an if's or a while's body are locals of the body
        if isinstance(write, If):
            known = self.known_condition(write.condition)
            if known is not None:
                # only the branch that runs; in a block of its own if it declares temps
                branch = write.body if known else write.otherwise
                text = self.statements(branch, set(declared))
                if any(isinstance(statement, Write) and isinstance(statement.location, Temp) for statement in branch):
                    return "{ %s }" % text
                return text
            body = self.statements(write.body, set(declared))
            text = "if (%s) { %s }" % (self.expression(write.condition), body)
            if write.otherwise:
                text += " else { %s }" % self.statements(write.otherwise, set(declared))
            return text
        if isinstance(write, While):
            body = self.statements(write.body, set(declared))
            return "while (%s) { %s }" % (self.expression(write.condition), body)
        if isinstance(write, ForLanes):
            index = write.index.name
            body = self.statements(write.body, declared | {index})
            return "for (uint32_t %s = 0; %s < %d; %s++) { %s }" % (index, index, write.count, index, body)
        if isinstance(write, Break):
            return "break;"
        if isinstance(write, Copy):
            return self.target.copy(self.expression(write.destination), self.expression(write.source),
                                    self.expression(write.count), write.size)
        if isinstance(write, Fill):
            return self.target.fill(self.expression(write.destination), self.expression(write.value),
                                    self.expression(write.count))
        if isinstance(write, X87Push):
            return self.target.x87_push(self.expression(write.value))
        if isinstance(write, X87Pop):
            return self.target.x87_pop()
        if isinstance(write, AtomicUpdate):
            return self.atomic_update(write, declared)
        if isinstance(write, AtomicCompareExchange):
            return self.atomic_compare_exchange(write, declared)
        location = write.location
        if isinstance(location, Flag) and isinstance(write.value, Parity):
            return self.target.parity_store(self.expression(write.value.result))
        value = self.expression(write.value)
        if isinstance(location, Temp):
            if location.name in declared:
                return "%s = %s;" % (location.name, value)
            declared.add(location.name)
            c_type = C_TYPES.get(location.kind) or UNSIGNED[location.size]
            return "%s %s = %s;" % (c_type, location.name, value)
        if isinstance(location, Register):
            return self.target.register_store(location, value)
        if isinstance(location, (Xmm, Mm, Field, Mxcsr, X87Register, X87State)):
            return "%s = %s;" % (self.read(location), value)
        if isinstance(location, Memory):
            return self.target.memory_store(location, self.target.address(location.address, True), value)
        if isinstance(location, Flag):
            return self.target.flag_store(location.name, value)
        raise ValueError("can't write %r" % (location,))

    def expression(self, node):
        if isinstance(node, Const):
            if node.size == 16:
                return "(XMM){0}"
            if node.size == 8:
                return "0x%xull" % node.value
            if node.size == 4:
                return "0x%xu" % node.value
            return "(%s)0x%xu" % (UNSIGNED[node.size], node.value)
        if isinstance(node, FloatConst):
            # repr gives the shortest decimal that reads back as the same double
            if node.kind == "f":
                return repr(node.value) + "f"
            return repr(node.value)
        if isinstance(node, Read):
            return self.read(node.location)
        if isinstance(node, AddressOf):
            return self.target.address(node.address, False)
        if isinstance(node, Op):
            return self.operation(node)
        if isinstance(node, Shuffle):
            indices = ", ".join(str(index) for index in node.indices)
            return "__builtin_shufflevector(%s, %s, %s)" % (self.expression(node.first), self.expression(node.second),
                                                            indices)
        raise ValueError("can't emit %r" % (node,))

    def atomic_pointer(self, memory):
        return self.target.atomic_pointer(memory, self.target.address(memory.address, True))

    def assign(self, temp, value, declared):
        """A temp set to the C value: declared here when this is its first write in the block."""
        if temp.name in declared:
            return "%s = %s;" % (temp.name, value)
        declared.add(temp.name)
        return "%s %s = %s;" % (UNSIGNED[temp.size], temp.name, value)

    def atomic_update(self, update, declared):
        value = "(%s)(%s)" % (UNSIGNED[update.memory.size], self.expression(update.value))
        call = "%s(%s, %s, __ATOMIC_SEQ_CST)" % (ATOMIC_BUILTINS[update.operator], self.atomic_pointer(update.memory),
                                                 value)
        return self.assign(update.old, call, declared)

    def atomic_compare_exchange(self, exchange, declared):
        new = "(%s)(%s)" % (UNSIGNED[exchange.memory.size], self.expression(exchange.new))
        call = ("__atomic_compare_exchange_n(%s, &%s, %s, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)"
                % (self.atomic_pointer(exchange.memory), exchange.expected.name, new))
        return self.assign(exchange.ok, call, declared)

    def read(self, location):
        if isinstance(location, Temp):
            return location.name
        if isinstance(location, Flag):
            return self.target.flag_value(location.name)
        if isinstance(location, Register):
            return self.target.register_value(location)
        if isinstance(location, Memory):
            return self.target.memory_load(location, self.target.address(location.address, True))
        if isinstance(location, Xmm):
            return self.target.xmm(location.number)
        if isinstance(location, Mm):
            return self.target.mm(location.number)
        if isinstance(location, Mxcsr):
            return self.target.mxcsr()
        if isinstance(location, X87Register):
            return self.target.x87_register(location.index)
        if isinstance(location, X87State):
            return self.target.x87_state(location.part)
        if isinstance(location, Field):
            text = "%s.%s" % (self.read(location.base), location.field)
            if isinstance(location.index, int):
                text += "[%d]" % location.index
            elif location.index is not None:
                text += "[%s]" % self.expression(location.index)
            return text
        raise ValueError("can't read %r" % (location,))

    def operation(self, node):
        if node.kind != "u":
            return self.float_or_vector_operation(node)
        if node.operator in ("to_int32", "to_int32_truncated"):
            return self.target.float_to_int32(self.expression(node.operands[0]),
                                              node.operator == "to_int32_truncated")
        if node.operator == "to_int64_truncated":
            return self.target.float_to_int64_truncated(self.expression(node.operands[0]))
        if node.operator in FLOAT_TESTS:
            return "(%s(%s) != 0)" % (node.operator, self.expression(node.operands[0]))
        c_type = UNSIGNED[node.size]
        operands = [self.expression(operand) for operand in node.operands]
        operator = node.operator
        if operator in ARITHMETIC:
            return "(%s)(%s %s %s)" % (c_type, operands[0], operator, operands[1])
        if operator in SIGNED_DIVISION:
            signed = SIGNED[node.size]
            return "(%s)((%s)%s %s (%s)%s)" % (c_type, signed, operands[0], SIGNED_DIVISION[operator], signed,
                                                operands[1])
        if operator == "sar":
            return "(%s)((%s)%s >> %s)" % (c_type, SIGNED[node.size], operands[0], operands[1])
        if operator == "mul_high":
            return "(uint64_t)(((unsigned __int128)%s * %s) >> 64)" % (operands[0], operands[1])
        if operator == "smul_high":
            return ("(uint64_t)((unsigned __int128)((__int128)(int64_t)%s * (int64_t)%s) >> 64)"
                    % (operands[0], operands[1]))
        if operator in WIDE_DIVISION:
            return self.wide_division(operator, operands)
        if operator == "select":
            known = self.known_condition(node.operands[0])
            if known is not None:
                return operands[1] if known else operands[2]
            return "(%s ? %s : %s)" % tuple(operands)
        if operator == "!":
            return "!%s" % operands[0]
        if operator == "~":
            return "(%s)~%s" % (c_type, operands[0])
        if operator in CONDITIONS:
            return "(%s %s %s)" % (operands[0], CONDITIONS[operator], operands[1])
        if operator == "s<":
            signed = SIGNED[node.operands[0].size]
            return "((%s)%s < (%s)%s)" % (signed, operands[0], signed, operands[1])
        if operator == "bit":
            return "((%s >> %d) & 1)" % (operands[0], node.operands[1].value)
        if operator in BIT_BUILTINS:
            builtin = BIT_BUILTINS[operator][node.operands[0].size]
            return "(%s)%s(%s)" % (c_type, builtin, operands[0])
        if operator in ("zext", "trunc"):
            return "(%s)%s" % (c_type, operands[0])
        if operator == "sext":
            source_size = node.operands[0].size
            return "(%s)(%s)(%s)%s" % (c_type, SIGNED[node.size], SIGNED[source_size], operands[0])
        raise ValueError("unknown operator " + operator)

    @staticmethod
    def wide_division(operator, operands):
        """A 128-bit dividend (its high and low halves) by a 64-bit divisor, the result truncated to 64 bits."""
        c_operator, signed = WIDE_DIVISION[operator]
        high, low, divisor = operands
        dividend = "(((unsigned __int128)%s << 64) | %s)" % (high, low)
        if signed:
            return "(uint64_t)((__int128)%s %s (int64_t)%s)" % (dividend, c_operator, divisor)
        return "(uint64_t)(%s %s %s)" % (dividend, c_operator, divisor)

    def known_condition(self, node):
        """A condition's value when the target fixes it (a flag it doesn't keep, or its negation), else None."""
        if isinstance(node, Read) and isinstance(node.location, Flag):
            return self.target.constant_flag(node.location.name)
        if isinstance(node, Op) and node.operator == "!":
            value = self.known_condition(node.operands[0])
            if value is not None:
                return int(not value)
        return None

    def float_or_vector_operation(self, node):
        """Operators on floats and vectors: the operands have the result's C type already, so there are no casts
        (but for a vector compare's mask)."""
        operands = [self.expression(operand) for operand in node.operands]
        operator = node.operator
        if node.kind in VECTOR_KINDS:
            if operator in CONDITIONS:
                return "(%s)(%s %s %s)" % (VECTOR_TYPES[node.kind], operands[0], operator, operands[1])
            if operator == "select":
                return self.target.vector_select(*operands)
            if operator == "convert":
                return "__builtin_convertvector(%s, %s)" % (operands[0], VECTOR_TYPES[node.kind])
            if operator == "to_int32_truncated":
                return self.target.vector_float_to_int32_truncated(operands[0])
        if operator in ARITHMETIC:
            return "(%s %s %s)" % (operands[0], operator, operands[1])
        if operator == "~":
            return "~%s" % operands[0]
        if operator == "sqrt":
            return "%s(%s)" % (SQUARE_ROOT[node.kind], operands[0])
        if operator == "neg":
            return "-(%s)" % operands[0]
        if operator in DOUBLE_FUNCTIONS and node.kind == "d":
            return "%s(%s)" % (DOUBLE_FUNCTIONS[operator], ", ".join(operands))
        if operator == "scale" and node.kind == "d":
            return "ldexp(%s, (int)trunc(%s))" % (operands[0], operands[1])
        if operator == "x87_round":
            return self.target.x87_round(operands[0])
        if operator == "reciprocal":
            return "(1.0f / %s)" % operands[0]
        if operator == "convert":
            return "(%s)%s" % (C_TYPES[node.kind], operands[0])
        if operator == "from_signed":
            return "(%s)(%s)%s" % (C_TYPES[node.kind], SIGNED[node.operands[0].size], operands[0])
        if operator in ROUNDINGS:
            if node.kind == "f":
                return "(float)%s(%s)" % (operator, operands[0])
            return "%s(%s)" % (operator, operands[0])
        if operator == "select":
            return "(%s ? %s : %s)" % tuple(operands)
        raise ValueError("unknown operator %s on %s" % (operator, node.kind))
