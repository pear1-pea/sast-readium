# Ask PDF 后续交付（2026-11-09）

本轮解决页级提取限制无法在产品界面识别、缓存无法恢复该提示、交互缺少跨组件测试，以及排序启发式缺少真实消融证据的问题。引用可信性仍未解决，不能将本轮工程通过写成全部质量待办完成。

## 已交付

- 新提取时记录失败或 trimmed text 少于 20 字符的页，Ready 状态列出 PDF 页号，超过 12 页时折叠并保留完整 tooltip。空白页也可能触发，这不是扫描分类或答案性判定。
- Schema v7 原子保存覆盖信息；v6 迁移保留文本、FTS 和 published vectors。旧索引的覆盖信息为 unknown，显式重建后才补齐，不为提示额外触发全文提取。取消写入保留旧信息。
- 缓存重开、清理失败恢复、切换文档、页索引 336 显示第 337 页均有测试。冻结 NASA 第 337 页仅有 3 个提取字符，会触发新提示。
- 新增真实两页 PDF + 本地 NDJSON fixture 的跨组件测试，使用实际 coordinator、provider、widget 和 viewer；覆盖分片 marker、停止、重生成、引用跳页、高亮请求、选中复制、整段复制和切换文档拒绝旧引用。模型内容为可控 fixture，不能证明真实模型回答质量。
- `rag_eval` 增加实验用 `--ranking-policy`、`--no-expansion`、`--dedup-only`。产品默认排序及 chat 协议未调整。
- 65 题运行发现模型会回显 `[chunk_id=...]` 等内部包装。新增回归先失败、修复后通过：流式正文和最终复制文本隐藏这些头及 `[/chunk]`，不把头转换成引用；保留普通方括号。覆盖全部分片切点、未完成头和超长 ID。引用语义错误及无关正文仍不因此消失。

## 29 题检索消融

复用 v2 六份索引的独立副本，固定 hybrid / top-k 5 / BGE digest，共 7 × 29 = 203 份报告。当前源码有未提交改动，报告记录 dirty=true，不替代干净 v2 基线。

| 变体 | context recall |
| --- | ---: |
| 纯 RRF | 0.902299 |
| + 标题 | 0.902299 |
| + 覆盖率 | 0.902299 |
| + 长度 | 0.902299 |
| production（再加页面分散） | 0.902299 |
| production，不扩展 | 0.816092 |
| production，仅范围合并 | 0.816092 |

production 逐题 recall 与冻结报告 29/29 一致；各排序变体逐题 recall 也一致。邻近扩展挽回 RFC safe-method-location、arXiv limit-dataset 两题，以及 China rd-education 的半份必要证据。本轮保留默认排序和邻近扩展；没有证据支持新增 ANN、重写 coordinator 或更换默认检索方案。

production retrieval P50/P95 为 90/210 ms，最大 2189 ms。其余单次顺序扫测受模型热身、缓存和运行次序影响；timer 不包含扩展、组装、首段生成，也未分解 embedding/向量加载/cosine，不能据此声称某个规则快多少或已找到性能热点。完整性能验收仍未完成。

证据：`~/sast-readium-eval/retrieval-ablation-2026-11-09/`，含报告、日志、measurements.json、summary.json、provenance.json、脚本与哈希清单。

## 候选 v3：65 题，尚非新正式基线

新增 `corpus-v3.json`、`annotations-v3.json`，保留 v2 文件及冻结包。7 份 PDF、65 题（60 answerable / 5 unanswerable），新增 20 个 BERT 双栏题、4 个 NIST 表格行列题及 6 个其他边界题；仅 v3 修正 NASA A-13 页号。65 份 parse 报告、84 个 quote anchor 映射均通过，矩形与生产映射一致。新增 CTest 和 pre-commit schema/语义检查。

BERT 来自 Jacob Devlin、Ming-Wei Chang、Kenton Lee、Kristina Toutanova，NAACL 2019，CC BY 4.0；PDF 保持 local-only，不提交仓库。已画面检查 BERT PDF p.1/3/4/5/6/7/13、NIST p.22、China p.13、RFC p.31/73/176 和 arXiv p.4 的新增题位置、左右栏及表格行列。附录 p.12 原生提取仍有栏序交错，不能声称所有双栏已解决。当前只有 7 份 PDF，尚未达到原方案 12–20 份；全量矩形逐画面复核与新正式签收仍未完成。

65 份 parse、195 份 retrieval、195 份 answer 共 **455 份报告，0 工具失败**。三模式 context recall：hybrid **0.906780**、lexical **0.836158**、vector **0.788136**，分母 59。题集和分母变化，不能直接与 v2 均值相减宣称收益。

