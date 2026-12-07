#!/usr/bin/env python3
"""Generate gr_sw_01.h from linux-firmware nvidia/gp10x/gr/sw_*.bin.

The tables are NVIDIA firmware data and are not redistributed here; this
script rebuilds the header locally from the user's own linux-firmware copy.
Every file is checked against the SHA-256 pinned below before use.
"""
import hashlib, os, struct, sys

# (var, path relative to linux-firmware root, record format, pinned sha256)
# av = {addr, data} (8 bytes), aiv = {addr, index, data} (12 bytes, index dropped)
FILES = [
    ("kSwNonctx", "nvidia/gp107/gr/sw_nonctx.bin", "av",
     "4890912b427bde77e4998a601ef8b282eae1ae5ce4dc20e5de2d7b50917f4ac0"),
    ("kSwCtx", "nvidia/gp107/gr/sw_ctx.bin", "aiv",
     "c60f4e9ea298af2ebfb466accacae95e4a1baa7138971b280a97c4131ff29121"),
    ("kSwBundleInit", "nvidia/gp102/gr/sw_bundle_init.bin", "av",
     "5f543872e72731f164e9e9f1fc19fc30e73a508629d2c6d0724fe6247c976c50"),
    ("kSwMethodInit", "nvidia/gp102/gr/sw_method_init.bin", "av",
     "1123176ec93df9046b3fb5071141235424c101e405294f505494e00ba925a719"),
]


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: gen_gr_sw.py <linux-firmware-root> <out.h>")
    root, out = sys.argv[1], sys.argv[2]
    lines = [
        "// Reconstructed from verified Linux-firmware GP107 SW firmware.",
        "// Parser semantics: Linux v6.6 gk20a_gr_av_to_init/aiv_to_init/av_to_method.",
        "// Do not treat this as an independent runtime dump.",
    ]
    for i, (var, rel, fmt, want) in enumerate(FILES):
        path = os.path.join(root, rel)
        if not os.path.exists(path):  # some trees ship these under gp107/
            path = os.path.join(root, rel.replace("gp102", "gp107"))
        b = open(path, "rb").read()
        got = hashlib.sha256(b).hexdigest()
        if got != want:
            sys.exit("sha256 mismatch for %s: %s" % (rel, got))
        rec = 8 if fmt == "av" else 12
        if len(b) % rec:
            sys.exit("bad size for %s" % rel)
        if fmt == "av":
            rows = list(struct.iter_unpack("<II", b))
        else:
            rows = [(a, d) for a, _, d in struct.iter_unpack("<III", b)]
        if i:
            lines.append("")
        lines.append("// %s: sha256=%s, entries=%d" % (os.path.basename(rel), got, len(rows)))
        lines.append("static const unsigned %s[][2] = {" % var)
        for a, d in rows:
            lines.append("  {0x%08x, 0x%08x}," % (a, d))
        lines.append("};")
    lines.append("")
    with open(out, "w") as f:
        f.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
