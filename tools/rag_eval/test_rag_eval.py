import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from report import compare, report, review_packet
from rag_eval import main
from judge import diagnose, model_metadata


def trace(case="q", run="old", valid=0, unknown=0, **checks):
    return {
        "schema_id": "run_trace/v1",
        "case_id": case,
        "run_id": run,
        "document_hash": "doc",
        "case_error": "",
        "reproducibility": {"git_commit": "abc", "sampling": {"seed": 7}},
        "sent_evidence": [{"chunk_id": "c1", "text_sent_to_model": "Evidence"}],
        "raw_model_output": "Answer",
        "generation": {
            "invoked": True,
            "error": "",
            "latency_ms": 3,
            "prompt_eval_tokens": 12,
            "estimated_input_tokens": 20,
        },
        "citation_audit": {
            "total_parsed_markers": valid + unknown,
            "valid_markers": valid,
            "unknown_id_markers": unknown,
        },
        "deterministic_checks": {
            "gold_anchor_status": "valid",
            "span_coverage": 1.0,
            **checks,
        },
    }


def sha256(text):
    return "sha256:" + hashlib.sha256(text.encode("utf-8")).hexdigest()


def frozen(case="q", run="old", valid=0, unknown=0, **checks):
    row = trace(case, run, valid, unknown, **checks)
    row["document_hash"] = sha256("document").split(":")[1]
    row["case_input"] = {
        "question_sha256": sha256("Q"),
        "gold_sha256": sha256("[]"),
        "corpus_version": "seed-v1",
    }
    row["reproducibility"].update(
        git_commit=("a" if run == "old" else "b") * 40,
        source_dirty=False,
        chat_model_digest=sha256("model"),
        embedding_model="",
        embedding_model_digest="disabled",
        sampling={"temperature": "unspecified", "seed": 7},
    )
    row["retrieval_config"] = {
        "mode": "lexical",
        "top_k": 10,
        "chunk_policy": "800/1200/120/0",
        "expansion": {
            "neighbor_radius": 1,
            "max_characters": 2400,
            "allow_adjacent_page": True,
        },
        "context": {
            "num_ctx": 16384,
            "max_output_tokens": 1024,
            "token_safety_margin": 128,
            "max_evidence_characters": 12000,
            "max_history_turns": 6,
        },
    }
    row["stages"] = dict.fromkeys(
        ("extraction", "indexing", "retrieval", "expansion", "assembly", "sent")
    )
    row["stages"]["sent"] = dict(count=1, latency_ms=None, span_coverage=1.0, ranges=[])
    row["stages"]["retrieval"] = dict(
        count=1, latency_ms=2, span_coverage=0.0, ranges=[]
    )
    row["generation"].update(generated_tokens=4, dispatched=True)
    row["deterministic_checks"].update(
        valid_anchors=1,
        invalid_anchors=0,
        gold_anchors=[
            dict(page_index=0, char_start=1, char_length=4, status="valid", reason="")
        ],
    )
    return row


def dry(row):
    row["reproducibility"].update(
        chat_model="",
        chat_model_digest="disabled",
        ollama_version="unspecified",
        sampling={"temperature": "unspecified", "seed": "unspecified"},
    )
    row["generation"].update(invoked=False, dispatched=False, generated_tokens=None)
    row.update(raw_model_output="", sent_evidence=[])
    row["stages"]["sent"] = None
    row["deterministic_checks"]["span_coverage"] = None
    return row


def write_rows(path, rows):
    path.write_text("".join(json.dumps(row) + "\n" for row in rows), encoding="utf-8")


