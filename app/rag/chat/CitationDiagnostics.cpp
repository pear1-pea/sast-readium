#include "CitationDiagnostics.h"

#include <QStringList>

namespace Rag {
namespace {

bool isExplicitRefusal(const QString& answer) {
    QString text = answer.simplified().toCaseFolded();
    text.replace(QChar(0x2019), QLatin1Char('\''));
    const QString punctuation = QStringLiteral(".!?。！？");
    while (!text.isEmpty() && punctuation.contains(text.back()))
        text.chop(1);
    text = text.trimmed();
    for (const auto& prefix :
         {QStringLiteral("sorry, "), QStringLiteral("sorry. "),
          QStringLiteral("抱歉，"), QStringLiteral("抱歉,"),
          QStringLiteral("对不起，")}) {
        if (text.startsWith(prefix)) {
            text = text.mid(prefix.size()).trimmed();
            break;
        }
    }
    // Whole-answer allowlist only: quoted refusals, mixed answers, and unknown
    // paraphrases remain eligible. No substring-based semantic classification.
    static const QStringList refusals{
        QStringLiteral("i cannot answer this question"),
        QStringLiteral("i can't answer this question"),
        QStringLiteral("i am unable to answer this question"),
        QStringLiteral(
            "i cannot answer this question based on the provided evidence"),
        QStringLiteral(
            "i cannot answer this question based on the provided document"),
        QStringLiteral(
            "i cannot answer this question from the provided document"),
        QStringLiteral(
            "the provided evidence is insufficient to answer this question"),
        QStringLiteral(
            "there is insufficient evidence to answer this question"),
        QStringLiteral("the document does not contain enough information to "
                       "answer this question"),
        QStringLiteral("there is not enough information in the document to "
                       "answer this question"),
        QStringLiteral("无法回答这个问题"),
        QStringLiteral("我无法回答这个问题"),
        QStringLiteral("我无法根据提供的文档回答这个问题"),
        QStringLiteral("无法根据提供的文档回答这个问题"),
        QStringLiteral("提供的证据不足以回答这个问题"),
        QStringLiteral("现有证据不足以回答这个问题"),
        QStringLiteral("文档中没有足够的信息回答这个问题"),
        QStringLiteral("文档中没有足够的证据回答这个问题"),
        QStringLiteral("文档中没有足够的检索依据")};
    return refusals.contains(text);
}

}  // namespace

CitationDiagnosticsSummary CitationDiagnostics::summarize(
    const QVector<RagConversationTurn>& turns) {
    CitationDiagnosticsSummary result;
    for (const RagConversationTurn& turn : turns) {
        if (turn.state != RagTurnState::Ready)
            continue;
        const int total = qMax(0, turn.totalCitationMarkers);
        result.totalCitationMarkers += total;
        result.unknownCitationMarkers +=
            qBound(0, turn.unknownCitationMarkers, total);
        if (turn.answerText.trimmed().isEmpty())
            continue;
        if (isExplicitRefusal(turn.answerText)) {
            ++result.refusedTurns;
            continue;
        }
        ++result.answeredTurns;
        if (!turn.citations.isEmpty())
            ++result.citedTurns;
    }
    if (result.totalCitationMarkers > 0) {
        result.unknownCitationIdRate =
            double(result.unknownCitationMarkers) / result.totalCitationMarkers;
    }
    if (result.answeredTurns > 0) {
        result.citationAttachmentRate =
            double(result.citedTurns) / result.answeredTurns;
    }
    return result;
}

QJsonObject CitationDiagnostics::toJson(
    const CitationDiagnosticsSummary& summary) {
    const auto optional = [](const std::optional<double>& value) {
        return value ? QJsonValue(*value) : QJsonValue(QJsonValue::Null);
    };
    return {{QStringLiteral("answered_turns"), summary.answeredTurns},
            {QStringLiteral("refused_turns"), summary.refusedTurns},
            {QStringLiteral("cited_turns"), summary.citedTurns},
            {QStringLiteral("total_citation_markers"),
             summary.totalCitationMarkers},
            {QStringLiteral("unknown_citation_markers"),
             summary.unknownCitationMarkers},
            {QStringLiteral("unknown_citation_id_rate"),
             optional(summary.unknownCitationIdRate)},
            {QStringLiteral("citation_attachment_rate"),
             optional(summary.citationAttachmentRate)}};
}

}  // namespace Rag
