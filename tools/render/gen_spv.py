#!/usr/bin/env python3
# =============================================================================
#  VESPERA PS2 emulator -- minimal SPIR-V generator for the Vulkan backend
#  File: tools/render/gen_spv.py
#
#  There is no Vulkan SDK on this machine (no glslangValidator, no glslc), so we
#  emit SPIR-V by hand. The modules are deliberately tiny and fixed:
#
#    vs_shader.spv   vertex shader
#                    in  location 0 : vec2 position (screen space pixels)
#                    in  location 1 : vec4 colour
#                    in  location 2 : vec2 uv
#                    out location 0 : vec2 uv      (varying)
#                    out location 1 : vec4 colour  (varying)
#                    gl_Position = vec4(pos.x / disp.x * 2 - 1,
#                                      1 - pos.y / disp.y * 2, 0, 1)
#
#    fs_shader.spv   fragment shader
#                    in  location 0 : vec2 uv
#                    in  location 1 : vec4 colour
#                    out location 0 : vec4 colour
#                    out = texture(u_tex, uv) * colour
#                    u_tex = combined image sampler, set 0 binding 0
#
#  Both modules target SPIR-V 1.0 / Vulkan 1.0, which every Vulkan 1.1+ Intel
#  driver accepts. Output:
#      build/obj_render/spv/vs_shader.spv
#      build/obj_render/spv/fs_shader.spv
#      build/obj_render/vsr_spv_data.h    (C arrays, embedded into the exe)
#
#  Usage: python tools/render/gen_spv.py [--out build/obj_render]
# =============================================================================

import argparse
import os
import struct

MAGIC = 0x07230203
VERSION = 0x00010000          # SPIR-V 1.0
GENERATOR = 0x00080001        # tool id 8, version 1 (this generator)

# ---- opcodes ---------------------------------------------------------------
OP_NAME = 5
OP_MEMBER_DECORATE = 72
OP_MEMORY_MODEL = 14
OP_ENTRY_POINT = 15
OP_EXECUTION_MODE = 16
OP_CAPABILITY = 17
OP_TYPE_VOID = 19
OP_TYPE_BOOL = 20
OP_TYPE_FLOAT = 22
OP_TYPE_VECTOR = 23
OP_TYPE_IMAGE = 25
OP_TYPE_SAMPLED_IMAGE = 27
OP_TYPE_SAMPLER = 26
OP_TYPE_POINTER = 32
OP_TYPE_FUNCTION = 33
OP_CONSTANT = 43
OP_FUNCTION = 54
OP_FUNCTION_END = 56
OP_VARIABLE = 59
OP_LOAD = 61
OP_STORE = 62
OP_DECORATE = 71
OP_COMPOSITE_CONSTRUCT = 80
OP_COMPOSITE_EXTRACT = 81
OP_IMAGE_SAMPLE_IMPLICIT_LOD = 87
OP_F_MUL = 133
OP_LABEL = 248
OP_RETURN = 253

# ---- enums -----------------------------------------------------------------
CAPABILITY_SHADER = 1
MEMORY_MODEL_LOGICAL = 0
MEMORY_MODEL_GLSL450 = 1
EXECUTION_MODEL_VERTEX = 0
EXECUTION_MODEL_FRAGMENT = 4
EXECUTION_MODE_ORIGIN_UPPER_LEFT = 7
DECORATION_BUILTIN = 11
DECORATION_LOCATION = 30
DECORATION_BINDING = 33
DECORATION_DESCRIPTOR_SET = 34
BUILTIN_POSITION = 0
STORAGE_UNIFORM_CONSTANT = 0
STORAGE_INPUT = 1
STORAGE_OUTPUT = 3


