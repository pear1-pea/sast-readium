# Ask PDF v4.1 契约补遗与评测归属

日期：2026-12-01。v4.1 冻结契约中三处字面写法与实现不同，均以代码为准；
本文件记录理由，避免后续按契约字面回退引入缺陷。运行时门控、离线校准/验证与
生成期指标分属不同层，不混在同一份报告里。

## 保留的三处实现偏差

### 1. 分桶键使用紧凑 JSON 数组

`RetrievalGating::bucketKey` 输出
`["<language>","<model_id|lexical_only>","<model_version>","coverage-cosine-v1"]`，
不是下划线拼接。模型名和 tag 可能包含 `_` 或 `:`，拼接会产生分隔符碰撞。
`QJsonDocument::Compact` 输出无额外空白，跨平台字节一致。

### 2. 设置键使用 `QSettings` 的 `/` 分组

功能开关与路径位于 `rag/<feature>`（如 `rag/hardInterceptionEnabled`、
`rag/gatingRulesPath`），Ollama 服务键位于 `rag/ollama/*`。`/` 是
`QSettings` 的原生分组分隔符，与既有键一致；不额外维护点号别名，避免
INI/Registry 结构割裂。

### 3. C++ 字段名 `retrievalSignals`，JSON 键 `"signals"`

Qt 的 `signals` 宏会使成员名 `signals` 无法编译。C++ 层使用
`RetrievalAssessment::retrievalSignals`；持久化与评测报告仍使用 JSON 键
`"signals"`，外部 schema 不受影响。

## 指标归属

### 检索与门控（离线报告 `schema_version: 3`）

两个生产者共用 v3 schema，以 `report_kind` 区分：

- `test_rag_evidence_baseline`：`report_kind = "synthetic-policy-baseline"`，
  `split = "synthetic_baseline"`。单题结果新增
  `gating.signals`、`gating.lexical_band`、`gating.vector_band`、
  `gating.assessment`。
- `test_rag_gating_eval`：`report_kind = "gating-corpus"`。消费
  `tests/fixtures/rag/GatingCorpus.h` 的 32 篇文档、184 题：原有 20 篇文档
  100 题（每篇 3 可答 + 2 不可答），另加 12 篇独立验证文档 84 题（每语言
  6 篇，每篇 3 可答 + 4 不可答）。新增文档为独立主题，不复制或改写校准
  文档文本。按 `calibration` 标记分为 12 篇校准 /
  20 篇验证，再按语言分成 `en`、`zh` 两个分桶（每桶 6 篇校准 / 10 篇验证，
  校准 18 正 12 负，验证 30 正 32 负）。语料共 40 页：8 篇多页文档，其中
  4 题的金证据分布在两页（跨页），4 篇在两页重复同一句（重复文本），
  用于验证真实分页索引和页码级命中。报告包含每桶规则、校准/验证混淆计数、
  逐题信号与评估，以及顶层 `gating_summary`（正样本误杀率、无答案拦截率、
  未评估数）。验证集只在校准规则固定后观察一次。

#### 标签定义

- `answerable` 只用于校准的正/负样本划分，不再充当相关性标签。
- `relevant` 由检索结果实测：可答题的每个金证据片段都带 `page_index` 和
  原文子串 `text`；只有返回证据覆盖全部片段、且片段所在页码落在证据的
  `page_start..page_end` 内，才记为 `relevant`。跨页题需要两页证据同时命中；
  重复文本题只认标注页码，同文异页不算命中。未命中的可答题、不可答题和
  空结果均为 `relevant = false`。
- 该标签只影响规则的高阈值选择（`highThreshold` 需要 ≥95% 命中样本相关）；
  低阈值与校准通过条件仍按 `answerable` 统计，避免把“检索没召回”误判为
  “问题不可答”。

#### 报告可复现元数据

报告仍使用 `schema_version: 3`（仅新增字段，基线生产者不变）：

