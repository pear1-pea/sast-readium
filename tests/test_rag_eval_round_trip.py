"""Exercise the C++ producer and Python consumer without Ollama or downloads."""

import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/rag_eval_runner/corpus"))
from prepare import render_pdf


def run_cases(runner, directory, name, cases, expected_exit):
    dataset = directory / f"{name}.jsonl"
    dataset.write_text(
        "".join(json.dumps(case) + "\n" for case in cases), encoding="utf-8"
    )
    traces = directory / f"{name}-traces.jsonl"
    result = subprocess.run(
        [
            runner,
            "--dataset",
            str(dataset),
            "--out",
            str(traces),
            "--work-dir",
            str(directory / "indexes"),
            "--dump-pages",
            str(directory / "pages"),
            "--no-llm",
        ],
        cwd=ROOT,
        capture_output=True,
        text=True,
        timeout=20,
    )
    assert result.returncode == expected_exit, result.stderr
    return traces, [
        json.loads(line) for line in traces.read_text(encoding="utf-8").splitlines()
    ]


def main(runner):
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        (directory / "fixture.pdf").write_bytes(
            render_pdf(b"Alpha policy: invoices are required for reimbursement.\n\f\n")
        )
        case = {
            "case_id": "valid",
            "doc_path": "fixture.pdf",
            "question": "Are invoices required for reimbursement?",
            "corpus_version": "round-trip/v1",
        }
        run_cases(runner, directory, "probe", [case], 0)
        (page_path,) = (directory / "pages").glob("*-p0000.txt")
        page = page_path.read_bytes()
        text = page.decode("utf-8")
        exact = "invoices are required"
        start = text.index(exact)
        end = start + len(exact)
        anchor = {
            "page_index": 0,
            "page_text_hash": "sha256:" + hashlib.sha256(page).hexdigest(),
            "char_start": start,
            "char_length": len(exact),
            "exact_text": exact,
            "prefix": text[:start],
            "suffix": text[end:],
            "status": "valid",
        }
        invalid = {**anchor, "exact_text": "fabricated assertion"}
        traces, (valid_row, stale_row, missing_row) = run_cases(
            runner,
            directory,
            "round-trip",
            [
                {**case, "anchors": [anchor], "top_k": 1},
                {**case, "case_id": "invalid", "anchors": [invalid]},
                {**case, "case_id": "missing", "doc_path": "missing.pdf"},
            ],
            1,
        )
        assert valid_row["schema_id"] == "run_trace/v1"
        assert valid_row["sent_evidence"] == []
        assert valid_row["stages"]["sent"] is None
        assert valid_row["generation"]["dispatched"] is False
        assert valid_row["retrieval_config"]["top_k"] == 1
        assert valid_row["deterministic_checks"]["span_coverage"] is None
        assert valid_row["stages"]["assembly"]["span_coverage"] == 1
        assert valid_row["stages"]["extraction"]["reused"] is False
        assert stale_row["stages"]["extraction"]["reused"] is True
        assert stale_row["stages"]["extraction"]["latency_ms"] is None
        assert stale_row["stages"]["assembly"]["span_coverage"] is None
        assert (
            stale_row["deterministic_checks"]["gold_anchors"][0]["reason"]
            == "exact_text_mismatch"
        )
        assert missing_row["case_error"]

        command = [
            sys.executable,
            "-B",
            str(ROOT / "tools/rag_eval/rag_eval.py"),
            "report",
            str(traces),
        ]
        output = subprocess.check_output(command, text=True, timeout=20)
        report = json.loads(output)
        (group,) = report["runs"]
        assert group["gold_anchor_status"] == {"valid": 1, "invalid": 1, "absent": 1}
        assert group["sent_span_coverage"] == {"mean": None, "n": 0}
        assert group["stages"]["assembly"]["span_coverage"] == {"mean": 1, "n": 1}
        assert group["case_errors"] == ["missing"]
        print("C++ trace round trip: 3 cases, 1 retained error, 1 invalid anchor")


if __name__ == "__main__":
    main(sys.argv[1])
