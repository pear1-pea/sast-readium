# RAG real-corpus evaluation data

This directory holds the real-PDF evaluation manifest, annotations and (locally, ignored) corpus files.

- `corpus.json`: pinned source URL, version, SHA-256, page count, license facts and `distribution_policy`.
- `annotations.schema.json`: schema v2 annotation contract.
- `annotations.json`: 35 questions: 30 core, 4 type probes and 1 unsupported-extraction probe.
- `corpus/`: downloaded PDFs, ignored by git.
- `scripts/rag_eval/validate_annotations.py`: JSON Schema (when `jsonschema` is installed) plus
  semantic checks; also runs as `ctest -R rag_eval_annotations_contract`.
- `scripts/rag_eval/run_baseline.py`: fixed parse/retrieval/answer batch run with manifest,
  summary and non-zero exit on failure.
- `scripts/rag_eval/signoff.py`: freezes reports, writes hashes, a review worksheet and a
  sign-off template. It never signs; an independent human must do that.
- `scripts/rag_eval/review_packet.py`: writes a single self-contained `review.html` with one
  compact card per question (evidence, page context, three answer rounds, review controls,
  localStorage and CSV/JSON export). `--questions/--documents` make a spot-check subset.

Fetch and verify:

```bash
python3 scripts/rag_eval/fetch_corpus.py
python3 scripts/rag_eval/fetch_corpus.py --check
```

The downloader stages into `.part`, verifies SHA-256, and only then replaces the target. PDFs are not committed. `china-15th-plan` and `nasa-apollo11` use `distribution_policy: local-only`.

## Runner

`rag_eval` is built from `rag_eval.cpp` (CMake target `rag_eval`) and is not part of `ctest`:

```bash
./build/tests/rag_eval \
  --corpus tests/rag_eval/corpus.json \
  --annotations tests/rag_eval/annotations.json \
  --corpus-dir tests/rag_eval/corpus \
  --question rfc9110-safe-method-pilot \
  --mode answer --retrieval hybrid \
  --reuse-index \
  --work-dir /tmp/rag-eval-work \
  --out /tmp/rfc9110.json
```

`--mode parse|retrieval|answer`, `--retrieval lexical|hybrid|vector`. `--reuse-index` reuses the text index and published vectors in the same work directory; `--embed-timeout-ms` defaults to 180000. The report includes parse/chunk/raw retrieval/expansion/context/generation/validation stages, model and policy configuration, actual `prompt_eval_count`, and per-stage evidence.

Pilot results and known limitations are in `docs/features/ask-pdf-baseline.md`; the human
sign-off procedure is in `docs/features/ask-pdf-signoff.md`.
