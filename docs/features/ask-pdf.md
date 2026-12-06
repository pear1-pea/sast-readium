# Ask PDF

Ask PDF adds document evidence search, optional local semantic retrieval, and
optional local answer generation to the reader. Lexical search works without any
external service.

## Data flow

```text
PDF -> text extraction -> chunks -> SQLite FTS5 index
                                  -> optional Ollama embeddings
query -> lexical + optional vector retrieval -> evidence list
      -> optional Ollama chat -> validated citations -> page highlight
```

The PDF text is extracted on a worker thread. The renderer and the indexer use
separate Poppler documents so indexing and page rendering do not share mutable
Poppler state.

## Local services

Both integrations are local-only and disabled by default. Configure them with
the gear button in the Ask PDF sidebar:

| Service | Endpoint | Configuration |
| --- | --- | --- |
| Embeddings | `<endpoint>/api/embed` | Embedding model (resolved digest identity) |
| Chat | `<endpoint>/api/chat` | Chat model + "AI 回答" toggle |

The endpoint defaults to `http://127.0.0.1:11434` and must point at the loopback
interface (`127.0.0.1`, `localhost`, or `::1`); remote hosts, user-info, query
strings, and fragments are rejected so PDF text never leaves the machine.
Settings are stored in the application settings under `rag/ollama/*`; the
environment variables
`READIUM_OLLAMA_EMBED_MODEL`, `READIUM_OLLAMA_EMBED_VERSION` and
`READIUM_OLLAMA_CHAT_MODEL` are only used to seed the values on first launch.
The migrated result is written back, including empty values, so later
environment changes cannot silently override the dialog.

"Test connection" checks the service and model list first, then performs the
embedding and chat checks one after another so two cold models are not loaded at
the same time. A successful test only means the service and model are usable at
that moment; it does not mean the current document has vectors. Requests are
asynchronous, cancellable, and their results are ignored after the address or
model changes.

Model lists are split by capability: `/api/tags` supplies names and digests, and
`/api/show` supplies `capabilities` for each model (at most three requests at a
time, with a per-request timeout and an overall deadline). Models with
`embedding` fill the embedding list, models with `completion` fill the chat list,
and models that support both appear in both. When a service does not report
capabilities, or a single lookup fails, the model stays in both lists marked
"能力未知" instead of being hidden. The annotation exists only in the item's
display text and tooltip; the raw tag lives in item data, so saving and testing
always use the raw tag, and a tag typed into the editable combo always wins over
a stale item selection. Capability results are cached by endpoint, model and
digest for the lifetime of the process.

Readium never starts or downloads an Ollama model. If embeddings are unavailable,
the lexical path remains usable. If answers are disabled, Ask PDF still returns
evidence and page navigation, and semantic retrieval keeps working when vectors
are ready. Changing the chat model keeps the conversation on screen but starts a new
history boundary: later answers are generated without earlier turns as model
context. Toggling answers off and on does not reset history.

## Progress and index management

While a document is indexed the panel shows a progress bar with the current
phase. Progress is stage-local: every phase starts at 0%, and the text names the
stage so a count of zero never looks like a finished bar:

| Phase | Progress |
| --- | --- |
| Checking cache | indeterminate; hashes the file and verifies the cached index |
| 1/4 Extracting text | `提取 N/M 页`, N/M of the pages (cache miss only) |
| 2/4 Chunking | indeterminate (`正在切分文本`); there is no reliable per-page count |
| 3/4 Writing the FTS index | indeterminate (`正在写入索引`) |
| 4/4 Generating vectors | `向量 N/M 个文本块`, N/M of the chunks; indeterminate while pending |

Without embeddings the pipeline reports three stages.

After a new extraction, pages with failed extraction or fewer than 20 trimmed
characters are listed in a coverage notice above the conversation. Page numbers
are PDF page positions, starting at one. This warning can include blank pages;
it is not an OCR classification or proof that a question is unanswerable. The
coverage list is persisted with the text index and restored without extracting
the PDF again. Legacy indexes have unknown coverage until explicitly rebuilt;
they do not trigger an automatic full extraction merely to populate the notice.

Model-echoed evidence wrappers (`[chunk_id=...]`, `[page=...]`, `[pages=...]`,
`[/chunk]`) are hidden from streaming answers and final copy/history text.
They never create citations. Ordinary bracketed prose remains visible. This
presentation filter does not remove unrelated quoted content or establish
whether a claim is supported by a valid citation.

