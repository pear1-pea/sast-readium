#!/usr/bin/env python3
"""Build a compact, self-contained HTML review page from a baseline packet.

The page shows one card per question: question, expected answer points, evidence
quote plus extracted page context, and round 1-3 answers (rounds 2-3 collapsed).
Review controls write to localStorage and can be exported as CSV or JSON. No
network requests, no automatic scoring.

Usage:

    python3 scripts/rag_eval/review_packet.py \
        --reports ~/sast-readium-eval/baseline-35-v2-frozen
"""

from __future__ import annotations

import argparse
import hashlib
import html
import json
import re
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
FIELDS = [
    "annotation_verdict",
    "answer_points_score",
    "unsupported_claims",
    "refusal_correct",
    "citation_supports_claim",
    "page_correct",
    "notes",
]
ANSWERABILITY_ZH = {"answerable": "可回答", "unanswerable": "无答案"}
EXTRACTION_ZH = {
    "supported": "可提取",
    "partial": "部分可提取",
    "unsupported": "不可提取",
}
ROLE_ZH = {
    "definition": "定义",
    "condition": "条件",
    "exception": "例外",
    "step": "步骤",
    "location": "位置",
    "other": "其他",
}


def load_json(path: Path) -> Any:
    with path.open(encoding="utf-8") as handle:
        return json.load(handle)


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def find_report_root(base: Path) -> Path:
    nested = base / "reports"
    return nested if nested.is_dir() else base


def first_existing(paths: list[Path]) -> Path | None:
    for path in paths:
        if path.is_file():
            return path
    return None


def answer_report(roots: Path, qid: str, round_index: int) -> Path | None:
    return first_existing([roots / f"answers-r{round_index}" / f"{qid}.json"])


def retrieval_report(roots: Path, qid: str) -> Path | None:
    return first_existing(
        [
            roots / "retrieval-hybrid" / f"{qid}.json",
            roots / "retrieval" / f"{qid}-hybrid.json",
            roots / "retrieval" / f"{qid}.json",
        ]
    )


def parse_report(roots: Path, qid: str) -> Path | None:
    return first_existing([roots / "parse" / f"{qid}.json"])


def report_pages(report: dict[str, Any] | None) -> dict[int, str]:
    if not report:
        return {}
    pages = ((report.get("stages") or {}).get("parse") or {}).get("pages") or []
    return {int(page["page_index"]): page.get("text") or "" for page in pages}


def compact(text: str) -> str:
    return re.sub(r"\s+", " ", text).strip()


def quote_context(page_text: str, quote: str, radius: int = 220) -> str:
    if not page_text:
        return "(页面文本不可用)"
    if not quote:
        return "(无 quote：unsupported 或纯图像页)"
    index = page_text.find(quote)
    if index < 0:
        normalized = compact(page_text)
        normalized_quote = compact(quote)
        index = normalized.find(normalized_quote)
        if index < 0:
            return "(在提取文本中未找到逐字 quote)"
        start = max(0, index - radius)
        end = min(len(normalized), index + len(normalized_quote) + radius)
        snippet = normalized[start:end]
        return (
            ("..." if start else "")
            + snippet
            + ("..." if end < len(normalized) else "")
        )
    start = max(0, index - radius)
    end = min(len(page_text), index + len(quote) + radius)
    snippet = compact(page_text[start:end])
    return ("..." if start else "") + snippet + ("..." if end < len(page_text) else "")


def generation(report: dict[str, Any] | None) -> dict[str, Any]:
    return ((report or {}).get("stages") or {}).get("generation") or {}


def answer_text(report: dict[str, Any] | None) -> str:
    generation_data = generation(report)
    if generation_data.get("degraded"):
        return ""
    return generation_data.get("answer") or ""


def validation_counts(report: dict[str, Any] | None) -> tuple[int, int]:
    validation = ((report or {}).get("stages") or {}).get("validation") or {}
    return int(validation.get("citation_markers") or 0), int(
        validation.get("valid_citations") or 0
    )


def badge(text: str, kind: str) -> str:
    return f'<span class="badge {kind}">{html.escape(text)}</span>'


def select_field(
    qid: str, field: str, label: str, options: list[tuple[str, str]]
) -> str:
    body = ['<option value="">待评</option>']
    for value, option_label in options:
        body.append(
            f'<option value="{html.escape(value)}">{html.escape(option_label)}</option>'
        )
    return (
        f"<label>{html.escape(label)}"
        f'<select data-field="{field}" data-qid="{html.escape(qid)}">'
        + "".join(body)
        + "</select></label>"
    )


