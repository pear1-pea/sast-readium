import hashlib
import json
import math
import re
from collections import Counter, defaultdict
from statistics import mean, median


STAGES = ("extraction", "indexing", "retrieval", "expansion", "assembly", "sent")
REVIEW_MANIFEST = "rag_eval_review_manifest/v1"
REVIEW_ROW = "rag_eval_review/v2"
REVIEW_LABELS = ("response_kind", "checked_claims", "supported_claims")


def case_key(row):
    return row["run_id"], row["case_id"], row["document_hash"]


def canonical(value):
    return json.dumps(
        value,
        sort_keys=True,
        ensure_ascii=False,
        separators=(",", ":"),
        allow_nan=False,
    )


def sha256(value):
    return hashlib.sha256(value.encode("utf-8")).hexdigest()


def trace_digest(row):
    return sha256(canonical(row))


def digest(value):
    if isinstance(value, str) and re.fullmatch(r"(?:sha256:)?[0-9a-fA-F]{64}", value):
        return "sha256:" + value.rsplit(":", 1)[-1].lower()
    return None


def nonempty(value):
    return isinstance(value, str) and bool(value.strip())


def integer(value, minimum=0):
    return type(value) is int and value >= minimum


def number(value, minimum=0):
    return (type(value) is int or type(value) is float and math.isfinite(value)) and (
        value >= minimum
    )


def has_binding_fields(row):
    return (
        any(key in row for key in ("case_input", "retrieval_config", "stages"))
        or "source_dirty" in row["reproducibility"]
        or "gold_anchors" in row["deterministic_checks"]
        or "generated_tokens" in row["generation"]
    )


def question_matches(row, question):
    if not nonempty(question):
        return False
    if not has_binding_fields(row):
        return True
    case_input = row.get("case_input")
    return isinstance(case_input, dict) and digest(
        case_input.get("question_sha256")
    ) == ("sha256:" + sha256(question))


def source_dirty_state(row):
    dirty = row["reproducibility"].get("source_dirty")
    return dirty if dirty is None or type(dirty) is bool else "invalid"


def full_commit(value):
    return isinstance(value, str) and bool(
        re.fullmatch(r"[0-9a-fA-F]{40}|[0-9a-fA-F]{64}", value)
    )


def frozen_settings(row):
    source = row["reproducibility"]
    result = {
        key: source.get(key)
        for key in (
            "git_commit",
            "chat_model_digest",
            "embedding_model_digest",
            "sampling",
        )
    }
    commit = result["git_commit"]
    if full_commit(commit):
        result["git_commit"] = commit.lower()
    for key in ("chat_model_digest", "embedding_model_digest"):
        result[key] = digest(result[key]) or result[key]
    return result


def group_key(row):
    return row["run_id"], canonical(frozen_settings(row))


def input_identity(row):
    metadata = row.get("case_input")
    if not isinstance(metadata, dict):
        metadata = {}
    return {
        "document_hash": digest(row["document_hash"]),
        "question_sha256": digest(metadata.get("question_sha256")),
        "gold_sha256": digest(metadata.get("gold_sha256")),
        "corpus_version": metadata.get("corpus_version"),
    }


def valid_config(config):
    if (
        not isinstance(config, dict)
        or config.get("mode") != "lexical"
        or not integer(config.get("top_k"), 1)
        or not nonempty(config.get("chunk_policy"))
    ):
        return False
    expansion, context = config.get("expansion"), config.get("context")
    return (
        isinstance(expansion, dict)
        and integer(expansion.get("neighbor_radius"))
        and integer(expansion.get("max_characters"))
        and type(expansion.get("allow_adjacent_page")) is bool
        and isinstance(context, dict)
        and all(
            integer(context.get(field), minimum)
            for field, minimum in (
                ("num_ctx", 1),
                ("max_output_tokens", 1),
                ("token_safety_margin", 0),
                ("max_evidence_characters", 0),
                ("max_history_turns", 0),
            )
        )
    )


def unit_interval(value):
    return number(value) and value <= 1


def valid_stage(value):
    return value is None or (
        isinstance(value, dict)
        and integer(value.get("count"))
        and "latency_ms" in value
        and (value["latency_ms"] is None or number(value["latency_ms"]))
        and "span_coverage" in value
        and (value["span_coverage"] is None or unit_interval(value["span_coverage"]))
        and isinstance(value.get("ranges"), list)
    )


