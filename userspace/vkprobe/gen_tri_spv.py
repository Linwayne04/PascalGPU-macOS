#!/usr/bin/env python3
"""Emit tri.vert.spv / tri.frag.spv (SPIR-V 1.0) without external tools.

vertex:   gl_Position from gl_VertexIndex: (-0.5,-0.5), (0.5,-0.5), (0,0.5)
fragment: constant colour (0, 1, 0, 1) at location 0
Usage: gen_tri_spv.py <out-dir>
"""
import struct, sys

def word_str(s):
    b = s.encode() + b'\0'
    b += b'\0' * (-len(b) % 4)
    return list(struct.unpack('<%dI' % (len(b) // 4), b))

class Mod:
    def __init__(self):
        self.ids = 1
        self.code = []
    def id(self):
        i = self.ids; self.ids += 1; return i
    def op(self, opc, *ops):
        w = []
        for o in ops:
            w += word_str(o) if isinstance(o, str) else [o]
        self.code += [((len(w) + 1) << 16) | opc] + w
    def f(self, v):
        return struct.unpack('<I', struct.pack('<f', v))[0]
    def bytes(self):
        hdr = [0x07230203, 0x00010000, 0, self.ids, 0]
        return struct.pack('<%dI' % (len(hdr) + len(self.code)), *(hdr + self.code))

(OpCapability, OpMemoryModel, OpEntryPoint, OpExecutionMode, OpDecorate, OpMemberDecorate,
 OpTypeVoid, OpTypeBool, OpTypeInt, OpTypeFloat, OpTypeVector, OpTypeStruct, OpTypePointer,
 OpTypeFunction, OpConstant, OpConstantComposite, OpVariable, OpFunction, OpLabel, OpLoad,
 OpStore, OpAccessChain, OpIEqual, OpSelect, OpCompositeConstruct, OpReturn, OpFunctionEnd) = (
 17, 14, 15, 16, 71, 72, 19, 20, 21, 22, 23, 30, 32, 33, 43, 44, 59, 54, 248, 61, 62, 65,
 170, 169, 80, 253, 56)
INPUT, OUTPUT = 1, 3

def vert():
    m = Mod()
    main, vid, pv = m.id(), m.id(), m.id()
    void, fnty, i32, f32, v4, b, PV = (m.id() for _ in range(7))
    p_out_PV, p_in_i32, p_out_v4 = m.id(), m.id(), m.id()
    c0, c1, c2, fm, fp, f0, f1 = (m.id() for _ in range(7))
    m.op(OpCapability, 1)
    m.op(OpMemoryModel, 0, 1)
    m.op(OpEntryPoint, 0, main, "main", vid, pv)
    m.op(OpDecorate, vid, 11, 42)            # BuiltIn VertexIndex
    m.op(OpDecorate, PV, 2)                  # Block
    m.op(OpMemberDecorate, PV, 0, 11, 0)     # BuiltIn Position
    m.op(OpTypeVoid, void); m.op(OpTypeFunction, fnty, void)
    m.op(OpTypeInt, i32, 32, 1); m.op(OpTypeFloat, f32, 32)
    m.op(OpTypeVector, v4, f32, 4); m.op(OpTypeBool, b)
    m.op(OpTypeStruct, PV, v4)
    m.op(OpTypePointer, p_out_PV, OUTPUT, PV)
    m.op(OpTypePointer, p_in_i32, INPUT, i32)
    m.op(OpTypePointer, p_out_v4, OUTPUT, v4)
    for c, v in ((c0, 0), (c1, 1), (c2, 2)): m.op(OpConstant, i32, c, v)
    for c, v in ((fm, -0.5), (fp, 0.5), (f0, 0.0), (f1, 1.0)): m.op(OpConstant, f32, c, m.f(v))
    m.op(OpVariable, p_out_PV, pv, OUTPUT)
    m.op(OpVariable, p_in_i32, vid, INPUT)
    m.op(OpFunction, void, main, 0, fnty)
    m.op(OpLabel, m.id())
    i = m.id(); m.op(OpLoad, i32, i, vid)
    is0, is1, is2 = m.id(), m.id(), m.id()
    m.op(OpIEqual, b, is0, i, c0); m.op(OpIEqual, b, is1, i, c1); m.op(OpIEqual, b, is2, i, c2)
    x1, x, y = m.id(), m.id(), m.id()
    m.op(OpSelect, f32, x1, is1, fp, f0)
    m.op(OpSelect, f32, x, is0, fm, x1)
    m.op(OpSelect, f32, y, is2, fp, fm)
    pos, ptr = m.id(), m.id()
    m.op(OpCompositeConstruct, v4, pos, x, y, f0, f1)
    m.op(OpAccessChain, p_out_v4, ptr, pv, c0)
    m.op(OpStore, ptr, pos)
    m.op(OpReturn); m.op(OpFunctionEnd)
    return m.bytes()

def frag():
    m = Mod()
    main, out = m.id(), m.id()
    void, fnty, f32, v4, p_out_v4, f0, f1, green = (m.id() for _ in range(8))
    m.op(OpCapability, 1)
    m.op(OpMemoryModel, 0, 1)
    m.op(OpEntryPoint, 4, main, "main", out)
    m.op(OpExecutionMode, main, 7)           # OriginUpperLeft
    m.op(OpDecorate, out, 30, 0)             # Location 0
    m.op(OpTypeVoid, void); m.op(OpTypeFunction, fnty, void)
    m.op(OpTypeFloat, f32, 32); m.op(OpTypeVector, v4, f32, 4)
    m.op(OpTypePointer, p_out_v4, OUTPUT, v4)
    m.op(OpConstant, f32, f0, m.f(0.0)); m.op(OpConstant, f32, f1, m.f(1.0))
    m.op(OpConstantComposite, v4, green, f0, f1, f0, f1)
    m.op(OpVariable, p_out_v4, out, OUTPUT)
    m.op(OpFunction, void, main, 0, fnty)
    m.op(OpLabel, m.id())
    m.op(OpStore, out, green)
    m.op(OpReturn); m.op(OpFunctionEnd)
    return m.bytes()

if __name__ == '__main__':
    d = sys.argv[1]
    open(d + '/tri.vert.spv', 'wb').write(vert())
    open(d + '/tri.frag.spv', 'wb').write(frag())
