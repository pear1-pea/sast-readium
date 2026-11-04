#!/usr/bin/env python3
"""Freeze a baseline report directory and prepare the human sign-off packet.

This tool does NOT sign anything. It copies reports to a stable directory,
records hashes and revisions, checks completeness and writes a review worksheet
plus a sign-off record template for an independent human reviewer.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import shutil
import subprocess
import sys
import urllib.error
import urllib.request
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
WORKSPACE_NAME = "reports"
SKIP_NAMES = {"__pycache__", "work"}


def now() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def load_json(path: Path) -> Any:
    with path.open(encoding="utf-8") as handle:
        return json.load(handle)


def git(*arguments: str) -> str | None:
    try:
        result = subprocess.run(
            ["git", *arguments],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
    except OSError:
        return None
    return result.stdout.strip() if result.returncode == 0 else None


def git_diff_sha256() -> str | None:
    try:
        result = subprocess.run(
            ["git", "diff", "--binary", "HEAD"],
            cwd=REPO_ROOT,
            capture_output=True,
            check=False,
        )
    except OSError:
        return None
    if result.returncode != 0:
        return None
    return hashlib.sha256(result.stdout).hexdigest()


def model_digests(endpoint: str) -> tuple[dict[str, str], str | None]:
    if not endpoint:
        return {}, None
    try:
        with urllib.request.urlopen(
            endpoint.rstrip("/") + "/api/tags", timeout=5
        ) as reply:
            payload = json.loads(reply.read().decode("utf-8"))
    except (urllib.error.URLError, OSError, ValueError) as error:
        return {}, f"{endpoint}/api/tags unreachable: {error}"
    return {
        item.get("name") or item.get("model"): item.get("digest", "")
        for item in payload.get("models", [])
        if item.get("name") or item.get("model")
    }, None


def ignore_work(directory: str, names: list[str]) -> set[str]:
    ignored = set()
    for name in names:
        if name in SKIP_NAMES or name.startswith("work-"):
            ignored.add(name)
        elif name.endswith(".sqlite") or name.endswith(".sqlite-wal"):
            ignored.add(name)
    return ignored


def report_roots(base: Path) -> dict[str, Path]:
    """Map logical phase names to directories for both layouts."""
    roots: dict[str, Path] = {}
    nested = base / WORKSPACE_NAME
    search = nested if nested.is_dir() else base
    for path in search.iterdir() if search.is_dir() else []:
        if not path.is_dir():
            continue
        if path.name.startswith("answers-r"):
            roots[path.name] = path
        elif path.name.startswith("retrieval-"):
            roots[path.name] = path
        elif path.name == "retrieval":
            roots["retrieval"] = path
        elif path.name == "parse":
            roots["parse"] = path
    return roots


def answer_metrics(path: Path) -> dict[str, Any]:
    if not path.is_file():
        return {}
    data = load_json(path)
    stages = data.get("stages") or {}
    validation = stages.get("validation") or {}
    generation = stages.get("generation") or {}
    metrics = data.get("metrics") or {}
    config = data.get("config") or {}
    return {
        "citation_markers": validation.get("citation_markers", 0),
        "valid_citations": validation.get("valid_citations", 0),
        "answer_chars": len(generation.get("answer") or ""),
        "degraded": bool(generation.get("degraded")),
        "errors": data.get("errors") or [],
        "extraction_observed": metrics.get("extraction_observed"),
        "unsupported_handled_correctly": metrics.get("unsupported_handled_correctly"),
        "end_to_end_mechanical_success": metrics.get("end_to_end_mechanical_success"),
        "run_git_revision": config.get("git_revision"),
        "run_git_dirty": config.get("git_dirty"),
        "chat_model": config.get("chat_model"),
        "chat_model_revision": config.get("chat_model_revision"),
        "embedding_model": config.get("embedding_model"),
        "embedding_revision": config.get("embedding_revision"),
    }


def retrieval_metrics(path: Path) -> float | None:
    if not path.is_file():
        return None
    data = load_json(path)
    stages = data.get("stages") or {}
    value = (stages.get("context") or {}).get("recall")
    if value is None:
        value = (stages.get("retrieval") or {}).get("recall")
    return value if isinstance(value, (int, float)) else None


def scan_runtime_identity(roots: Path) -> dict[str, Any]:
    """Read config identity from every report, not only the frozen tree."""
    revisions: Counter[str] = Counter()
    dirty: Counter[bool] = Counter()
    chat: Counter[tuple[str, str]] = Counter()
    embedding: Counter[tuple[str, str]] = Counter()
    unreadable: list[str] = []
    reports = 0
    for path in sorted(roots.rglob("*.json")):
        try:
            data = load_json(path)
        except (OSError, ValueError):
            unreadable.append(str(path.relative_to(roots)))
            continue
        config = data.get("config")
        if not isinstance(config, dict) or not config.get("git_revision"):
            continue
        reports += 1
        revisions[str(config["git_revision"])] += 1
        dirty[bool(config.get("git_dirty"))] += 1
        if config.get("chat_model_revision"):
            chat[
                (
                    str(config.get("chat_model") or ""),
                    str(config["chat_model_revision"]),
                )
            ] += 1
        if config.get("embedding_revision"):
            embedding[
                (
                    str(config.get("embedding_model") or ""),
                    str(config["embedding_revision"]),
                )
            ] += 1
    return {
        "reports_with_config": reports,
        "git_revisions": sorted(revisions),
        "git_dirty_values": sorted(dirty),
        "chat_models": [
            {"model": model, "digest": digest, "reports": count}
            for (model, digest), count in sorted(chat.items())
        ],
        "embedding_models": [
            {"model": model, "digest": digest, "reports": count}
            for (model, digest), count in sorted(embedding.items())
        ],
        "unreadable_reports": unreadable,
    }


def find_first(root: Path, patterns: list[str]) -> Path | None:
    for pattern in patterns:
        matches = sorted(root.glob(pattern))
        if matches:
            return matches[0]
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--dest", type=Path, required=True)
    parser.add_argument(
        "--corpus", type=Path, default=REPO_ROOT / "tests/rag_eval/corpus.json"
    )
    parser.add_argument(
        "--annotations",
        type=Path,
        default=REPO_ROOT / "tests/rag_eval/annotations.json",
    )
    parser.add_argument(
        "--corpus-dir", type=Path, default=REPO_ROOT / "tests/rag_eval/corpus"
    )
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--endpoint", default="")
    parser.add_argument(
        "--allow-dirty",
        action="store_true",
        help="accept reports whose runtime git_dirty is true or revision differs",
    )
    parser.add_argument(
        "--copy",
        choices=["full", "compact", "none"],
        default="full",
        help="full copies reports verbatim; compact drops per-page text",
    )
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()

    source = args.source.expanduser().resolve()
    dest = args.dest.expanduser().resolve()
    if not source.is_dir():
        print(f"error: source does not exist: {source}")
        return 2
    if dest.exists() and any(dest.iterdir()) and not args.force:
        print(f"error: destination is not empty: {dest} (pass --force)")
        return 2
    dest.mkdir(parents=True, exist_ok=True)

    annotations = load_json(args.annotations)
    corpus = load_json(args.corpus)
    questions = annotations["questions"]
    roots = report_roots(source)

    if args.copy == "full":
        source_reports = (
            source / WORKSPACE_NAME if (source / WORKSPACE_NAME).is_dir() else source
        )
        shutil.copytree(
            source_reports,
            dest / WORKSPACE_NAME,
            dirs_exist_ok=True,
            ignore=ignore_work,
        )
        for name in ("manifest.json", "summary.json", "summary.md"):
            if (source / name).is_file():
                shutil.copy2(source / name, dest / name)
        report_base = dest / WORKSPACE_NAME
    elif args.copy == "compact":
        report_base = dest / WORKSPACE_NAME
        source_reports = (
            source / WORKSPACE_NAME if (source / WORKSPACE_NAME).is_dir() else source
        )
        shutil.copytree(
            source_reports,
            report_base,
            dirs_exist_ok=True,
            ignore=ignore_work,
        )
        for name in ("manifest.json", "summary.json", "summary.md"):
            if (source / name).is_file():
                shutil.copy2(source / name, dest / name)
        removed = 0
        for path in report_base.rglob("*.json"):
            try:
                data = load_json(path)
            except (OSError, ValueError):
                continue
            pages = (((data.get("stages") or {}).get("parse") or {}).get("pages")) or []
            changed = False
            for page in pages:
                if page.get("text"):
                    page["text"] = ""
                    page["text_removed_for_signoff"] = True
                    changed = True
                    removed += 1
            if changed:
                path.write_text(
                    json.dumps(data, ensure_ascii=False, indent=2) + "\n",
                    encoding="utf-8",
                )
        print(f"compact copy: removed page text from {removed} pages")
    else:
        report_base = source

    final_roots = report_roots(report_base)
    if args.copy == "none":
        final_roots = roots

    missing: list[str] = []
    rows: list[dict[str, Any]] = []
    run_revisions: set[str] = set()
    run_dirty: set[bool] = set()
    run_chat: set[tuple[str, str]] = set()
    run_embedding: set[tuple[str, str]] = set()
    for question in questions:
        qid = question["question_id"]
        answer_dir = final_roots.get("answers-r1")
        answer_path = answer_dir / f"{qid}.json" if answer_dir else None
        if answer_path is None or not answer_path.is_file():
            missing.append(f"answers-r1/{qid}.json")
        metrics = answer_metrics(answer_path) if answer_path else {}
        if metrics.get("run_git_revision"):
            run_revisions.add(str(metrics["run_git_revision"]))
            run_dirty.add(bool(metrics.get("run_git_dirty")))
        if metrics.get("chat_model"):
            run_chat.add(
                (
                    str(metrics["chat_model"]),
                    str(metrics.get("chat_model_revision") or ""),
                )
            )
        if metrics.get("embedding_model"):
            run_embedding.add(
                (
                    str(metrics["embedding_model"]),
                    str(metrics.get("embedding_revision") or ""),
                )
            )

        hybrid_path = None
        hybrid_dir = final_roots.get("retrieval-hybrid")
        if hybrid_dir:
            hybrid_path = hybrid_dir / f"{qid}.json"
        if hybrid_path is None or not hybrid_path.is_file():
            hybrid_path = find_first(
                final_roots.get("retrieval", Path("/nonexistent")),
                [f"{qid}-hybrid.json", f"{qid}.json"],
            )
        recall = retrieval_metrics(hybrid_path) if hybrid_path else None

        for index in range(2, args.rounds + 1):
            directory = final_roots.get(f"answers-r{index}")
            if directory and not (directory / f"{qid}.json").is_file():
                missing.append(f"answers-r{index}/{qid}.json")

        rows.append(
            {
                "question_id": qid,
                "document_id": question["document_id"],
                "category": question.get("category", ""),
                "answerability": question["answerability"],
                "extraction_expectation": question["extraction_expectation"],
                "hybrid_context_recall": "" if recall is None else f"{recall:.3f}",
                "citation_markers": metrics.get("citation_markers", ""),
                "valid_citations": metrics.get("valid_citations", ""),
                "annotation_verdict": "",
                "answer_points_score": "",
                "unsupported_claims": "",
                "refusal_correct": "",
                "citation_supports_claim": "",
                "page_correct": "",
                "notes": "",
                "reviewer": "",
            }
        )

    worksheet = dest / "worksheet.csv"
    with worksheet.open("w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)

    files = sorted(path for path in dest.rglob("*") if path.is_file())
    manifest_lines = [f"{sha256(path)}  {path.relative_to(dest)}" for path in files]
    (dest / "MANIFEST.sha256").write_text(
        "\n".join(manifest_lines) + "\n", encoding="utf-8"
    )

    digests, digest_error = model_digests(args.endpoint)
    corpus_documents = {
        document["document_id"]: {
            "filename": document["filename"],
            "expected_sha256": document["sha256"],
            "actual_sha256": sha256(args.corpus_dir / document["filename"])
            if (args.corpus_dir / document["filename"]).is_file()
            else None,
        }
        for document in corpus["documents"]
    }
    runtime = scan_runtime_identity(report_base)
    expected_revision = git("rev-parse", "HEAD")
    runtime_ok = (
        runtime["reports_with_config"] > 0
        and runtime["git_revisions"] == [expected_revision]
        and runtime["git_dirty_values"] == [False]
        and not runtime["unreadable_reports"]
    )

    freeze = {
        "baseline_id": dest.name,
        "frozen_at": now(),
        "source": str(source),
        "copy_mode": args.copy,
        "git_revision": git("rev-parse", "HEAD"),
        "git_dirty": bool(git("status", "--porcelain")),
        "git_status_at_freeze": git("status", "--porcelain"),
        "git_diff_sha256_at_freeze": git_diff_sha256(),
        "corpus_manifest_sha256": sha256(args.corpus),
        "annotations_sha256": sha256(args.annotations),
        "documents": corpus_documents,
        "models": {
            "endpoint": args.endpoint,
            "digests": digests,
            "digest_error": digest_error,
        },
        "questions": len(questions),
        "missing_reports": missing,
        "runtime_identity": runtime,
        "runtime_identity_ok": runtime_ok,
        "run_config": {
            "git_revisions": sorted(run_revisions),
            "git_dirty_values": sorted(run_dirty),
            "chat_models": [
                {"model": model, "digest": digest} for model, digest in sorted(run_chat)
            ],
            "embedding_models": [
                {"model": model, "digest": digest}
                for model, digest in sorted(run_embedding)
            ],
        },
        "completeness": {
            "answers_r1": f"{len(questions) - len([m for m in missing if m.startswith('answers-r1')])}/{len(questions)}",
            "answers_rounds": args.rounds,
        },
        "worksheet": str(worksheet.relative_to(dest)),
        "manifest": "MANIFEST.sha256",
        "signed": False,
    }
    (dest / "freeze.json").write_text(
        json.dumps(freeze, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )

    embedding_text = (
        ", ".join(
            f"{model} {digest[:12]}..." for model, digest in sorted(run_embedding)
        )
        or "{digest}"
    )
    chat_text = (
        ", ".join(f"{model} {digest[:12]}..." for model, digest in sorted(run_chat))
        or "{digest}"
    )
    run_revision_text = ", ".join(sorted(run_revisions)) or "{sha}"

    template = f"""# Baseline sign-off record

