# Public RFC corpus (`rfc/v1`)

This dataset contains 12 questions, four each for [RFC 2119 (requirement
keywords)][2119], [RFC 8259 (JSON)][8259], and [RFC 6902 (JSON Patch)][6902].
Each case refers to a single document. Ten cases have one gold evidence span
and two have none: RFC 2119 specifies no maximum timeout for `MAY`, and RFC
6902 does not define a separate binary patch syntax. Its `Encoding
considerations: binary` in Section 6 is part of the media-type registration.

## Prepare and run

Run these commands from the repository root with Python 3 and `curl`:

```sh
python3 -I tools/rag_eval_runner/corpus/prepare.py --out-dir build/eval/rfc-public
cmake --build build --target rag_eval_runner
build/bin/rag_eval_runner --no-llm \
  --dataset build/eval/rfc-public/cases.jsonl \
  --out build/eval/rfc-public/traces.jsonl \
  --dump-pages build/eval/rfc-public/pages
```

The build command assumes the CMake build directory is already configured.
The runner resolves `doc_path` relative to the dataset; keep `cases.jsonl`
beside the generated PDFs. Expect `cases=12 with_errors=0`, with ten valid
anchors and no anchors for `rfc2119_q4` and `rfc6902_q4`. This run does not
require a model or an Ollama service.

The preparation script downloads the three linked ASCII text files from the
RFC Editor and checks their raw SHA-256 digests before writing any output.
For offline preparation, pass `--source-dir DIRECTORY` containing those same
`rfc2119.txt`, `rfc8259.txt`, and `rfc6902.txt` files; `curl` is not needed.
The Python standard-library renderer keeps the original lines, form-feed
pagination, and any copyright and license notices. It adds no timestamps,
local paths, or machine-dependent fonts and prints the generated PDF hashes.
The source texts and generated PDFs are not checked in.

## Frozen annotations

[`cases.jsonl`](cases.jsonl) is the authored manifest. Preparation copies it
byte for byte. Offsets were checked against the runner's `--dump-pages`
output with Poppler 25.09.1. Page indexes are zero-based. Offsets and lengths
use UTF-16 code units, and each page hash covers the exact UTF-8 dump bytes.
The prefix and suffix record up to 32 UTF-16 units of immediate context.

`status: "valid"` records the annotation at authoring time. Check
`deterministic_checks.gold_anchor_status` and `invalid_anchors` in the run
trace for runtime validation. Extractor changes that affect a page hash will
invalidate the anchor; preparation never reanchors it. Keep the manifest fixed
for comparisons and review any revised anchors as a new corpus version.

[2119]: https://www.rfc-editor.org/rfc/rfc2119.txt
[8259]: https://www.rfc-editor.org/rfc/rfc8259.txt
[6902]: https://www.rfc-editor.org/rfc/rfc6902.txt
