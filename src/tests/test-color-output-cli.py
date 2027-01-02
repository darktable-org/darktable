"""Check image rendering independently of the file profile. Requires NumPy, OpenCV and the integration fixtures."""

import argparse
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import xml.etree.ElementTree as ET

import cv2
import numpy as np

DT = "{http://darktable.sf.net/}"
RDF = "{http://www.w3.org/1999/02/22-rdf-syntax-ns#}"
FIXTURES = Path(__file__).parent / "integration"
REC709_TO_REC2020 = np.array([[.627404, .329283, .043313],
                             [.069097, .919540, .011362],
                             [.016391, .088013, .895595]])


def edit(path, case, op, profile, peak=None, dither=False):
    fixture = next(FIXTURES.glob(f"{case}-*/*.xmp"))
    for _, (prefix, uri) in ET.iterparse(fixture, events=["start-ns"]):
        ET.register_namespace(prefix, uri)
    tree = ET.parse(fixture)
    desc = tree.find(f".//{RDF}Description")
    history = desc.find(f"{DT}history/{RDF}Seq")
    mapper = next(item for item in reversed(history) if item.get(DT + "operation") == op)
    if op == "agx":
        # AgX v8 base primaries, image output profile
        assert mapper.get(DT + "modversion") == "8"
        params = bytearray.fromhex(mapper.get(DT + "params"))
        struct.pack_into("<i", params, 76, 0)
        mapper.set(DT + "params", params.hex())
    history.clear()
    # The patches and working space are linear Rec.2020.
    colorin = struct.pack("<i512siiii512si", 4, b"", 0, 0, 0, 4, b"", 1)
    colorout = struct.pack("<i512si", profile, b"", 0)
    if peak is not None:
        colorout += struct.pack("<if", 0, peak)

    def append(name, v, params):
        attrs = dict(num=str(len(history)), operation=name, modversion=str(v), enabled="1",
                     params=params.hex(), multi_name="", multi_priority="0")
        ET.SubElement(history, RDF + "li", {DT + k: value for k, value in attrs.items()})

    append("colorin", 8, colorin)
    mapper.set(DT + "num", "1")
    history.append(mapper)
    append("colorout", 5 if peak is None else 6, colorout)
    if dither:
        append("dither", 2, struct.pack("<ii6f", 5, 0, 0, 0, 0, 1, 1, -100))
    desc.set(DT + "history_end", str(len(history)))
    tree.write(path, encoding="utf-8", xml_declaration=True)