def valid_audit(checks):
    anchors = checks.get("gold_anchors")
    if not isinstance(anchors, list) or any(
        not isinstance(a, dict)
        or a.get("status") not in ("valid", "invalid")
        or not isinstance(a.get("reason"), str)
        or (a["status"] == "valid") != (a["reason"] == "")
        or any(
            type(a.get(key)) is not int
            for key in ("page_index", "char_start", "char_length")
        )
        for a in anchors
    ):
        return False
    counts = Counter(a["status"] for a in anchors)
    valid, invalid = counts["valid"], counts["invalid"]
    status = (
        ("partial" if invalid else "valid")
        if valid
        else ("invalid" if invalid else "absent")
    )
    return checks["gold_anchor_status"] == status and all(
        integer(checks.get(key)) and checks[key] == count
        for key, count in (("valid_anchors", valid), ("invalid_anchors", invalid))
    )


def binding_issues(row):
    if not has_binding_fields(row):
        return ["legacy_trace"]
    source, generation = row["reproducibility"], row["generation"]
    sampling = source.get("sampling")
    identity = input_identity(row)
    issues = [key for key, value in identity.items() if not nonempty(value)]
    commit = source.get("git_commit")
    if not full_commit(commit):
        issues.append("git_commit")
    if source.get("source_dirty") is not False:
        issues.append("source_dirty")
    chat = source.get("chat_model_digest")
    if not digest(chat) and not (
        chat == "disabled"
        and source.get("chat_model") == ""
        and generation["invoked"] is False
        and not row["raw_model_output"]
        and not row["sent_evidence"]
        and isinstance(row.get("stages"), dict)
        and row["stages"].get("sent") is None
    ):
        issues.append("chat_model_digest")
    embedding = source.get("embedding_model_digest")
    if not digest(embedding) and not (
        embedding == "disabled" and source.get("embedding_model") == ""
    ):
        issues.append("embedding_model_digest")
    if not isinstance(sampling, dict) or not all(
        key in sampling and (sampling[key] == "unspecified" or validator(sampling[key]))
        for key, validator in (
            ("temperature", number),
            ("seed", lambda x: type(x) is int),
        )
    ):
        issues.append("sampling")
    if not valid_config(row.get("retrieval_config")):
        issues.append("retrieval_config")
    stages = row.get("stages")
    if not isinstance(stages, dict) or not all(
        name in stages and valid_stage(stages[name]) for name in STAGES
    ):
        issues.append("stages")
    else:
        sent = stages["sent"]
        if (sent or {}).get("span_coverage") != row["deterministic_checks"][
            "span_coverage"
        ]:
            issues.append("sent_span_coverage")
        if "dispatched" in generation and generation["dispatched"] is not (
            sent is not None
        ):
            issues.append("dispatched")
    if "generated_tokens" not in generation or (
        generation["generated_tokens"] is not None
        and not integer(generation["generated_tokens"])
    ):
        issues.append("generated_tokens")
    if not valid_audit(row["deterministic_checks"]):
        issues.append("gold_anchors")
    return issues


def generation_status(row):
    if not row["generation"]["invoked"]:
        return "not_invoked"
    if row["generation"]["error"]:
        return "failed"
    return "completed" if row["raw_model_output"].strip() else "empty_output"


def rate(numerator, denominator):
    return {
        "numerator": numerator,
        "denominator": denominator,
        "rate": numerator / denominator if denominator else None,
    }


def coverage(row):
    checks = row["deterministic_checks"]
    return checks["span_coverage"] if checks["gold_anchor_status"] == "valid" else None


def stage_value(row, name, field):
    stages = row.get("stages")
    stage = stages.get(name) if isinstance(stages, dict) else None
    if not isinstance(stage, dict):
        return None
    if (
        field == "span_coverage"
        and row["deterministic_checks"]["gold_anchor_status"] != "valid"
    ):
        return None
    value = stage.get(field)
    valid = {"span_coverage": unit_interval, "count": integer, "latency_ms": number}[
        field
    ]
    return value if valid(value) else None


def average(values):
    values = [v for v in values if v is not None]
    return {"mean": mean(values) if values else None, "n": len(values)}