Indexing verifies the file identity first: the worker reads the whole file once
in the background, computes its SHA-256, and checks the size and modification
time before and after hashing. It then looks up the content hash in
`documents`; a hit must also match the stored extractor and chunker policies,
have a positive page count, contain at least one chunk and have searchable FTS
rows. Before registering the path the snapshot is checked once more, so a file
replaced during the database work fails with `FileChanged` instead of mapping
the path to old content. On a hit the coordinator retargets the current
canonical path (pruning mappings to older content and that content when no
other path references it), restores the page and chunk counts from the cache,
and goes straight to `Ready` without loading Poppler, chunking or writing an
index. A miss, a policy change, an incomplete cache or a forced rebuild
continues with extraction, chunking and the transactional index write (the
database connection is closed during the parse). Database errors fail the task
instead of being treated as a cache miss.

The same content indexed through two paths shares one content index; the second
path only adds a mapping. A rebuild rechecks the file snapshot after extraction
and immediately before the transaction, and a changed file fails with
`FileChanged` while the previous index is left untouched. Because extraction
and the hash read the same path rather than one captured snapshot, a concurrent
rewrite that preserves both size and modification time is not detected; the
file is still read in full, so a file replaced before the task starts is
detected by its hash.

The index schema stores the extractor policy
(`pdf-text-v2+poppler-<version>`) and the chunker policy. Databases created
before those policies existed migrate and rebuild each document once, because
an index without a recorded policy cannot prove it is compatible. Because
`replaceDocument` replaces chunks, the stored vectors for that content are
regenerated as well; this is a one-time upgrade cost for documents with
embeddings configured.

Worker threads report progress through `RagJobContext::onProgress`; both the
worker and the coordinator throttle updates to roughly one publish per 100 ms
and always publish the final value. Vector progress counts the vectors that
exist for the configured model (including ones stored by an earlier run), so
`向量 N/M` reaches `M` when the document is fully embedded. Progress is reset
when the document is rebuilt, cancelled or its index is deleted.

The gear next to the status row opens the local AI settings; the index button
opens **Ask PDF 索引管理**:

- Current document: file name, index state (including the typed failure
  reason), page/chunk/vector counts, and the logical size (text + vector
  bytes). Actions: rebuild, delete the current document index.
- All documents: document count and the SQLite file size. Action: clear every
  index.

Deleting the current document index removes only the path mapping for this
document. Content shared with another open tab is kept until its last path is
removed. Deleting or clearing an index never modifies the PDF file. The
per-document size is a logical size and can differ from the file size shown for
the whole database.

## Conversation UI

Each question becomes a turn card: question, answer, citations and per-turn
actions (copy, regenerate, stop, retry). Answers are rendered as Markdown after
generation completes; while streaming the card shows plain text. Long answers
start collapsed and can be expanded.

Citations are user-facing page references, not chunk handles. The validator
accepts both `[[cite:chunk_id]]` and the `[cite:chunk_id]` form some models
produce, and replaces the marker with `[第 12 页](readium-cite:…)` (or
`第 12–13 页` for a merged range); the copyable text keeps `（第 12 页）`.
Unknown pages render as `引用`, never `第 0 页`; the citation list below the
answer uses `未知页码` for the same case. A marker whose id is not in the sent
evidence — including an echoed `chunk_id` placeholder or a hallucinated hash —
is dropped instead of shown as text. Otherwise the list shows the same page
label; the chunk id stays only in the item data used for navigation. While an
answer streams, complete and partial citation markers in either form are
filtered out (including markers split across deltas), so chunk ids never appear
in the visible text or in a copy made mid-stream. Regenerating or retrying
clears the held-back fragment, so a stopped answer cannot prefix the next one.

The question prompt asks the model to answer location questions with the page
number from the evidence's `[page=N]`/`[pages=N-M]` header, to never invent page
numbers, and to keep chunk ids inside citation markers only.

Copy shortcuts are scoped to the widget that owns them. Cmd/Ctrl+C copies PDF
text only while the viewer or one of its children has focus, and the thumbnail
list copies its selected page only while the list has focus; the answer view
keeps its native text copy instead of losing the key to the PDF viewer. Thumbnail
copy is silent (no confirmation dialog) so it stays repeatable. The thumbnail
context menu is not wired into the window yet; the shortcut is the supported
copy path.