- `corpus_metadata`：文档数、页数、可答/不可答题数、校准/验证文档数、
  跨页题数、重复文本文档数、`retrieval_limit`（固定 3）、
  `fingerprint_algorithm` 与 `fingerprint`（对 id、语言、分片、页文本、
  题目和金证据片段做长度前缀 sha256）。
- `label_definition`、`split_definition`：文字化标签和划分定义。
- `qt_version`：生成报告的 Qt 版本；`environment` 记录 OS、内核版本与 CPU 架构。
  `environment.hardware` 记录可选 `READIUM_RAG_EVAL_HARDWARE` 描述，未设置时为 `null`。
  本轮实测环境为 Apple M1 / 8 GiB RAM / macOS 26.5.2 / Qt 6.11.1。
- `embedding_model_digest`：可选环境变量 `READIUM_OLLAMA_EMBED_DIGEST` 的
  去空白值；未设置时写 `null`。它只记录调用者提供的模型 digest，测试不自行
  查询模型仓库。
- `chat_model`：恒为 `null`。本测试只做检索与门控，不生成回答，也不调用聊天
  模型。
- 逐题新增 `relevant`、`gold_spans`、`retrieved`（chunk id、页码范围和证据
  原文），可离线核对命中判定；未新增耗时或质量测量字段。

#### 契约样本量

v4.1 评审要求每桶验证集至少 30 个正样本和 30 个负样本。新增验证文档后，
每个语言桶有 30 正 / 32 负（10 篇验证文档；原有 4 篇各 3 正 2 负，新增
6 篇各 3 正 4 负），达到下限。报告同时输出：

- `corpus_metadata.validation_counts`：按语言的实测 `positives` / `negatives`、
  契约 `required_*` 和 `minimum_met`（本轮为 `true`）；
- 逐桶 `validation_sample_counts`：该分桶的实测计数和 `meets_minimum`；
- 顶层 `contract_compliance.validation_sample_minimum_met`。

本地 bge-m3 重跑中，四桶（中英文 × lexical/hybrid）的验证正样本误杀率均为 0%，
无答案拦截率均为 100%，未评估样本为 0。每桶 48 个可答题均命中全部金证据。
生产规则加载器已读取并选择实际导出的四桶报告，确认评测格式可用于运行时。
达到样本量下限只表示符合契约计数要求，不代表统计可靠性或人工质量指标已证明。

#### 未自动测量的手工指标

`key_claim_support_rate`、答案漏项率、引用是否真正支撑结论等属于人工抽样
审核项。本轮未运行人工标注，也没有把目标值写成已测结果；这些指标仍需要
从会话记录导出条目后在离线标注表中填写。门控语料只覆盖合成文本上的检索与
校准/验证行为，不证明真实 PDF、OCR、表格阅读顺序或生成质量的改善。

真实 PDF 的自动部分已由 `test_rag_real_eval` 测量（公开论文 10 题）：可答题
事实命中 8/8，但引用附着率 0%、金标页引用 0/8、不可答题拒答 0/2；界面线程
心跳最大间隔为索引 20 ms、问答 121 ms。图扩展覆盖 0.75 → 0.75。详细的运行
条件与逐题结果见 [评测记录](ask-pdf-evaluation.md)，人工支撑率仍未测量。

离线 `ctest` 只跑词法分桶，不依赖 Ollama。向量分桶需要本地嵌入模型，未纳入
默认测试。校准与验证仍按文档 id 严格不相交：`RetrievalGating::calibrate`
在校准集上选规则，验证集只在规则固定后评估一次；文档重叠会令
`disjoint_documents = false` 并拒绝校准。

三个构建工作流（Linux、macOS、Windows MSYS2）都显式传
`-DBUILD_TESTING=ON`，先构建全部目标再执行
`ctest --test-dir <build> --output-on-failure`。测试目标的超时和
`QT_QPA_PLATFORM=offscreen` 由 `tests/CMakeLists.txt` 设置。Windows runner
使用 `build/Release-MSYS2`，Linux/macOS 使用 `build/Release`。

