#pragma once

#include <QJsonObject>
#include <QVector>

#include <optional>

#include "rag/domain/RagConversation.h"

namespace Rag {

struct CitationDiagnosticsSummary {
    // Completed non-empty turns, excluding recognized explicit refusals.
    int answeredTurns = 0;
    int refusedTurns = 0;
    int citedTurns = 0;
    int totalCitationMarkers = 0;
    int unknownCitationMarkers = 0;
    /** Fraction of parsed markers in all completed turns (including refusals
     * and answers emptied by removing unknown markers) whose id was not in
     * the sent evidence. */
    std::optional<double> unknownCitationIdRate;
    /** Fraction of answered turns that attached at least one valid citation.
     * Only whole-answer English/Chinese refusal templates are excluded after
     * case/whitespace/punctuation normalization and an optional apology prefix.
     * Unrecognized paraphrases and mixed refusal/answer text remain eligible.
     */
    std::optional<double> citationAttachmentRate;
};

class CitationDiagnostics {
public:
    static CitationDiagnosticsSummary summarize(
        const QVector<RagConversationTurn>& turns);
    static QJsonObject toJson(const CitationDiagnosticsSummary& summary);
};

}  // namespace Rag
