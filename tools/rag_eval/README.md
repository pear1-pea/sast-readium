# Ask PDF offline evaluation (Part B)

These Python 3.9+ tools use only the standard library. Input is `run_trace/v1`
from the [Part A runner](../rag_eval_runner/README.md), not the evidence baseline's
JSON. The offline report does not call a model.

## Summaries and comparisons

```bash
python3 tools/rag_eval/rag_eval.py report baseline.jsonl target.jsonl --out summary.json
python3 tools/rag_eval/rag_eval.py report baseline.jsonl target.jsonl \
  --compare BASELINE_RUN TARGET_RUN --out comparison.json
```

`runs` in `rag_eval_report/v2` contains descriptive summaries grouped by `run_id`,
full git commit, chat digest, embedding digest and sampling settings. Source state
(clean, dirty, unknown or malformed) is shown separately. Legacy traces and new
traces with incomplete or invalid metadata can be summarized. They cannot produce
a formal comparison or a review packet. An incomparable `--compare` returns
`comparison.status: "incomparable"` with reasons and no formal rates or deltas.

A bound comparison requires unambiguous runs with `source_dirty: false`, full
commit SHAs, valid model digests (or the explicit disabled embedding pair), and
explicit `temperature` and `seed` entries. `"unspecified"` records an unset value;
it does not imply a deterministic model default. The same corpus version and
exact same case set must appear on both sides. Each pair must agree on document,
question and normalized gold SHA-256 hashes, and effective retrieval configuration.
Digests can be plain hex or `sha256:`-prefixed. The report records each side's
model and sampling settings, which may differ and should be considered when
interpreting a comparison. Two `--no-llm` runs with explicitly disabled chat
can bind a deterministic-only comparison. They cannot be paired with a run that
uses chat or exported for manual review. `--corpus-version` optionally asserts
the version in the traces; it cannot supply a missing version.

- **Stage coverage:** mean over cases with fully valid gold and an observed
  coverage value. For paired deltas, both sides must have such a value for that
  stage. Missing stages remain missing. The report shows `n` for means and
  medians, lists stale cases, and records effective valid anchor counts excluding
  `absent`, `invalid` and `partial` cases.
- **Citation diagnostics:** unknown IDs divided by all parsed markers, and
  responses with at least one valid marker divided by completed nonempty responses.
  Malformed strings that the C++ parser does not recognize are not counted. The
  paired metrics use only cases with completed responses and a recorded `sent`
  stage on both sides. A zero denominator means `null`.
- **Cost diagnostics:** medians for observed stage counts and latency, estimated
  input tokens, measured prompt and generated tokens, and generation latency.
  Assembly and actual sent evidence are separate stages; absent latency or token
  observations are not treated as zero.

## Paired manual review

```bash
python3 tools/rag_eval/rag_eval.py report baseline.jsonl target.jsonl \
  --compare BASELINE_RUN TARGET_RUN --cases cases.jsonl \
  --review-out review.jsonl --review-limit 10 --review-seed 7

python3 tools/rag_eval/rag_eval.py report baseline.jsonl target.jsonl \
  --compare BASELINE_RUN TARGET_RUN --cases cases.jsonl \
  --reviews review.jsonl --review-limit 10 --review-seed 7 --out reviewed.json
```

Without `--review-limit`, the packet includes every eligible pair. With a limit,
case pairs are selected by a stable SHA-256 ordering of seed and case identity;
both responses for each selected case are included. The seed defaults to `0`
with a limit. Repeat the same sampling options and both trace inputs on import.
When `--cases` is provided, sampled questions must match the trace SHA-256 over
exact UTF-8 text, and the same question data must be supplied on import. Omit
`--cases` from both commands to leave questions blank. No case file paths or gold
annotations are copied to the packet. Raw answers and evidence are included
verbatim; review them before sharing.

The packet starts with `rag_eval_review_manifest/v1`, followed by paired
`rag_eval_review/v2` rows. The manifest records both runs' provenance and total,
completed and eligible counts, the selected case IDs and trace checksums, and the
effective valid anchor counts across the run, eligible cohort and sample. The
report includes the same manifest under `comparison.review_protocol`. Import
recomputes the expected manifest and verifies the complete packet, including the
source trace set fingerprints and immutable reviewer inputs. Older standalone
review packets cannot be imported.

Edit only `response_kind` (`answer`, `refusal`, or `uncertain`), `checked_claims`,
and `supported_claims`. Leave unreviewed rows in place with null labels. Only
pairs with both response kinds labeled enter the manual metrics. **Citation
attachment** uses labeled answers as its denominator. **Key claim support** uses
optional integer claim counts on answers (`0 <= supported_claims <= checked_claims`),
verified by a human against the cited evidence. Each side reports its actual
numerators and denominators. Neither metric uses the local judge.

## Optional local judge

```bash
python3 tools/rag_eval/rag_eval.py judge baseline.jsonl \
  --cases cases.jsonl --model qwen2.5:3b --limit 3 --out diagnoses.jsonl
```

The judge calls Ollama on `127.0.0.1` (port `11434` by default) with no proxy or
redirect. Use an exact installed local GGUF model tag. It sends only the question,
actual sent evidence, raw answer and valid citation mapping. Gold annotations
never enter the request. New traces with a mismatched or missing question hash
are not sent for judgment; legacy questions cannot be verified.

Faithfulness and citation support are auxiliary diagnostics, separate from
execution failures and human review. No valid citation makes citation support
`NOT_APPLICABLE`; faithfulness can still be checked. The judge does not estimate
answer completeness against gold. Identical judge and answer models may share
biases. Use `--judge-results diagnoses.jsonl` when reporting the source traces.
Existing output paths are never overwritten.

Ollama API reference: [Generate a chat message](https://docs.ollama.com/api/chat).

## Tests

```bash
python3 -m unittest discover -s tools/rag_eval -v
```

Unit tests have no network or model dependency.
