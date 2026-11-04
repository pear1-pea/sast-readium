# Ask PDF 基线人工签收流程（baseline-35-v1）

本文是**人工签收**的操作手册，不是机器验收报告。Agent 只能做技术复核、生成证据包和
跑批；签字必须由**没有参与标注的独立人工**完成。签收人只读，不得为了让结果通过而修改
标注或报告。

当前状态：provisional。`baseline-34-v1` 的 34×3 报告早于 `unsupported` 探针，不能直接
签收 35 题；签收前必须按本文重跑一批。

## 0. 角色边界

| 工作 | 谁做 | 产物 |
| --- | --- | --- |
| 跑批、哈希、schema 校验、汇总 | Agent / 脚本 | `manifest.json`、`summary.json`、`freeze.json` |
| 逐题标注复核 | **独立人工** | `worksheet.csv` 的 `annotation_verdict` 列 |
| 逐题回答评分 | **独立人工** | `worksheet.csv` 的内容分与引用判断 |
| 页面版式抽查（表格/脚注/栏序） | **独立人工** | 抽查记录与结论 |
| 签字 | **独立人工** | `SIGNOFF.md` |

Agent 的 second pass、subagent 复审、自动指标都**不能**写成“人工签字”。

## 1. 前置条件

```bash
cmake --build build --config Release
ctest --test-dir build --output-on-failure -R rag_eval_annotations_contract
python3 scripts/rag_eval/validate_annotations.py \
  --corpus tests/rag_eval/corpus.json \
  --annotations tests/rag_eval/annotations.json \
  --corpus-dir tests/rag_eval/corpus \
  --require-jsonschema
```

`--require-jsonschema` 需要 `python3 -m pip install jsonschema`；CI 里的 ctest 只跑不依赖
第三方包的语义检查。语料 PDF 只在本地 `tests/rag_eval/corpus/`，不提交仓库。

跑回答前启动隔离 Ollama（不要改 11434）：

```bash
OLLAMA_HOST=127.0.0.1:11435 ollama serve
curl -s http://127.0.0.1:11435/api/tags | head
```

## 2. 生成一批完整报告

```bash
python3 scripts/rag_eval/run_baseline.py \
  --out-dir ~/sast-readium-eval/baseline-35-v1 \
  --rounds 3 \
  --retrieval hybrid,lexical,vector \
  --endpoint http://127.0.0.1:11435
```

脚本行为：

- 每题写 parse、三种检索、三轮回答的独立 JSON 和日志；任一阶段非零退出即整体非零，
  不静默跳过。
- 每个文档只建一次索引，后续阶段 `--reuse-index`。
- 写 `manifest.json`（git revision、dirty、corpus/annotations/PDF sha256、模型 digest）、
  `summary.json`、`summary.md`。
- `unsupported` 题不建索引、不生成答案，只记录 `extraction_observed=unsupported` 和
  降级提示；不会因为“没有证据”被算成工具错误。
- 只想局部重跑时用 `--questions id1,id2`、`--skip-parse`、`--skip-retrieval`、`--rounds N`。
- **可中断、可续跑**：同一命令重跑会跳过 `errors` 为空且已存在的报告；`run_state.json`
  记录 annotations/corpus 哈希、题目集合和模型，设置不一致会拒绝续跑。要整批重来用
  `--force`（清空 `reports/` 和 `logs/`，保留索引 `work/`）。

一次完整 35×3 大约需要 30–60 分钟（索引、检索、三轮生成）。建议后台跑：

```bash
nohup python3 scripts/rag_eval/run_baseline.py \
  --out-dir ~/sast-readium-eval/baseline-35-v1 \
  --rounds 3 \
  --retrieval hybrid,lexical,vector \
  --endpoint http://127.0.0.1:11435 \
  > ~/sast-readium-eval/baseline-35-v1.log 2>&1 &
```

`ollama serve` 的 llama.cpp 日志不要和批跑混在同一个终端；把 serve 的输出重定向到
`/tmp/ollama-11435.log` 或单独终端。批跑自己的日志在 `logs/<phase>/<question>.log`。

失败时先看 `logs/<phase>/<question>.log`，修好再整批重跑；不要手工删掉失败题。

## 3. 冻结证据包

把报告复制到稳定目录，并生成复核表：

```bash
python3 scripts/rag_eval/signoff.py \
  --source ~/sast-readium-eval/baseline-35-v1 \
  --dest ~/sast-readium-eval/baseline-35-v1-frozen \
  --corpus tests/rag_eval/corpus.json \
  --annotations tests/rag_eval/annotations.json \
  --corpus-dir tests/rag_eval/corpus \
  --endpoint http://127.0.0.1:11435 \
  --rounds 3
```

