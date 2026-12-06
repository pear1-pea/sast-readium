# Ask PDF：第一批切分与证据验证

上下文按字符截取会把证据尾部条件截掉，同时引用仍保留完整块信息。
第一批改为只发送完整块，并为 embedding 请求禁用静默截断。
离线评测用于定位证据损失，尚不证明真实文档上的回答质量改善。

日期：2026-10-22。范围对应 [待办](ask-pdf-todo.md) 的 01 基础设施、02 部分和 03。

## 实现与回归

- `ContextAssembler` 跳过放不下的块，继续选择后续块，保持正文、原文位置和引用一致。
- 回归覆盖精确预算、预算少一个字符、中英文和代理对、尾部条件、后续小块及引用校验。
- `/api/embed` 显式发送 `truncate: false`，错误保留 HTTP 状态和服务端诊断。
- HTTP fixture 覆盖成功、超限、模型不存在、无效响应、超时、取消及服务不可用。
- Coordinator 回归确认 embedding 失败时索引仍 Ready，词法检索仍返回证据。

## 离线评测

新增 `test_rag_evidence_baseline`：合成页文本 → PdfChunker → SQLite FTS5 →
HybridRetriever（仅词法）→ ContextAssembler。六类问题覆盖定义、流程、条件、例外、
跨页和重复召回。标注使用文档 hash、页码和原文范围，不依赖 chunk ID。

证据 recall 为被返回范围完整覆盖的必要证据条数占比，忽略切分时修剪的空白。
每题等权平均。重复量按同页原文范围重合计算，不是语义相似度。

| 切分配置：目标/最大/重叠 | 字符预算 | recall@3 | 上下文证据 recall |
| --- | ---: | ---: | ---: |
| 800/1200/120（当前） | 12000 | 0.916667 | 0.916667 |
| 800/1200/120（当前） | 700 | 0.916667 | 0.750000 |
| 800/1200/0 | 12000 | 0.916667 | 0.916667 |
| 800/1200/0 | 700 | 0.916667 | 0.833333 |
| 180/260/120 | 12000 | 0.833333 | 0.833333 |
| 180/260/120 | 700 | 0.833333 | 0.833333 |

这里的字符是 QString UTF-16 code units，不是 token；不同配置也不保证实际输入量相等。
表格使用完整块组装后的结果，不是旧版与新版的收益对照。跨页问题始终只覆盖两条必要
证据中的一条。700 字符预算下跳过大块会降低覆盖率，是后续邻近扩展与预算选择需要
解决的取舍。样本规模很小，保留默认切分参数，暂不采用某个实验配置。

## 复现

在仓库根目录执行：

```bash
cmake --build build --config Release --target test_rag_evidence_baseline
cmake --build build --config Release --target test_rag_gating_eval
QT_QPA_PLATFORM=offscreen READIUM_RAG_EVAL_REPORT="$PWD/build/rag-evidence-baseline.json" \
  ./build/tests/unit/test_rag_evidence_baseline
QT_QPA_PLATFORM=offscreen READIUM_RAG_EVAL_REPORT="$PWD/build/rag-gating-v3.json" \
  ./build/tests/unit/test_rag_gating_eval
```

报告为 `schema_version: 3`，以 `report_kind` 区分合成基线与门控语料；
逐题结果包含检索信号、词法/向量分级和门控评估。门控语料报告的字段与指标
归属见 [Ask PDF v4.1 notes](ask-pdf-v4.1-notes.md)。

报告包含源文本、标注范围、全部 chunk、召回结果、实际组装正文、覆盖率、重复字符、
索引块数、索引文本量和阶段耗时。输出路径必须为绝对路径；不设置环境变量时只运行测试。
生成报告位于 git-ignored 的 `build/`，不自动上传。

## 第二批：统一上下文预算（02 剩余项）

日期：2026-10-22。范围对应待办 02 的预算与 tokenizer 两项。

- 预算同时覆盖系统提示、问题、历史、证据和输出预留；证据优先，历史只在剩余预算内按完整轮次加入，放不下就整轮丢弃，不切断问句和回答。
- 估算值 = 各消息内容的 UTF-8 字节数 + 每条消息固定开销，作为 BPE tokenizer 的保守上界。它不是真实 tokenizer，估算大于实际，因此不会溢出窗口。
- 请求显式发送 `num_ctx = contextWindowTokens` 与 `num_predict = maxOutputTokens`，服务窗口不再取决于 Ollama 版本默认值。
- 服务在最后一帧返回 `prompt_eval_count`，coordinator 逐次记录实际 token 数与估算值；实际值超过估算时输出 warning，作为估算需要收紧的信号。
- 默认窗口 16384。实测 4096 窗口（输入容量约 2816 字节）放不下单个 1200 字中文块（约 3600 字节），会让几乎所有中文问题返回预算错误，因此不采用。
- 回归：`test_chat_budget` 覆盖整块保留、超大块跳过、历史后缀完整、预算少一字节、问题不截断和默认窗口容纳大块；`test_rag_p3` 覆盖请求体携带 `num_ctx`/`num_predict`/系统提示、超预算请求被拒绝，以及 `prompt_eval_count` 回传。

