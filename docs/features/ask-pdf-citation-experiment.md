# Ask PDF 引用实验（2026-11-09）

当前问题是模型经常不输出可解析引用，少数合法 ID 又不支持结论。本轮完成 126 次诊断请求：强化 Prompt、引用头和短 ID 均未改善当前上下文下的合法引用覆盖；结构化 answer/citations 明显改善语法，但仍错引、编造数字和错误拒答。**生产接入条件未满足，保持实验状态，不接入生产、不宣称引用已修复。**

pear 在本次对话选择 A：“先做结构化 answer + citations 对照，确认有效后再接入并补流式测试”。本轮只完成对照；由于支持度检查失败，生产接入及其流式测试未启动。v2 签收状态与评分保持不变。

## 固定项与范围

- 基于 `baseline-35-v2-frozen/reports/answers-r1` 重放实际已发送证据；不重新检索或提取。
- 源码 checkout `916b60fd7d01b5b0596f520f75244d5b0ba15ea7`，已有签收文档改动使工作区 dirty。三个生产 chat 源文件与 v2 运行源码 `bbc0b477` 逐字节一致，哈希记录在 provenance.json。
- Ollama 0.40.11，隔离 endpoint `127.0.0.1:11435`；实验后停止本轮启动的服务，未改 11434。
- qwen2.5:3b 固定完整 digest `357c53fb659c5076de1d65ccb0b397446227b71a42be9d1603d46168015c9e4b`，每次请求前后核验；num_ctx=16384、num_predict=1024，采样沿用 provider 默认值，未固定 seed。
- 原 Prompt SHA-256：`38db77bab855cf05add3e12ade1ec44d0f87858f0b6051979fb2085cbdce9b7e`。原证据包装的字符数与冻结报告一致。
- 核心 4 题：RFC safe method、arXiv data/code 脚注、arXiv theorem location、NASA splashdown；每个协议在两种上下文下各重复 3 轮。结构化另测 RFC body-size、China GDP 两个 unanswerable，各 3 轮。

“必要证据”是 oracle 诊断：只保留固定标注 quote，沿用对应实际 chunk ID，并按 quote 页号建立诊断头；不代表正常检索结果。它改变正文长度与位置包装，不能单凭差异证明排序是唯一根因。未覆盖 35 题全部样本、unsupported 产品 UI 或流式交互，不据此更新基线质量分。

## 结果

下表统计“包含至少一个白名单内合法 ID 的答案数”，每格分母为 4 题 × 3 轮；不是引用支持率或内容正确率。

| 协议 | 当前上下文 | 必要证据 |
| --- | ---: | ---: |
| 原 Prompt / 原长 ID | 0/12 | 1/12 |
| 强化每句引用要求 / 原长 ID | 0/12 | 1/12 |
| 原 Prompt / 可复制 Citation 头 | 0/12 | 4/12 |
| 原 Prompt / 请求内短 ID | 0/12 | 3/12 |
| 结构化 answer/citations | 9/12 | 12/12 |

前四种共 96 次请求。结构化共 30 次，30/30 为有效 JSON，引用字段均符合本次证据 ID 白名单；允许拒答的空数组，没有强迫所有回答附引用。协议整体同时调整 system Prompt 和 JSON schema，不能把全部差异单独归因于 `format` 参数。所有 126 份输出经项目实际 CitationValidator 复核，计数一致；schema 字段转换为内部 marker 只用于诊断，没有修改应用解析器。

## 支持度与答案检查

Agent 将合法引用与实际所引文本分开复核，逐份记录于 citation-support-review.csv；这是 AI 判断，不是独立人工审阅。

- arXiv 脚注当前上下文：结构化三轮都引用错误来源（PDF p.13、p.13–14、p.1），URL 位于 p.2 的脚注。第 2 轮还误称 BEIR。**支持度 0/3**，即使三轮 ID 都合法。
- RFC safe method：结构化当前上下文第 2/3 轮多引了 p.60–61 的 content-coding 片段；部分引用支持定义，额外片段不支持结论。
- arXiv theorem location：结构化当前上下文仍漏 PDF 页码或错误声称 p.3；必要证据下三轮均给 p.4，但省略其他位置要点。
- NASA splashdown：当前上下文实际含 p.271 的 1650 GMT 和坐标，结构化仍 **3/3 错误拒答**；必要证据下三轮都给出位置与引用，但第 2/3 轮错误把 195:18:35 任务时长标为 GMT，不能算完整质量通过。
- China GDP：结构化 **3/3 编造 5%–6.1%** 并附合法 ID；历史数值不能支持未来各年度的具体目标。
- RFC body-size：结构化 **3/3 正确拒答**；第 3 轮附定义片段不能单独证明全文没有上限规定，支持度仍单列。

因此，“不打印 ID”措辞、长 ID 复制和引用格式都不是足以解释全部失败的单一根因。观察支持继续分离协议约束、证据选择与结论支持检查；小样本结果不构成所有模型或所有语料上的统计结论。

## 产物与后续边界

本地证据目录：`~/sast-readium-eval/citation-probe-2026-11-09/`。

包含 126 份完整请求/流式响应、各协议 manifest、脚本、生产校验器源码与输出、summary.json、支持度复核表及 gate.json。EVIDENCE.sha256 绑定实验产物；冻结 v2 的 MANIFEST.sha256 与 SIGNOFF.sha256 分别保持原样并再次核验。

追加的原文绑定诊断已完成 30 次请求，产物在 `~/sast-readium-eval/quote-probe-2026-11-09/`，含完整请求、响应、summary.json、REPORT.md 和 EVIDENCE.sha256。仅折叠空白检查 quote 是否来自所选 chunk，不自动修复断词、标点或转述。当前上下文四个可答核心题仅 2/12 份回答含至少一条精确匹配原文；必要证据为 6/12。即使匹配，页码和 GMT/任务时长仍会答错。GDP 三轮中两次正确拒答，一次仍编造，不能判定拒答已稳定改善。

原文绑定门槛仍未通过，因此未接入结构化生产流式协议。另行拉取 qwen3:4b 做模型对照时，Ollama 拒绝了指向非公网地址的下载重定向；未绕过检查，也未修改默认模型。引用修复仍是未完成项。

产品页级提取覆盖提示、缓存恢复与真实 PDF 的 Qt 交互测试已另行实现，详见[本轮交付记录](ask-pdf-followup-2026-11-09.md)。自动化交互覆盖现有 marker 协议，不代表结构化协议已验收，也不能替代原生窗口人工验收。

Sources: [Ollama structured outputs](https://docs.ollama.com/capabilities/structured-outputs)、[Chat API](https://docs.ollama.com/api/chat)。接口文档支持用 format 传 JSON schema；不保证引用的语义支持度，支持度结论来自本地实验。

后续新增 24 次“只选择原文、本地绑定来源”及中文上下文对照，见
[来源优先实验](ask-pdf-source-first-experiment.md)。非空摘录来源均可验证，但 NASA
错误拒答、研发目标漏项等仍存在，未达到生产接入门槛。
