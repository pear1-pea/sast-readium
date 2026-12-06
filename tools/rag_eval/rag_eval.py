import argparse
import json
import math
import sys
from contextlib import nullcontext

from judge import DECISIONS, DIMENSIONS, diagnose, model_metadata
from report import (
    REVIEW_LABELS,
    REVIEW_ROW,
    canonical,
    case_key,
    compare,
    diagnosis_key,
    group_key,
    report,
    review_metrics,
    review_packet,
    trace_digest,
)


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"Duplicate JSON key: {key}")
        result[key] = value
    return result


def reject_constant(value):
    raise ValueError(f"Invalid JSON number: {value}")


def read_jsonl(path, schema=None):
    with open(path, encoding="utf-8") as stream:
        for number, line in enumerate(stream, 1):
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            try:
                row = json.loads(
                    line,
                    object_pairs_hook=unique_object,
                    parse_constant=reject_constant,
                )
                if not isinstance(row, dict):
                    raise ValueError("Expected a JSON object")
                if schema and row.get("schema_id") != schema:
                    raise ValueError(f"Expected schema_id {schema!r}")
            except ValueError as error:
                raise ValueError(f"{path}:{number}: {error}") from error
            yield row


def validate_trace(row):
    for field in (
        "run_id",
        "case_id",
        "document_hash",
        "raw_model_output",
        "case_error",
    ):
        if not isinstance(row[field], str) or (
            field in ("run_id", "case_id") and not row[field].strip()
        ):
            raise ValueError(f"Invalid trace field: {field}")
    for field in (
        "reproducibility",
        "generation",
        "citation_audit",
        "deterministic_checks",
    ):
        if not isinstance(row[field], dict):
            raise ValueError(f"Invalid trace object: {field}")
    if not isinstance(row["sent_evidence"], list):
        raise ValueError("Expected sent_evidence array")
    gen = row["generation"]
    if not isinstance(gen["invoked"], bool) or not isinstance(gen["error"], str):
        raise ValueError("Invalid generation status")
    audit = row["citation_audit"]
    total, valid, unknown = (
        audit[key]
        for key in ("total_parsed_markers", "valid_markers", "unknown_id_markers")
    )
    if (
        any(type(value) is not int or value < 0 for value in (total, valid, unknown))
        or total != valid + unknown
    ):
        raise ValueError("Invalid citation counts")
    checks = row["deterministic_checks"]
    if checks.get("gold_anchor_status") not in (
        "valid",
        "invalid",
        "absent",
        "partial",
    ):
        raise ValueError("Invalid gold_anchor_status")
    value = checks["span_coverage"]
    if value is not None and (type(value) not in (int, float) or not 0 <= value <= 1):
        raise ValueError("Invalid span_coverage")


def load_traces(paths):
    rows, keys = [], set()
    for path in paths:
        for row in read_jsonl(path, "run_trace/v1"):
            validate_trace(row)
            key = (*group_key(row), row["case_id"])
            if key in keys:
                raise ValueError(
                    f"Duplicate case_id in frozen run {row['run_id']}: {row['case_id']}"
                )
            keys.add(key)
            rows.append(row)
    if not rows:
        raise ValueError("No trace rows supplied")
    return rows


def load_cases(path):
    cases = {}
    if path:
        for row in read_jsonl(path):
            key = row["case_id"]
            if not isinstance(key, str) or not key or key in cases:
                raise ValueError(f"Invalid or duplicate case ID: {key!r}")
            cases[key] = row
    return cases


def review_immutable(row):
    return canonical(
        {key: value for key, value in row.items() if key not in REVIEW_LABELS}
    )


def load_reviews(path, packet):
    records = read_jsonl(path)
    if canonical(next(records, None)) != canonical(packet[0]):
        raise ValueError(
            "Review manifest does not match the paired traces and sampling options"
        )
    expected = {case_key(row): review_immutable(row) for row in packet[1:]}
    reviews = {}
    for row in records:
        if row.get("schema_id") != REVIEW_ROW:
            raise ValueError(f"Expected a {REVIEW_ROW} row")
        key = case_key(row)
        if expected.pop(key, None) != review_immutable(row):
            raise ValueError(f"Unexpected, duplicate, or altered review row: {key}")
        kind = row.get("response_kind")
        checked, supported = row.get("checked_claims"), row.get("supported_claims")
        if kind is None and checked is None and supported is None:
            continue
        if kind not in ("answer", "refusal", "uncertain"):
            raise ValueError(f"Invalid response_kind: {key}")
        review = {"response_kind": kind}
        if checked is not None or supported is not None:
            if (
                kind != "answer"
                or type(checked) is not int
                or type(supported) is not int
                or not 0 <= supported <= checked
            ):
                raise ValueError(f"Invalid manual claim counts: {key}")
            review.update(checked_claims=checked, supported_claims=supported)
        reviews[key] = review
    if expected:
        raise ValueError(
            "Review packet is missing sampled rows; keep unreviewed rows blank"
        )
    return reviews


