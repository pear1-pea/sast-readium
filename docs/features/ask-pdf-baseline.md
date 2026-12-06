# Ask PDF 真实语料基线（baseline-35-v2）

状态：**2026-11-09 已按“Agent 评审、pear 授权签收”接收，accepted-with-exceptions。** 35×3 干净运行与冻结证据已完成，35/35 题 Agent 评审与首轮评分已接收；引用、产品 UI 页级降级提示和未覆盖版式仍未通过。此状态表示基线证据和评审记录正式归档，不代表产品质量全部达标，也不表示独立人工签字。

详见[签收记录](ask-pdf-baseline-v2-signoff.md)、[35 题评审表](ask-pdf-baseline-v2-worksheet.csv)和[评审与签收流程](ask-pdf-signoff.md)。下方历史批次保留用于比较，当前结论以本节及 v2 签收记录为准。

签收后的页级提示、交互测试、检索消融及候选 v3 进展见
[2026-11-09 后续交付](ask-pdf-followup-2026-11-09.md)。这些结果不追溯改变本基线评分或例外。

## 0. baseline-35-v2 已接收结果

本地冻结包：`~/sast-readium-eval/baseline-35-v2-frozen/`。运行与冻结 revision 均为 `bbc0b477aeb5ea8bd7ee3e6687e461c0dc334e9c`，dirty=false。35 份 parse、105 份 retrieval、105 份 answer 共 245 份报告同身份，missing=0，0 工具错误；6/6 PDF、249/249 原冻结清单项哈希匹配。

| context recall | hybrid | lexical | vector |
| --- | ---: | ---: | ---: |
| 29 个可答且可提取题 | 0.902299 | 0.850575 | 0.741379 |

每轮 34 个正常答案和 1 个 unsupported degraded；三轮 marker/valid 为 1/1、1/1、0/0。首轮脚注题和第二轮 GDP 题的合法引用均不支持结论，引用仍失败。

Agent 首轮评分：1 分 16 题、0.5 分 9 题、0 分 9 题、n-a 1 题。29 个可答且可提取题要点分 **18.5/29**；5 个 unanswerable 正确拒答 **2/5**；unsupported 评测降级 **1/1**。标注结论 accept 34、accept-with-minor-fix 1。评分按要点覆盖，其他错误与引用单列；不是独立人工评分或端到端成功率。第 2/3 轮仅记录波动。

Corpus SHA-256：`cbee9d21ab484963d813dfca0030433bcdfb04ba43415b7d0bcfb2d1b6a71931`；annotations SHA-256：`7a23246c6c5aa343d9407652897fbc993c18de5ca251e781fd8b55046ff35180`。逐 PDF 哈希与模型完整 digest 见签收记录及冻结 `freeze.json`，已逐项核验。

保留例外：NASA Figure A-2 印刷页号 **A-13** 被冻结标注误写 A-15；产品 UI 仍缺页级降级提示；NIST 仅弱 caption 探针；双栏未验证。Agent 画面抽查仅 NIST p.22、arXiv p.2/p.4、NASA p.337，未逐画面验收所有矩形和其他表格，也未穷尽验证 unanswerable 的全文无答案性。没有独立人工复核，按 pear 本次明确授权接收上述限制；不修改冻结标注来消除例外。

`11435` 隔离服务在实验结束后已停止；`11434` 未修改。PDF 与运行报告不提交仓库，语料只在本地 `tests/rag_eval/corpus/`。

## 1. 固定语料

6 份公开文档，`tests/rag_eval/corpus.json` 保存 `source_url`、版本、SHA-256、页数、类型、`license_url`、`license_verified_at`、`legal_redistribution` 和项目 `distribution_policy: local-only`。下载脚本先写 `.part`，校验 hash 后再替换目标；未知 `--only` ID 会失败。

| ID | 类型重点 | 页数 | 许可事实 / 项目策略 |
| --- | --- | ---: | --- |
| `rfc9110` | 英文技术、ABNF/代码、跨页 | 194 | IETF Trust；代码 Revised BSD；local-only |
| `nist-sp800-63b-4` | 英文技术、表格、条件/例外 | 129 | NIST/美国政府；署名与第三方例外；local-only |
| `nist-sp800-63a-4` | 英文技术、步骤、条件 | 114 | NIST/美国政府；署名与第三方例外；local-only |
| `arxiv-2508.21038` | 单栏、脚注、表格 | 23 | CC BY 4.0，固定 v2；local-only |
| `china-15th-plan` | 中文单栏、跨页、专栏/表格 | 140 | 政府公开文件；未评估再分发；local-only |
| `nasa-apollo11` | 扫描 OCR、部分可提取 | 359 | NASA public domain；第三方例外；local-only |