未验证或未采用：

- 未在真实 Ollama 模型上跑长上下文或超限场景，仍使用本地 HTTP fixture。
- 未查询模型自身的 `context_length`，`num_ctx` 固定为 16384 作为运行窗口；若所选模型训练窗口更小，需要后续按模型设置。
- 字节估算对英文约保守 3–4 倍，证据量仍受 12000 字符上限约束；窗口大小与估算方式属于 05 的对照实验。

验证：`cmake --build build --config Release` 退出码 0；`ctest --test-dir build
--output-on-failure` 26/26 通过（含新增 `test_chat_budget`）；`pre-commit run
--all-files` 通过。

## 第三批：邻近扩展、切分策略与 token 预算评测

日期：2026-10-22。范围对应 01 的 token 预算对照、04、05 和 06 的评估项。

### 邻近扩展与范围合并（04）

检索仍以小块为单位，命中后补充阅读顺序上前后各一个块，只允许同页或相邻页，
单条合并文本上限 2400 字符。重叠或相接的原文范围合并成一条证据：重叠部分只
保留一次，`locations` 取区间并集，引用沿用组内排名最高块的 `chunkId`，因此页
码跳转与高亮仍可定位。合成基线上，扩展前后的上下文证据召回（token 窗口
16384，Top K = 3，四组切分配置）：

| 切分配置 | 扩展前 | 扩展后 | 上下文重复字符 |
| --- | ---: | ---: | ---: |
| 800/1200/120（当前） | 0.917 | **1.000** | 0 |
| 800/1200/0 | 0.917 | **1.000** | 0 |
| 800/1200/120 + 句子回带 | 0.917 | **1.000** | 0 |
| 180/260/120 | 0.833 | **0.917** | 0 |

跨页问题由 0.5 提升到 1.0，是本次唯一可归因的质量改善。重复字符为 0 是因为
合并按原文范围去重，不是检索去重；索引层仍保留 overlap 带来的重复文本。

### 切分边界与 overlap（05）

- 新增 `PdfChunkerOptions::sentenceAwareOverlap`：重叠起点前移到最近的句末，
  回看上限 240 字符，避免新块以半句话开头。
- 四种配置在合成基线上 recall@3 完全一致（0.917 / 0.917 / 0.917 / 0.833），
  差距来自块大小而不是 overlap 或句子回带。因此保留当前默认配置，不切换策略。
- 每轮只改变一个参数：`no-overlap` 只改 overlap，`sentence-overlap` 只改回带
  开关，`smaller` 只改块大小。
- 索引入库现在记录 `chunker_policy`（`target/max/overlap/sentences`）。策略不
  一致时文档整体重建，旧 chunk、FTS 和向量一起替换；schema 从 v1 迁移到 v2，
  旧库的空策略不会匹配任何新策略，只会重建一次。

### 结构增强评估（06）

- `sectionPath`：从 Poppler outline 构造“父标题 › 子标题”，按页取最近的目录
  项，随页写入 chunk。它只进入重排权重，不作为原文证据发送，因此不会制造无法
  引用的事实。无目录的文档保持空值，行为不变。尚未在带目录的真实 PDF 上验证。
- 父子分块：邻近扩展已把合成基线召回提到 1.0，条件“扩展仍不足”不成立，暂不
  立项；若真实语料显示长距离前提仍丢失，再按父块范围与最终预算重新评估。
- Contextual Retrieval：需要本地生成模型逐块改写，当前无可用的真实模型基线，
  无法比较成本与收益，保持待定。
- late chunking：Ollama 的 `/api/embed` 不返回 token 级表示，现有本地服务能力
  无法实现，未立项。语义切分与更换 embedding 模型需要真实模型对照，等 01 的
  真实语料基线完成后另行立项。

## 第四批：交互修复（复制、模型分类、阶段进度、页码引用）

日期：2026-10-27。2026-10-28 完成验收修复。

