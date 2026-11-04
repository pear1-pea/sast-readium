#!/usr/bin/env python3
"""Run the fixed Ask PDF real-corpus baseline.

Phases: parse -> lexical/vector/hybrid retrieval -> N answer rounds. One index
per document; later phases pass ``--reuse-index``. Every stage writes a JSON
report and a log; any tool failure makes the script exit non-zero instead of
silently skipping a question.

Example:

    python3 scripts/rag_eval/run_baseline.py \
        --out-dir ~/sast-readium-eval/baseline-35-v1 \
        --rounds 3 --endpoint http://127.0.0.1:11435
"""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]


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
    if result.returncode != 0:
        return None
    return result.stdout.strip()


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
    try:
        with urllib.request.urlopen(
            endpoint.rstrip("/") + "/api/tags", timeout=5
        ) as reply:
            payload = json.loads(reply.read().decode("utf-8"))
    except (urllib.error.URLError, OSError, ValueError) as error:
        return {}, f"{endpoint}/api/tags unreachable: {error}"
    digests = {}
    for item in payload.get("models", []):
        name = item.get("name") or item.get("model")
        if name:
            digests[name] = item.get("digest", "")
    return digests, None


def mean(values: list[float]) -> float | None:
    return round(sum(values) / len(values), 6) if values else None


def build_command(
    args: argparse.Namespace, question_id: str, mode: str, retrieval: str, out: Path
) -> list[str]:
    command = [
        str(args.build / "tests" / "rag_eval"),
        "--corpus",
        str(args.corpus),
        "--annotations",
        str(args.annotations),
        "--corpus-dir",
        str(args.corpus_dir),
        "--question",
        question_id,
        "--mode",
        mode,
        "--retrieval",
        retrieval,
        "--top-k",
        str(args.top_k),
        "--endpoint",
        args.endpoint,
        "--embed-model",
        args.embed_model,
        "--chat-model",
        args.chat_model,
        "--out",
        str(out),
    ]
    if mode != "parse":
        command.extend(["--reuse-index", "--work-dir", str(args.work_dir)])
    return command


def report_usable(path: Path) -> bool:
    if not path.is_file():
        return False
    try:
        data = load_json(path)
    except (OSError, ValueError):
        return False
    return not (data.get("errors") or [])


def run_stage(
    args: argparse.Namespace,
    label: str,
    question_id: str,
    mode: str,
    retrieval: str,
    report_dir: Path,
    log_dir: Path,
) -> tuple[bool, str | None]:
    report = report_dir / f"{question_id}.json"
    log_path = log_dir / f"{question_id}.log"
    command = build_command(args, question_id, mode, retrieval, report)
    if args.dry_run:
        print(f"[dry-run] {label}/{question_id}: {' '.join(command)}")
        return True, None
    if not args.force and report_usable(report):
        print(f"[resume] {label}/{question_id} (report already complete)")
        return True, None
    report_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)
    with log_path.open("w", encoding="utf-8") as log:
        log.write("$ " + " ".join(command) + "\n\n")
        log.flush()
        try:
            result = subprocess.run(
                command,
                cwd=REPO_ROOT,
                stdout=log,
                stderr=subprocess.STDOUT,
                timeout=args.timeout,
                check=False,
            )
        except subprocess.TimeoutExpired:
            print(f"TIMEOUT {label}/{question_id} (see {log_path})")
            return False, "timeout"
    if result.returncode != 0:
        print(f"FAIL {label}/{question_id} rc={result.returncode} (see {log_path})")
        return False, f"rc={result.returncode}"
    if not report.is_file():
        print(f"FAIL {label}/{question_id}: report missing")
        return False, "report missing"
    return True, None


def report_metrics(path: Path) -> dict[str, Any]:
    if not path.is_file():
        return {}
    try:
        data = load_json(path)
    except (OSError, ValueError):
        return {}
    stages = data.get("stages") or {}
    generation = stages.get("generation") or {}
    validation = stages.get("validation") or {}
    metrics = data.get("metrics") or {}
    return {
        "parse_ok": bool((stages.get("parse") or {}).get("success")),
        "retrieval_recall": (stages.get("retrieval") or {}).get("recall"),
        "expanded_recall": (stages.get("expansion") or {}).get("recall"),
        "context_recall": (stages.get("context") or {}).get("recall"),
        "retrieval_evidence": len(
            (stages.get("retrieval") or {}).get("evidence") or []
        ),
        "answer_chars": len(generation.get("answer") or ""),
        "degraded": bool(generation.get("degraded")),
        "degraded_reason": generation.get("reason"),
        "citation_markers": validation.get("citation_markers", 0),
        "valid_citations": validation.get("valid_citations", 0),
        "answer_elapsed_ms": generation.get("elapsed_ms"),
        "extraction_observed": metrics.get("extraction_observed"),
        "source_answer_present": metrics.get("source_answer_present"),
        "end_to_end_eligible": metrics.get("end_to_end_eligible"),
        "end_to_end_mechanical_success": metrics.get("end_to_end_mechanical_success"),
        "unsupported_handled_correctly": metrics.get("unsupported_handled_correctly"),
        "errors": data.get("errors") or [],
    }


