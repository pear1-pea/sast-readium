#include "RetrievalGating.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <limits>

namespace Rag {
namespace {

ChannelBand band(const std::optional<double>& value,
                 const GatingChannelRule& rule, double minimum,
                 double maximum) {
    if (!value || !std::isfinite(*value) || *value < minimum ||
        *value > maximum || !rule.isValid(minimum, maximum))
        return ChannelBand::Unassessed;
    if (*value < *rule.lowThreshold)
        return ChannelBand::Weak;
    if (rule.highThreshold && *value >= *rule.highThreshold)
        return ChannelBand::Strong;
    return ChannelBand::Intermediate;
}

QJsonValue number(const std::optional<double>& value) {
    return value && std::isfinite(*value) ? QJsonValue(*value)
                                          : QJsonValue(QJsonValue::Null);
}

QJsonObject channelJson(const GatingChannelRule& rule) {
    return {{"calibrated", rule.calibrated},
            {"allowHardIntercept", rule.allowHardIntercept},
            {"lowThreshold", number(rule.lowThreshold)},
            {"highThreshold", number(rule.highThreshold)}};
}

GatingChannelRule parseChannel(const QJsonObject& object) {
    GatingChannelRule rule;
    rule.calibrated = object.value("calibrated").toBool();
    rule.allowHardIntercept = object.value("allowHardIntercept").toBool();
    if (object.value("lowThreshold").isDouble())
        rule.lowThreshold = object.value("lowThreshold").toDouble();
    if (object.value("highThreshold").isDouble())
        rule.highThreshold = object.value("highThreshold").toDouble();
    return rule;
}

QString normalizedBucketKey(const QString& key) {
    const auto document = QJsonDocument::fromJson(key.toUtf8());
    if (!document.isArray())
        return key;
    const auto parts = document.array();
    if (parts.size() != 4)
        return key;
    for (const auto& part : parts) {
        if (!part.isString())
            return key;
    }
    // Older standalone lexical rules inherited the configured model version.
    // No embedding model participates in this bucket, so its version is inert.
    if (parts.at(1).toString() == "lexical_only" &&
        parts.at(3).toString() == "coverage-cosine-v1")
        return RetrievalGating::bucketKey(parts.at(0).toString(), {}, {});
    return key;
}

bool validBucketKey(const GatingBucketRule& rule) {
    const auto document = QJsonDocument::fromJson(rule.bucketKey.toUtf8());
    if (!document.isArray())
        return false;
    const auto parts = document.array();
    if (parts.size() != 4)
        return false;
    for (const auto& part : parts) {
        if (!part.isString())
            return false;
    }
    return !parts.at(0).toString().isEmpty() &&
           !parts.at(1).toString().isEmpty() &&
           parts.at(3).toString() == rule.featureRuleVersion &&
           rule.bucketKey == RetrievalGating::bucketKey(parts.at(0).toString(),
                                                        parts.at(1).toString(),
                                                        parts.at(2).toString());
}

QVector<double> thresholds(const QVector<GatingSample>& samples, bool vector) {
    QVector<double> values{vector ? -1.0 : 0.0};
    for (const auto& sample : samples) {
        const auto value = vector ? sample.retrievalSignals.top1VectorScore
                                  : sample.retrievalSignals.lexicalTermCoverage;
        if (value && std::isfinite(*value) && *value >= (vector ? -1.0 : 0.0) &&
            *value <= 1.0) {
            values.append(*value);
            if (*value < 1.0)
                values.append(std::nextafter(*value, 1.0));
        }
    }
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    return values;
}

std::optional<double> highThreshold(const QVector<GatingSample>& samples,
                                    bool vector, double low) {
    for (double candidate : thresholds(samples, vector)) {
        if (candidate <= low)
            continue;
        int selected = 0;
        int relevant = 0;
        for (const auto& sample : samples) {
            const auto score =
                vector ? sample.retrievalSignals.top1VectorScore
                       : sample.retrievalSignals.lexicalTermCoverage;
            if (score && std::isfinite(*score) && *score >= candidate) {
                ++selected;
                relevant += sample.relevant;
            }
        }
        if (selected > 0 && double(relevant) / selected >= 0.95)
            return candidate;
    }
    return {};
}

}  // namespace

bool GatingChannelRule::isValid(double minimum, double maximum) const {
    if (!calibrated || !lowThreshold || !std::isfinite(*lowThreshold) ||
        *lowThreshold < minimum || *lowThreshold > maximum)
        return false;
    return !highThreshold ||
           (std::isfinite(*highThreshold) && *highThreshold > *lowThreshold &&
            *highThreshold >= minimum && *highThreshold <= maximum);
}

QString RetrievalGating::bucketKey(const QString& language,
                                   const QString& modelId,
                                   const QString& modelVersion) {
    // JSON avoids delimiter collisions between model IDs and versions.
    const bool lexical = modelId.isEmpty() || modelId == "lexical_only";
    return QString::fromUtf8(
        QJsonDocument(QJsonArray{language, lexical ? "lexical_only" : modelId,
                                 lexical ? QString() : modelVersion,
                                 "coverage-cosine-v1"})
            .toJson(QJsonDocument::Compact));
}

GatingBucketRule RetrievalGating::defaultBucket(const QString& language,
                                                const QString& modelId,
                                                const QString& modelVersion) {
    GatingBucketRule rule;
    rule.bucketKey = bucketKey(language, modelId, modelVersion);
    return rule;
}

RetrievalAssessment RetrievalGating::assess(
    const RetrievalSignals& retrievalSignals, const GatingBucketRule& rule) {
    RetrievalAssessment result;
    result.retrievalSignals = retrievalSignals;
    result.bucketKey = rule.bucketKey;
    result.reasonCode = QStringLiteral("uncalibrated");
    if (retrievalSignals.lexicalCandidateCount == 0 &&
        retrievalSignals.vectorCandidateCount == 0) {
        result.level = EvidenceConfidence::Low;
        result.hardInterceptionAllowed = true;
        result.reasonCode = QStringLiteral("no_evidence");
        return result;
    }
    if (rule.featureRuleVersion != QStringLiteral("coverage-cosine-v1"))
        return result;
    result.lexicalBand =
        band(retrievalSignals.lexicalTermCoverage, rule.lexicalRule, 0, 1);
    if (retrievalSignals.vectorAvailable)
        result.vectorBand =
            band(retrievalSignals.top1VectorScore, rule.vectorRule, -1, 1);
    if (result.lexicalBand == ChannelBand::Unassessed ||
        (retrievalSignals.vectorAvailable &&
         result.vectorBand == ChannelBand::Unassessed))
        return result;
    if (result.lexicalBand == ChannelBand::Strong ||
        result.vectorBand == ChannelBand::Strong)
        result.level = EvidenceConfidence::High;
    else if (result.lexicalBand == ChannelBand::Weak &&
             (!retrievalSignals.vectorAvailable ||
              result.vectorBand == ChannelBand::Weak))
        result.level = EvidenceConfidence::Low;
    else
        result.level = EvidenceConfidence::Medium;
    result.hardInterceptionAllowed =
        rule.validationPassed &&
        (retrievalSignals.vectorAvailable
             ? rule.combinedCalibrated && rule.combinedAllowHardIntercept
             : rule.lexicalRule.allowHardIntercept);
    result.reasonCode = result.level == EvidenceConfidence::Low
                            ? QStringLiteral("weak_evidence")
                            : QStringLiteral("ok");
    return result;
}

GatingEvaluation RetrievalGating::evaluate(const QVector<GatingSample>& samples,
                                           const GatingBucketRule& rule) {
    GatingEvaluation evaluation;
    for (const auto& sample : samples) {
        const bool rejected = assess(sample.retrievalSignals, rule).level ==
                              EvidenceConfidence::Low;
        if (sample.answerable) {
            ++evaluation.positives;
            evaluation.rejectedPositives += rejected;
        } else {
            ++evaluation.negatives;
            evaluation.rejectedNegatives += rejected;
        }
    }
    evaluation.positiveRejectionRate =
        evaluation.positives
            ? double(evaluation.rejectedPositives) / evaluation.positives
            : 0;
    evaluation.negativeInterceptionRate =
        evaluation.negatives
            ? double(evaluation.rejectedNegatives) / evaluation.negatives
            : 0;
    evaluation.passed = evaluation.positives > 0 && evaluation.negatives > 0 &&
                        evaluation.positiveRejectionRate <= 0.05 &&
                        evaluation.negativeInterceptionRate >= 0.85;
    return evaluation;
}

GatingCalibration RetrievalGating::calibrate(
    const QVector<GatingSample>& calibration,
    const QVector<GatingSample>& validation, GatingBucketRule bucket,
    const QString& calibrationDataset, const QString& validationDataset) {
    GatingCalibration result;
    result.rule = defaultBucket({}, {}, {});
    result.rule.bucketKey = bucket.bucketKey;
    result.rule.calibrationDataset = calibrationDataset;
    result.rule.validationDataset = validationDataset;
    QSet<QString> documents;
    bool validIds = !calibrationDataset.isEmpty() &&
                    !validationDataset.isEmpty() &&
                    calibrationDataset != validationDataset;
    for (const auto& sample : calibration) {
        documents.insert(sample.documentId);
        validIds = validIds && !sample.documentId.isEmpty();
    }
    result.disjointDocuments = validIds;
    for (const auto& sample : validation)
        result.disjointDocuments = result.disjointDocuments &&
                                   !sample.documentId.isEmpty() &&
                                   !documents.contains(sample.documentId);
    if (!result.disjointDocuments)
        return result;
    const bool vector = std::any_of(
        calibration.begin(), calibration.end(),
        [](const auto& item) { return item.retrievalSignals.vectorAvailable; });
    const auto lexicalValues = thresholds(calibration, false);
    const auto vectorValues =
        vector ? thresholds(calibration, true) : QVector<double>{-1.0};
    double bestTnr = -1;
    for (double lexical : lexicalValues) {
        for (double cosine : vectorValues) {
            GatingBucketRule candidate = result.rule;
            candidate.lexicalRule = {true, false, lexical, {}};
            if (vector)
                candidate.vectorRule = {true, false, cosine, {}};
            const auto score = evaluate(calibration, candidate);
            if (score.positives && score.negatives &&
                score.positiveRejectionRate <= 0.05 &&
                score.negativeInterceptionRate > bestTnr) {
                result.rule = candidate;
                result.calibration = score;
                bestTnr = score.negativeInterceptionRate;
            }
        }
    }
    if (bestTnr < 0)
        return result;
    result.rule.lexicalRule.highThreshold = highThreshold(
        calibration, false, *result.rule.lexicalRule.lowThreshold);
    if (vector)
        result.rule.vectorRule.highThreshold = highThreshold(
            calibration, true, *result.rule.vectorRule.lowThreshold);
    // Validation is observed once, after calibration has selected the rule.
    result.validation = evaluate(validation, result.rule);
    // Successful rates on a small holdout do not establish a validated bucket.
    constexpr int minimumValidationClassSize = 30;
    result.rule.validationPassed =
        result.calibration.passed && result.validation.passed &&
        result.validation.positives >= minimumValidationClassSize &&
        result.validation.negatives >= minimumValidationClassSize;
    result.rule.combinedCalibrated = vector;
    result.rule.combinedAllowHardIntercept =
        vector && result.rule.validationPassed;
    if (!vector)
        result.rule.lexicalRule.allowHardIntercept =
            result.rule.validationPassed;
    return result;
}

QJsonObject RetrievalGating::rulesToJson(const GatingBucketRule& rule) {
    return {{"bucketKey", rule.bucketKey},
            {"featureRuleVersion", rule.featureRuleVersion},
            {"lexicalRule", channelJson(rule.lexicalRule)},
            {"vectorRule", channelJson(rule.vectorRule)},
            {"combinedCalibrated", rule.combinedCalibrated},
            {"combinedAllowHardIntercept", rule.combinedAllowHardIntercept},
            {"validationPassed", rule.validationPassed},
            {"calibrationDataset", rule.calibrationDataset},
            {"validationDataset", rule.validationDataset}};
}

GatingBucketRule RetrievalGating::rulesFromJson(const QJsonObject& object,
                                                QString* error) {
    if (error)
        error->clear();
    GatingBucketRule rule;
    rule.bucketKey = normalizedBucketKey(object.value("bucketKey").toString());
    rule.featureRuleVersion = object.value("featureRuleVersion").toString();
    rule.lexicalRule = parseChannel(object.value("lexicalRule").toObject());
    rule.vectorRule = parseChannel(object.value("vectorRule").toObject());
    rule.combinedCalibrated = object.value("combinedCalibrated").toBool();
    rule.combinedAllowHardIntercept =
        object.value("combinedAllowHardIntercept").toBool();
    rule.validationPassed = object.value("validationPassed").toBool();
    rule.calibrationDataset = object.value("calibrationDataset").toString();
    rule.validationDataset = object.value("validationDataset").toString();
    if (rule.bucketKey.isEmpty() ||
        rule.featureRuleVersion != "coverage-cosine-v1" ||
        !rule.lexicalRule.isValid() ||
        (rule.vectorRule.calibrated && !rule.vectorRule.isValid(-1, 1))) {
        if (error)
            *error = QStringLiteral("Invalid or incompatible gating rule");
        rule.lexicalRule.calibrated = false;
        rule.vectorRule.calibrated = false;
        rule.validationPassed = false;
    }
    if (rule.calibrationDataset.isEmpty() || rule.validationDataset.isEmpty() ||
        rule.calibrationDataset == rule.validationDataset)
        rule.validationPassed = false;
    return rule;
}

QVector<GatingBucketRule> RetrievalGating::ruleSetFromJson(
    const QJsonObject& object, QString* error) {
    if (error)
        error->clear();
    const auto fail = [error](const QString& reason) {
        if (error)
            *error = reason;
        return QVector<GatingBucketRule>{};
    };
    QJsonArray entries;
    if (object.contains("schema_version") || object.contains("buckets")) {
        if (object.value("schema_version") != QJsonValue(3) ||
            !object.value("buckets").isArray() ||
            object.value("buckets").toArray().isEmpty()) {
            return fail(QStringLiteral(
                "Expected schema_version 3 with non-empty buckets"));
        }
        for (const auto& entry : object.value("buckets").toArray()) {
            if (!entry.isObject() || !entry.toObject().value("rule").isObject())
                return fail(QStringLiteral("Bucket is missing a rule object"));
            entries.append(entry.toObject().value("rule"));
        }
    } else {
        entries.append(object);
    }
    QVector<GatingBucketRule> rules;
    QSet<QString> keys;
    for (const auto& entry : entries) {
        QString ruleError;
        const auto rule = rulesFromJson(entry.toObject(), &ruleError);
        if (!ruleError.isEmpty())
            return fail(ruleError);
        if (!validBucketKey(rule))
            return fail(QStringLiteral("Invalid gating bucket key"));
        if (keys.contains(rule.bucketKey))
            return fail(QStringLiteral("Duplicate gating bucket key"));
        keys.insert(rule.bucketKey);
        rules.append(rule);
    }
    return rules;
}

GatingBucketRule RetrievalGating::selectBucket(
    const QVector<GatingBucketRule>& rules, const QString& language,
    const QString& modelId, const QString& modelVersion, bool vectorAvailable,
    QString* error) {
    if (error)
        error->clear();
    const auto fallback = vectorAvailable
                              ? defaultBucket(language, modelId, modelVersion)
                              : defaultBucket(language);
    const auto fail = [error, &fallback](const QString& reason) {
        if (error)
            *error = reason;
        return fallback;
    };
    if (language.isEmpty() ||
        (vectorAvailable && (modelId.isEmpty() || modelId == "lexical_only")))
        return fail(
            QStringLiteral("Missing language or embedding model identity"));
    const GatingBucketRule* match = nullptr;
    for (const auto& rule : rules) {
        if (normalizedBucketKey(rule.bucketKey) != fallback.bucketKey)
            continue;
        if (match)
            return fail(QStringLiteral("Duplicate gating bucket key"));
        match = &rule;
    }
    if (!match)
        return fail(QStringLiteral("No matching gating bucket"));
    QString ruleError;
    auto selected = rulesFromJson(rulesToJson(*match), &ruleError);
    if (!ruleError.isEmpty() || !validBucketKey(selected))
        return fail(QStringLiteral("Invalid matching gating bucket"));
    if (!vectorAvailable &&
        (selected.vectorRule.calibrated || selected.combinedCalibrated ||
         selected.combinedAllowHardIntercept))
        return fail(
            QStringLiteral("Lexical-only bucket contains hybrid calibration"));
    return selected;
}

QJsonObject RetrievalGating::signalsToJson(
    const RetrievalSignals& retrievalSignals) {
    return {
        {"vectorConfigured", retrievalSignals.vectorConfigured},
        {"vectorAvailable", retrievalSignals.vectorAvailable},
        {"lexicalCandidateCount", retrievalSignals.lexicalCandidateCount},
        {"vectorCandidateCount", retrievalSignals.vectorCandidateCount},
        {"top1RawBm25", number(retrievalSignals.top1RawBm25)},
        {"top1LexicalScore", number(retrievalSignals.top1LexicalScore)},
        {"lexicalTermCoverage", number(retrievalSignals.lexicalTermCoverage)},
        {"top1VectorScore", number(retrievalSignals.top1VectorScore)},
        {"vectorTop10Margin", number(retrievalSignals.vectorTop10Margin)}};
}

QJsonObject RetrievalGating::assessmentToJson(
    const RetrievalAssessment& assessment) {
    return {{"level", int(assessment.level)},
            {"lexicalBand", int(assessment.lexicalBand)},
            {"vectorBand", int(assessment.vectorBand)},
            {"hardInterceptionAllowed", assessment.hardInterceptionAllowed},
            {"bucketKey", assessment.bucketKey},
            {"reasonCode", assessment.reasonCode},
            {"signals", signalsToJson(assessment.retrievalSignals)}};
}

QJsonObject RetrievalGating::evaluationToJson(
    const GatingEvaluation& evaluation) {
    return {{"positives", evaluation.positives},
            {"negatives", evaluation.negatives},
            {"rejectedPositives", evaluation.rejectedPositives},
            {"rejectedNegatives", evaluation.rejectedNegatives},
            {"positiveRejectionRate", evaluation.positiveRejectionRate},
            {"negativeInterceptionRate", evaluation.negativeInterceptionRate},
            {"passed", evaluation.passed}};
}

}  // namespace Rag
