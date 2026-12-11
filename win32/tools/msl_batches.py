#!/usr/bin/env python3
"""Packs the Metal shaders tools/sm3msl writes (one [vp]s_*.metal per shader) into a few large sources, for builds
without Apple's offline Metal compiler (the Metal Toolchain comes with Xcode, not the Command Line Tools).

Each shader goes into a namespace of its own (bN::<name>), since every converted shader defines the same helper
types; the shared headers and the alpha-test function constant are declared once per batch. The runtime
(mtl_render.m, mtlr_load_shaders given the folder) compiles the batches with macOS's own compiler at startup: macOS
compiles source one library at a time, and a batch of a few hundred shaders costs far less than as many libraries.

usage: msl_batches.py SHADER_DIR OUT_DIR [shaders per batch, default 200]
"""
import os
import re
import sys

HEADER = ('#pragma clang diagnostic ignored "-Wmissing-prototypes"\n'
          '#include <metal_stdlib>\n#include <simd/simd.h>\nusing namespace metal;\n'
          'constant bool rn_alpha_test_fc [[function_constant(0)]];\n')
DROP = re.compile(r'^\s*(#pragma clang diagnostic ignored "-Wmissing-prototypes"|#include <metal_stdlib>|'
                  r'#include <simd/simd\.h>|using namespace metal;|constant bool rn_alpha_test_fc \[\[function_constant\(0\)\]\];)\s*$')


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    shader_dir = sys.argv[1]
    out_dir = sys.argv[2]
    shaders_per_batch = 200
    if len(sys.argv) > 3:
        shaders_per_batch = int(sys.argv[3])
    names = sorted(name for name in os.listdir(shader_dir) if re.match(r'[vp]s_[0-9a-f]+\.metal$', name))
    if not names:
        sys.exit("msl_batches: no shaders in %s" % shader_dir)
    os.makedirs(out_dir, exist_ok=True)
    for name in os.listdir(out_dir):
        if name.startswith("batch_") and name.endswith(".metal"):
            os.remove(os.path.join(out_dir, name))
    batch_count = 0
    for first in range(0, len(names), shaders_per_batch):
        parts = [HEADER]
        for i, name in enumerate(names[first:first + shaders_per_batch]):
            lines = open(os.path.join(shader_dir, name)).read().split("\n")
            body = "\n".join(line for line in lines if not DROP.match(line))
            parts.append("namespace b%d {\n%s\n}\n" % (first + i, body))
        open(os.path.join(out_dir, "batch_%03d.metal" % batch_count), "w").write("".join(parts))
        batch_count += 1
    print("%d shaders -> %d batches in %s" % (len(names), batch_count, out_dir))


if __name__ == "__main__":
    main()
