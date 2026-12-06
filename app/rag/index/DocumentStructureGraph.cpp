#include "DocumentStructureGraph.h"

#include <QHash>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

namespace Rag {
namespace {

QString anchorKey(const QString& type, const QString& number) {
    const QString normalized = type.toLower();
    if (normalized.startsWith(QStringLiteral("fig")) ||
        normalized == QStringLiteral("图"))
        return QStringLiteral("figure:") + number;
    if (normalized == QStringLiteral("table") ||
        normalized == QStringLiteral("表"))
        return QStringLiteral("table:") + number;
    return QStringLiteral("section:") + number;
}

int firstCharacter(const RagEvidence& chunk) {
    return chunk.locations.isEmpty() ? 0 : chunk.locations.first().charStart;
}

// An outline title is authoritative for its numeric section label.
void addSectionPathAnchors(const QString& sectionPath, const QString& chunkId,
                           QHash<QString, QString>& anchors) {
    static const QRegularExpression numberedSection(
        QStringLiteral("^\\s*(?:Section\\s+|第\\s*)?(\\d+(?:\\.\\d+)*)(?=\\s|[."
                       ":：、]|[章节]|$)"),
        QRegularExpression::CaseInsensitiveOption);
    const QStringList parts =
        sectionPath.split(QStringLiteral(" › "), Qt::SkipEmptyParts);
    for (const QString& part : parts) {
        const auto match = numberedSection.match(part);
        if (!match.hasMatch())
            continue;
        const QString label = QStringLiteral("section:") + match.captured(1);
        if (!anchors.contains(label))
            anchors.insert(label, chunkId);
    }
}

// A heading is a short line that does not continue as a sentence, so
// "Section 3 describes the method." is a reference, not a definition.
bool headingLikeSectionLine(const QString& text, int labelEnd) {
    int end = text.indexOf(QLatin1Char('\n'), labelEnd);
    if (end < 0)
        end = text.size();
    QString tail = text.mid(labelEnd, end - labelEnd).trimmed();
    while (!tail.isEmpty() && QStringLiteral(".:：、").contains(tail.front()))
        tail.remove(0, 1);
    tail = tail.trimmed();
    static const QRegularExpression sentenceEnd(
        QStringLiteral("[.!?。！？;；]"));
    return tail.size() <= 80 && !sentenceEnd.match(tail).hasMatch();
}

}  // namespace

QString DocumentStructureGraph::policyId() {
    return QStringLiteral("structure-v1-bounded");
}

QVector<DocumentStructureLink> DocumentStructureGraph::build(
    const QVector<RagEvidence>& chunks,
    const RagCancellationToken& cancellation) {
    QVector<DocumentStructureLink> links;
    if (cancellation.isCancelled())
        return links;
    QVector<const RagEvidence*> ordered;
    ordered.reserve(chunks.size());
    for (const auto& chunk : chunks)
        ordered.append(&chunk);
    std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) {
        if (a->pageStart != b->pageStart)
            return a->pageStart < b->pageStart;
        if (firstCharacter(*a) != firstCharacter(*b))
            return firstCharacter(*a) < firstCharacter(*b);
        return a->chunkId < b->chunkId;
    });

    // Captions and numbered headings are recognized only at a line start.
    // Duplicate labels resolve to the first source occurrence
    // deterministically.
    const QRegularExpression definitions(
        QStringLiteral(
            R"((?:^|\n)\s*(?:(Figure|Fig\.?|Table|Section|图|表)\s*(\d+(?:\.\d+)*)\b|第\s*(\d+(?:\.\d+)*)\s*[章节]))"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpression numericHeading(
        QStringLiteral(R"((?:^|\n)\s*(\d+(?:\.\d+)+)\s+\S)"));
    const QRegularExpression references(
        QStringLiteral(
            R"((?:(Figure|Fig\.?|Table|Section|图|表)\s*(\d+(?:\.\d+)*)\b|第\s*(\d+(?:\.\d+)*)\s*[章节]))"),
        QRegularExpression::CaseInsensitiveOption);
    QHash<QString, QString> anchors;
    QHash<QString, QVector<const RagEvidence*>> sections;
    // Outline paths take precedence so a prose mention cannot steal a label
    // from the section that actually owns it.
    for (const auto* chunk : ordered) {
        if (cancellation.isCancelled())
            return {};
        if (!chunk->sectionPath.trimmed().isEmpty()) {
            sections[chunk->sectionPath].append(chunk);
            addSectionPathAnchors(chunk->sectionPath, chunk->chunkId, anchors);
        }
    }
    for (const auto* chunk : ordered) {
        if (cancellation.isCancelled())
            return {};
        auto definitionsIt = definitions.globalMatch(chunk->text);
        while (definitionsIt.hasNext()) {
            const auto match = definitionsIt.next();
            const QString type = match.captured(1);
            const bool chineseLabel = !match.captured(3).isEmpty();
            const bool sectionLabel =
                chineseLabel || type.compare(QStringLiteral("Section"),
                                             Qt::CaseInsensitive) == 0;
            if (sectionLabel &&
                !headingLikeSectionLine(chunk->text, match.capturedEnd()))
                continue;
            const QString label =
                chineseLabel ? QStringLiteral("section:") + match.captured(3)
                             : anchorKey(type, match.captured(2));
            if (!anchors.contains(label))
                anchors.insert(label, chunk->chunkId);
        }
        auto headingIt = numericHeading.globalMatch(chunk->text);
        while (headingIt.hasNext()) {
            const auto match = headingIt.next();
            const QString label =
                QStringLiteral("section:") + match.captured(1);
            if (!anchors.contains(label))
                anchors.insert(label, chunk->chunkId);
        }
    }

    QSet<QString> seen;
    auto append = [&](const QString& source, const QString& target,
                      const QString& type, double weight) {
        if (source == target || source.isEmpty() || target.isEmpty())
            return;
        const QString identity =
            source + QChar(0x1f) + target + QChar(0x1f) + type;
        if (!seen.contains(identity)) {
            seen.insert(identity);
            links.append({source, target, type, weight});
        }
    };
    for (const auto* chunk : ordered) {
        if (cancellation.isCancelled())
            return {};
        auto matches = references.globalMatch(chunk->text);
        int referenceCount = 0;
        // Constant fan-out keeps highly repetitive reference lists bounded.
        while (matches.hasNext() && referenceCount < 16) {
            const auto match = matches.next();
            const QString label =
                match.captured(3).isEmpty()
                    ? anchorKey(match.captured(1), match.captured(2))
                    : QStringLiteral("section:") + match.captured(3);
            const QString target = anchors.value(label);
            if (!target.isEmpty() && target != chunk->chunkId) {
                append(chunk->chunkId, target, QStringLiteral("cross_ref"),
                       1.0);
                ++referenceCount;
            }
        }
    }
    for (auto it = sections.cbegin(); it != sections.cend(); ++it) {
        const auto& siblings = it.value();
        for (int i = 0; i < siblings.size(); ++i) {
            if (cancellation.isCancelled())
                return {};
            append(siblings[i]->chunkId, siblings.first()->chunkId,
                   QStringLiteral("section_sibling"), 0.3);
            if (i > 0)
                append(siblings[i]->chunkId, siblings[i - 1]->chunkId,
                       QStringLiteral("section_sibling"), 0.2);
            if (i + 1 < siblings.size())
                append(siblings[i]->chunkId, siblings[i + 1]->chunkId,
                       QStringLiteral("section_sibling"), 0.2);
        }
    }
    std::sort(links.begin(), links.end(), [](const auto& a, const auto& b) {
        if (a.sourceId != b.sourceId)
            return a.sourceId < b.sourceId;
        if (a.type != b.type)
            return a.type < b.type;
        return a.targetId < b.targetId;
    });
    return links;
}

}  // namespace Rag
