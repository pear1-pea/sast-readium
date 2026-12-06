# baseline-35-v2 签收记录

本批此前缺少最终评审与签收。2026-11-09，pear 明确授权采用 Agent 评审和授权签收，并保留所有失败项和例外。本记录接收冻结评测证据与下列 Agent 评分；产品引用能力、UI 降级能力和未覆盖版式均未验收通过。

## 决定与身份

- Baseline: baseline-35-v2
- Disposition: **accepted-with-exceptions**
- Review route: Agent 评审、pear 授权签收
- Reviewer / executor: Codex（AI）
- Authorization: pear 在本次对话中回复 `ok`，确认此前提出的“改为 Agent 评审、pear 授权签收，保留所有失败项和例外”
- Authorization / review date: 2026-11-09（Asia/Shanghai）
- Signature: **Codex（AI），依据 pear 的对话授权记录并执行签收**
- Independent human review / handwritten signature: **未执行，不作此声明**

## 冻结证据

本地证据包：`~/sast-readium-eval/baseline-35-v2-frozen/`。运行与冻结源码均为 `bbc0b477aeb5ea8bd7ee3e6687e461c0dc334e9c`，dirty=false；评审时 checkout 为 `916b60fd7d01b5b0596f520f75244d5b0ba15ea7`。

| 身份项 | SHA-256 / 结果 |
| --- | --- |
| corpus.json | `cbee9d21ab484963d813dfca0030433bcdfb04ba43415b7d0bcfb2d1b6a71931` |
| annotations.json | `7a23246c6c5aa343d9407652897fbc993c18de5ca251e781fd8b55046ff35180` |
| bge-m3:latest | `7907646426070047a77226ac3e684fbbe8410524f7b4a74d02837e43f2146bab` |
| qwen2.5:3b | `357c53fb659c5076de1d65ccb0b397446227b71a42be9d1603d46168015c9e4b` |
| 报告 | 245/245 revision、dirty、模型身份一致；0 工具错误；missing=0 |
| 原冻结清单 | 249/249 项哈希匹配，6/6 PDF 哈希匹配 |

逐 PDF 哈希保存在冻结 `freeze.json.documents`；本次未修改任何 PDF、标注或运行报告。原 `worksheet.csv`、`MANIFEST.sha256` 及 `freeze.json.signed=false` 是冻结时历史快照，保持原样；本次签收状态以本记录及其绑定的已评审表为准。本地副本为冻结包新增的 `SIGNOFF.md`，新增签收文件由单独清单绑定。

## 接收的评审结果

正式评审表：[35 题 worksheet](ask-pdf-baseline-v2-worksheet.csv)。第 1 轮主评分，第 2/3 轮只记录波动；内容分、无依据陈述、拒答、引用支持和页码分别记录。每行 reviewer 均明确为 AI。

- Worksheet SHA-256: `2972430906d38fa10139389a10f2c80eca87e42f5d709aeed5db8dc7cbaf514e`
- Rows reviewed / answer scoring: **35/35**（Agent）
- Annotation verdict: **accept-with-exceptions**；accept 34，accept-with-minor-fix 1，reject 0
- Score distribution: 1 分 16 题，0.5 分 9 题，0 分 9 题，n-a 1 题
- Answerable and extractable: **18.5/29** 要点分；不等于端到端成功率
- Unanswerable: **2/5** 首轮正确拒答
- Unsupported: **1/1** 三轮评测均正确 degraded，内容分/refusal 填 n-a
- Retrieval context recall: hybrid **0.902299**，lexical **0.850575**，vector **0.741379**，分母均为 29

## 保留例外与未完成检查

1. 引用失败：三轮 marker/valid 为 1/1、1/1、0/0。首轮 arXiv 脚注题 URL 正确但误称 BEIR，所引 PDF p.13–14 为参考文献，不支持结论；第二轮 GDP 引用也不支持编造的 5%–6.1%。
2. 内容质量：GDP 编造数字、NASA liftoff 时间/landing 短语/first-landing 页码错误、splashdown 错误拒答；Theorem 1 公式将组合数误写为 n/k；其余漏项、位置错误和波动逐题保存在表中。满分只表示预期要点覆盖，不代表无其他错误。
3. NASA partial 四题：liftoff 0、landing 0.5、first-landing-location 0、splashdown 0。unsupported 图像题正确 degraded，但印刷页号标注 A-15 应为 **A-13**；PDF p.337 正确。接受为 minor fix，下一批修标注并重新冻结。
4. 产品 UI 页级提取降级提示缺失，仅有通用 NoEvidence；本次只接收评测工具的 degraded 路径，UI 仍未通过。
5. 实际画面抽查为 NIST PDF p.22、arXiv p.2/p.4、NASA p.337。NIST 表格抽样行列、LIMIT 脚注归属与单栏顺序已检查；caption 探针仍弱，双栏未验证。
6. 未逐画面验收所有证据矩形及 China 等其他表格；unanswerable 的全文无答案性未穷尽核查；没有独立人工复核。上述范围限制随本次授权接收，不记成检查通过。
7. 必要证据直送诊断未覆盖全部失败题；引用修复留作下一阶段独立实验，不混入本次签收。

## 验证及产物

`cmake --build build --config Release`、`ctest --test-dir build --output-on-failure`（30/30）、`pre-commit run --all-files`、schema/语义校验通过。工程检查针对评审 checkout；没有重跑模型或将当前文档变更冒充运行源码。

原始 Agent 草稿保存在 `~/sast-readium-eval/baseline-35-v2-agent-review-2026-11-09/`，其 `AGENT-REVIEW.md` SHA-256 为 `9b5835306073fd164d2a2399f9a7f3eff915fd8ddb18a0b89c7e2b4f04da658f`，保留当时“待授权签收”的历史结论。评审 PNG 与技术核验 JSON 在同一目录。当前签收决定以后续本记录为准。