This record is filled and signed by an independent human reviewer. It is not a
machine-generated pass. Copy it to `SIGNOFF.md`, fill every field, and keep the
worksheet next to it.

Baseline: {dest.name}
Git revision at freeze: {freeze['git_revision']}
Git revision used by the run: {run_revision_text}
Git dirty at freeze: {freeze['git_dirty']}
Git diff sha256 at freeze: {freeze['git_diff_sha256_at_freeze']}
Corpus manifest sha256: {freeze['corpus_manifest_sha256']}
Annotations sha256: {freeze['annotations_sha256']}
PDF hashes verified: {{yes/no}}
Models: {embedding_text} / {chat_text}
Reviewer (independent, not an annotation author): {{name}}
Date: {{YYYY-MM-DD}}
Rows reviewed: {{n}}/{len(questions)}
Annotations verdict: {{accept / accept-with-exceptions / reject}}
Answer scoring: {{n}}/{len(questions)} reviewed
Annotation verdict counts: accept {{n}}, accept-with-minor-fix {{n}}, reject {{n}}
Unsupported/partial cases: {{list question ids + outcome}}
Known exceptions: {{list, do not silently pass}}
Rejected or unreviewed rows: {{list}}
Signature: {{signature}}

## Reviewer checklist

- [ ] Every row has an annotation verdict and an answer score.
- [ ] Every citation is checked for support, not only for a legal id.
- [ ] Refusals are judged against `answerability`, not against answer style.
- [ ] Location answers state the PDF page; visible page = index + 1.
- [ ] Unsupported rows show the degraded notice, not a normal answer.
- [ ] Exceptions and unattributed items are written down, not omitted.
- [ ] No annotation was edited to make a result pass.