def embedded_profile(path):
    data = path.read_bytes()
    assert data[:4] == b"II*\0"
    ifd, = struct.unpack_from("<I", data, 4)
    for k in range(struct.unpack_from("<H", data, ifd)[0]):
        tag, _, count, offset = struct.unpack_from("<HHII", data, ifd + 2 + 12 * k)
        if tag == 34675:
            return data[offset:offset + count]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--workdir", required=True, type=Path)
    parser.add_argument("--opencl", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.workdir) as tmp:
        root = Path(tmp).resolve()
        patches = np.array([[.18, .18, .18], [3, 3, 3], [.04, 1, .03], [1, .02, .01]], dtype="<f4")
        pixels = np.tile(np.repeat(patches, 64, axis=0), (64, 1, 1))
        source = root / "patches.pfm"
        source.write_bytes(b"PF\n256 64\n-1.0\n" + pixels.tobytes())
        xmp = root / "edit.xmp"

        def export(output, profile, *options):
            command = [args.cli.resolve(), source, xmp, output, "--icc-type", profile, *options,
                       "--apply-custom-presets", "false", "--core", "--configdir", root / "config",
                       "--cachedir", root / "cache", "--library", ":memory:", "-t", "4",
                       "--conf", "plugins/darkroom/workflow=none", "--conf", "write_sidecar_files=never",
                       "--conf", "plugins/imageio/format/tiff/bpp=32"]
            if args.opencl:
                command.extend(["-d", "pipe", "--conf", "opencl=TRUE",
                                "--conf", "opencl_device_priority=+*/+*/+*/+*/+*"])
            else:
                command.append("--disable-opencl")
            return subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

        def render(name, profile, *options):
            # TIFF labels PQ with its ICC profile, PFM labels nothing
            output = root / (name + ".tif")
            result = export(output, profile, *options)
            if result.returncode or (args.opencl and not re.search(rf"process\s+CL\d+ .*\b{op}\b", result.stdout)):
                raise AssertionError(f"{name} did not render on the requested backend\n{result.stdout}")
            return cv2.imread(str(output), cv2.IMREAD_UNCHANGED)[32, 32::64, ::-1]

        for case, op in [("0185", "sigmoid"), ("0189", "agx"), ("0148", "filmicrgb")]:
            hdr = ("--pq-peak", "1000")
            edit(xmp, case, op, 1, 203)
            linear = render(op + "-linear", "LIN_REC2020", *hdr)
            narrow = render(op + "-narrow", "LIN_REC709", *hdr)
            sdr = render(op + "-sdr", "LIN_REC2020")
            np.testing.assert_allclose(sdr, render(op + "-white", "LIN_REC2020", "--pq-peak", "203"), atol=.001)
            # A linear file holds any color. Sigmoid ignores the output's primaries here, the others aim for them.
            difference = np.abs(narrow @ REC709_TO_REC2020.T - linear).max()
            assert difference < .001 if op == "sigmoid" else difference > .1
            if op == "filmicrgb":
                continue
            assert sdr[1].max() <= 1 < linear[1].min()
            # Decode PQ with ST 2084 and compare in units of reference white.
            code = render(op + "-pq", "PQ_REC2020", *hdr).astype(float)
            p = code ** (32 / 2523)
            light = (10000 / 203) * (np.maximum(p - .8359375, 0) / (18.8515625 - 18.6875 * p)) ** (16384 / 2610)
            np.testing.assert_allclose(light, linear.clip(min=0), atol=.001)
            np.testing.assert_allclose(render(op + "-preset", "PQ_REC2020"), code, atol=.001)
            # An override equals the same setting in the module, whatever the image has.
            for profile, name, options, expected in [(4, "NONE", (), linear), (22, "NONE", (), code),
                                                     (22, "LIN_REC2020", hdr, linear), (22, "LIN_REC2020", (), sdr)]:
                edit(xmp, case, op, profile, 1000)
                np.testing.assert_allclose(render(f"{op}-{profile}-{name}-{len(options)}", name, *options),
                                           expected, atol=.001)
            edit(xmp, case, op, 4, 1000, dither=True)
            np.testing.assert_allclose(render(op + "-dither", "NONE"), linear, atol=.001)
            # v5 had no peak. A PQ edit used 1000 nits.
            edit(xmp, case, op, 22)
            np.testing.assert_allclose(render(op + "-v5", "NONE"), code, atol=.001)
            edit(xmp, case, op, 22, 400)
            np.testing.assert_allclose(render(op + "-v6", "NONE"),
                                       render(op + "-400", "PQ_REC2020", "--pq-peak", "400"), atol=.001)

        # A file for a display says so.
        edit(xmp, "0185", "sigmoid", 2, 203)
        op = "sigmoid"
        np.testing.assert_allclose(render("display", "DISPLAY"), render("srgb", "SRGB"), atol=.001)
        render("adobe", "NONE")
        assert embedded_profile(root / "display.tif") not in (None, embedded_profile(root / "adobe.tif"))
        # Only a file that cannot hold the output is refused.
        for name, profile, options, accepted in [("sdr.exr", "NONE", (), True), ("pq.jpg", "PQ_REC2020", (), False),
                                                 ("linear.jpg", "LIN_REC2020", (), True),
                                                 ("hdr.jpg", "LIN_REC2020", ("--pq-peak", "1000"), False)]:
            assert (export(root / name, profile, *options).returncode == 0) == accepted, name


if __name__ == "__main__":
    main()