**65/65 首轮 Agent 评分完成**：1 分 33、0.5 分 21、0 分 10、n-a 1；59 个可答可提取题 **40.5/59**，5 个无答案题正确拒答 **3/5**。按全部标注子要点严格评分，定位/筛选说明也计入；核心矛盾给部分分。内容要点、额外事实错误、引用支持分别记录；满分不等于没有错误，也不是独立人工评审。

每轮 64 答案 + 1 degraded。marker/valid 分别为 **0/0、0/0、1/1**；唯一合法引用是第三轮 BERT 词表题，错误指向 p.3 的结构说明，不能支持 p.4 的词表结论。AAL2/AAL3 新表格题漏 inactivity 条件，NSP 混入 QNLI/MLM 解释，寿命题错附 2035，PM2.5 首轮回显内部头与无关正文。不能以工具无错误或内容分代替质量验收。

本批源码 dirty=true，生成按“同题连续三轮”续跑，中断后在第 50 题前重启隔离服务；digest 与评测二进制哈希复核一致，但 RNG/缓存状态会重置，不能把各轮耗时当独立冷启动对照。生成完成后才补元数据显示过滤；`before-header-fix/` 保存原生产者二进制、patch 和未跟踪输入，原 455 份报告保持原样。显示修复的重放单独记录，不冒充新的干净模型基线。

解析与画面证据：`~/sast-readium-eval/candidate-65-v3/`；完整跑批、`AGENT-REVIEW.csv`、`answer-review.json`、汇总、续跑身份与显示重放：`~/sast-readium-eval/candidate-65-v3-run/`。来源：[BERT 官方论文](https://aclanthology.org/N19-1423/)、[ACL 许可说明](https://aclanthology.org/faq/#what-is-the-copyright-for-materials-in-the-acl-anthology)。

## 仍未完成与阻碍

后续已完成 qwen3:4b 的 42 份响应对照和 531 组原生预算/顺序专项，见
[模型对照与 8 GB 约束](ask-pdf-qwen3-contrast.md)。模型及协议仍未过质量门槛；
本机 8 GB 下模型进程曾占约 4.38 GiB RSS，隔离服务已关闭，保留 3B 默认。

- 引用：126 次协议诊断及追加 30 次原文绑定诊断仍不通过，见[引用实验](ask-pdf-citation-experiment.md)。结构化生产接入条件未满足，未接入或宣称修复。
- 更强模型对照：此前 qwen3:4b 下载被非公网重定向检查拒绝。FlClash DNS 过滤修正后，2026-11-09 下载及 SHA-256 校验成功，结构化 JSON smoke 通过；完整 digest 为 `359d7dd4bcdab3d86b87d73ac27966f4dbb9f5efdfcc75d34a8764a09474fae7`。下载阻碍已解除，Ask PDF 质量对照尚未完成，默认模型未修改。记录在 `~/sast-readium-eval/qwen3-download-2026-11-09/`。
- 原生窗口人工流程：此前入口两次失败，当前工具已禁用 native computer API。offscreen 自动化及截图不等同原生人工验收；NASA 提示也未在原生窗口独立验收。
- 真实模型 Cmd+C / PDF 文本与缩略图键盘路由、上下文/中文查询专项、细分性能和峰值内存等原方案项目不能由本次测试一并勾选。

本轮未提交 Git；v2 accepted-with-exceptions 的历史例外及原始冻结清单保持原样。后续工程改善不会追溯修改历史评分。

## 最终验证

Review 全部 diff 后重新构建，CTest **32/32** 通过，pre-commit 全量及未跟踪文件定向检查通过。当前实际验证环境为 Qt 6.11.1、Apple LLVM 21、macOS；未据此声称 Qt 6.8.2 或其他平台已验证。

内部头回归保留 red/green 日志；实际生产 validator 和 conversation model 对 **195/195** 原始输出做最终文本及逐字符流式重放：16 份显示文本变化，无内部头/已发送 chunk ID 泄露，引用数量保持不变。没有重生成答案或提高历史评分；无关正文和语义错引仍然失败。

原始输出：

```text
100% tests passed, 0 tests failed out of 32
Replayed 195/195 reports; 16 display texts changed; no header/ID leaks; citation counts unchanged
```

完整 build、ctest、pre-commit、定向检查和重放日志在 `candidate-65-v3-run/`。原 v2 的 249 项冻结清单及 3 项补充签收清单再次核验通过；本轮隔离 11435 服务已停止，11434 未修改。

Sources: [Qt QString](https://doc.qt.io/qt-6/qstring.html)、[Qt QRegularExpression](https://doc.qt.io/qt-6/qregularexpression.html)。接口资料用于核对清理实现；行为结论来自上述本地回归与重放。