def summarize(
    args: argparse.Namespace,
    questions: list[dict[str, Any]],
    modes: list[str],
    rounds: int,
    report_root: Path,
) -> dict[str, Any]:
    retrieval: dict[str, Any] = {}
    for mode in modes:
        per_question = {}
        values = []
        for question in questions:
            qid = question["question_id"]
            metrics = report_metrics(report_root / f"retrieval-{mode}" / f"{qid}.json")
            per_question[qid] = {
                "document_id": question["document_id"],
                "recall": metrics.get("retrieval_recall"),
                "expanded_recall": metrics.get("expanded_recall"),
                "context_recall": metrics.get("context_recall"),
                "evidence": metrics.get("retrieval_evidence"),
            }
            recall = metrics.get("context_recall")
            if isinstance(recall, (int, float)):
                values.append(float(recall))
        by_document: dict[str, list[float]] = {}
        for qid, item in per_question.items():
            recall = item["context_recall"]
            if isinstance(recall, (int, float)):
                by_document.setdefault(item["document_id"], []).append(float(recall))
        retrieval[mode] = {
            "mean_context_recall": mean(values),
            "denominator": len(values),
            "by_document": {
                document: mean(doc_values)
                for document, doc_values in by_document.items()
            },
            "per_question": per_question,
        }

    answers: dict[str, Any] = {}
    for index in range(1, rounds + 1):
        rows = []
        for question in questions:
            qid = question["question_id"]
            metrics = report_metrics(report_root / f"answers-r{index}" / f"{qid}.json")
            rows.append({"question_id": qid, **metrics})
        answers[f"round-{index}"] = {
            "questions": len(rows),
            "answer_available": sum(1 for row in rows if row["answer_chars"]),
            "degraded": sum(1 for row in rows if row["degraded"]),
            "citation_markers": sum(int(row["citation_markers"] or 0) for row in rows),
            "valid_citations": sum(int(row["valid_citations"] or 0) for row in rows),
            "mean_elapsed_ms": mean(
                [
                    float(row["answer_elapsed_ms"])
                    for row in rows
                    if isinstance(row["answer_elapsed_ms"], (int, float))
                ]
            ),
            "tool_errors": sum(1 for row in rows if row["errors"]),
            "rows": rows,
        }

    extraction = {}
    unsupported_expected = 0
    unsupported_observed = 0
    unsupported_handled = 0
    end_to_end_eligible = 0
    end_to_end_success = 0
    for question in questions:
        qid = question["question_id"]
        source = (
            "answers-r1" if rounds else f"retrieval-{modes[0]}" if modes else "parse"
        )
        metrics = report_metrics(report_root / source / f"{qid}.json")
        observed = metrics.get("extraction_observed")
        extraction[qid] = observed
        if question["extraction_expectation"] == "unsupported":
            unsupported_expected += 1
            if observed == "unsupported":
                unsupported_observed += 1
            if metrics.get("unsupported_handled_correctly") is True:
                unsupported_handled += 1
        if metrics.get("end_to_end_eligible"):
            end_to_end_eligible += 1
            if metrics.get("end_to_end_mechanical_success") is True:
                end_to_end_success += 1

    return {
        "generated_at": now(),
        "questions": len(questions),
        "answerable": sum(1 for q in questions if q["answerability"] == "answerable"),
        "unanswerable": sum(
            1 for q in questions if q["answerability"] == "unanswerable"
        ),
        "extraction": extraction,
        "retrieval": retrieval,
        "answers": answers,
        "unsupported_expected_count": unsupported_expected,
        "unsupported_observed_count": unsupported_observed,
        "unsupported_handled_correctly": unsupported_handled,
        "end_to_end_eligible": end_to_end_eligible,
        "end_to_end_success_mechanical": end_to_end_success,
        "end_to_end_note": (
            "mechanical success only means a non-empty answer with no tool error; "
            "answer-point scoring is the human reviewer's job"
        ),
    }


