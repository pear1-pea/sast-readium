#!/usr/bin/env python3
"""Validate RAG evaluation annotations.

Two layers:

1. JSON Schema (draft 2020-12) when ``jsonschema`` is installed.
2. Semantic checks that do not depend on third-party packages: ids, page
   ranges, page labels, expected_pages vs evidence pages, unsupported-extraction
   contract and, when the local corpus exists, PDF SHA-256.

Exit codes: 0 clean, 1 semantic/schema errors, 2 environment error.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from collections import Counter
from pathlib import Path
from typing import Any

PAGE_LABEL_PREFIX = "p. "
PAGE_LABEL_SUFFIX = " of PDF"


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def load_json(path: Path) -> Any:
    with path.open(encoding="utf-8") as handle:
        return json.load(handle)


def check_schema(schema_path: Path, data: Any, require: bool) -> list[str]:
    try:
        import jsonschema
    except ImportError:
        if require:
            raise SystemExit(
                "jsonschema is required for this run: "
                "python3 -m pip install jsonschema"
            )
        print(
            "note: jsonschema not installed; only semantic checks ran "
            "(use --require-jsonschema for sign-off)",
            file=sys.stderr,
        )
        return []

    schema = load_json(schema_path)
    validator_cls = jsonschema.validators.validator_for(schema)
    validator = validator_cls(schema)
    errors = []
    for error in sorted(validator.iter_errors(data), key=lambda item: item.path):
        location = "/".join(str(part) for part in error.absolute_path) or "<root>"
        errors.append(f"schema: {location}: {error.message}")
    return errors


def label_ok(page_index: int, label: str) -> bool:
    if not label:
        return True
    expected = f"{PAGE_LABEL_PREFIX}{page_index + 1}{PAGE_LABEL_SUFFIX}"
    return label == expected


def rects_ok(rects: Any, page_size: Any) -> str | None:
    if not isinstance(rects, list) or not rects:
        return "rects_pdf_points must be a non-empty array"
    if (
        not isinstance(page_size, list)
        or len(page_size) != 2
        or page_size[0] <= 0
        or page_size[1] <= 0
    ):
        return "page_size_pdf_points must be two positive numbers"
    for rect in rects:
        if not isinstance(rect, list) or len(rect) != 4:
            return "each rect must have four numbers"
        x, y, width, height = (float(value) for value in rect)
        if width <= 0 or height <= 0:
            return "rect width and height must be positive"
        if x < 0 or y < 0:
            return "rect starts outside the page"
        if x + width > page_size[0] + 1.0 or y + height > page_size[1] + 1.0:
            return "rect extends outside the page"
    return None


def semantic_errors(
    annotations: dict[str, Any],
    corpus: dict[str, Any],
    corpus_dir: Path | None,
) -> tuple[list[str], dict[str, Any]]:
    errors: list[str] = []
    counts: Counter[str] = Counter()

    if annotations.get("schema_version") != 2:
        errors.append("annotations: unsupported schema_version")
    if annotations.get("corpus_id") != corpus.get("corpus_id"):
        errors.append("annotations: corpus_id does not match corpus manifest")

    documents = {document["document_id"]: document for document in corpus["documents"]}
    questions = annotations.get("questions") or []
    if not questions:
        errors.append("annotations: no questions")

    question_ids: set[str] = set()
    evidence_ids: set[str] = set()
    for question in questions:
        qid = question.get("question_id", "<missing>")
        prefix = f"{qid}: "

        if qid in question_ids:
            errors.append(prefix + "duplicate question_id")
        question_ids.add(qid)

        document_id = question.get("document_id")
        document = documents.get(document_id)
        if document is None:
            errors.append(prefix + f"unknown document_id {document_id!r}")
            page_count = 0
        else:
            page_count = int(document["page_count"])

        answerability = question.get("answerability")
        expectation = question.get("extraction_expectation")
        counts[f"answerability:{answerability}"] += 1
        counts[f"extraction:{expectation}"] += 1
        if expectation == "unsupported":
            counts["unsupported"] += 1

        evidence = question.get("required_evidence") or []
        answer_points = question.get("expected_answer_points") or []
        expected_pages = question.get("expected_pages") or []
        source_pages = question.get("source_pages") or []
        anchor = question.get("source_anchor")

        if answerability == "answerable":
            counts["answerable"] += 1
            if not answer_points:
                errors.append(
                    prefix + "answerable question needs expected_answer_points"
                )
            if expectation == "unsupported":
                if evidence:
                    errors.append(
                        prefix + "unsupported question must not carry evidence"
                    )
                if not source_pages:
                    errors.append(prefix + "unsupported question needs source_pages")
                if not anchor:
                    errors.append(prefix + "unsupported question needs source_anchor")
                elif anchor.get("pdf_page_index") not in source_pages:
                    errors.append(prefix + "source_anchor page is not in source_pages")
            else:
                if not evidence:
                    errors.append(prefix + "answerable question needs evidence")
                if not expected_pages:
                    errors.append(prefix + "answerable question needs expected_pages")
        elif answerability == "unanswerable":
            counts["unanswerable"] += 1
            if evidence:
                errors.append(prefix + "unanswerable question must not carry evidence")
        else:
            errors.append(prefix + f"invalid answerability {answerability!r}")

        if expectation not in {"supported", "partial", "unsupported"}:
            errors.append(prefix + f"invalid extraction_expectation {expectation!r}")

        for page in expected_pages:
            if page_count and not 0 <= int(page) < page_count:
                errors.append(prefix + f"expected page out of range: {page}")
        for page in source_pages:
            if page_count and not 0 <= int(page) < page_count:
                errors.append(prefix + f"source page out of range: {page}")

        evidence_pages = set()
        for item in evidence:
            evidence_id = item.get("evidence_id", "<missing>")
            item_prefix = prefix + f"evidence {evidence_id}: "
            if evidence_id in evidence_ids:
                errors.append(item_prefix + "duplicate evidence_id")
            evidence_ids.add(evidence_id)

            page_index = item.get("pdf_page_index", -1)
            if page_count and not 0 <= int(page_index) < page_count:
                errors.append(item_prefix + "page index out of range")
            if not label_ok(int(page_index), item.get("page_label", "")):
                errors.append(item_prefix + "page_label must be p. <index+1> of PDF")
            evidence_pages.add(int(page_index))

            quote = item.get("quote") or ""
            if not quote.strip():
                errors.append(item_prefix + "quote is empty")
            problem = rects_ok(
                item.get("rects_pdf_points"), item.get("page_size_pdf_points")
            )
            if problem:
                errors.append(item_prefix + problem)

        if answerability == "answerable" and expectation in {"supported", "partial"}:
            if set(int(page) for page in expected_pages) != evidence_pages:
                errors.append(prefix + "expected_pages != evidence page set")

        if anchor:
            page_index = anchor.get("pdf_page_index", -1)
            if page_count and not 0 <= int(page_index) < page_count:
                errors.append(prefix + "source_anchor page out of range")
            if not label_ok(int(page_index), anchor.get("page_label", "")):
                errors.append(prefix + "source_anchor page_label mismatch")
            problem = rects_ok(
                anchor.get("rects_pdf_points"), anchor.get("page_size_pdf_points")
            )
            if problem:
                errors.append(prefix + "source_anchor: " + problem)

    verified_pdfs = 0
    if corpus_dir is not None and corpus_dir.is_dir():
        for document_id, document in documents.items():
            path = corpus_dir / document["filename"]
            if not path.is_file():
                print(
                    f"note: PDF not present, skipped hash check: {path}",
                    file=sys.stderr,
                )
                continue
            actual = sha256(path)
            if actual != document["sha256"]:
                errors.append(
                    f"{document_id}: PDF SHA-256 mismatch "
                    f"(expected {document['sha256']}, actual {actual})"
                )
            else:
                verified_pdfs += 1

    summary = {
        "questions": len(questions),
        "evidence": sum(
            len(question.get("required_evidence") or []) for question in questions
        ),
        "pdfs_verified": verified_pdfs,
        "answerable": counts["answerable"],
        "unanswerable": counts["unanswerable"],
        "unsupported": counts["unsupported"],
        "supported": counts["extraction:supported"],
        "partial": counts["extraction:partial"],
    }
    return errors, summary


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--corpus",
        type=Path,
        default=Path("tests/rag_eval/corpus.json"),
        help="corpus manifest",
    )
    parser.add_argument(
        "--annotations",
        type=Path,
        default=Path("tests/rag_eval/annotations.json"),
        help="annotation file",
    )
    parser.add_argument(
        "--schema",
        type=Path,
        default=Path("tests/rag_eval/annotations.schema.json"),
        help="JSON schema",
    )
    parser.add_argument(
        "--corpus-dir",
        type=Path,
        default=None,
        help="directory with local PDFs; hashes are verified when present",
    )
    parser.add_argument(
        "--require-jsonschema",
        action="store_true",
        help="fail when the jsonschema package is not installed",
    )
    parser.add_argument(
        "--report-json",
        type=Path,
        default=None,
        help="write a machine-readable validation summary",
    )
    args = parser.parse_args()

    corpus = load_json(args.corpus)
    annotations = load_json(args.annotations)

    errors = check_schema(args.schema, annotations, args.require_jsonschema)
    semantic, summary = semantic_errors(annotations, corpus, args.corpus_dir)
    errors.extend(semantic)

    summary["errors"] = len(errors)
    if args.report_json:
        args.report_json.parent.mkdir(parents=True, exist_ok=True)
        args.report_json.write_text(
            json.dumps(
                {"summary": summary, "errors": errors}, ensure_ascii=False, indent=2
            )
            + "\n",
            encoding="utf-8",
        )

    print(
        "annotations: "
        f"{summary['questions']} questions, {summary['evidence']} evidence, "
        f"answerable {summary['answerable']}, unanswerable {summary['unanswerable']}, "
        f"supported {summary['supported']}, partial {summary['partial']}, "
        f"unsupported {summary['unsupported']}, "
        f"pdfs verified {summary['pdfs_verified']}"
    )
    if errors:
        print(f"annotations schema/semantic check FAILED ({len(errors)} errors)")
        for error in errors:
            print("  - " + error)
        return 1
    print("annotations schema/semantic check ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