- 复制：PDF 视图与缩略图列表的 `Copy` 快捷键改为 `WidgetWithChildrenShortcut`；
  缩略图的快捷键动作挂到列表控件上并复制当前选中页。回答区恢复 `QTextBrowser`
  原生选中复制。缩略图复制不再弹出模态“复制成功”提示，否则每次 Cmd+C 都会抢
  焦点；缩略图右键菜单目前未接入窗口，快捷键是唯一支持的复制路径。
- 模型分类：`/api/tags` 取名称与 digest，`/api/show` 取 capabilities，最多 3 个
  并发请求，单请求 5 秒、整轮 15 秒截止；结果按 endpoint + model + digest 缓存。
  缺少能力或请求失败时模型保留在两个列表并标注“能力未知”。标注只出现在显示
  文本和 tooltip，原始 tag 保存在 item data，保存与请求始终使用原始 tag；可编辑
  下拉框中手动输入的 tag 优先于陈旧选中项。能力查询改为共享状态 + 成员函数，
  取消或截止后不会再保留自引用回调。
- 进度：改为阶段内进度，阶段号与计数一致；切分和写索引使用不定进度，向量按
  文本块计数，Pending 为不定进度；未启用 embedding 时显示三阶段。
- 页码引用：证据头提供 `[page=N]`/`[pages=N-M]`（一基，未知页不输出字段）；
  校验后内联引用为 `[第 12 页](readium-cite:…)`，纯文本保留 `（第 12 页）`；
  引用列表使用页码标签，chunk id 只作为跳转键。流式期间完整与跨 delta 的半截
  引用标记都会被过滤。重新生成或重试时清空暂存的半截标记，旧回答的片段不会
  进入新回答（`RagConversationModel::beginAnswer`）。

验收发现并修复的两处问题：

1. 可编辑下拉框里手动输入的 tag 会被陈旧 `currentIndex` 的 item data 覆盖，
   导致保存/测试使用了错误的模型。
2. 取消生成时若恰好停在 `[[cit` 这类半截标记，重新生成会把该片段拼到新回答前。

验证：`cmake --build build --config Release` 通过；`ctest` 28/28 通过（新增
`test_thumbnail_list_copy`、`test_ask_pdf_model_combo`，扩展 `test_ollama_probe`、
`test_rag_p3`、`test_pdf_viewer`）；`pre-commit run --all-files` 通过。

### 真实服务与真实 PDF 验收（2026-10-28）

环境：Ollama 0.40.11，模型 `qwen2.5:3b`（chat/tools）与 `bge-m3:latest`
（embedding）；用 `QPdfWriter` 生成 5 页真实 PDF，经 poppler 解析。临时验收程序
放在仓库外，复用 coordinator，未新增产品功能。

- 模型列表刷新：真实 `/api/tags` + `/api/show` 得到
  `embedding=[bge-m3:latest]`、`chat=[qwen2.5:3b]`、`unknown=[]`；embedding 与
  chat 探测均通过，冷启动合计约 6.9 秒。
- 索引进度：观察到 `Extracting 0/5 → 5/5 → CheckingCache → Chunking → Indexing
  → Ready`，随后 `Pending → Running 0/5 → 5/5 → Ready`；5 页 5 块，向量齐全。
- 缓存：同一 PDF 再次打开时仍在 `Extracting 5/5` 之后才出现 `CheckingCache`
  （耗时 62 ms）。这就是第二步“把缓存检查提前到全文提取之前”的现状基线。
- 页码引用：真实 `qwen2.5:3b` 的引用行为不稳定——一次输出完整句子但不带标记；
  一次输出 `[cite:chunk_id=4]`（虚构 id，单方括号）；一次只输出截断的 id 标记。
  这些无效标记都被过滤，未泄露到可见文本；只输出无效标记时最终回答为空，属于
  模型能力限制，不是标记泄露。用真实索引、真实 embedding 和脚本化 chat provider
  验证固定路径：流式半截标记不显示，最终纯文本为 `答案：（第 1–5 页） 完成`，
  Markdown 为 `[第 1–5 页](readium-cite:…)`，点击引用解析到证据首部并带 5 个
  高亮位置。
- 合并证据的粒度：该 PDF 检索结果被邻近扩展合并成跨 1–5 页的单条证据，因此
  引用标签是页码范围，跳转目标是 `pageStart`（第 1 页）。这与发送给模型的证据
  一致，但对“答案在第 4 页”的用户不够精确；后续可考虑聚焦最高排名位置，本轮
  未改动。
- 应用本体（最终构建）已用同一 PDF 启动：日志确认主窗口创建、文档打开、首页
  渲染和缩略图生成。界面内的鼠标选中复制、缩略图快捷键、设置对话框模型刷新、
  引用点击仍需人工在运行中的应用里完成；自动化验收程序只覆盖到 coordinator
  与控件级测试。