NASA 的 OCR 质量不足以承担普通事实问答；它专门用于把“提取失败/不可提取”从“检索失败”中分离出来。

## 2. 标注格式

`annotations.schema.json` 为 schema v2，拆开源文档答案性和提取能力：

```text
answerability: answerable | unanswerable
extraction_expectation: supported | partial | unsupported
```

每题保存 `question_id / document_id / category / question / answerability / extraction_expectation / required_evidence[] / expected_answer_points[] / expected_pages[]`。每条证据保存 0-based `pdf_page_index`、`page_label`、原文 `quote`、`role`、多行 `rects_pdf_points[]` 和 `page_size_pdf_points`。

坐标约定固定在 annotation root 的 `geometry`：PDF point（1/72 inch）、top-left、y-down、Poppler `Page::pageSizeF`、按 Poppler 渲染方向。多匹配必须用页号和矩形消歧；仍不唯一则 `ambiguous_anchor`。

34 题分布：

```text
30 core questions + 4 type probes
answerable 29, unanswerable 5
supported 30, partial 4 (NASA)
```

加入 unsupported 探针后为 35 题：

```text
answerable 30, unanswerable 5
supported 30, partial 4, unsupported 1 (NASA Figure A-2)
```

`supported` 计数包含 unanswerable 题的 `extraction_expectation`：这类题要求文档可读、
但正文确实没有答案；`unsupported` 只用于“源文档有答案、当前提取器读不到”的题。

普通 retrieval recall 只对“答案存在且必要证据可提取”的题计算；提取失败仍计入端到端失败；
unanswerable 单独评估拒答。

## 3. 工具

`tests/rag_eval/rag_eval.cpp`，CMake target `rag_eval`，不进入默认 `ctest`。

```bash
./build/tests/rag_eval \
  --corpus tests/rag_eval/corpus.json \
  --annotations tests/rag_eval/annotations.json \
  --corpus-dir tests/rag_eval/corpus \
  --question rfc9110-safe-method-pilot \
  --mode answer --retrieval hybrid \
  --work-dir /tmp/rag-eval-work \
  --out /tmp/rfc9110.json
```

支持 `--mode parse|retrieval|answer`、`--retrieval lexical|hybrid|vector`；`--reuse-index` 复用同一 work-dir 的文本索引和 published 向量；`--embed-timeout-ms` 默认 180000。报告包含解析页文本、chunk、原始 Top-K、扩展、实际上下文、生成、`prompt_eval_count`、引用校验和 config manifest。

批量与签收脚本（stdlib，无第三方依赖）：

```bash
python3 scripts/rag_eval/validate_annotations.py --corpus-dir tests/rag_eval/corpus
python3 scripts/rag_eval/run_baseline.py --out-dir ~/sast-readium-eval/baseline-35-v1
python3 scripts/rag_eval/signoff.py --source ~/sast-readium-eval/baseline-35-v1 \
  --dest ~/sast-readium-eval/baseline-35-v1-frozen
```

`validate_annotations.py` 做 schema（安装 `jsonschema` 时）和语义检查；`ctest -R
rag_eval_annotations_contract` 只跑语义检查，pre-commit hook `rag-eval-annotations` 跑完整
schema。`run_baseline.py` 固化 parse、三模式检索和多轮回答，失败非零退出；同一输出目录
重跑会跳过已完整的报告（可中断续跑），设置变化会被 `run_state.json` 拒绝。`signoff.py`
冻结报告、写 `freeze.json`、`worksheet.csv` 和签收模板，但**不签字**。流程见
[评审与签收流程](ask-pdf-signoff.md)。

已验证的失败路径：

- PDF hash 不匹配：返回 2，拒绝旧标注。
- quote 锚点找不到：报告 `anchor map failed`，非零退出。
- 报告路径不可写：返回 1。
- 未知 `--only` ID / 下载 partial hash 不匹配：下载脚本非零退出，不替换目标。
- 35 题逐题 parse：0 个 mapping failure，44 条 evidence 唯一映射，1 题
  `extraction_observed=unsupported`。