def question_card(
    question: dict[str, Any],
    roots: Path,
    pdf_href: str | None,
) -> str:
    qid = question["question_id"]
    parse_path = parse_report(roots, qid)
    parse = load_json(parse_path) if parse_path else None
    pages = report_pages(parse)
    retrieval_path = retrieval_report(roots, qid)
    retrieval = load_json(retrieval_path) if retrieval_path else None
    recall = ((retrieval or {}).get("stages") or {}).get("context", {}).get("recall")
    answers = []
    for round_index in (1, 2, 3):
        path = answer_report(roots, qid, round_index)
        answers.append(load_json(path) if path else None)

    title = html.escape(qid)
    doc = html.escape(question["document_id"])
    r1_markers, r1_valid = validation_counts(answers[0])
    recall_attr = "" if recall is None else f"{recall:.3f}"
    badges = [
        badge(
            ANSWERABILITY_ZH.get(question["answerability"], question["answerability"]),
            "answer",
        ),
        badge(
            EXTRACTION_ZH.get(
                question["extraction_expectation"], question["extraction_expectation"]
            ),
            question["extraction_expectation"],
        ),
    ]
    if recall is not None:
        badges.append(badge(f"召回 {recall:.2f}", "recall"))

    evidence_html = []
    for item in question.get("required_evidence") or []:
        page_index = int(item["pdf_page_index"])
        page_link = (
            f'<a href="{html.escape(pdf_href)}#page={page_index + 1}" target="_blank">'
            f"p.{page_index + 1}</a>"
            if pdf_href
            else f"p.{page_index + 1}"
        )
        evidence_html.append(
            '<div class="evidence">'
            f'<div class="ev-head">{page_link} · '
            f'<span class="role">'
            f'{html.escape(ROLE_ZH.get(item.get("role", ""), item.get("role", "")))}'
            "</span></div>"
            f'<div class="quote">{html.escape(item["quote"])}</div>'
            "<details><summary>页面上下文 / 矩形</summary>"
            f'<p>{html.escape(quote_context(pages.get(page_index, ""), item["quote"]))}</p>'
            f'<p class="meta">矩形 {html.escape(json.dumps(item.get("rects_pdf_points")))} '
            f'· 页面尺寸 {html.escape(json.dumps(item.get("page_size_pdf_points")))}</p>'
            "</details></div>"
        )
    if not evidence_html:
        anchor = question.get("source_anchor") or {}
        pages_text = ", ".join(str(p + 1) for p in question.get("source_pages") or [])
        evidence_html.append(
            '<div class="evidence unsupported">'
            f"<b>无文本证据（不可提取）</b>：可见页 {html.escape(pages_text)}；"
            f"锚点页 {int(anchor.get('pdf_page_index', -1)) + 1}，"
            f"矩形 {html.escape(json.dumps(anchor.get('rects_pdf_points')))}"
            "</div>"
        )

    points = "".join(
        f"<li>{html.escape(point)}</li>"
        for point in question.get("expected_answer_points") or []
    )

    answer_blocks = []
    for round_index, report in enumerate(answers, start=1):
        text = answer_text(report)
        markers, valid = validation_counts(report)
        round_label = "第 1 轮（主评分）" if round_index == 1 else f"第 {round_index} 轮（波动）"
        head = (
            f"<summary>{round_label} · {len(text)} 字 · "
            f"引用标记 {markers} · 合法引用 {valid}</summary>"
        )
        if not report:
            body = "<p class='meta'>缺少报告</p>"
        elif generation(report).get("degraded"):
            body = (
                "<p class='degraded'>降级提示："
                + html.escape(generation(report).get("notice") or "")
                + "</p>"
            )
        elif not text:
            body = "<p class='meta'>无回答文本</p>"
        else:
            body = f"<pre>{html.escape(text)}</pre>"
        open_attr = " open" if round_index == 1 else ""
        answer_blocks.append(f"<details{open_attr}>{head}{body}</details>")

    controls = "".join(
        [
            select_field(
                qid,
                "annotation_verdict",
                "标注结论",
                [
                    ("accept", "接受"),
                    ("accept-with-minor-fix", "接受（小修）"),
                    ("reject", "拒绝"),
                ],
            ),
            select_field(
                qid,
                "answer_points_score",
                "要点得分",
                [("0", "0"), ("0.5", "0.5"), ("1", "1"), ("n-a", "不适用")],
            ),
            select_field(
                qid,
                "refusal_correct",
                "拒答正确",
                [("yes", "是"), ("no", "否"), ("n-a", "不适用")],
            ),
            select_field(
                qid,
                "citation_supports_claim",
                "引用支持结论",
                [
                    ("yes", "是"),
                    ("partial", "部分"),
                    ("no", "否"),
                    ("none", "无引用"),
                ],
            ),
            select_field(
                qid,
                "page_correct",
                "页码正确",
                [("yes", "是"), ("no", "否"), ("n-a", "不适用")],
            ),
        ]
    )
    controls += (
        f'<label class="wide">无依据陈述'
        f'<input data-field="unsupported_claims" data-qid="{html.escape(qid)}" '
        f'placeholder="none，或列出无依据句子"></label>'
        f'<label class="wide">备注'
        f'<input data-field="notes" data-qid="{html.escape(qid)}" '
        f'placeholder="页码 / 条件 / 三轮波动"></label>'
    )

    return f"""
<section class="card" data-qid="{html.escape(qid)}" data-doc="{doc}"
         data-answerability="{html.escape(question['answerability'])}"
         data-extraction="{html.escape(question['extraction_expectation'])}"
         data-category="{html.escape(question.get('category', ''))}"
         data-recall="{recall_attr}" data-markers="{r1_markers}" data-valid="{r1_valid}">
  <header>
    <h2>{title}</h2>
    <div class="badges">{''.join(badges)}<span class="badge doc">{doc}</span></div>
  </header>
  <p class="question">{html.escape(question['question'])}</p>
  <details class="points"><summary>答案要点（{len(question.get('expected_answer_points') or [])}）</summary>
    <ul>{points}</ul></details>
  <div class="evidence-list">{''.join(evidence_html)}</div>
  <div class="answers">{''.join(answer_blocks)}</div>
  <div class="review">{controls}</div>
</section>"""