Typed chat failures drive the copy and actions:

- timeout: "回答生成超时，模型可能正在加载。" (retry)
- unreachable: "无法连接本地 Ollama，请确认服务已启动。" (retry / settings)
- missing model: "Chat 模型不存在，请先在 Ollama 中安装。" (settings)
- evidence/history budget: retry, or clear the conversation when history no
  longer fits the context window
- cancelled: a normal terminal state, not a red error

Clicking a citation records the viewer position before jumping. "返回原位置"
restores the page and continuous-scroll offset and clears the evidence
highlight. Only the first jump of a series updates the saved position.

## Conversation persistence

Completed turns (question, answer, numbered citations) are stored in
`<QStandardPaths::AppDataLocation>/rag/conversations.json` with owner-only
permissions. In-flight, failed and cancelled turns are not persisted; evidence
is not stored, so regenerating a restored turn runs retrieval again. Clearing
the conversation, rebuilding or deleting the index removes the stored turns.

## Empty and error states

Ask PDF shows an inline state block above the answer/evidence area. The state is
derived from the index state, the failure reason, whether a search has run, and
whether answer generation is enabled:

| Situation | Message | Actions |
| --- | --- | --- |
| No document | 打开 PDF 后即可搜索证据。 | – |
| Answer generation disabled | 未启用回答生成。当前仅显示本地证据。 | 配置本地模型 |
| No relevant evidence | 没有找到足够相关的证据。尝试换一种问法或重建索引。 | 换个问法 / 重建索引 |
| Semantic retrieval unavailable | 语义检索不可用，当前使用关键词检索。 | 检查本地模型 |
| Encrypted PDF | PDF 已加密，无法提取文本。 | 重试 |
| Corrupt PDF | PDF 无法解析，文件可能已损坏。 | 重试 |
| Scanned/image-only PDF | 当前 PDF 没有可提取文本，可能是扫描版。 | – |
| Index database error | 本地索引不可用或已损坏。 | 重建索引 / 清除索引 |
| Retrieval failed | 检索失败。 | 重试 |
| Answer generation failed | 回答生成失败。 | 重试 / 检查本地模型 |

Failure reasons are typed (`RagIndexFailureReason`), not matched from error
strings. When a search returns no evidence, answer generation is skipped so the
empty state is not mixed with a chat error. "Retry" for answers reuses the last
evidence without running a new search; use "换个问法" to search again.

## Vector identity and model changes

User configuration only stores the endpoint and the model tag. Before vectors
are built or queried, the app resolves the tag through `/api/tags` and
`/api/show` into a full identity:

```text
provider · normalized endpoint · model tag · digest/revision · encoding policy
```

The stable `identityKey` is derived from those fields with an explicit versioned
serialization; dimension is stored for validation, not treated as proof of
compatibility. A tag that omits an explicit suffix resolves only through the
exact `model:latest` entry; other variants are never selected automatically.
`/api/show` and `/api/embed` are pinned to the resolved **digest**, not the
mutable tag, so retagging a model during a build cannot mix vectors from two
manifests. Vector sets are keyed by this identity, so the same tag served with a
new digest, from another endpoint, or under another encoding policy is a
different set. Switching back to an identity with a complete published build
reuses it without recomputing; text is never re-extracted.

Resolution runs inside the embedding and query workflows, not only when the
settings dialog is open. Positive results are cached for 60 seconds; failures are
negatively cached for one second (cancellation is not cached). A forced refresh
bypasses both caches, and cache epoch/generation checks prevent an older response
from overwriting a newer one or filling the cache after `clearCache()`. Concurrent
normal resolutions for the same endpoint/tag share one in-flight request; each
waiter has its own cancellation/timeout and never cancels the shared request, and
a forced refresh starts a new request instead of joining the old one. A missing
digest, missing capabilities, a non-embedding model or an unreachable service
leaves lexical search available and marks the vector layer unavailable instead of
trusting an old cache. A service that does not accept digest references fails
closed (lexical fallback) rather than silently reverting to the tag.

Each embedding job freezes its resolved identity and writes into a **staged
build** (`vector_builds` + `chunk_vectors.build_id`). Staged rows are never
readable and never count as available. Only after the final digest check and an
atomic publish transaction (identity, format, dimension, current chunk/hash
coverage) does the build become query-readable through
`document_vector_state.published_build_id`. A digest change, unconfirmable
identity, cancellation or write failure aborts the build; the previous published
build is untouched. A crash leaves `Building` rows that stay unreadable and are
retired after a 24-hour lease; aborted builds are removed at startup. Published
`Complete` builds are never deleted by cleanup.