无法自动验证的部分：PDF 文本选中复制的真实鼠标选择与剪贴板内容、缩略图快捷键
在真实窗口焦点下的触发、设置对话框中点击“刷新模型”的界面反馈、`/api/show`
超时/降级在真实旧版服务上的表现，均需要重启应用手工验收。`/api/show` 的截止
与取消路径已用本地 HTTP fixture 覆盖；真实服务只验证了正常能力返回。

## 未完成与限制

- 合成语料绕过 PDF 解析，未测试表格阅读顺序、OCR 或生成质量；本轮已使用真实
  `bge-m3` 完成门控语料的 embedding 与校准/验证。
- 未测答案漏项率；真实 token 数已逐轮持久化，同时保存估算输入规模，实测超过估算时
  输出 warning。生成期 token 指标仍不进入离线检索报告。
- `key_claim_support_rate` 只做人工抽样审核，不计算运行时指标。
- 新 embedding 请求受保护，旧向量缓存不自动失效；需重建文档索引才能按新策略生成。
- 邻近扩展与范围合并已通过合成基线、单元测试及 2026-10-28 的生成 PDF 验收；
  尚未评测自然来源 PDF 上的证据覆盖率与引用精度。
- 章节信息来自 outline，带目录的真实 PDF 尚未验证；无目录时为空。
- 本机验证环境为 Qt 6.11.1、Apple Clang 21；尚未验证项目标称 Qt 6.8.2 环境。
- 本机 Ollama 已用于真实模型验收及本轮门控校准；自然来源 PDF、表格和代码语料上的
  回答质量、答案漏项率与长上下文 token 估算仍未完成系统评测。

## 本轮验证结果

先新增测试复现失败：完整块组装 2 项失败，embedding 防护 8 项失败；实现后通过。
已 review 本轮改动，再完成以下检查，原始命令输出保留于本轮执行记录：

- `cmake --build build --config Release`：退出码 0。
- `ctest --test-dir build --output-on-failure`：25/25 通过，耗时 19.80 秒。
- `pre-commit run --all-files`：退出码 0。
- 新增未跟踪文件额外执行 `pre-commit run --files ...`：退出码 0。
- 评测报告导出 3 组配置、36 次查询，文档相对链接校验通过。

工作区包含本轮开始前及执行期间其他工作产生的改动；以上是当前工作区验证结果，
不是对所有改动归属的声明。未创建 commit。

## v4.1 补充：门控语料与报告 v3（2026-12-01）

- 新增 `test_rag_gating_eval`，消费 184 题语料（32 篇文档）：原有 20 篇 100 题
  （每篇 3 可答 + 2 不可答），另加 12 篇独立验证文档 84 题（每语言 6 篇，
  每篇 3 可答 + 4 不可答）。新增文档为独立主题，不复制或改写校准文档。全语料
  12 篇校准 / 20 篇验证，每语言 6 篇校准 /
  10 篇验证；校准 18 正 12 负，验证 30 正 32 负。验证集只在校准规则固定后
  观察一次，文档 id 在校准与验证之间严格不相交。
- 语料共 40 页：8 篇两页文档，其中 4 题的金证据跨两页，4 篇在
  两页重复同一句。测试断言每个 gold span 确实出现在标注页，分页索引覆盖每一页，
  跨页题和重复文本在 chunk 层真实存在。
- 相关性标签改为实测金证据命中，不再直接复制 `answerable`。`answerable` 只划分
  校准正负样本；`relevant` 需要返回证据覆盖全部带页码的 gold span，重复文本只认
  标注页。高阈值选择使用 `relevant`，低阈值与校准通过条件仍用 `answerable`。
- 本机 `bge-m3` 已重跑：中英文 × lexical/hybrid 四个桶的校准与验证均通过。
  每桶验证 30 正 / 32 负，正样本误杀率 0%，无答案拦截率 100%，未评估样本 0；
  每桶全部 48 个可答题均命中完整金证据。结果只适用于该合成语料。
  设置 `READIUM_OLLAMA_EMBED_MODEL` 后追加 `hybrid` 分桶。
- 评测报告升级为 `schema_version: 3`，逐题输出 `signals`、`lexical_band`、
  `vector_band`、`assessment`，以及 `relevant`、`gold_spans`、`retrieved`；门控
  语料报告额外输出每桶规则、校准/验证计数、`gating_summary`、`corpus_metadata`
  （含 sha256 语料指纹和计数）、`label_definition`、`split_definition` 和
  `qt_version`。可选 `READIUM_OLLAMA_EMBED_DIGEST` 写入
  `embedding_model_digest`，未设置时为 `null`；`chat_model` 恒为 `null`，本测试
  不生成回答。字段与指标归属见 [v4.1 notes](ask-pdf-v4.1-notes.md)。