SCRIPT = r"""
(() => {
  'use strict';
  const meta = JSON.parse(document.getElementById('review-meta').textContent);
  const key = 'rag-baseline-review:' + meta.annotations_sha256;
  const cards = [...document.querySelectorAll('.card')];
  const fields = ['annotation_verdict','answer_points_score','unsupported_claims',
                  'refusal_correct','citation_supports_claim','page_correct','notes'];
  let saved = {};
  try { saved = JSON.parse(localStorage.getItem(key)) || {}; } catch (_) {}
  if (saved.reviewer) document.getElementById('reviewer').value = saved.reviewer;
  for (const card of cards) {
    const qid = card.dataset.qid;
    const row = saved[qid] || {};
    for (const field of fields) {
      const input = card.querySelector(`[data-field="${field}"]`);
      if (input && row[field] != null) input.value = row[field];
    }
    for (const input of card.querySelectorAll('[data-field]')) {
      input.addEventListener('input', save);
      input.addEventListener('change', save);
    }
  }
  function collect() {
    const rows = {};
    for (const card of cards) {
      const row = {};
      for (const field of fields) {
        const input = card.querySelector(`[data-field="${field}"]`);
        row[field] = input ? input.value : '';
      }
      rows[card.dataset.qid] = row;
    }
    return rows;
  }
  function save() {
    const data = {annotations_sha256: meta.annotations_sha256,
                  baseline: meta.baseline, reviewer: document.getElementById('reviewer').value,
                  rows: collect()};
    try { localStorage.setItem(key, JSON.stringify(data)); } catch (_) {}
    progress();
  }
  function progress() {
    const rows = collect();
    let done = 0;
    for (const qid in rows) if (rows[qid].annotation_verdict && rows[qid].answer_points_score) done++;
    document.getElementById('progress').textContent = `${done} / ${cards.length} 已评`;
  }
  function csvCell(value) {
    const text = value == null ? '' : String(value);
    return /[",\n]/.test(text) ? '"' + text.replaceAll('"','""') + '"' : text;
  }
  function download(name, text, type) {
    const url = URL.createObjectURL(new Blob([text], {type}));
    const link = document.createElement('a');
    link.href = url; link.download = name; link.click();
    setTimeout(() => URL.revokeObjectURL(url), 1000);
  }
  document.getElementById('export-csv').addEventListener('click', () => {
    const header = ['question_id','document_id','category','answerability',
      'extraction_expectation','hybrid_context_recall','citation_markers',
      'valid_citations',...fields,'reviewer'];
    const reviewer = document.getElementById('reviewer').value;
    const lines = [header.join(',')];
    const rows = collect();
    for (const card of cards) {
      const qid = card.dataset.qid;
      const row = rows[qid];
      const cells = [qid, card.dataset.doc, card.dataset.category,
        card.dataset.answerability, card.dataset.extraction, card.dataset.recall,
        card.dataset.markers, card.dataset.valid, ...fields.map(f => row[f]), reviewer];
      lines.push(cells.map(csvCell).join(','));
    }
    download(meta.baseline + '-worksheet.csv', lines.join('\n') + '\n', 'text/csv');
  });
  document.getElementById('export-json').addEventListener('click', () => {
    const data = {baseline: meta.baseline, annotations_sha256: meta.annotations_sha256,
      reviewer: document.getElementById('reviewer').value, rows: collect()};
    download(meta.baseline + '-review.json', JSON.stringify(data, null, 2), 'application/json');
  });
  document.getElementById('only-open').addEventListener('change', filter);
  document.getElementById('doc-filter').addEventListener('change', filter);
  document.getElementById('search').addEventListener('input', filter);
  function filter() {
    const onlyOpen = document.getElementById('only-open').checked;
    const doc = document.getElementById('doc-filter').value;
    const needle = document.getElementById('search').value.toLowerCase();
    const rows = collect();
    for (const card of cards) {
      const qid = card.dataset.qid;
      const done = rows[qid].annotation_verdict && rows[qid].answer_points_score;
      const hide = (onlyOpen && done) || (doc && card.dataset.doc !== doc)
        || (needle && !card.textContent.toLowerCase().includes(needle));
      card.hidden = hide;
    }
  }
  progress();
})();
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reports", type=Path, required=True)
    parser.add_argument(
        "--annotations",
        type=Path,
        default=REPO_ROOT / "tests/rag_eval/annotations.json",
    )
    parser.add_argument(
        "--corpus", type=Path, default=REPO_ROOT / "tests/rag_eval/corpus.json"
    )
    parser.add_argument(
        "--corpus-dir", type=Path, default=REPO_ROOT / "tests/rag_eval/corpus"
    )
    parser.add_argument("--out", type=Path, default=None)
    parser.add_argument(
        "--questions",
        default="",
        help="comma-separated subset for a spot check (sign-off needs all)",
    )
    parser.add_argument(
        "--documents",
        default="",
        help="comma-separated document ids to include",
    )
    args = parser.parse_args()

    base = args.reports.expanduser().resolve()
    roots = find_report_root(base)
    annotations = load_json(args.annotations)
    corpus = load_json(args.corpus)
    files = {
        document["document_id"]: document["filename"]
        for document in corpus["documents"]
    }
    out = (args.out or base / "review.html").resolve()
    out.parent.mkdir(parents=True, exist_ok=True)

    questions = annotations["questions"]
    if args.questions:
        wanted = {item.strip() for item in args.questions.split(",") if item.strip()}
        questions = [q for q in questions if q["question_id"] in wanted]
    if args.documents:
        wanted_docs = {
            item.strip() for item in args.documents.split(",") if item.strip()
        }
        questions = [q for q in questions if q["document_id"] in wanted_docs]
    if not questions:
        print("error: filter selected no questions")
        return 2

    cards = []
    for question in questions:
        document_id = question["document_id"]
        pdf_path = args.corpus_dir / files.get(document_id, "")
        pdf_href = pdf_path.as_uri() if pdf_path.is_file() else None
        cards.append(question_card(question, roots, pdf_href))

    docs = sorted({question["document_id"] for question in questions})
    doc_options = "".join(
        f'<option value="{html.escape(doc)}">{html.escape(doc)}</option>'
        for doc in docs
    )
    meta = {
        "baseline": base.name,
        "annotations_sha256": sha256(args.annotations),
        "questions": len(questions),
    }
    page = f"""<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta http-equiv="Content-Security-Policy"
      content="default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'">