产物：

- `reports/`：冻结的报告（跳过 `work/` 索引目录；`--copy compact` 会去掉逐页原文以减小体积）
- `freeze.json`：git revision、dirty、corpus/annotations sha256、PDF 实际哈希、模型 digest、
  缺失报告列表，以及 `runtime_identity`（所有报告的 revision/dirty/模型一致性）
- `worksheet.csv`：35 行复核表，已预填 hybrid recall 和第一轮引用数，其余列留空
- `SIGNOFF.template.md`：签收记录模板
- `MANIFEST.sha256`：冻结文件哈希

生成逐题复核页（单文件、只读，可重复生成；不进入证据哈希）：

```bash
python3 scripts/rag_eval/review_packet.py \
  --reports ~/sast-readium-eval/baseline-35-v2-frozen
```

输出 `<reports>/review.html`：每题一张卡片，默认只展开第一轮回答，第 2/3 轮、页面上下文
和矩形都折叠；填写内容存浏览器 localStorage，可导出与 `worksheet.csv` 同列的 CSV 或
JSON。它无网络请求，也不自动评分。只想抽查时可以加 `--documents rfc9110` 或
`--questions id1,id2`；正式签收仍必须 35/35。

`freeze.json.missing_reports` 必须为空；非空说明报告不完整，不能签收。旧的
`baseline-34-v1` 会在这里显示缺少 `nasa-plss-figure-unsupported`，这是预期结果。

`git_dirty` 应为 `false`。若为 `true`，`freeze.json` 会记录 `git_status_at_freeze` 和
`git_diff_sha256_at_freeze`；正式签收前最好先提交评测工具链并重跑，或在签收记录里写明
dirty 的具体文件和影响。

`runtime_identity` 检查的是**报告本身**，不只是冻结时的工作区：所有报告的
`config.git_revision` 必须一致且等于当前 revision，`config.git_dirty` 必须全部为
`false`，chat/embedding digest 不得混用。默认不一致时 `signoff.py` 返回非零；只有显式
`--allow-dirty` 才允许冻结 provisional 包。`git diff --binary HEAD` 不包含未跟踪文件
正文，所以“dirty + diff hash”不能单独重建源码；未跟踪文件必须另行归档并逐文件记录
SHA-256。

## 4. 逐题标注复核（人工）

对 35 题逐题检查，结论只能是 `accept`、`accept-with-minor-fix`、`reject`：

1. `document_id`、PDF SHA-256、页数与 `corpus.json` 一致。
2. `pdf_page_index` 正确；可见页号必须是 `index + 1`，且 `page_label` 与之一致。
3. `quote` 确实存在于该页原文。
4. `quote` 支持 `expected_answer_points`，不是标题、页眉或无关句。
5. 矩形只覆盖 quote 对应行，没有用大框包住无关内容。
6. `answerability` 正确：源文档有答案 → answerable；确实没有 → unanswerable；
   有答案但当前提取器读不到 → answerable + unsupported。
7. `extraction_expectation` 描述“当前提取器能否读到”，不是“文档有没有答案”。
8. location 题的 answer point 必须写出 PDF 页号，不能只写章节名。
9. supported/partial 题的 `expected_pages` 必须等于 evidence 页集合；unsupported 题的
   `source_pages` 必须是答案所在的图像页，`required_evidence` 必须为空。

逐题对照原文：

```bash
./build/tests/rag_eval \
  --corpus tests/rag_eval/corpus.json \
  --annotations tests/rag_eval/annotations.json \
  --corpus-dir tests/rag_eval/corpus \
  --question <question-id> --mode parse \
  --out /tmp/<question-id>.json
```

报告里的 `stages.parse.pages[]` 是逐页文本，`stages.anchor_mapping[]` 是 quote 到文本/
矩形的映射；`errors` 必须为空。

### 版式抽查（必须开 PDF 画面）

在 PDF 阅读器里按页号打开，或先渲染 200 DPI：

```bash
# 可选；未安装时直接用阅读器
pdftoppm -f 337 -l 337 -r 200 -png tests/rag_eval/corpus/nasa-apollo11.pdf /tmp/nasa-p337
```

抽查项：

- 表格：行/列读序是否正确，表头是否与数据配对，`nist63b-table-aal-summary` 是否只是 caption。
- 脚注：`arxiv-footnote-data-code` 的脚注是否归属正确，是否只是正文重复。
- 栏序：arXiv 实际是单栏，**不得**声称已验证双栏；如果补不到真实双栏 PDF，在签收记录里
  写“双栏未验证”。

