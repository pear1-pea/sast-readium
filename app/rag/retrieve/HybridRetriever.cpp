#include "HybridRetriever.h"

#include <QHash>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace Rag {
namespace {

double cosine(const QVector<float>& left, const QVector<float>& right) {
    if (left.size() != right.size() || left.isEmpty())
        return std::numeric_limits<double>::quiet_NaN();
    double dot = 0, a = 0, b = 0;
    for (int i = 0; i < left.size(); ++i) {
        dot += double(left[i]) * right[i];
        a += double(left[i]) * left[i];
        b += double(right[i]) * right[i];
    }
    return a > 0 && b > 0 ? qBound(-1.0, dot / std::sqrt(a * b), 1.0)
                          : std::numeric_limits<double>::quiet_NaN();
}

double coverage(const QString& text, const QStringList& terms) {
    if (terms.isEmpty())
        return 0;
    int matches = 0;
    for (const QString& term : terms) {
        if (text.contains(term, Qt::CaseInsensitive))
            ++matches;
    }
    return double(matches) / terms.size();
}

}  // namespace

HybridRetriever::HybridRetriever(QString databasePath)
    : m_databasePath(std::move(databasePath)) {}

QVector<RagEvidence> HybridRetriever::retrieve(
    const DocumentKey& document, const QString& query, int limit,
    EmbeddingProvider* provider, const RagCancellationToken& cancel,
    QString* error, RetrievalSignals* retrievalSignals,
    const QVector<RagEvidence>* reusableLexical,
    QVector<RagEvidence>* lexicalOutput, RetrievalMode mode,
    const RetrievalRankingPolicy& policy) const {
    if (error)
        error->clear();
    if (retrievalSignals)
        *retrievalSignals = {};
    if (limit <= 0 || query.trimmed().isEmpty() || cancel.isCancelled())
        return {};
    RagIndexStore store;
    if (!store.open(m_databasePath, error))
        return {};
    return retrieve(store, document, query, limit, provider, cancel, error,
                    retrievalSignals, reusableLexical, lexicalOutput, mode,
                    policy);
}