def write_summary_markdown(summary: dict[str, Any], path: Path) -> None:
    lines = [
        "# Baseline run summary",
        "",
        f"Generated: {summary['generated_at']}",
        f"Questions: {summary['questions']} "
        f"(answerable {summary['answerable']}, unanswerable {summary['unanswerable']})",
        "",
        "## Retrieval",
        "",
        "| mode | mean context recall | denominator |",
        "| --- | ---: | ---: |",
    ]
    for mode, data in summary["retrieval"].items():
        lines.append(
            f"| {mode} | {data['mean_context_recall']} | {data['denominator']} |"
        )
    lines += [
        "",
        "## Answers",
        "",
        "| round | answered | degraded | citation markers | valid citations | tool errors |",
        "| --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    for name, data in summary["answers"].items():
        lines.append(
            f"| {name} | {data['answer_available']} | {data['degraded']} | "
            f"{data['citation_markers']} | {data['valid_citations']} | "
            f"{data['tool_errors']} |"
        )
    lines += [
        "",
        "## Extraction and end-to-end",
        "",
        f"- unsupported expected: {summary['unsupported_expected_count']}",
        f"- unsupported observed: {summary['unsupported_observed_count']}",
        f"- unsupported handled correctly: {summary['unsupported_handled_correctly']}",
        f"- end-to-end eligible: {summary['end_to_end_eligible']}",
        f"- end-to-end mechanical success: {summary['end_to_end_success_mechanical']}",
        "",
        summary["end_to_end_note"],
        "",
    ]
    path.write_text("\n".join(lines), encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=REPO_ROOT / "build")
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
    parser.add_argument("--out-dir", type=Path, required=True)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--retrieval", default="hybrid,lexical,vector")
    parser.add_argument("--answer-retrieval", default="hybrid")
    parser.add_argument("--top-k", type=int, default=5)
    parser.add_argument("--endpoint", default="http://127.0.0.1:11435")
    parser.add_argument("--embed-model", default="bge-m3:latest")
    parser.add_argument("--chat-model", default="qwen2.5:3b")
    parser.add_argument("--questions", default="", help="comma-separated subset")
    parser.add_argument("--skip-parse", action="store_true")
    parser.add_argument("--skip-retrieval", action="store_true")
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--fail-fast", action="store_true")
    parser.add_argument(
        "--force",
        action="store_true",
        help="discard existing reports/logs and rerun everything "
        "(default: reuse complete reports)",
    )
    parser.add_argument("--timeout", type=int, default=1800, help="per-run seconds")
    args = parser.parse_args()

    args.build = args.build.resolve()
    args.corpus = args.corpus.resolve()
    args.annotations = args.annotations.resolve()
    args.corpus_dir = args.corpus_dir.resolve()

    binary = args.build / "tests" / "rag_eval"
    if not args.dry_run and not binary.is_file():
        print(f"error: missing {binary}; build the rag_eval target first")
        return 2

    corpus = load_json(args.corpus)
    annotations = load_json(args.annotations)
    documents = {item["document_id"]: item for item in corpus["documents"]}
    questions = annotations["questions"]
    if args.questions:
        wanted = [item.strip() for item in args.questions.split(",") if item.strip()]
        known = {question["question_id"] for question in questions}
        unknown = sorted(set(wanted) - known)
        if unknown:
            print(f"error: unknown question ids: {', '.join(unknown)}")
            return 2
        questions = [q for q in questions if q["question_id"] in wanted]
    for question in questions:
        if question["document_id"] not in documents:
            print(f"error: {question['question_id']} has unknown document")
            return 2

    modes = [item.strip() for item in args.retrieval.split(",") if item.strip()]
    invalid = sorted(set(modes) - {"lexical", "vector", "hybrid"})
    if invalid:
        print(f"error: invalid retrieval modes: {', '.join(invalid)}")
        return 2

    out_dir = args.out_dir.expanduser().resolve()
    report_root = out_dir / "reports"
    state_path = out_dir / "run_state.json"
    previous_state = (
        load_json(state_path) if state_path.is_file() and not args.force else {}
    )
    run_identity = {
        "annotations_sha256": sha256(args.annotations),
        "corpus_manifest_sha256": sha256(args.corpus),
        "question_ids": [question["question_id"] for question in questions],
        "retrieval_modes": modes,
        "rounds": args.rounds,
        "embed_model": args.embed_model,
        "chat_model": args.chat_model,
        "endpoint": args.endpoint,
        "started_at": previous_state.get("started_at") or now(),
    }
    if not args.dry_run:
        if args.force:
            for path in (report_root, out_dir / "logs"):
                if path.exists():
                    shutil.rmtree(path)
        for directory in (
            report_root,
            out_dir / "logs",
            out_dir / "work",
        ):
            directory.mkdir(parents=True, exist_ok=True)
        if previous_state:
            changed = sorted(
                key
                for key, value in run_identity.items()
                if key != "started_at" and previous_state.get(key) != value
            )
            if changed:
                print(
                    "error: existing run uses different settings: " + ", ".join(changed)
                )
                print("       pass --force to discard reports, or use a new --out-dir")
                return 2
        state_path.write_text(
            json.dumps(run_identity, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8",
        )
    else:
        args.work_dir = out_dir / "work" / "dry-run"

    started = run_identity["started_at"]
    failures: list[str] = []
    total = len(questions)

    def stage(label: str, mode: str, retrieval: str, index: int) -> bool:
        report_dir = report_root / label
        log_dir = out_dir / "logs" / label
        ok, error = run_stage(
            args,
            label,
            questions[index]["question_id"],
            mode,
            retrieval,
            report_dir,
            log_dir,
        )
        if not ok:
            failures.append(f"{label}/{questions[index]['question_id']}: {error}")
            return not args.fail_fast
        return True

    try:
        if not args.skip_parse:
            for index in range(total):
                print(f"[parse {index + 1}/{total}] {questions[index]['question_id']}")
                if not stage("parse", "parse", args.answer_retrieval, index):
                    break

        if not args.skip_retrieval and not (args.fail_fast and failures):
            for mode in modes:
                print(f"[retrieval {mode}] {total} questions")
                for index in range(total):
                    question = questions[index]
                    args.work_dir = out_dir / "work" / question["document_id"]
                    if not stage(f"retrieval-{mode}", "retrieval", mode, index):
                        break

        if args.rounds and not (args.fail_fast and failures):
            for round_index in range(1, args.rounds + 1):
                print(f"[answers round {round_index}] {total} questions")
                for index in range(total):
                    question = questions[index]
                    args.work_dir = out_dir / "work" / question["document_id"]
                    if not stage(
                        f"answers-r{round_index}",
                        "answer",
                        args.answer_retrieval,
                        index,
                    ):
                        break
    except KeyboardInterrupt:
        print(
            "\ninterrupted: completed reports are kept; rerun the same command to resume"
        )
        return 130

    summary = summarize(args, questions, modes, args.rounds, report_root)
    digests, digest_error = model_digests(args.endpoint)
    status = "ok" if not failures else "failed"
    manifest = {
        "schema_version": 1,
        "baseline_id": out_dir.name,
        "status": status,
        "started_at": started,
        "finished_at": now(),
        "git_revision": git("rev-parse", "HEAD"),
        "git_dirty": bool(git("status", "--porcelain")),
        "git_status": git("status", "--porcelain"),
        "git_diff_sha256": git_diff_sha256(),
        "corpus_manifest": str(args.corpus),
        "corpus_manifest_sha256": sha256(args.corpus),
        "annotations": str(args.annotations),
        "annotations_sha256": sha256(args.annotations),
        "questions": len(questions),
        "question_ids": [question["question_id"] for question in questions],
        "documents": {
            document_id: {
                "filename": document["filename"],
                "sha256": document["sha256"],
                "page_count": document["page_count"],
                "pdf_sha256_actual": sha256(args.corpus_dir / document["filename"])
                if (args.corpus_dir / document["filename"]).is_file()
                else None,
            }
            for document_id, document in documents.items()
        },
        "models": {
            "endpoint": args.endpoint,
            "embed_model": args.embed_model,
            "chat_model": args.chat_model,
            "digests": digests,
            "digest_error": digest_error,
        },
        "settings": {
            "rounds": args.rounds,
            "retrieval_modes": modes,
            "answer_retrieval": args.answer_retrieval,
            "top_k": args.top_k,
            "timeout_seconds": args.timeout,
        },
        "failures": failures,
    }
    if not args.dry_run:
        (out_dir / "manifest.json").write_text(
            json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
        )
        (out_dir / "summary.json").write_text(
            json.dumps(summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
        )
        write_summary_markdown(summary, out_dir / "summary.md")

    if digest_error:
        print(f"warning: {digest_error}", file=sys.stderr)
    print(
        f"baseline {status}: {len(questions)} questions, "
        f"{len(failures)} failures, out={out_dir}"
    )
    for failure in failures:
        print("  - " + failure)
    return 0 if not failures else 1


if __name__ == "__main__":
    raise SystemExit(main())