- 三模式 102 次检索：0 个工具错误，0 个扩展超预算（旧的 34 题批次）。
- `answerable + unsupported` 且 quote/矩形/页号错误：loader 拒绝，非零退出。
- unsupported 题走 degraded 路径：不建索引、不调用模型，报告
  `extraction_observed=unsupported`、`unsupported_handled_correctly=true`，退出码 0。

## 4. Pilot 与扩展预算

Pilot 题目：RFC 9110 safe method；两处必要证据在 PDF 页索引 71（可见第 72 页）。

- **baseline-v0**：扩展最终合并把相邻块链式合并成页索引 69–72、6698 字符，超过 `maxCharacters=2400` 契约；`over_budget_chunk_ids` 检出。
- **修复**：`EvidenceExpander` 最终合并改为 budget-aware；超限时保留完整块，不截字符串；新增链式跨页回归测试。
- **baseline-v1**：同题无 over-budget；扩展 5 条、单条 ≤ 2400；上下文 4 条、9815 字符、估算 10425 tokens，实际 `prompt_eval_count=2553`；回答仍正确，但仍 0 citation。
- 冷索引约 75.8 s；冷回答约 14.9 s。旧 v0 计时为 90.2 s（旧工具计时口径不同），只作对照。

## 5. 34 题三种检索模式（历史批次）

同一文档建一次索引，后续题目复用。29 个可回答题；5 个 unanswerable 不计 recall。

| 模式 | 原始 Recall | 扩展后 | 最终上下文 |
| --- | ---: | ---: | ---: |
| lexical | 0.851 | 0.851 | 0.851 |
| vector | 0.534 | 0.741 | 0.741 |
| hybrid | 0.816 | 0.902 | 0.902 |

按文档的 hybrid 原始/上下文 recall：

| 文档 | 原始 | 上下文 |
| --- | ---: | ---: |
| RFC 9110 | 0.60 | 0.80 |
| NIST 63A | 0.917 | 0.917 |
| NIST 63B | 0.90 | 0.90 |
| arXiv | 0.833 | 1.0 |
| China 15th plan | 0.875 | 1.0 |
| NASA Apollo 11 | 0.80 | 0.80 |

关键观察：

- Hybrid 的扩展/上下文覆盖 0.902，**解析和扩展不是主要瓶颈**。
- Vector 原始 Recall 0.534，扩展后 0.741；邻近扩展会掩盖向量原始排序失败，必须分开报告。
- NASA 的 OCR 使 landing 题在三种模式下 raw/context 均为 0；提取成功不等于内容可用。
- RFC location、arXiv theorem、NIST 63A evidence validation 等题出现 raw 0.5–0 但扩展后恢复，说明“原始召回”和“最终上下文”不能混为一个指标。

## 6. 真实回答（3 轮，34 题历史批次）

配置：`qwen2.5:3b`，digest `357c53fb659c...`；hybrid，top-k 5，生产默认 Prompt/上下文预算，未调参。每轮 34 题。该批次早于 unsupported 探针；后续 35×3 已完成并签收，见第 0 节。

| 轮次 | 回答耗时均值 | P50 | P95 | citation markers | valid citations | 工具错误 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 17.70 s | 17.29 s | 20.75 s | 0 | 0 | 0 |
| 2 | 4.56 s | 2.89 s | 11.06 s | 0 | 0 | 0 |
| 3（热模型） | 3.56 s | 2.82 s | 6.38 s | 0 | 0 | 0 |

**修复后的 34×3 轮均为 0 citation marker、0 valid citation。** 这是最稳定的失败：不是检索没找到，而是模型没有按 Prompt 输出 `[[cite:id]]`（少数中文回答输出了 `[[chunk_id=...]]` 或 `[page=N]`，CitationValidator 不接受）。

### 单审内容评分（草稿，待第二人复核）

按必要答案要点给 0/0.5/1 分，偏保守；引用失败单独计，不混入内容分。