QVector<RagEvidence> HybridRetriever::retrieve(
    RagIndexStore& store, const DocumentKey& document, const QString& query,
    int limit, EmbeddingProvider* provider, const RagCancellationToken& cancel,
    QString* error, RetrievalSignals* retrievalSignals,
    const QVector<RagEvidence>* reusableLexical,
    QVector<RagEvidence>* lexicalOutput, RetrievalMode mode,
    const RetrievalRankingPolicy& policy) const {
    if (error)
        error->clear();
    RetrievalSignals collected;
    collected.vectorConfigured = provider != nullptr;
    if (retrievalSignals)
        *retrievalSignals = collected;
    if (limit <= 0 || query.trimmed().isEmpty() || cancel.isCancelled())
        return {};
    const int pool = qMax(10, qMin(200, limit * 4));
    QVector<RagEvidence> lexical;
    if (mode != RetrievalMode::VectorOnly) {
        lexical = reusableLexical ? *reusableLexical
                                  : store.search(document, query, pool, error);
        if (error && !error->isEmpty())
            return {};
        if (cancel.isCancelled())
            return {};
        if (lexicalOutput)
            *lexicalOutput = lexical;
        collected.lexicalCandidateCount = lexical.size();
        const auto queryTerms = RagIndexStore::queryTermsFor(query);
        if (!queryTerms.isEmpty())
            collected.lexicalTermCoverage = 0.0;
        if (!lexical.isEmpty()) {
            collected.top1RawBm25 = lexical.first().rawBm25;
            collected.top1LexicalScore = lexical.first().lexicalScore;
            // Coverage describes the hit that will be sent to the model, not
            // the best match anywhere in the candidate pool.
            collected.lexicalTermCoverage =
                lexicalCoverage(lexical.first().text, query);
        }
    }
    QVector<RagIndexStore::VectorChunk> vectors;
    if (mode != RetrievalMode::LexicalOnly && provider &&
        provider->identity().isResolved()) {
        QString vectorError;
        vectors =
            store.loadVectors(document, provider->identity(), &vectorError);
    }
    QVector<QPair<QString, double>> ranked;
    if (!vectors.isEmpty() && provider) {
        QString embedError;
        const auto queryVectors = provider->embed({query}, cancel, &embedError);
        if (!queryVectors.isEmpty() && !cancel.isCancelled()) {
            const QVector<float>& queryVector = queryVectors.first();
            bool queryUsable = !queryVector.isEmpty();
            double queryNorm = 0.0;
            for (float value : queryVector) {
                if (!std::isfinite(value)) {
                    queryUsable = false;
                    break;
                }
                queryNorm += double(value) * double(value);
            }
            queryUsable =
                queryUsable && std::isfinite(queryNorm) && queryNorm > 0.0;
            if (queryUsable) {
                for (const auto& chunk : vectors) {
                    if (cancel.isCancelled())
                        return {};
                    if (chunk.vector.size() != queryVector.size()) {
                        continue;
                    }
                    const double score = cosine(queryVector, chunk.vector);
                    if (std::isfinite(score) && score > -1.0)
                        ranked.append({chunk.chunkId, score});
                }
            }
            std::sort(ranked.begin(), ranked.end(),
                      [](const auto& a, const auto& b) {
                          if (a.second != b.second)
                              return a.second > b.second;
                          return a.first < b.first;
                      });
            if (cancel.isCancelled())
                return {};
            collected.vectorCandidateCount = ranked.size();
            collected.vectorAvailable = !ranked.isEmpty();
            if (!ranked.isEmpty()) {
                collected.top1VectorScore = ranked.first().second;
                const int count = qMin(10, int(ranked.size()));
                const double median = count % 2
                                          ? ranked[count / 2].second
                                          : (ranked[count / 2 - 1].second +
                                             ranked[count / 2].second) /
                                                2;
                collected.vectorTop10Margin = ranked.first().second - median;
            }
            ranked.resize(qMin(pool, int(ranked.size())));
        }
    }
    if (cancel.isCancelled())
        return {};
    if (retrievalSignals)
        *retrievalSignals = collected;
    QHash<QString, RagEvidence> candidates;
    for (int i = 0; i < lexical.size(); ++i) {
        RagEvidence item = lexical.at(i);
        item.finalScore = 1.0 / (60 + i + 1);
        candidates.insert(item.chunkId, std::move(item));
    }
    if (!ranked.isEmpty()) {
        QStringList ids;
        for (const auto& entry : ranked)
            ids.append(entry.first);
        const auto extras = store.evidenceByIds(document, ids, error);
        if (error && !error->isEmpty())
            return {};
        for (const RagEvidence& item : extras) {
            if (!candidates.contains(item.chunkId))
                candidates.insert(item.chunkId, item);
        }
        for (int i = 0; i < ranked.size(); ++i) {
            auto it = candidates.find(ranked[i].first);
            if (it == candidates.end())
                continue;
            it->vectorScore = ranked[i].second;
            it->finalScore += 1.0 / (60 + i + 1);
        }
    }
    const QStringList terms = query.split(
        QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    QVector<RagEvidence> results;
    results.reserve(candidates.size());
    for (auto it = candidates.cbegin(); it != candidates.cend(); ++it) {
        if (cancel.isCancelled())
            return {};
        RagEvidence item = it.value();
        const double title = coverage(item.sectionPath, terms);
        const double text = coverage(item.text, terms);
        if (mode != RetrievalMode::VectorOnly) {
            item.rerankScore =
                (policy.titleBoost ? 0.002 * title : 0.0) +
                (policy.coverageBoost ? 0.001 * text : 0.0) -
                (policy.lengthPenalty
                     ? 0.0002 * qMax(0, item.text.size() - 1200) / 1200.0
                     : 0.0);
            item.finalScore += item.rerankScore;
        }
        results.append(std::move(item));
    }
    std::sort(results.begin(), results.end(), [](const auto& a, const auto& b) {
        if (a.finalScore != b.finalScore)
            return a.finalScore > b.finalScore;
        return a.chunkId < b.chunkId;
    });
    QVector<RagEvidence> selected;
    QHash<int, int> pages;
    while (!results.isEmpty() && selected.size() < limit) {
        if (cancel.isCancelled())
            return {};
        int best = 0;
        double score = -1e9;
        for (int i = 0; i < results.size(); ++i) {
            const double adjusted =
                results[i].finalScore -
                (policy.pageDiversity
                     ? 0.001 * pages.value(results[i].pageStart)
                     : 0.0);
            if (adjusted > score) {
                score = adjusted;
                best = i;
            }
        }
        RagEvidence item = results.takeAt(best);
        item.finalScore = score;
        item.rank = selected.size();
        ++pages[item.pageStart];
        selected.append(std::move(item));
    }
    return selected;
}

std::optional<double> HybridRetriever::lexicalCoverage(const QString& text,
                                                       const QString& query) {
    const QStringList terms = RagIndexStore::queryTermsFor(query);
    if (terms.isEmpty())
        return {};
    const QString normalized =
        text.normalized(QString::NormalizationForm_KC).toCaseFolded();
    const QRegularExpression words(QStringLiteral("[\\p{L}\\p{N}_]+"));
    QSet<QString> wordSet;
    auto matches = words.globalMatch(normalized);
    while (matches.hasNext())
        wordSet.insert(matches.next().captured());
    int matched = 0;
    for (const QString& term : terms) {
        if (term.contains(QLatin1Char(' '))) {
            QString phrase = term;
            phrase.remove(QLatin1Char(' '));
            matched += normalized.contains(phrase);
        } else {
            const bool cjk = !term.isEmpty() &&
                             term.at(0).unicode() >= 0x3400 &&
                             term.at(0).unicode() <= 0x9fff;
            matched += cjk ? normalized.contains(term) : wordSet.contains(term);
        }
    }
    return double(matched) / terms.size();
}

}  // namespace Rag
