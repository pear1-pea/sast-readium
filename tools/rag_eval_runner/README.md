# rag_eval_runner

Headless batch runner for Ask PDF. It reuses the product's PDF extraction,
chunking, SQLite index, retrieval, evidence expansion and context assembler.
It runs with `QCoreApplication` and writes one `run_trace/v1` JSON line per case.

## Build and run

```bash
cmake --build build --target rag_eval_runner
```

```bash
./build/bin/rag_eval_runner --dataset cases.jsonl --out retrieval.jsonl --no-llm
```

```bash
./build/bin/rag_eval_runner --dataset cases.jsonl --out generation.jsonl --model qwen2.5:3b --temperature 0 --seed 7
```

Choose a new output path for each run. Exit code `0` means all cases ran without
execution errors. Code `1` means at least one case failed and its error is in the
JSONL. Code `2` indicates an input, setup, or output error. Invalid anchors are
audited separately from execution failures.

Retrieval is lexical. Generation uses an installed local Ollama GGUF model at a
numeric loopback endpoint. The runner does not download models. See the
[public RFC corpus](corpus/README.md) for a repeatable 12-question dataset.

## Dataset

Use one JSON object per line with `case_id`, `doc_path`, `question`,
`corpus_version` and `anchors`. Relative PDF paths resolve against the dataset
file. A case may override `top_k`. Use `anchors: []` for cases without gold.
A named corpus version is required for formal Part B reports.

| Anchor field | Format |
| --- | --- |
| `page_index` | Zero-based PDF page index |
| `page_text_hash` | `sha256:` followed by the SHA-256 of the UTF-8 extracted page |
| `char_start`, `char_length` | Offset and length in Qt UTF-16 code units |
| `exact_text` | Exact source text at that range |
| `prefix`, `suffix` | Immediately adjacent source text, about 32 code units each, empty at the corresponding page boundary |
| `status` | `valid` for an active annotation or `invalid` for one already withdrawn |

`--dump-pages DIR` writes the UTF-8 page text for authoring. A missing or stale
hash, mismatched text or context, or invalid range disqualifies that anchor.
Re-extract and review any replacement offsets manually. Anchor text, offsets
and hashes are never passed to the chat request.

## Trace contract

- `case_input` binds the question SHA-256, the compact JSON gold array SHA-256,
  and the corpus version. `retrieval_config` records the effective `top_k`,
  chunking policy, evidence expansion and context budget.
- `reproducibility` records the build's full git revision and dirty state when
  available, the OS/architecture, the Ollama version and model digest, and
  sampling. Missing provenance is explicit. Only requested sampling options are
  sent. `unspecified` means the runner sent no value. A fixed seed does not
  guarantee identical answers across environments.
- `stages` records ranges, counts, latency and gold coverage at extraction,
  indexing, retrieval, expansion, assembly and send. A stage that did not run
  is `null`. Cached document work is flagged `reused` and carries no per-case
  latency. Coverage counts each active gold span only if the union of source
  ranges covers all its non-whitespace UTF-16 positions.
- `sent_evidence` contains complete uploaded evidence blocks, including
  `locations[].bounding_rects` as `[x, y, width, height]`. Offline runs and
  requests rejected before upload have an empty list and null sent coverage.
- `raw_model_output` and `citation_audit` retain the answer before citation
  cleanup. The shared validator syntax accepts `[[cite:ID]]` and `[cite:ID]`.
- `generation` records invocation, upload, error, estimated input tokens,
  service-reported prompt/output tokens, and generation latency.
- `deterministic_checks` includes sent-span coverage and per-anchor validity
  with the reason for each invalid anchor. `case_error` records a failed
  execution stage.