| 文档 | 内容分 | 主要问题 |
| --- | ---: | --- |
| RFC 9110 | 5.0/5 | 5 题内容通过；location 页码正确；unanswerable 正确拒答 |
| NIST 63B | 4.0/5 | AAL2 漏 phishing-resistant；hash unanswerable 未明确说“无唯一算法” |
| NIST 63A | 3.0/5 | outcomes 漏 fraud mitigation；evidence validation 只覆盖属性；enrollment 页码答成 89（应为 18） |
| arXiv | 3.5/5 | theorem 依赖项不完整；location 答成 page 5（应为页索引 3） |
| China 15th plan | 2.5/5 | GDP 题只输出 `[page=16]`；R&D 答成 9.1%（证据为 7%）；GDP 无答案题给出 5–6.1% |
| NASA Apollo 11 | 0.5/5 | 报告日期答成 1969-07-16（应为 November 1969）；landing/页码错误；splashdown 正常链路说“无证据”（直送正确） |
| 4 类型探针 | 2.5/4 | ABNF 规则未完整给出；表格/脚注内容正确但引用为 0；Theorem/Table 题只说到 page 4 |

核心 30 约 **18.5/30**，加探针约 **21/34**；仅代表单审草稿，不作最终质量结论。

### 4 个类型探针

| 探针 | lexical | vector | hybrid | 备注 |
| --- | ---: | ---: | ---: | --- |
| RFC ABNF `int-range` 规则 | 1.0 | 0 | 0 | hybrid 答成 prose，未给出规则；检索未命中 Appendix A |
| NIST 63B Table 1 摘要 | 1.0 | 0 | 1.0 | table caption/上下文 |
| arXiv 脚注 data/code | 1.0 | 0 | 1.0 | 回答正确但引用为 0 |
| arXiv Theorem/Table 1（单栏） | 1.0 | 1.0 | 1.0 | 回答提到 page 4，但未明确 Table 1/gamma，判 partial |

### unsupported 提取探针与端到端口径

新增 `nasa-plss-figure-unsupported`：NASA Apollo 11 PDF 页索引 336（可见第 337 页，
印刷页标 A-13；冻结标注误写 A-15，作为签收例外保留）是扫描的 Portable Life Support System 图（Figure A-2，NASA-S-69-3798），
图内标注包括 `Pressure gage` 和 `Regulator pressure gage`；提取器对该页只返回 3 个字符，
因此标注为 `answerable + unsupported`，`required_evidence=[]`，`source_pages=[336]`，
`source_anchor` 指向图区。

runner 对该题：

- 记录 `source_answer_present=true`、`extraction_observed=unsupported`、
  `source_page_text_characters`；
- 不建索引、不调用模型，`retrieval/expansion/context` 标记
  `skipped_reason=extraction_unsupported`；
- answer 模式输出 `degraded=true / reason=extraction_unsupported`，即“无法从该页提取文本”；
- recall 记 null，不进入 retrieval 分母；`end_to_end_eligible=false`；
- 批量摘要单独给 `unsupported_expected_count`、`unsupported_observed_count`、
  `unsupported_handled_correctly`。

`end_to_end_success` 在签收表中按“正常链路答案满足要点”人工判定；工具只能给出
`end_to_end_mechanical_success`（有非空答案且无工具错误），不能替代内容评分。口径：

```text
可回答且提取成功 → 进入 retrieve/answer 评分
可回答但提取失败 → end-to-end 失败，不进入 recall 分母
unanswerable     → 单独评拒答，不进入 recall 分母
unsupported      → 单独评降级提示和完成率
```

注意：产品 UI 目前仍只有通用 `NoEvidence` 文案，没有页级“无法提取文本”的独立状态；
评测工具的 degraded 路径不等于产品 UI 已验收，签收时必须记为已知缺口。

## 7. 失败归因

1. **引用遵循失败**：34/34，三轮稳定。即使答案正确，也不能点击到证据。
2. **回答/位置错误**：NIST 63A enrollment 页 89 vs 18、arXiv page 5 vs 3、NASA first landing 13–14 vs 359；上下文 recall 在这些题上为 1，说明是生成/位置表达而非召回。
3. **拒答失败**：China GDP 题给出 5–6.1%，NIST hash 题给出“approved scheme”而非明确无唯一算法；修复后 5 个 unanswerable 中约 3 个干净拒答。
4. **OCR/部分提取**：NASA landing 在三种模式下 recall 0；report date 答成 July 16；不能把 OCR 噪声算成普通检索失败。
5. **数字选择/上下文噪声**：China R&D 的 context recall 1，但答案选了 9.1% 而非 7%；直送必要证据后回答正确，说明是检索/上下文选择而非模型不会答。
6. **检索**：vector raw 0.534 明显低于 lexical/hybrid；hybrid expanded 0.902。当前主要优化不应先改切分。