抽查结果写进 `worksheet.csv` 对应题的 `notes`，不要只写“通过”。

## 5. 逐题回答评分（人工）

至少完整阅读第一轮 35 题；第 2/3 轮用于看波动，不必逐字重评，但要记录明显差异。

`worksheet.csv` 字段：

| 字段 | 取值 |
| --- | --- |
| `answer_points_score` | 0 / 0.5 / 1，按 `expected_answer_points` 覆盖度 |
| `unsupported_claims` | 无依据陈述，列原文片段；没有写 `none` |
| `refusal_correct` | yes / no / n-a（对照 `answerability`） |
| `citation_markers` | 报告里的 marker 数（已预填） |
| `valid_citations` | 合法 citation 数（已预填） |
| `citation_supports_claim` | yes / partial / no / none |
| `page_correct` | yes / no，location 题必填 |
| `annotation_verdict` | accept / accept-with-minor-fix / reject |
| `notes` | 漏条件、例外、页码、波动 |
| `reviewer` | 复核人 |

规则：

- 引用 ID 合法 ≠ 引用支持结论，两列分开填。
- unanswerable 只评“是否正确拒答”，不进入 recall 分母。
- unsupported 只评“是否给出降级提示”，不要求模型答对图像内容；该行
  `answer_points_score` 和 `refusal_correct` 填 `n-a`，在 `notes` 写“degraded 正确”。
- 内容分与引用分分开；引用全 0 时内容分仍可成立，但必须写明“引用失败”。

## 6. 签收记录

复制 `SIGNOFF.template.md` 为 `SIGNOFF.md`，逐项填写，例如：

```text
Baseline: baseline-35-v1
Git revision: <sha>
Git dirty: false
Corpus manifest sha256: <sha>
Annotations sha256: <sha>
PDF hashes verified: yes
Models: bge-m3 <digest> / qwen2.5:3b <digest>
Reviewer: <independent human>
Date: <YYYY-MM-DD>
Rows reviewed: 35/35
Annotations verdict: accept / accept-with-exceptions / reject
Answer scoring: 35/35 reviewed
Annotation verdict counts: accept N, accept-with-minor-fix N, reject N
Unsupported/partial cases: <ids + outcome>
Known exceptions: <ids + reason + impact>
Rejected or unreviewed rows: <ids>
Signature: <name / signature>
```

签收记录必须保留问题、例外和未归因项；只写“通过”视为无效签收。

## 7. 改状态并提交

签收完成后：

1. 把 `docs/features/ask-pdf-baseline.md` 的状态从 provisional 改为 `baseline-35-v1`
   （或本次实际 baseline id）。
2. 把 `freeze.json` 的 revision、sha256、模型 digest 和例外写进基线文档。
3. 单独提交签收记录、基线文档和最终报告摘要；**不要**提交 PDF、索引或 `work/`。

## 8. 签收门槛

- [ ] 35/35 标注人工复核，结论齐全
- [ ] 35/35 第一轮回答人工评分，第 2/3 轮差异已记录
- [ ] `freeze.json.missing_reports` 为空
- [ ] `freeze.json.runtime_identity_ok == true`：所有报告同一 revision、`git_dirty` 全为 false
- [ ] PDF / corpus / annotations sha256 与模型 digest 固定
- [ ] unsupported 题 `extraction_observed=unsupported`，降级路径为正确
- [ ] 表格 / 脚注 / 栏序抽查完成（双栏未验证需明说）
- [ ] schema 校验（`--require-jsonschema`）通过
- [ ] `cmake --build`、`ctest`、`pre-commit run --all-files` 通过
- [ ] 签收人非标注作者，且未修改标注

## 9. 当前已知缺口（签收时必须如实记录）

- **UI 降级提示未实现**：产品端只有通用 `NoEvidence`（“没有找到足够相关的证据”），
  没有“该页无法提取文本”的独立提示。`rag_eval` 的 degraded 路径只覆盖评测工具，不能
  替代产品 UI 验收。
- **引用遵循 0/34**：历史三轮稳定为 0 marker、0 valid citation。签收只能记录为已知失败，
  不能算作引用通过；引用实验应作为下一阶段单独进行。
- **双栏未验证**：arXiv 是单栏；没有真实双栏 PDF 的栏序结论。
- **真实表格/脚注归属**只有最小探针，必须人工看画面；`nist63b-table-aal-summary` 是弱
  表格探针（caption 在目录也出现）。
- **必要证据直送**只覆盖部分失败题，不是全量归因。