def load_diagnoses(path, trace_digests):
    diagnoses, configuration = {}, None
    if path:
        for row in read_jsonl(path, "rag_eval_judge/v1"):
            key = diagnosis_key(row, row["trace_digest"])
            if key not in trace_digests:
                raise ValueError(f"Judge result does not match the source trace: {key}")
            if key in diagnoses:
                raise ValueError(f"Duplicate judge result: {key}")
            identity = {"rubric_id": row["rubric_id"], **row["judge"]}
            if configuration is not None and identity != configuration:
                raise ValueError("Summarize mixed judge configurations separately")
            configuration = identity
            verdicts = row.get("verdicts")
            if row["execution_status"] == "completed":
                if (
                    not isinstance(verdicts, dict)
                    or set(verdicts) != set(DIMENSIONS)
                    or any(
                        value["verdict"] not in DECISIONS for value in verdicts.values()
                    )
                ):
                    raise ValueError(f"Invalid judge verdicts: {key}")
            elif verdicts is not None:
                raise ValueError(
                    f"Unexpected verdict on unsuccessful judge result: {key}"
                )
            diagnoses[key] = row
    return diagnoses, configuration


def output_stream(path):
    return open(path, "x", encoding="utf-8") if path else nullcontext(sys.stdout)


def write_jsonl(stream, rows):
    for row in rows:
        stream.write(json.dumps(row, ensure_ascii=False, allow_nan=False) + "\n")
        stream.flush()


def run_report(args, rows, cases):
    reviewing = args.review_out or args.reviews
    if reviewing and not args.compare:
        raise ValueError(
            "--review-out and --reviews require --compare BASELINE_RUN TARGET_RUN"
        )
    if args.review_limit is not None and not reviewing:
        raise ValueError("--review-limit requires --review-out or --reviews")
    if args.review_seed is not None and args.review_limit is None:
        raise ValueError("--review-seed requires --review-limit")
    if args.corpus_version is not None and not args.compare:
        raise ValueError("--corpus-version requires --compare")
    if args.out and args.review_out and args.out == args.review_out:
        raise ValueError("Report and review paths must differ")
    digests = (
        {diagnosis_key(row, trace_digest(row)) for row in rows}
        if args.judge_results
        else set()
    )
    diagnoses, judge_config = load_diagnoses(args.judge_results, digests)
    result = report(rows, diagnoses=diagnoses)
    result["judge_configuration"] = judge_config
    if args.compare:
        comparison = compare(rows, *args.compare)
        result["comparison"] = comparison
        if (
            args.corpus_version is not None
            and not reviewing
            and args.corpus_version
            != comparison.get("binding", {}).get("corpus_version")
        ):
            raise ValueError(
                "--corpus-version could not be verified against the paired traces"
            )
    if reviewing:
        packet = review_packet(
            rows,
            *args.compare,
            cases=cases if args.cases else None,
            limit=args.review_limit,
            seed=args.review_seed if args.review_seed is not None else 0,
            corpus_version=args.corpus_version,
        )
        comparison["review_protocol"] = packet[0]
        if args.reviews:
            comparison["manual_review"] = review_metrics(
                packet, load_reviews(args.reviews, packet)
            )
        if args.review_out:
            with output_stream(args.review_out) as stream:
                write_jsonl(stream, packet)
    with output_stream(args.out) as stream:
        json.dump(result, stream, ensure_ascii=False, allow_nan=False, indent=2)
        stream.write("\n")
    return 0


def run_judge(args, rows, cases):
    if (
        not 1 <= args.port <= 65535
        or not math.isfinite(args.timeout)
        or args.timeout <= 0
    ):
        raise ValueError("Invalid Ollama port or timeout")
    if args.limit is not None:
        rows = rows[: args.limit]
    metadata = model_metadata(args.port, args.model, timeout=args.timeout)
    with output_stream(args.out) as stream:
        for row in rows:
            diagnosis = diagnose(
                row,
                cases.get(row["case_id"], {}),
                args.model,
                args.port,
                timeout=args.timeout,
            )
            diagnosis["judge"] = metadata
            write_jsonl(stream, [diagnosis])
    return 0


def positive_int(text):
    value = int(text)
    if value <= 0:
        raise argparse.ArgumentTypeError("Expected a positive integer")
    return value


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Analyze Ask PDF run_trace/v1 files offline"
    )
    commands = parser.add_subparsers(dest="command", required=True)
    summary = commands.add_parser(
        "report", help="Summarize traces and optionally bind a paired comparison"
    )
    judge = commands.add_parser("judge", help="Run a local Ollama diagnostic")
    for sub in (summary, judge):
        sub.add_argument("traces", metavar="TRACE", nargs="+")
        sub.add_argument(
            "--cases", required=sub is judge, help="Case JSONL supplying question text"
        )
        sub.add_argument(
            "--out", help="Create a new output file instead of writing to stdout"
        )
    summary.add_argument("--compare", nargs=2, metavar=("BASELINE_RUN", "TARGET_RUN"))
    summary.add_argument(
        "--review-out", help="Create a JSONL packet for human reviewers"
    )
    summary.add_argument(
        "--review-limit",
        type=positive_int,
        help="Number of case pairs to sample; default is all paired completed cases",
    )
    summary.add_argument("--review-seed", type=int, help="Sampling seed (default: 0)")
    summary.add_argument(
        "--corpus-version", help="Assert the corpus version recorded by both runs"
    )
    summary.add_argument("--reviews", help="Completed manual review packet")
    summary.add_argument("--judge-results", help="JSONL output of the judge command")
    judge.add_argument("--model", required=True, help="Exact local Ollama model tag")
    judge.add_argument("--port", type=int, default=11434)
    judge.add_argument("--timeout", type=float, default=60)
    judge.add_argument(
        "--limit", type=positive_int, help="Maximum input rows to diagnose"
    )
    args = parser.parse_args(argv)
    try:
        rows = load_traces(args.traces)
        cases = load_cases(args.cases)
        return (run_report if args.command == "report" else run_judge)(
            args, rows, cases
        )
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as error:
        print(f"rag_eval: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