def median_value(values, minimum=0):
    values = [v for v in values if number(v, minimum)]
    return {"median": median(values) if values else None, "n": len(values)}


def present(row):
    return row["citation_audit"]["valid_markers"] > 0


def automatic_citations(completed):
    cited = [row["citation_audit"] for row in completed]
    return {
        "unknown_citation_id_rate": rate(
            sum(a["unknown_id_markers"] for a in cited),
            sum(a["total_parsed_markers"] for a in cited),
        ),
        "valid_citation_presence": rate(sum(map(present, completed)), len(completed)),
    }


def diagnosis_key(row, checksum):
    return (*case_key(row), checksum)


def group_report(run_id, rows, diagnoses):
    completed = [r for r in rows if generation_status(r) == "completed"]
    statuses = Counter(r["deterministic_checks"]["gold_anchor_status"] for r in rows)
    issues = Counter(issue for row in rows for issue in binding_issues(row))
    judge_status = Counter()
    verdicts = defaultdict(Counter)
    if diagnoses:
        for row in rows:
            diagnosis = diagnoses.get(diagnosis_key(row, trace_digest(row)))
            if diagnosis:
                judge_status[diagnosis["execution_status"]] += 1
                for dimension, item in (diagnosis.get("verdicts") or {}).items():
                    verdicts[dimension][item["verdict"]] += 1
    return {
        "run_id": run_id,
        "status": "diagnostic_only",
        "unique_cases": len({r["case_id"] for r in rows}),
        "unique_documents": len(
            {
                digest(r["document_hash"]) or r["document_hash"]
                for r in rows
                if r["document_hash"]
            }
        ),
        "frozen_settings": frozen_settings(rows[0]),
        "source_dirty_states": sorted(
            {source_dirty_state(r) for r in rows}, key=canonical
        ),
        "binding_issues": dict(sorted(issues.items())),
        "reproducibility": [
            json.loads(v)
            for v in sorted({canonical(r["reproducibility"]) for r in rows})
        ],
        "case_errors": sorted(r["case_id"] for r in rows if r["case_error"]),
        "generation_status": dict(Counter(map(generation_status, rows))),
        "gold_anchor_status": dict(statuses),
        "stale_gold_cases": sorted(
            r["case_id"]
            for r in rows
            if r["deterministic_checks"]["gold_anchor_status"] in {"invalid", "partial"}
        ),
        "sent_span_coverage": average(map(coverage, rows)),
        "stages": {
            name: {
                "count": median_value(stage_value(r, name, "count") for r in rows),
                "latency_ms": median_value(
                    stage_value(r, name, "latency_ms") for r in rows
                ),
                "span_coverage": average(
                    stage_value(r, name, "span_coverage") for r in rows
                ),
            }
            for name in STAGES
        },
        **automatic_citations(completed),
        **{
            metric: median_value(
                (r["generation"].get(field) for r in completed), minimum
            )
            for metric, field, minimum in (
                ("estimated_input_tokens", "estimated_input_tokens", 1),
                ("prompt_eval_tokens", "prompt_eval_tokens", 1),
                ("generated_tokens", "generated_tokens", 0),
                ("generation_latency_ms", "latency_ms", 0),
            )
        },
        "judge_diagnostics": {
            "execution_status": dict(judge_status),
            "verdicts": {name: dict(counts) for name, counts in verdicts.items()},
        },
    }


def report(rows, diagnoses=None):
    groups = defaultdict(list)
    for row in rows:
        groups[group_key(row)].append(row)
    return {
        "schema_id": "rag_eval_report/v2",
        "runs": [
            group_report(run, groups[run, frozen], diagnoses)
            for run, frozen in sorted(groups)
        ],
    }


def effective_anchors(rows):
    return sum(
        r["deterministic_checks"]["valid_anchors"]
        for r in rows
        if r["deterministic_checks"]["gold_anchor_status"] == "valid"
    )


def side_binding(rows, eligible):
    return {
        "run_id": rows[0]["run_id"],
        **frozen_settings(rows[0]),
        "source_dirty": False,
        "total_size": len(rows),
        "completed_size": sum(generation_status(r) == "completed" for r in rows),
        "eligible_size": len(eligible),
        "effective_valid_anchors": effective_anchors(rows),
        "eligible_effective_valid_anchors": effective_anchors(eligible),
        "trace_set_digest": trace_digest(
            [[r["case_id"], trace_digest(r)] for r in rows]
        ),
    }