class ReportTests(unittest.TestCase):
    def test_excludes_stale_and_partial_anchors_without_hiding_counts(self):
        rows = [
            trace(),
            trace("p", gold_anchor_status="partial"),
            trace("s", gold_anchor_status="invalid", span_coverage=None),
            trace("u", gold_anchor_status="absent", span_coverage=None),
        ]
        group = report(rows)["runs"][0]
        self.assertEqual(group["sent_span_coverage"], {"mean": 1.0, "n": 1})
        self.assertEqual(
            group["gold_anchor_status"],
            {"valid": 1, "partial": 1, "invalid": 1, "absent": 1},
        )
        self.assertEqual(group["stale_gold_cases"], ["p", "s"])

    def test_markers_weighted_by_counts_and_no_markers_are_na(self):
        group = report([trace(), trace("a", valid=1, unknown=1), trace("b", valid=3)])[
            "runs"
        ][0]
        self.assertEqual(
            group["unknown_citation_id_rate"],
            {"numerator": 1, "denominator": 5, "rate": 0.2},
        )
        self.assertIsNone(
            report([trace()])["runs"][0]["unknown_citation_id_rate"]["rate"]
        )
        self.assertNotIn("citation_attachment_rate", group)
        self.assertEqual(group["status"], "diagnostic_only")

    def test_execution_failures_not_missing_citations(self):
        failed = trace("failed")
        failed["generation"]["error"] = "timeout"
        skipped = trace("skipped")
        skipped["generation"]["invoked"] = False
        group = report([trace(), failed, skipped])["runs"][0]
        self.assertEqual(
            group["generation_status"], {"completed": 1, "failed": 1, "not_invoked": 1}
        )
        self.assertEqual(group["valid_citation_presence"]["denominator"], 1)

    def test_groups_by_frozen_tuple_and_displays_dirty_state(self):
        rows = [frozen("clean"), frozen("dirty"), frozen("missing"), frozen("seed")]
        rows[1]["reproducibility"]["source_dirty"] = True
        del rows[2]["reproducibility"]["source_dirty"]
        rows[3]["reproducibility"]["sampling"]["seed"] = 6
        groups = report(rows)["runs"]
        self.assertEqual(len(groups), 2)
        self.assertEqual({g["unique_cases"] for g in groups}, {1, 3})
        mixed = next(g for g in groups if g["unique_cases"] == 3)
        self.assertCountEqual(mixed["source_dirty_states"], [False, True, None])
        self.assertEqual(mixed["generated_tokens"], {"median": 4, "n": 3})

    def test_sampling_is_stable_and_omits_input_paths_and_gold(self):
        rows = [frozen(str(i), run) for i in range(5) for run in ("old", "new")]
        metadata = {
            str(i): {"question": "Q", "doc_path": "/private/a.pdf", "anchors": ["gold"]}
            for i in range(5)
        }
        kwargs = dict(cases=metadata, limit=2, seed=30)
        packet = review_packet(rows, "old", "new", **kwargs)
        self.assertEqual(packet, review_packet(rows[::-1], "old", "new", **kwargs))
        self.assertEqual(len(packet), 5)
        self.assertEqual(packet[1]["question"], "Q")
        self.assertNotIn("/private/a.pdf", json.dumps(packet))
        self.assertNotIn('"anchors"', json.dumps(packet))
        self.assertEqual(
            {r["case_id"] for r in packet[1::2]}, {r["case_id"] for r in packet[2::2]}
        )

    def test_legacy_cannot_emit_deltas_or_export_review(self):
        rows = [trace(), trace(run="new")]
        result = compare(rows, "old", "new")
        self.assertEqual(result["status"], "incomparable")
        self.assertNotIn("sent_span_coverage_delta", result)
        with self.assertRaises(ValueError):
            review_packet(rows, "old", "new")

    def test_comparison_verifies_document_and_case_identity_and_config(self):
        a, b = frozen(), frozen(run="new", valid=1)
        bound = compare([a, b], "old", "new")
        self.assertEqual(bound["status"], "bound")
        self.assertEqual(bound["paired_cases"], 1)
        self.assertEqual(bound["citation_presence_changes"][0]["case_id"], "q")
        for key in (
            "document_hash",
            "question_sha256",
            "gold_sha256",
            "corpus_version",
            "top_k",
        ):
            with self.subTest(key=key):
                b = frozen(run="new")
                container = (
                    b["case_input"]
                    if key in b["case_input"]
                    else b["retrieval_config"]
                    if key == "top_k"
                    else b
                )
                container[key] = {"top_k": 2, "corpus_version": "seed-v2"}.get(
                    key, sha256("other")
                )
                result = compare([a, b], "old", "new")
                self.assertEqual(result["status"], "incomparable")
                self.assertNotIn("citation_presence_changes", result)
        self.assertEqual(
            compare([a, b, frozen("extra")], "old", "new")["baseline_only"], ["extra"]
        )

    def test_invalid_frozen_metadata_is_diagnostic_only(self):
        for key, value in (
            ("git_commit", "abc"),
            ("git_commit", "g" * 40),
            ("chat_model_digest", "latest"),
            ("embedding_model_digest", "disabled:yes"),
            ("embedding_model", "model"),
            ("source_dirty", 0),
            ("source_dirty", None),
            ("source_dirty", True),
            ("sampling", {"seed": 0}),
            ("sampling", {"seed": True, "temperature": 0}),
        ):
            with self.subTest(key=key, value=value):
                a, b = frozen(), frozen(run="new")
                b["reproducibility"][key] = value
                self.assertEqual(
                    compare([a, b], "old", "new")["status"], "incomparable"
                )
                with self.assertRaises(ValueError):
                    review_packet([a, b], "old", "new")

    def test_dry_runs_bind_stages_without_citation_metrics_or_review(self):
        a, b = dry(frozen()), dry(frozen(run="new"))
        b["stages"]["retrieval"]["span_coverage"] = 1.0
        result = compare([a, b], "old", "new")
        self.assertEqual(result["status"], "bound")
        self.assertEqual(
            result["stage_span_coverage_deltas"]["retrieval"], {"mean": 1.0, "n": 1}
        )
        self.assertEqual(result["sent_span_coverage_delta"], {"mean": None, "n": 0})
        self.assertNotIn("citations", result)
        with self.assertRaisesRegex(ValueError, "No paired completed responses"):
            review_packet([a, b], "old", "new")
        result = compare([a, frozen(run="new")], "old", "new")
        self.assertIn("generation_mode_mismatch", result["reasons"])

    def test_dry_summary_keeps_mixed_top_k_and_missing_pdf_diagnostics(self):
        good, stale, missing = [
            dry(frozen(case)) for case in ("good", "stale", "missing")
        ]
        stale["retrieval_config"]["top_k"] = 3
        for row in (stale, missing):
            row["deterministic_checks"].update(
                gold_anchor_status="invalid", valid_anchors=0, invalid_anchors=1
            )
            row["deterministic_checks"]["gold_anchors"][0].update(
                status="invalid", reason="stale"
            )
        missing.update(
            document_hash="",
            case_error="Unable to open PDF",
            stages=dict.fromkeys(missing["stages"]),
        )
        with tempfile.TemporaryDirectory() as tmp:
            src, out = Path(tmp) / "trace", Path(tmp) / "report"
            write_rows(src, [good, stale, missing])
            self.assertEqual(main(["report", str(src), "--out", str(out)]), 0)
            (group,) = json.loads(out.read_text())["runs"]
        self.assertEqual(group["case_errors"], ["missing"])
        self.assertEqual(group["binding_issues"], {"document_hash": 1})
        self.assertEqual(group["stages"]["retrieval"]["span_coverage"]["n"], 1)

    def test_normalizes_digests_but_detects_mixed_settings(self):
        a, b = frozen(), frozen(run="new")
        b["document_hash"] = "sha256:" + a["document_hash"].upper()
        b["case_input"]["question_sha256"] = b["case_input"]["question_sha256"].split(
            ":"
        )[1]
        self.assertEqual(compare([a, b], "old", "new")["status"], "bound")
        changed = frozen()
        changed["reproducibility"]["chat_model_digest"] = sha256("different model")
        result = compare([a, b, changed], "old", "new")
        self.assertIn("baseline:mixed_frozen_settings", result["reasons"])
        self.assertNotIn("binding", result)

    def test_protocol_counts_total_completed_eligible_samples_and_anchors(self):
        rows = [frozen(case, run) for case in ("q", "r", "s") for run in ("old", "new")]
        rows[-1]["generation"]["error"] = "timeout"
        rows[3]["deterministic_checks"].update(
            gold_anchor_status="partial", invalid_anchors=1
        )
        rows[3]["deterministic_checks"]["gold_anchors"].append(
            dict(
                page_index=-1,
                char_start=1,
                char_length=4,
                status="invalid",
                reason="page",
            )
        )
        protocol = review_packet(rows, "old", "new", limit=10)[0]["protocol"]
        self.assertEqual(protocol["corpus_version"], "seed-v1")
        self.assertEqual(protocol["baseline"]["total_size"], 3)
        self.assertEqual(protocol["baseline"]["completed_size"], 3)
        self.assertEqual(protocol["target"]["completed_size"], 2)
        self.assertEqual(protocol["target"]["eligible_size"], 2)
        self.assertEqual(protocol["target"]["effective_valid_anchors"], 2)
        self.assertEqual(protocol["sample_size"], 2)
        self.assertEqual(protocol["requested_limit"], 10)
        self.assertEqual(
            protocol["sample_effective_valid_anchors"], {"baseline": 2, "target": 1}
        )
        self.assertEqual(len(protocol["sample"]), 2)

    def test_review_round_trip_binds_full_trace_and_sample(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, packet, result, cases = (
                Path(tmp) / name for name in ("trace", "review", "result", "cases")
            )
            rows = [
                frozen(case, run, valid=int(run == "old"))
                for case in ("q", "r", "s")
                for run in ("old", "new")
            ]
            write_rows(src, rows)
            write_rows(
                cases, [{"case_id": case, "question": "Q"} for case in ("q", "r", "s")]
            )
            cli = ["report", str(src), "--compare", "old", "new", "--cases", str(cases)]
            sample = ["--review-limit", "2", "--review-seed", "19"]
            self.assertEqual(
                main(
                    cli + sample + ["--review-out", str(packet), "--out", str(result)]
                ),
                0,
            )
            items = [json.loads(line) for line in packet.read_text().splitlines()]
            items[1].update(
                response_kind="answer", supported_claims=1, checked_claims=2
            )
            items[2].update(
                response_kind="answer", supported_claims=0, checked_claims=1
            )
            items[3].update(
                response_kind="answer", supported_claims=1, checked_claims=1
            )
            write_rows(packet, items)
            result2 = Path(tmp) / "result2"
            command = cli + sample + ["--reviews", str(packet)]
            self.assertEqual(main(command + ["--out", str(result2)]), 0)
            manual = json.loads(result2.read_text())["comparison"]["manual_review"]
            self.assertEqual(manual["reviewed_pair_count"], 1)
            self.assertEqual(manual["baseline"]["key_claim_support_rate"]["rate"], 0.5)
            self.assertEqual(manual["target"]["citation_attachment_rate"]["rate"], 0.0)
            self.assertEqual(
                manual["baseline"]["citation_attachment_rate"]["denominator"], 1
            )
            self.assertEqual(main(cli + ["--reviews", str(packet)]), 2)
            self.assertEqual(main(command + ["--corpus-version", "changed"]), 2)
            write_rows(
                cases,
                [{"case_id": case, "question": "Changed"} for case in ("q", "r", "s")],
            )
            self.assertEqual(main(command), 2)
            write_rows(
                cases, [{"case_id": case, "question": "Q"} for case in ("q", "r", "s")]
            )
            write_rows(packet, items[:-1])
            self.assertEqual(main(command), 2)
            items[1]["raw_model_output"] = "Changed reviewer input"
            write_rows(packet, items)
            self.assertEqual(main(command), 2)
            items[1]["raw_model_output"] = "Answer"
            items[0]["protocol"]["sample_size"] += 1
            write_rows(packet, items)
            self.assertEqual(main(command), 2)
            items[0]["protocol"]["sample_size"] -= 1
            write_rows(packet, items)
            unsampled = {r["case_id"] for r in rows} - {
                item["case_id"] for item in items[1:]
            }
            next(r for r in rows if r["case_id"] in unsampled)[
                "raw_model_output"
            ] = "Changed trace"
            write_rows(src, rows)
            self.assertEqual(main(command), 2)

    def test_cli_rejects_wrong_schema_and_output_overwrite(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "source.jsonl"
            src.write_text(json.dumps({"schema_version": 2}) + "\n")
            self.assertEqual(main(["report", str(src)]), 2)
            src.write_text(json.dumps(trace()) + "\n")
            self.assertEqual(main(["report", str(src), "--out", str(src)]), 2)
            self.assertEqual(json.loads(src.read_text())["run_id"], "old")


class JudgeTests(unittest.TestCase):
    def test_cloud_model_is_rejected_at_preflight(self):
        entry = {"name": "proxy:cloud", "digest": "abc", "details": {"format": "gguf"}}
        with patch("judge.call_ollama", return_value={"models": [entry]}) as call:
            with self.assertRaises(ValueError):
                model_metadata(11434, entry["name"], timeout=3)
            self.assertEqual(call.call_count, 1)

    def test_judge_sends_actual_context_but_no_gold(self):
        row = frozen(valid=1)
        row["citation_audit"]["parsed_citations"] = [
            {"valid": True, "raw_marker": "[[cite:c1]]", "chunk_id": "c1"},
        ]
        response = {
            "faithfulness": {"verdict": "PASS", "reason": "Supported"},
            "citation_support": {"verdict": "PASS", "reason": "Supported"},
        }
        with patch(
            "judge.call_ollama",
            return_value={"done": True, "message": {"content": json.dumps(response)}},
        ) as call:
            result = diagnose(
                row, {"question": "Q", "anchors": ["SECRET_GOLD"]}, "judge", 11434
            )
        payload = call.call_args.args[2]
        self.assertIn("Evidence", json.dumps(payload, ensure_ascii=False))
        self.assertNotIn("SECRET_GOLD", json.dumps(payload))
        self.assertEqual(result["execution_status"], "completed")
        self.assertEqual(result["verdicts"]["faithfulness"]["verdict"], "PASS")

    def test_new_question_mismatch_prevents_chat_request(self):
        row = frozen()
        row["case_input"]["question_sha256"] = sha256("问题 ")
        with patch("judge.call_ollama") as call:
            result = diagnose(row, {"question": "问题"}, "judge", 11434)
            self.assertEqual(result["execution_status"], "question_trace_mismatch")
            self.assertIsNone(result["verdicts"])
            call.assert_not_called()

    def test_bad_json_is_not_a_semantic_verdict(self):
        with patch(
            "judge.call_ollama",
            return_value={"done": True, "message": {"content": "bad"}},
        ):
            result = diagnose(trace(), {"question": "Q"}, "judge", 11434)
        self.assertEqual(result["execution_status"], "invalid_output")
        self.assertIsNone(result["verdicts"])

    def test_skips_unrun_and_preserves_negative_case_with_answer(self):
        row = trace()
        row["generation"]["invoked"] = False
        with patch("judge.call_ollama") as call:
            self.assertEqual(
                diagnose(row, {"question": "Q"}, "judge", 11434)["execution_status"],
                "not_applicable",
            )
            call.assert_not_called()


if __name__ == "__main__":
    unittest.main()
