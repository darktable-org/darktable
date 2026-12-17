"""Check both Ultra HDR JPEG renditions. Requires darktable-cli, ImageMagick with UHDR, ExifTool, and NumPy."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import xml.etree.ElementTree as ET

import numpy as np


DT = "{http://darktable.sf.net/}"
RDF = "{http://www.w3.org/1999/02/22-rdf-syntax-ns#}"


def chart(directory):
    # The saturated Rec.2020 primaries expose an accidental sRGB intermediate.
    patches = [[.18, .18, .18], [1, 1, 1], [3, 3, 3], [3, .03, .03],
               [.03, 2, .03], [.03, .03, 2], [1, .2, .03], [.06, .09, .12]]
    pixels = np.tile(np.repeat(np.array(patches, dtype="<f4"), 40, axis=0), (81, 1, 1))
    image = directory / "chart.pfm"
    image.write_bytes(b"PF\n320 81\n-1.0\n" + pixels.tobytes())

    template = Path(__file__).parent / "integration/0185-sigmoid-pq-follow/sigmoid-pq-follow.xmp"
    for _, (prefix, uri) in ET.iterparse(template, events=["start-ns"]):
        ET.register_namespace(prefix, uri)
    xmp = ET.parse(template)
    desc = xmp.find(f".//{RDF}Description")
    history = desc.find(f"{DT}history/{RDF}Seq")
    sigmoid = next(item for item in history if item.get(DT + "operation") == "sigmoid")
    history.clear()
    colorin = ET.SubElement(history, RDF + "li")
    # colorin v7, linear Rec.2020 for input and work, no gamut clipping
    params = struct.pack("<i512siiii512s", 4, b"", 0, 0, 0, 4, b"")
    for key, value in dict(num="0", operation="colorin", enabled="1", modversion="7",
                           params=params.hex(), multi_name="", multi_priority="0").items():
        colorin.set(DT + key, value)
    sigmoid.set(DT + "num", "1")
    history.append(sigmoid)
    desc.set(DT + "history_end", "2")
    xmp.write(str(image) + ".xmp", encoding="utf-8", xml_declaration=True)
    return image


def samples(path, decoder="", options=()):
    raw = subprocess.check_output(["magick", *options, decoder + str(path), "-set", "colorspace",
                                   "sRGB", "-depth", "16", "-endian", "LSB", "rgb:-"])
    # Sample patch centers, away from JPEG block and gain-map interpolation boundaries.
    return np.frombuffer(raw, "<u2").reshape(81, 320, 3)[40, 20::40] / 65535.


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--workdir", type=Path, required=True)
    args = parser.parse_args()
    cli = args.cli.resolve()
    with tempfile.TemporaryDirectory(dir=args.workdir) as temp:
        root = Path(temp)
        image = chart(root)

        def export(name, profile, *options):
            output = root / name
            subprocess.run([cli, image, output, "--icc-type", profile, *options,
                            "--apply-custom-presets", "false", "--core", "--disable-opencl",
                            "--configdir", root / "config", "--cachedir", root / "cache",
                            "--library", ":memory:", "--conf", "write_sidecar_files=never",
                            "--conf", "plugins/darkroom/workflow=none",
                            "--conf", "plugins/imageio/format/png/bpp=16"], check=True)
            return output

        for gamut, sdr_profile in [("REC2020", "SRGB_TRC_REC2020"), ("P3", "DISPLAY_P3")]:
            sdr = samples(export(f"sdr-{gamut}.png", sdr_profile))
            bright_gray = []
            for peak in (203, 1000):
                profile = "PQ_" + gamut
                peak_option = ["--pq-peak", str(peak)]
                hdr = samples(export(f"hdr-{gamut}-{peak}.png", profile, *peak_option))
                jpeg = export(f"{gamut}-{peak}.jpg", profile, "--out-ext", "uhdr", *peak_option)
                np.testing.assert_allclose(samples(jpeg, "JPEG:"), sdr, atol=.015)
                reconstructed = samples(jpeg, "UHDR:", ["-define", "uhdr:output-color-transfer=pq"])
                np.testing.assert_allclose(reconstructed, hdr, atol=.02)
                bright_gray.append(reconstructed[2].mean())
                tags = json.loads(subprocess.check_output(
                    ["exiftool", "-j", "-n", "-G1", "-MPImageLength", "-MPImageStart",
                     "-Subject", str(jpeg)]))[0]
                offset = tags["MPImage2:MPImageStart"]
                assert offset == tags["MPImage1:MPImageLength"]
                assert offset + tags["MPImage2:MPImageLength"] == jpeg.stat().st_size
                assert jpeg.read_bytes()[offset:offset + 2] == bytes.fromhex("ffd8")
                assert "Folk" in tags["XMP-dc:Subject"]
            assert bright_gray[1] > bright_gray[0] + .05

        metadata = json.loads(subprocess.check_output(
            ["exiftool", "-j", "-ProfileDescription", str(root / "hdr-REC2020-1000.png")]))[0]
        assert "Rec2020" in metadata["ProfileDescription"]


if __name__ == "__main__":
    main()