## Files

- `worksheet.csv`: per-question review sheet
- `freeze.json`: revisions, hashes, completeness
- `MANIFEST.sha256`: hashes of every frozen file
"""
    (dest / "SIGNOFF.template.md").write_text(template, encoding="utf-8")

    print(f"frozen: {dest}")
    print(f"questions: {len(questions)}, missing reports: {len(missing)}")
    for item in missing[:20]:
        print("  missing: " + item)
    if len(missing) > 20:
        print(f"  ... {len(missing) - 20} more")
    print(
        "runtime identity: "
        f"{runtime['reports_with_config']} reports, "
        f"revisions {runtime['git_revisions']}, "
        f"dirty {runtime['git_dirty_values']}, "
        f"ok={runtime_ok}"
    )
    if not runtime_ok and not args.allow_dirty:
        print(
            "error: report runtime identity is not clean; pass --allow-dirty "
            "to freeze a provisional packet anyway"
        )
    if digest_error:
        print(f"warning: {digest_error}", file=sys.stderr)
    print(f"worksheet: {worksheet}")
    print(f"template: {dest / 'SIGNOFF.template.md'}")
    print("this tool did not sign the baseline; a human reviewer must do that")
    return 0 if not missing and (runtime_ok or args.allow_dirty) else 1


if __name__ == "__main__":
    raise SystemExit(main())