- 契约样本量达到下限：v4.1 要求每桶验证集至少 30 个正样本和 30 个负样本，
  新增验证文档后每桶为 30 正 / 32 负。报告输出
  `contract_compliance.validation_sample_minimum_met = true`、按语言统计的
  `corpus_metadata.validation_counts`，以及逐桶 `validation_sample_counts`。
  达到计数下限只说明校准/验证流程有足够样本，不代表人工质量指标已测量。
- 轮次保存 `estimatedInputTokens`；服务返回的 `prompt_eval_count` 超过估算时输出
  warning。`CitationDiagnostics` 汇总引用指标，零标记时未知 id 率为 `null`。
- Linux、macOS、Windows MSYS2 构建工作流显式启用 `BUILD_TESTING`，构建全部目标后
  执行 `ctest --output-on-failure`。工作流改动未在本机 runner 上执行。

验证记录（2026-12-01）：

- 本机 Apple M1 / 8 GiB RAM / macOS 26.5.2，实际 Qt 6.11.1，Release 全目标构建通过。
- `ctest --test-dir build --output-on-failure`：33/33 通过，25.36 秒；本地 HTTP
  服务测试在沙箱外运行，沙箱内禁止端口监听。
- 本地 `bge-m3` 四桶评测：4 个测试函数通过，17.161 秒。最终报告
  `build/gating-v3-vector.json` 包含环境、硬件、模型 digest、语料指纹和逐题金证据；
  报告同时经过生产 `ruleSetFromJson` / `selectBucket` 读取并匹配每个桶。
- `pre-commit run --all-files` 通过；另对所有未跟踪文件显式执行 hooks，避免
  `--all-files` 漏检新增文件。52 个修改或新增 C++ 文件通过 pinned clang-format 17.0.6。
- `ChatRequest` 复用、QtConcurrent 组装守卫（路径/hash/generation/chat serial）、
  worker 预算与 JSON 序列化、取消及视觉探测回退已纳入回归测试，见
  [v4.1 notes](ask-pdf-v4.1-notes.md)。

未验证项：Windows/Linux runner；真实 PDF 上的引用附着率 ≥90%、人工关键结论
支撑率 ≥85%、跨引用覆盖提升 ≥25%。真实 PDF 的答案漏项率与界面响应性能已有
一次本地实测，见下节。

Qt 6.8.2 验证（2026-12-01）：通过 aqt 安装官方 6.8.2，同一份源码在
`build/qt682` 中全目标构建通过，`ctest` 34/34 通过（43.46 秒）。该 Qt 版本的
QtGui 在 macOS 26 上仍声明链接已损坏的系统 `AGL.framework`，本机用一个空实现
框架满足加载器，未参与任何代码路径。此结果证明源码与 6.8.2 API 兼容，不覆盖
Windows/Linux runner。

### 真实 PDF 端到端评测（2026-12-01）

`test_rag_real_eval` 用公开论文 arXiv 1706.03762（15 页，sha256
`bdfaa68d8984f0dc02beaca527b76f207d99b666d31d1da728ee0728182df697`）替代
私有文档。10 题中 8 题可答、2 题不可答；每题前清空会话，检索 top-3，使用本地
`qwen2.5:3b` 与 `bge-m3`。本地实测：

| 指标 | 结果 |
| --- | --- |
| 可答题金标事实命中 | 8/8，漏项率 0% |
| 单题延迟（含检索与生成） | 31.9–43.4 秒 |
| 输入 token（服务端 `prompt_eval_count`） | 2192–4034 |
| 引用附着率 | 0%（10 轮均未输出引用标记） |
| 金标页被引用 | 0/8 |
| 不可答题正确拒答 | 0/2（两题都给出了错误回答） |
| 界面线程心跳最大间隔 | 索引 20 ms，问答 121 ms |
| 图扩展金页覆盖（4 条跨引用查询） | 关闭 0.75，开启 0.75 |

结论：检索与上下文组装能把正确证据送到模型，可答题答案全部包含金标事实；但
生成器不输出引用标记，引用附着率与金标页引用为 0，低于 ≥90% 目标。不可答题
未被识别，拒答行为未达成。图扩展在该查询集上没有带来覆盖提升（0%，目标
≥25%）。`key_claim_support_rate` 仍需人工抽样，未在本轮运行。界面线程在问答
收尾阶段出现 121 ms 停顿，未达到"零阻塞"的严格解释，但未观察到秒级卡顿。