def bind_comparison(rows, baseline, target):
    if baseline == target:
        raise ValueError("Comparison requires two distinct run IDs")
    old = [r for r in rows if r["run_id"] == baseline]
    new = [r for r in rows if r["run_id"] == target]
    if not old or not new:
        raise ValueError("Both comparison run IDs must be present")
    left = {r["case_id"]: r for r in old}
    right = {r["case_id"]: r for r in new}
    paired = [(left[key], right[key]) for key in sorted(left.keys() & right.keys())]
    reasons, mismatches = [], defaultdict(list)
    for side, run_rows, by_case in (("baseline", old, left), ("target", new, right)):
        if len({group_key(r) for r in run_rows}) != 1:
            reasons.append(f"{side}:mixed_frozen_settings")
        if len(run_rows) != len(by_case):
            reasons.append(f"{side}:duplicate_case_ids")
        issues = Counter(issue for row in run_rows for issue in binding_issues(row))
        reasons.extend(f"{side}:{issue}" for issue in sorted(issues))
    baseline_only = sorted(left.keys() - right.keys())
    target_only = sorted(right.keys() - left.keys())
    # Only compare identities when the metadata is valid and there is one row per side.
    if not reasons:
        if (old[0]["reproducibility"]["chat_model_digest"] == "disabled") != (
            new[0]["reproducibility"]["chat_model_digest"] == "disabled"
        ):
            reasons.append("generation_mode_mismatch")
        if len({input_identity(r)["corpus_version"] for r in old + new}) != 1:
            reasons.append("mixed_corpus_version")
        for a, b in paired:
            x, y = input_identity(a), input_identity(b)
            for key in x:
                if x[key] != y[key]:
                    mismatches[key].append(a["case_id"])
            if canonical(a["retrieval_config"]) != canonical(b["retrieval_config"]):
                mismatches["retrieval_config"].append(a["case_id"])
        if mismatches:
            reasons.append("case_input_or_config_mismatch")
    if baseline_only or target_only:
        reasons.append("case_set_mismatch")
    comparison = {
        "baseline_run_id": baseline,
        "target_run_id": target,
        "status": "incomparable" if reasons else "bound",
        "reasons": reasons,
        "baseline_only": baseline_only,
        "target_only": target_only,
        "mismatches": dict(sorted(mismatches.items())),
    }
    if reasons:
        return comparison, [], []
    eligible = [
        (a, b)
        for a, b in paired
        if generation_status(a) == generation_status(b) == "completed"
        and a["stages"]["sent"] is not None
        and b["stages"]["sent"] is not None
    ]
    comparison["binding"] = {
        "corpus_version": input_identity(paired[0][0])["corpus_version"],
        "case_inputs_digest": trace_digest(
            [
                [a["case_id"], input_identity(a), a["retrieval_config"]]
                for a, _ in paired
            ]
        ),
        "baseline": side_binding([a for a, _ in paired], [a for a, _ in eligible]),
        "target": side_binding([b for _, b in paired], [b for _, b in eligible]),
    }
    return comparison, paired, eligible


def stage_delta(paired, name):
    pairs = [
        (stage_value(a, name, "span_coverage"), stage_value(b, name, "span_coverage"))
        for a, b in paired
    ]
    return average(y - x for x, y in pairs if x is not None and y is not None)


def compare(rows, baseline, target):
    result, paired, eligible = bind_comparison(rows, baseline, target)
    if result["status"] != "bound":
        return result
    stage_deltas = {name: stage_delta(paired, name) for name in STAGES}
    result.update(
        paired_cases=len(paired),
        paired_completed_cases=len(eligible),
        stage_span_coverage_deltas=stage_deltas,
        sent_span_coverage_delta=stage_deltas["sent"],
    )
    if result["binding"]["baseline"]["chat_model_digest"] == "disabled":
        return result
    return {
        **result,
        "sent_span_coverage_changes": [
            {"case_id": a["case_id"], "baseline": x, "target": y}
            for a, b in paired
            for x, y in [(coverage(a), coverage(b))]
            if x is not None and y is not None and x != y
        ],
        "citations": {
            "baseline": automatic_citations([a for a, _ in eligible]),
            "target": automatic_citations([b for _, b in eligible]),
        },
        "citation_presence_changes": [
            {"case_id": a["case_id"], "baseline": present(a), "target": present(b)}
            for a, b in eligible
            if present(a) != present(b)
        ],
    }