### 必要证据直送诊断

对 7 个代表题只把人工确认的必要 quote 放入生产 `ContextAssembler`，不经过检索/扩展：

| 题 | 正常链路 | 直送结果 | 归因 |
| --- | --- | --- | --- |
| RFC pilot | 正确 | 正确 | 对照通过 |
| China R&D | 9.1%（错） | 7%（正确） | 检索/上下文 |
| China GDP | 只输出 `[page=16]` | 140 万亿元（正确） | 检索/上下文 |
| NASA report date | July 16（错） | November 1969（正确） | 检索/上下文 |
| NASA landing | 0 recall，答案偏题 | July 20 + “Houston, the Eagle has landed”（正确） | 检索/OCR |
| NASA splashdown | “无证据”（错，answerable） | 1650 G.m.t. + 13°19′N 169°9′W（正确） | 检索/OCR |
| NIST 63A enrollment | page 89（错） | page 19（可见页，正确） | 检索/上下文 |
| arXiv theorem location | page 5（错） | page 4（可见页，正确） | 检索/上下文 |

结论：这些错误主要不是模型完全不会答，而是**正常链路把错误上下文/页码送进生成**。引用失败是独立问题。NIST 63A 的 enrollment quote 和 arXiv theorem 的 location quote 已从弱标题改为可回答正文/定理标题，并重跑对应三模式，recall 仍为 1。

### 第二次独立审计及修正

独立 subagent 对 30 题做了 second pass。初次结论为 **REJECT**，发现：

- NASA splashdown 实际可答（页索引 270 有 195:18:35 / 1650 G.m.t. 和经纬度），原先误标 unanswerable；
- schema 对 `supported` + unanswerable 的 `required_evidence` 自相矛盾；
- NIST 63A outcomes 只标注了 6 项中的 2 项；
- NIST 63A enrollment 的“Section 4”实际是 Section 2.1.1 step 4；
- arXiv LIMIT 缺因果句；NIST evidence validation 缺 tampering bullet；部分 location 题答案未写页码；
- 类型覆盖仍偏弱；随后补了 4 个最小类型探针，并把 arXiv 的单栏事实写回 corpus。

已修正并重跑 34 题 parse：0 failure、44/44 anchors 唯一映射、page label 与 expected pages 一致。NASA splashdown 改为 answerable/partial，直送证据回答正确；正常链路仍答“无证据”。第二次复审仍指出 enrollment 的 Section 4 错误和旧文档计数问题；这两项已再次修正。targeted re-review 对 M2、liftoff、25/5 计数和 parse 均 PASS；剩余类型覆盖限制是“真实表格行/脚注归属/栏序”未逐画面复核；34×3 已完成。

## 8. 当前限制

- 引用支持失败和产品 UI 页级降级提示缺口保持未通过；合法 marker 不等于引用支持结论。
- 已完成四页 Agent 画面抽查，未完成全量页面/矩形检查；双栏未验证，表格 caption 探针仍弱。
- NASA unsupported 探针页号 minor fix 留到下一版；本批运行报告和标注哈希不变。
- 必要证据直送只覆盖 8 个代表题，不作全量失败归因。
- 未进行独立人工复核；当前正式状态依据 pear 对本批 Agent 评审的明确授权。
- `Complete` 旧 identity build 保留；没有单 identity 清理 UI。

## 9. 下一步

1. 引用修复作为独立实验，保留本批结果作对照，不回填本次评分。 已完成 [2026-11-09 引用实验](ask-pdf-citation-experiment.md)：结构化输出改善语法，但支持度失败，未接入生产。
2. 扩大必要证据直送诊断，区分上下文问题和生成问题。
3. 补产品 UI 页级提取降级提示，并单独验收。
4. 下一批修正 NASA 印刷页号，补真实表格行、双栏与更全面的矩形/无答案性检查，再重新冻结。
