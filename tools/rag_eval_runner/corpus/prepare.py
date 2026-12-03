#!/usr/bin/env python3
"""Prepare the pinned RFC PDFs and copy the authored JSONL dataset."""

import argparse
import hashlib
from pathlib import Path
import subprocess


RFC_EDITOR = "https://www.rfc-editor.org/rfc"
SOURCE_SHA256 = {
    "rfc2119": "3c2ceb7bfc84cd34720f4a5271338ab9d8280d34bdd1eb250c64306202f2ed8b",
    "rfc8259": "61a5378f4255c720beb2a4b4a63b29540147c140f36988bf086291989b4cd2d7",
    "rfc6902": "ded8fa1754ab1566fd72611c9d5bcde931cd2bdf8351889e2ef5b50efdf1eed4",
}


def read_source(name, source_dir):
    filename = f"{name}.txt"
    if source_dir is None:
        # Ignore user curl settings, and do not follow redirects.
        text = subprocess.check_output(
            [
                "curl",
                "-q",
                "--fail",
                "--silent",
                "--show-error",
                "--proto",
                "=https",
                "--max-time",
                "30",
                f"{RFC_EDITOR}/{filename}",
            ]
        )
    else:
        text = (source_dir / filename).read_bytes()
    actual = hashlib.sha256(text).hexdigest()
    if actual != SOURCE_SHA256[name]:
        raise ValueError(
            f"{filename}: expected SHA-256 {SOURCE_SHA256[name]}, got {actual}"
        )
    return text


def render_pdf(text):
    # Pinned sources are ASCII. The final form feed is followed by a newline.
    pages = text.split(b"\f")[:-1]
    page_refs = " ".join(f"{4 + 2 * i} 0 R" for i in range(len(pages)))
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        f"<< /Type /Pages /Count {len(pages)} /Kids [{page_refs}] >>".encode("ascii"),
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Courier /Encoding /WinAnsiEncoding >>",
    ]
    for page in pages:
        commands = [b"BT /F1 10 Tf 12 TL 1 0 0 1 72 750 Tm"]
        for line in page.splitlines():
            commands.append(b"<" + line.hex().encode("ascii") + b"> Tj T*")
        stream = b"\n".join([*commands, b"ET", b""])
        stream_ref = len(objects) + 2
        objects.append(
            b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
            b"/Resources << /Font << /F1 3 0 R >> >> "
            + f"/Contents {stream_ref} 0 R >>".encode("ascii")
        )
        objects.append(
            f"<< /Length {len(stream)} >>\nstream\n".encode("ascii")
            + stream
            + b"endstream"
        )

    pdf = bytearray(b"%PDF-1.4\n")
    offsets = []
    for number, body in enumerate(objects, start=1):
        offsets.append(len(pdf))
        pdf.extend(f"{number} 0 obj\n".encode("ascii") + body + b"\nendobj\n")
    xref = len(pdf)
    count = len(objects) + 1
    pdf.extend(f"xref\n0 {count}\n0000000000 65535 f \n".encode("ascii"))
    for offset in offsets:
        pdf.extend(f"{offset:010d} 00000 n \n".encode("ascii"))
    pdf.extend(
        f"trailer\n<< /Size {count} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode(
            "ascii"
        )
    )
    return bytes(pdf)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out-dir", required=True, type=Path, help="output directory")
    parser.add_argument(
        "--source-dir", type=Path, help="use local RFC .txt files offline"
    )
    args = parser.parse_args()

    try:
        pdfs = {
            name: render_pdf(read_source(name, args.source_dir))
            for name in SOURCE_SHA256
        }
        cases = Path(__file__).with_name("cases.jsonl").read_bytes()
        args.out_dir.mkdir(parents=True, exist_ok=True)
        for name, pdf in pdfs.items():
            (args.out_dir / f"{name}.pdf").write_bytes(pdf)
            print(f"{hashlib.sha256(pdf).hexdigest()}  {name}.pdf")
        dataset = args.out_dir / "cases.jsonl"
        dataset.write_bytes(cases)
        print(dataset)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    main()
