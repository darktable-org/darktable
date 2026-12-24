"""Verify separated TIFF output with a local CMYK ICC, NumPy, Pillow and LittleCMS."""

import argparse
import ctypes as ct
from ctypes.util import find_library
from pathlib import Path
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET
from copy import deepcopy

import numpy as np
from PIL import Image


def reference(rgb, destination, bits, intent, bpc):
    """Use LittleCMS directly on the RGB samples, independently of darktable's packing."""
    lib = ct.CDLL(find_library("lcms2"))
    ptr, u32 = ct.c_void_p, ct.c_uint32
    lib.cmsOpenProfileFromMem.argtypes = [ptr, u32]
    lib.cmsOpenProfileFromMem.restype = ptr
    lib.cmsCreateTransform.argtypes = [ptr, u32, ptr, u32, u32, u32]
    lib.cmsCreateTransform.restype = ptr
    lib.cmsDoTransform.argtypes = [ptr, ptr, ptr, u32]
    lib.cmsDeleteTransform.argtypes = [ptr]
    lib.cmsCloseProfile.argtypes = [ptr]
    # Rebuild linear Rec.2020 from xyY. The ICC in the reference TIFF has
    # rounded s15Fixed16 colorants, which change separation LUT interpolation.
    lib.cmsBuildGamma.argtypes = [ptr, ct.c_double]
    lib.cmsBuildGamma.restype = ptr
    lib.cmsCreateRGBProfile.argtypes = [ptr, ptr, ptr]
    lib.cmsCreateRGBProfile.restype = ptr
    lib.cmsSetProfileVersion.argtypes = [ptr, ct.c_double]
    lib.cmsFreeToneCurve.argtypes = [ptr]
    curve = lib.cmsBuildGamma(None, 1.)
    white = (ct.c_double * 3)(.31271, .32902, 1.)
    primaries = (ct.c_double * 9)(.708, .292, 1., .170, .797, 1., .131, .046, 1.)
    src = lib.cmsCreateRGBProfile(white, primaries, (ptr * 3)(curve, curve, curve))
    lib.cmsSetProfileVersion(src, 2.4)
    lib.cmsFreeToneCurve(curve)
    dst = lib.cmsOpenProfileFromMem(destination, len(destination))
    assert src and dst
    # lcms2.h TYPE_RGB_FLT and TYPE_CMYK_8/16
    transform = lib.cmsCreateTransform(src, (1 << 22) | (4 << 16) | (3 << 3) | 4,
                                       dst, (6 << 16) | (4 << 3) | (bits // 8),
                                       intent, 0x2000 if bpc else 0)
    assert transform
    ink = np.empty((len(rgb), 4), dtype=np.uint8 if bits == 8 else np.uint16)
    lib.cmsDoTransform(transform, rgb.ctypes.data, ink.ctypes.data, len(rgb))
    lib.cmsDeleteTransform(transform)
    lib.cmsCloseProfile(src)
    lib.cmsCloseProfile(dst)
    return ink


def read_tiff(path, dtype, channels):
    # Uncompressed little-endian strips preserve 16-bit K and float RGB.
    import struct
    data = path.read_bytes()
    assert data[:4] == b"II*\0"
    directory = struct.unpack_from("<I", data, 4)[0]
    entries = struct.unpack_from("<H", data, directory)[0]
    tags = {}
    for index in range(entries):
        pos = directory + 2 + 12 * index
        key, kind, count, offset = struct.unpack_from("<HHII", data, pos)
        if key in (273, 279):
            code = {3: "H", 4: "I"}[kind]
            tags[key] = struct.unpack_from(f"<{count}{code}", data,
                                           pos + 8 if count * struct.calcsize(code) <= 4 else offset)
        if key == 34675:
            tags[key] = data[offset:offset+count]
    raw = b"".join(data[o:o+n] for o, n in zip(tags[273], tags[279]))
    return np.frombuffer(raw, dtype=dtype).reshape(-1, channels), tags[34675]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--profile", required=True, type=Path)
    parser.add_argument("--workdir", required=True, type=Path)
    parser.add_argument("--opencl", action="store_true")
    parser.add_argument("--perceptual-only", action="store_true",
                        help="for profiles without a relative colorimetric output table")
    args = parser.parse_args()
    fixtures = Path(__file__).resolve().parent / "integration"
    with tempfile.TemporaryDirectory(dir=args.workdir) as tmp:
        root = Path(tmp).resolve()
        profile = root / "config/color/out/print.icc"
        profile.parent.mkdir(parents=True)
        shutil.copyfile(args.profile, profile)
        icc = profile.read_bytes()
        assert icc[16:20] == b"CMYK"

        template = fixtures / "0185-sigmoid-pq-follow/sigmoid-pq-follow.xmp"

        def export(name, bits, output="FILE", intent="PERCEPTUAL", bpc=False, compression=0, xmp=template):
            path = root / name
            command = [args.cli.resolve(), fixtures / "images/hlrecovery.arw",
                       xmp, path,
                       "--width", "256", "--height", "256",
                       *([] if output == "NONE" else ["--icc-type", output, "--icc-file", profile, "--icc-intent", intent]),
                       "--apply-custom-presets", "false",
                       "--core", "--configdir", root / "config", "--cachedir", root / "cache",
                       "--conf", f"plugins/imageio/format/tiff/bpp={bits}",
                       "--conf", f"plugins/imageio/format/tiff/compress={compression}",
                       "--conf", "plugins/imageio/format/tiff/pixelformat=FALSE",
                       "--conf", f"plugins/lighttable/export/black_point_compensation={bpc}"]
            if not args.opencl:
                command.append("--disable-opencl")
            result = subprocess.run(command, capture_output=True, text=True)
            if name.startswith("invalid"):
                assert result.returncode and not path.exists(), result.stdout + result.stderr
            else:
                assert result.returncode == 0, result.stdout + result.stderr
            return path

        rgb, _ = read_tiff(export("linear.tif", 32, "LIN_REC2020"), "<f4", 3)
        second = ("PERCEPTUAL", False) if args.perceptual_only else ("RELATIVE_COLORIMETRIC", True)
        for bits, intent, bpc in ((8, "PERCEPTUAL", False), (16, *second)):
            path = export(f"separated-{bits}.tif", bits, intent=intent, bpc=bpc)
            with Image.open(path) as image:
                assert image.mode == "CMYK" and image.tag_v2[262] == 5
                assert image.tag_v2[277] == 4 and image.tag_v2.get(332, 1) == 1
                assert image.tag_v2[258] == (bits,) * 4 and 338 not in image.tag_v2
                assert image.info["icc_profile"] == icc
            ink, _ = read_tiff(path, "<u1" if bits == 8 else "<u2", 4)
            expected = reference(rgb, icc, bits, int(intent != "PERCEPTUAL"), bpc)
            error = np.abs(ink.astype(int) - expected)
            print(bits, "bit maximum C, M, Y, K error", error.max(axis=0), flush=True)
            np.testing.assert_array_equal(ink, expected)
        with Image.open(export("compressed.tif", 8, compression=2)) as compressed:
            with Image.open(root / "separated-8.tif") as plain:
                assert compressed.tobytes() == plain.tobytes()
        export("invalid.tif", 32)
        export("invalid.png", 8)
        export("invalid.jpg", 8)

        # A redo entry must never determine the profile embedded in a file.
        dt = "{http://darktable.sf.net/}"
        rdf = "{http://www.w3.org/1999/02/22-rdf-syntax-ns#}"
        for _, (prefix, uri) in ET.iterparse(template, events=["start-ns"]):
            ET.register_namespace(prefix, uri)
        xmp = ET.parse(template)
        history = xmp.find(f".//{dt}history/{rdf}Seq")
        redo = deepcopy(next(op for op in history if op.get(dt + "operation") == "colorout"))
        redo.set(dt + "num", str(len(history)))
        redo.set(dt + "params", "01000000" + redo.get(dt + "params")[8:])
        history.append(redo)
        xmp.write(root / "undo.xmp", encoding="utf-8", xml_declaration=True)
        baseline = export("pq.tif", 16, "NONE")
        undone = export("undo.tif", 16, "NONE", xmp=root / "undo.xmp")
        with Image.open(baseline) as a, Image.open(undone) as b:
            assert a.tobytes() == b.tobytes()
            assert a.info["icc_profile"][128:] == b.info["icc_profile"][128:]


if __name__ == "__main__":
    main()