### 引用指标（运行时诊断）

`CitationDiagnostics::summarize(turns)` 只做纯计算，不改变轮次状态：

- `unknown_citation_id_rate`：未知 id 标记数 / 解析出的引用标记总数；
  标记总数为 0 时为 `nullopt`，JSON 写 `null`。
- `citation_attachment_rate`：至少附着一条有效引用的已回答轮次 /
  已回答轮次；完整匹配中英文拒答白名单的回合从分母排除，计入 `refused_turns`。
  没有已回答轮次时为 `nullopt`。白名单以外的拒答改写仍计入分母，需要人工核对；
  引述或混合回答不会因为包含拒答词语被排除。未知引用率仍统计所有 Ready 回合，
  包括拒答和删除未知标记后正文为空的回合。
- 原始计数仍逐轮持久化（`totalCitationMarkers`、`unknownCitationMarkers`），
  汇总写入会话文件的 `citationDiagnostics` 字段。

`key_claim_support_rate` 是人工抽样审核指标，不进入运行时代码，也不做自动化
统计。需要时从会话记录导出待抽检条目，在离线标注表中填写。

## 复现

```bash
cmake --build build --config Release
ctest --test-dir build --output-on-failure
QT_QPA_PLATFORM=offscreen READIUM_RAG_EVAL_REPORT="$PWD/build/gating-v3.json" \
  ./build/tests/unit/test_rag_gating_eval
QT_QPA_PLATFORM=offscreen READIUM_RAG_EVAL_REPORT="$PWD/build/baseline-v3.json" \
  ./build/tests/unit/test_rag_evidence_baseline
READIUM_OLLAMA_EMBED_MODEL=bge-m3 READIUM_OLLAMA_EMBED_VERSION=1 \
  READIUM_RAG_EVAL_HARDWARE="MacBookAir10,1; Apple M1; 8 GiB RAM" \
  READIUM_OLLAMA_EMBED_DIGEST=7907646426070047a77226ac3e684fbbe8410524f7b4a74d02837e43f2146bab \
  QT_QPA_PLATFORM=offscreen READIUM_RAG_EVAL_REPORT="$PWD/build/gating-v3-vector.json" \
  ./build/tests/unit/test_rag_gating_eval
```

报告路径必须为绝对路径；不设置环境变量时只运行测试。两次离线报告的
`corpus_metadata.fingerprint` 应一致；改变语料、分片、金证据或划分都会改变该值。

## 请求执行与回归边界

- 首次生成复用检索线程预组装的 `ChatRequest`，避免在界面线程再次组装。
- 重新生成与强制回答在 QtConcurrent worker 中组装；完成回调校验文档路径、
  内容 hash、generation 和 chat serial，丢弃过期结果。
- provider 的预算检查与请求 JSON 序列化在 worker 中执行，取消或超时后不发送
  准备好的请求。worker 只捕获值，任务对象销毁后不会访问悬空对象。
- 证据扩展、查询改写和页面渲染后检查取消与截止时间，再启动下一阶段。
- vision 重新探测失败或不支持视觉时保留原因，不渲染或附带页面图像。
- 规则文件支持单桶及 v3 多桶报告。每次检索后按实际 `vectorAvailable` 选桶；
  向量不可用时只选对应语言的 lexical-only 桶，不借用 hybrid 阈值。
- 校准器要求独立验证集至少 30 正例和 30 负例，样本不足时即使误杀率和拦截率
  达标，也不会开启硬拦截。旧单桶规则继续兼容，加载时信任其已有验证标记。

回归测试覆盖上述取消、过期回调、多桶选择与视觉回退行为。真实界面的响应时延、
吞吐和生成质量尚无测量结果。