def review_packet(
    rows, baseline, target, *, cases=None, limit=None, seed=0, corpus_version=None
):
    comparison, _, eligible = bind_comparison(rows, baseline, target)
    if comparison["status"] != "bound":
        raise ValueError(
            "Cannot bind a paired review: " + ", ".join(comparison["reasons"])
        )
    if not eligible:
        raise ValueError("No paired completed responses for review")
    binding = comparison["binding"]
    if corpus_version is not None and corpus_version != binding["corpus_version"]:
        raise ValueError("--corpus-version does not match the paired traces")
    if limit is not None and not integer(limit, 1):
        raise ValueError("Review limit must be a positive integer")
    # Case identities and the seed determine ordering, independently of trace input order.
    chosen = (
        eligible
        if limit is None
        else sorted(
            eligible,
            key=lambda pair: sha256(
                canonical([seed, pair[0]["case_id"], input_identity(pair[0])])
            ),
        )[:limit]
    )
    sample = []
    for a, b in chosen:
        sample.append(
            {
                "case_id": a["case_id"],
                "baseline_trace_digest": trace_digest(a),
                "target_trace_digest": trace_digest(b),
            }
        )
    protocol = {
        **binding,
        "sampling_rule": "all_paired_completed"
        if limit is None
        else "seeded_sha256_paired",
        "requested_limit": limit,
        "seed": seed if limit is not None else None,
        "includes_question": cases is not None,
        "sample_size": len(chosen),
        "sample": sample,
        "sample_effective_valid_anchors": {
            "baseline": effective_anchors([a for a, _ in chosen]),
            "target": effective_anchors([b for _, b in chosen]),
        },
    }
    protocol_digest = trace_digest(protocol)
    packet = [
        {
            "schema_id": REVIEW_MANIFEST,
            "protocol": protocol,
            "protocol_digest": protocol_digest,
        }
    ]
    for (a, b), item in zip(chosen, sample):
        case_id = a["case_id"]
        question = None
        if cases is not None:
            question = cases.get(case_id, {}).get("question")
            if not question_matches(a, question):
                raise ValueError(
                    f"Review question missing or does not match trace: {case_id}"
                )
        for side, row in (("baseline", a), ("target", b)):
            packet.append(
                {
                    "schema_id": REVIEW_ROW,
                    "protocol_digest": protocol_digest,
                    "side": side,
                    "trace_digest": item[f"{side}_trace_digest"],
                    **{
                        key: row[key]
                        for key in (
                            "run_id",
                            "case_id",
                            "document_hash",
                            "raw_model_output",
                            "sent_evidence",
                            "citation_audit",
                        )
                    },
                    "question": question,
                    **dict.fromkeys(REVIEW_LABELS),
                }
            )
    return packet


def manual_metrics(items, reviews):
    responses = [reviews[case_key(row)] for row in items]
    answers = [
        (r, label)
        for r, label in zip(items, responses)
        if label["response_kind"] == "answer"
    ]
    claims = [label for _, label in answers if "checked_claims" in label]
    return {
        "response_counts": dict(Counter(label["response_kind"] for label in responses)),
        "citation_attachment_rate": rate(
            sum(present(r) for r, _ in answers), len(answers)
        ),
        "key_claim_support_rate": rate(
            sum(r["supported_claims"] for r in claims),
            sum(r["checked_claims"] for r in claims),
        ),
    }


def review_metrics(packet, reviews):
    pairs = list(zip(packet[1::2], packet[2::2]))
    scored = [
        (a, b) for a, b in pairs if case_key(a) in reviews and case_key(b) in reviews
    ]
    return {
        "reviewed_pair_count": len(scored),
        "partially_reviewed_pair_count": sum(
            (case_key(a) in reviews) != (case_key(b) in reviews) for a, b in pairs
        ),
        "baseline": manual_metrics([a for a, _ in scored], reviews),
        "target": manual_metrics([b for _, b in scored], reviews),
    }
