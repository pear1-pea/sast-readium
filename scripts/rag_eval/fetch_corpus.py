#!/usr/bin/env python3
"""Fetch the pinned RAG evaluation corpus and verify SHA-256.

PDFs are deliberately not committed. The manifest is the source of truth for
the source URL, license note and content hash.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_MANIFEST = ROOT / "tests" / "rag_eval" / "corpus.json"
DEFAULT_DEST = ROOT / "tests" / "rag_eval" / "corpus"


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def verify(path: Path, expected: str) -> bool:
    return path.is_file() and sha256(path) == expected


def download(url: str, partial: Path) -> None:
    partial.parent.mkdir(parents=True, exist_ok=True)
    request = urllib.request.Request(
        url, headers={"User-Agent": "sast-readium-rag-eval/1"}
    )
    with urllib.request.urlopen(request, timeout=120) as response:
        with partial.open("wb") as handle:
            while True:
                block = response.read(1024 * 1024)
                if not block:
                    break
                handle.write(block)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    parser.add_argument("--dest", type=Path, default=DEFAULT_DEST)
    parser.add_argument("--only", action="append", default=[])
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()

    manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
    documents = manifest.get("documents", [])
    selected = set(args.only)
    matched = set()
    failures = 0
    for document in documents:
        document_id = document["document_id"]
        if selected and document_id not in selected:
            continue
        matched.add(document_id)
        destination = args.dest / document["filename"]
        expected = document["sha256"]
        if verify(destination, expected):
            print(f"ok      {document_id} {destination}")
            continue
        if args.check:
            print(f"missing {document_id} {destination}", file=sys.stderr)
            failures += 1
            continue
        partial = destination.with_suffix(destination.suffix + ".part")
        print(f"fetch   {document_id} {document['source_url']}")
        try:
            download(document["source_url"], partial)
        except Exception as exc:  # noqa: BLE001 - report the failing document
            partial.unlink(missing_ok=True)
            print(f"failed  {document_id}: {exc}", file=sys.stderr)
            failures += 1
            continue
        if not verify(partial, expected):
            actual = sha256(partial) if partial.is_file() else "missing"
            partial.unlink(missing_ok=True)
            print(
                f"hash mismatch {document_id}: expected {expected}, got {actual}",
                file=sys.stderr,
            )
            failures += 1
            continue
        # Replace only after the downloaded file has the pinned hash.
        partial.replace(destination)
        print(f"ok      {document_id} {destination}")
    missing = sorted(selected - matched)
    if missing:
        print(f"unknown document id(s): {', '.join(missing)}", file=sys.stderr)
        failures += len(missing)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
