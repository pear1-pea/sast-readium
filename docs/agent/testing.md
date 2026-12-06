# Testing

Tests live in `tests/` and are built by the top-level CMake target.

## Layout

- `tests/unit/` — unit tests, one file per component (e.g. `test_zoom_controller.cpp`,
  `test_rag_p0.cpp` …)
- `tests/integration/` — integration tests (e.g. `test_pdf_viewer.cpp`)
- `tests/smoke_test.cpp` — smoke test

## Running

```bash
ctest --test-dir build --output-on-failure
```

Run a single test binary directly while iterating, for example:

```bash
./build/tests/unit/test_pdf_continuous_blueprint
```

`test_rag_real_eval` is opt-in because it needs a running Ollama and a PDF. It
skips (and therefore passes) when `READIUM_RAG_REAL_PDF` is unset:

```bash
QTEST_FUNCTION_TIMEOUT=1800000 READIUM_RAG_REAL_PDF=/abs/path/paper.pdf \
READIUM_OLLAMA_CHAT_MODEL=qwen2.5:3b READIUM_OLLAMA_EMBED_MODEL=bge-m3 \
READIUM_RAG_REAL_REPORT="$PWD/build/rag-real-eval.json" \
  ./build/tests/unit/test_rag_real_eval
```

QtTest aborts a function after five minutes by default; the explicit
`QTEST_FUNCTION_TIMEOUT` covers indexing plus ten real generations.

The report records per-question citations, gold-page hits, answer omission,
graph-expansion coverage and GUI-thread heartbeat gaps.

## Rules

- When changing code under `app/` or `tests/`, add or update tests for the behavior change
  in the same change when practical.
- Do not land source changes without running the appropriate validation: configure, build,
  `ctest`, and `pre-commit run --all-files`.

## Related docs

- [Build](build.md) — presets and build commands
- [Conventions](conventions.md) — code and logging conventions