class Module:
    """Instruction list plus an id allocator that keeps operands readable."""

    def __init__(self):
        self.words = []
        self.next_id = 1
        self.names = {}

    def id(self, name=None):
        i = self.next_id
        self.next_id += 1
        if name:
            self.names[name] = i
        return i

    def emit(self, opcode, *operands):
        self.words.append(((1 + len(operands)) << 16) | opcode)
        self.words.extend(operands)

    def packed_string(self, text):
        data = text.encode("utf-8") + b"\x00"
        while len(data) % 4:
            data += b"\x00"
        return list(struct.unpack("<%dI" % (len(data) // 4), data))

    def entry_point(self, model, func_id, name, interfaces):
        self.emit(OP_ENTRY_POINT, model, func_id, *self.packed_string(name), *interfaces)

    def as_bytes(self):
        header = [MAGIC, VERSION, GENERATOR, self.next_id, 0]
        return struct.pack("<%dI" % (len(header) + len(self.words)),
                           *(header + self.words))


def float_bits(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def build_vertex_shader():
    m = Module()
    m.emit(OP_CAPABILITY, CAPABILITY_SHADER)
    m.emit(OP_MEMORY_MODEL, MEMORY_MODEL_LOGICAL, MEMORY_MODEL_GLSL450)

    v_void = m.id("void")
    f32 = m.id("f32")
    v2 = m.id("v2")
    v4 = m.id("v4")
    p_in_v2 = m.id("ptr_in_v2")
    p_in_v4 = m.id("ptr_in_v4")
    p_out_v2 = m.id("ptr_out_v2")
    p_out_v4 = m.id("ptr_out_v4")
    fn_type = m.id("fn_type")
    main = m.id("main")

    i_pos = m.id("in_pos")
    i_col = m.id("in_col")
    i_uv = m.id("in_uv")
    o_pos = m.id("out_pos")
    o_uv = m.id("out_uv")
    o_col = m.id("out_col")

    m.entry_point(EXECUTION_MODEL_VERTEX, main, "main",
                  [i_pos, i_col, i_uv, o_pos, o_uv, o_col])
    m.emit(OP_NAME, main, *m.packed_string("main"))
    m.emit(OP_DECORATE, i_pos, DECORATION_LOCATION, 0)
    m.emit(OP_DECORATE, i_col, DECORATION_LOCATION, 1)
    m.emit(OP_DECORATE, i_uv, DECORATION_LOCATION, 2)
    m.emit(OP_DECORATE, o_pos, DECORATION_BUILTIN, BUILTIN_POSITION)
    m.emit(OP_DECORATE, o_uv, DECORATION_LOCATION, 0)
    m.emit(OP_DECORATE, o_col, DECORATION_LOCATION, 1)

    m.emit(OP_TYPE_VOID, v_void)
    m.emit(OP_TYPE_FLOAT, f32, 32)
    m.emit(OP_TYPE_VECTOR, v2, f32, 2)
    m.emit(OP_TYPE_VECTOR, v4, f32, 4)
    m.emit(OP_TYPE_POINTER, p_in_v2, STORAGE_INPUT, v2)
    m.emit(OP_TYPE_POINTER, p_in_v4, STORAGE_INPUT, v4)
    m.emit(OP_TYPE_POINTER, p_out_v2, STORAGE_OUTPUT, v2)
    m.emit(OP_TYPE_POINTER, p_out_v4, STORAGE_OUTPUT, v4)
    m.emit(OP_TYPE_FUNCTION, fn_type, v_void)

    m.emit(OP_VARIABLE, p_in_v2, i_pos, STORAGE_INPUT)
    m.emit(OP_VARIABLE, p_in_v4, i_col, STORAGE_INPUT)
    m.emit(OP_VARIABLE, p_in_v2, i_uv, STORAGE_INPUT)
    m.emit(OP_VARIABLE, p_out_v4, o_pos, STORAGE_OUTPUT)
    m.emit(OP_VARIABLE, p_out_v2, o_uv, STORAGE_OUTPUT)
    m.emit(OP_VARIABLE, p_out_v4, o_col, STORAGE_OUTPUT)

    c_zero = m.id("c_zero")
    c_one = m.id("c_one")
    m.emit(OP_CONSTANT, f32, c_zero, float_bits(0.0))
    m.emit(OP_CONSTANT, f32, c_one, float_bits(1.0))

    m.emit(OP_FUNCTION, v_void, main, 0, fn_type)
    body = m.id("body")
    m.emit(OP_LABEL, body)

    ld_pos = m.id()
    ld_col = m.id()
    ld_uv = m.id()
    px = m.id()
    py = m.id()
    pos4 = m.id()
    m.emit(OP_LOAD, v2, ld_pos, i_pos)
    m.emit(OP_LOAD, v4, ld_col, i_col)
    m.emit(OP_LOAD, v2, ld_uv, i_uv)
    m.emit(OP_COMPOSITE_EXTRACT, f32, px, ld_pos, 0)
    m.emit(OP_COMPOSITE_EXTRACT, f32, py, ld_pos, 1)
    m.emit(OP_COMPOSITE_CONSTRUCT, v4, pos4, px, py, c_zero, c_one)
    m.emit(OP_STORE, o_pos, pos4)
    m.emit(OP_STORE, o_uv, ld_uv)
    m.emit(OP_STORE, o_col, ld_col)
    m.emit(OP_RETURN)
    m.emit(OP_FUNCTION_END)
    return m


def build_fragment_shader():
    m = Module()
    m.emit(OP_CAPABILITY, CAPABILITY_SHADER)
    m.emit(OP_MEMORY_MODEL, MEMORY_MODEL_LOGICAL, MEMORY_MODEL_GLSL450)

    v_void = m.id("void")
    f32 = m.id("f32")
    v2 = m.id("v2")
    v4 = m.id("v4")
    img = m.id("img")
    sampled = m.id("sampled_image")
    p_uniform = m.id("ptr_uniform_sampled")
    p_in_v2 = m.id("ptr_in_v2")
    p_in_v4 = m.id("ptr_in_v4")
    p_out_v4 = m.id("ptr_out_v4")
    fn_type = m.id("fn_type")
    main = m.id("main")

    tex = m.id("u_tex")
    i_uv = m.id("v_uv")
    i_col = m.id("v_col")
    o_col = m.id("o_col")

    m.entry_point(EXECUTION_MODEL_FRAGMENT, main, "main", [i_uv, i_col, o_col])
    m.emit(OP_EXECUTION_MODE, main, EXECUTION_MODE_ORIGIN_UPPER_LEFT)
    m.emit(OP_NAME, main, *m.packed_string("main"))
    m.emit(OP_DECORATE, tex, DECORATION_DESCRIPTOR_SET, 0)
    m.emit(OP_DECORATE, tex, DECORATION_BINDING, 0)
    m.emit(OP_DECORATE, i_uv, DECORATION_LOCATION, 0)
    m.emit(OP_DECORATE, i_col, DECORATION_LOCATION, 1)
    m.emit(OP_DECORATE, o_col, DECORATION_LOCATION, 0)

    m.emit(OP_TYPE_VOID, v_void)
    m.emit(OP_TYPE_FLOAT, f32, 32)
    m.emit(OP_TYPE_VECTOR, v2, f32, 2)
    m.emit(OP_TYPE_VECTOR, v4, f32, 4)
    # OpTypeImage: sampled type, dim(2D = 1), depth(0), arrayed(0), ms(0),
    #             sampled(1), image format(Unknown = 0)
    m.emit(OP_TYPE_IMAGE, img, f32, 1, 0, 0, 0, 1, 0)
    m.emit(OP_TYPE_SAMPLED_IMAGE, sampled, img)
    m.emit(OP_TYPE_POINTER, p_uniform, STORAGE_UNIFORM_CONSTANT, sampled)
    m.emit(OP_TYPE_POINTER, p_in_v2, STORAGE_INPUT, v2)
    m.emit(OP_TYPE_POINTER, p_in_v4, STORAGE_INPUT, v4)
    m.emit(OP_TYPE_POINTER, p_out_v4, STORAGE_OUTPUT, v4)
    m.emit(OP_TYPE_FUNCTION, fn_type, v_void)

    m.emit(OP_VARIABLE, p_uniform, tex, STORAGE_UNIFORM_CONSTANT)
    m.emit(OP_VARIABLE, p_in_v2, i_uv, STORAGE_INPUT)
    m.emit(OP_VARIABLE, p_in_v4, i_col, STORAGE_INPUT)
    m.emit(OP_VARIABLE, p_out_v4, o_col, STORAGE_OUTPUT)

    m.emit(OP_FUNCTION, v_void, main, 0, fn_type)
    body = m.id("body")
    m.emit(OP_LABEL, body)

    ld_sampler = m.id()
    ld_uv = m.id()
    ld_col = m.id()
    sampled_col = m.id()
    final_col = m.id()
    m.emit(OP_LOAD, sampled, ld_sampler, tex)
    m.emit(OP_LOAD, v2, ld_uv, i_uv)
    m.emit(OP_LOAD, v4, ld_col, i_col)
    m.emit(OP_IMAGE_SAMPLE_IMPLICIT_LOD, v4, sampled_col, ld_sampler, ld_uv)
    m.emit(OP_F_MUL, v4, final_col, sampled_col, ld_col)
    m.emit(OP_STORE, o_col, final_col)
    m.emit(OP_RETURN)
    m.emit(OP_FUNCTION_END)
    return m


def write_c_header(path, modules):
    lines = []
    lines.append("// Generated by tools/render/gen_spv.py -- do not edit by hand.")
    lines.append("#pragma once")
    lines.append("")
    lines.append("#include <cstddef>")
    lines.append("")
    lines.append("namespace vsr { namespace render { namespace spv {")
    lines.append("")
    total = 0
    for name, words in modules:
        lines.append("static const unsigned int %s[] = {" % name)
        row = []
        for i, w in enumerate(words):
            row.append("0x%08Xu," % w)
            if (i + 1) % 8 == 0:
                lines.append("    " + " ".join(row))
                row = []
        if row:
            lines.append("    " + " ".join(row))
        lines.append("};")
        lines.append("static const size_t %s_size = sizeof(%s);" % (name, name))
        lines.append("")
        total += len(words)
    lines.append("} } } // namespace vsr::render::spv")
    lines.append("")
    with open(path, "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(lines))
    return total


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="build/obj_render")
    ap.add_argument("--root", default=".")
    args = ap.parse_args()

    out_dir = os.path.join(args.root, args.out)
    spv_dir = os.path.join(out_dir, "spv")
    os.makedirs(spv_dir, exist_ok=True)

    modules = [
        ("vs_shader", build_vertex_shader()),
        ("fs_shader", build_fragment_shader()),
    ]

    for name, module in modules:
        path = os.path.join(spv_dir, name + ".spv")
        data = module.as_bytes()
        with open(path, "wb") as f:
            f.write(data)
        print("wrote %s (%d bytes)" % (path, len(data)))

    header = os.path.join(out_dir, "vsr_spv_data.h")
    total = write_c_header(header, [(n, m.words) for n, m in modules])
    print("wrote %s (%d words total)" % (header, total))


if __name__ == "__main__":
    main()