Query embedding first checks that a complete published build exists for the
expected identity, then resolves the model, generates the query vector, confirms
the identity again and loads only published vectors. A change or failure during
the query discards the vector contribution and keeps lexical evidence. A
dimension conflict is rejected instead of deleting existing vectors.

The database schema is v7. Its nullable `limited_pages_json` stores page coverage:
NULL means unknown legacy coverage; an empty array means known empty coverage.
Migration from v6 preserves published vectors, chunks, and FTS rows.
Builds are isolated by
`(document_hash, identity_key, build_id)` and the published pointer is
`(document_hash, identity_key)`. Migrating from v5 drops all old vectors because
they cannot be distinguished from an interrupted, unconfirmed build; documents,
chunks, FTS, paths and conversations are preserved. Re-embedding is required
once, but PDFs are not re-extracted. The legacy hidden version (`1` or a
migrated `READIUM_OLLAMA_EMBED_VERSION`) is ignored and never re-enables a
trusted cache.

The index manager shows two vector counts: the current identity's available
vectors and the sum of all currently published identities across the database
(staged, aborted and superseded rows are excluded).

## Persistence and privacy

The index is stored at:

```text
<QStandardPaths::AppDataLocation>/rag/rag-index.sqlite
```

It contains the extracted PDF text, chunk metadata, and optional embedding
vectors. The `rag` directory is created owner-only (`0700`) and a newly created
database file is set to owner read/write (`0600`) on platforms that support POSIX
permissions. On Windows these calls only affect the read-only bit; access control
comes from the user profile ACL.

The index persists after a tab is closed. A document is not automatically removed
from the index when its tab closes, because keeping the cache avoids rebuilding
after reopening the same file. Use **Ask PDF → clear index** to delete all local
index data. The clear operation uses SQLite `secure_delete` before deleting rows
and runs `VACUUM` afterwards to reclaim file space. Clearing the index does not
modify the PDF files themselves.

SQLite must be built with FTS5 enabled (SQLite 3.9+); see the build
documentation for the supported baseline.

## Extraction status

- Text PDFs are indexed normally.
- Scanned/image-only PDFs are reported as unsupported until OCR is added.
- Encrypted or unreadable PDFs enter the failed state but keep their file
  identity so the user can retry after fixing the file.

## Planned improvements

See the [chunking and evidence completeness TODO](ask-pdf-todo.md) for priorities,
dependencies, and acceptance criteria.

The context assembler sends whole evidence blocks only. Blocks that do not fit
the remaining budget are skipped; smaller later blocks can still be included.
Citation metadata therefore refers to the full text actually assembled. Evidence
is selected first, then recent complete history turns are added only if they
fit, and the output reservation is subtracted before either.

Before assembly, retrieval expands each hit with its immediate reading-order
neighbours (same or one adjacent page, bounded text size) and merges overlapping
or touching source ranges. The merged block keeps the highest-ranked chunk id,
so citations and page highlights still resolve, and the duplicated overlap text
is sent once.

The budget covers the system prompt, question, history, evidence and output
reservation. It is estimated from UTF-8 bytes plus per-message overhead: a
conservative upper bound rather than a model tokenizer, so a request that fits
the estimate also fits the declared window. The request sets `num_ctx` to that
window and `num_predict` to the output reservation, so the service limit no
longer depends on an Ollama version default. Each answer reports
`prompt_eval_count`, which is logged against the estimate; it is the real
tokenizer count and the signal for tightening the bound.

Each indexed document records its chunking strategy
(`target/max/overlap/sentence-aware`). Reopening a document whose stored policy
differs rebuilds its chunks, FTS rows and vectors instead of mixing strategies.
Page section paths come from the PDF outline when one exists; they are used for
reranking only, never sent as evidence.

New embedding requests set `truncate: false`. Service errors retain the HTTP
status and Ollama diagnostic; failed embedding jobs leave lexical search usable.
The encoding policy (`ollama-embed-v1`) covers this request shape; changing
normalisation, prefixes, truncation or output-dimension parameters must bump the
policy so old vectors are not reused.

See the [initial evaluation record](ask-pdf-evaluation.md) for the synthetic
evidence benchmark, its reproduction command, and remaining limitations.