<meta name="referrer" content="no-referrer">
<title>{html.escape(base.name)} · 人工复核</title>
<style>
body{{max-width:1180px;margin:1.5rem auto;padding:0 1rem;font:15px/1.65 system-ui;
     background:#f3f5f8;color:#182331}}
header.top{{position:sticky;top:0;background:#f3f5f8;padding:.6rem 0;z-index:2;
     border-bottom:1px solid #d8dee7}}
h1{{font-size:1.35rem;margin:.2rem 0}}
.toolbar{{display:flex;gap:.6rem;flex-wrap:wrap;align-items:center;margin:.6rem 0}}
.toolbar input,.toolbar select{{padding:.35rem .5rem;border:1px solid #c6cfdb;border-radius:6px}}
button{{padding:.4rem .7rem;border:1px solid #9fb0c6;background:#fff;border-radius:6px;
     cursor:pointer}}
button:hover{{background:#eef3f9}}
.card{{background:#fff;border:1px solid #d8dee7;border-radius:10px;padding:1rem 1.1rem;
     margin:1rem 0}}
.card header{{display:flex;gap:.6rem;justify-content:space-between;align-items:flex-start;
     flex-wrap:wrap}}
.card h2{{font-size:1.02rem;margin:0;font-family:ui-monospace,Menlo,monospace}}
.badges{{display:flex;gap:.3rem;flex-wrap:wrap}}
.badge{{font-size:.75rem;padding:.1rem .45rem;border-radius:999px;background:#eef1f5;
     border:1px solid #d8dee7;white-space:nowrap}}
.badge.answer{{background:#eaf4ec;border-color:#bcdcc4}}
.badge.unsupported{{background:#fdeeee;border-color:#e6bcbc}}
.badge.partial{{background:#fff6e5;border-color:#e8d3a8}}
.badge.recall{{background:#eaf0fb;border-color:#c3d2ea}}
.question{{font-weight:600;margin:.55rem 0}}
details{{margin:.35rem 0}}
summary{{cursor:pointer;color:#3c556f}}
pre{{white-space:pre-wrap;overflow-wrap:anywhere;background:#f7f9fc;border:1px solid #e1e7ef;
     padding:.6rem;border-radius:6px;margin:.35rem 0;font:inherit}}
.points ul{{margin:.3rem 0 .3rem 1.2rem;padding:0}}
.evidence{{border-left:3px solid #c9d6e6;padding:.25rem .7rem;margin:.45rem 0}}
.evidence .quote{{font-family:ui-monospace,Menlo,monospace;font-size:.9rem;
     background:#f6f8fb;padding:.3rem .4rem;border-radius:5px}}
.evidence .meta,.meta{{color:#66788e;font-size:.8rem}}
.evidence.unsupported{{border-color:#d99}}
.answers details{{border-top:1px dashed #e1e7ef;padding-top:.25rem}}
.degraded{{color:#a33}}
.review{{display:grid;grid-template-columns:repeat(auto-fit,minmax(190px,1fr));gap:.5rem;
     margin-top:.8rem;border-top:1px solid #e1e7ef;padding-top:.7rem}}
.review label{{display:flex;flex-direction:column;font-size:.78rem;color:#556}}
.review select,.review input{{margin-top:.15rem;padding:.3rem .4rem;border:1px solid #c6cfdb;
     border-radius:5px;font-size:.85rem}}
.review .wide{{grid-column:span 2}}
@media(max-width:640px){{.review .wide{{grid-column:span 1}}}}
</style></head>
<body>
<header class="top">
<h1>{html.escape(base.name)} · 人工复核</h1>
<p>只读复核页：标注结论 / 要点得分 / 引用支持 / 页码。三轮是<strong>独立重复采样，不是逐轮修正</strong>：
主评分看第 1 轮，第 2/3 轮只用于记录波动。填写结果保存在浏览器
localStorage，可导出 CSV 或 JSON；CSV 列名保持英文以兼容 worksheet.csv。
本页无网络请求，也不自动判定通过。</p>
<div class="toolbar">
  <span id="progress" class="badge recall">0 / {len(cards)} 已评</span>
  <label>文档 <select id="doc-filter"><option value="">全部</option>{doc_options}</select></label>
  <label><input type="checkbox" id="only-open"> 只看未评</label>
  <input id="search" placeholder="搜索题目 / 文本" size="22">
  <input id="reviewer" placeholder="复核人" size="10">
  <button id="export-csv">导出 CSV</button>
  <button id="export-json">导出 JSON</button>
</div>
</header>
{''.join(cards)}
<script type="application/json" id="review-meta">{json.dumps(meta, ensure_ascii=False)}</script>
<script>{SCRIPT}</script>
</body></html>
"""
    out.write_text(page, encoding="utf-8")
    print(f"review page: {out}")
    print(f"questions: {len(cards)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
