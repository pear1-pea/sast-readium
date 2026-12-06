#pragma once

#include <QJsonObject>

#include "rag/domain/RagTypes.h"

namespace Rag {

struct GatingChannelRule {
    bool calibrated = false;
    bool allowHardIntercept = false;
    std::optional<double> lowThreshold;
    std::optional<double> highThreshold;

    bool isValid(double minimum = 0.0, double maximum = 1.0) const;
};

struct GatingBucketRule {
    QString bucketKey;
    QString featureRuleVersion = QStringLiteral("coverage-cosine-v1");
    GatingChannelRule lexicalRule;
    GatingChannelRule vectorRule;
    bool combinedCalibrated = false;
    bool combinedAllowHardIntercept = false;
    bool validationPassed = false;
    QString calibrationDataset;
    QString validationDataset;
};

struct GatingSample {
    QString documentId;
    bool answerable = false;
    bool relevant = false;
    RetrievalSignals retrievalSignals;
};

struct GatingEvaluation {
    int positives = 0;
    int negatives = 0;
    int rejectedPositives = 0;
    int rejectedNegatives = 0;
    double positiveRejectionRate = 0;
    double negativeInterceptionRate = 0;
    bool passed = false;
};

struct GatingCalibration {
    GatingBucketRule rule;
    GatingEvaluation calibration;
    GatingEvaluation validation;
    bool disjointDocuments = false;
};

class RetrievalGating {
public:
    static QString bucketKey(const QString& language, const QString& modelId,
                             const QString& modelVersion);
    static GatingBucketRule defaultBucket(const QString& language,
                                          const QString& modelId = {},
                                          const QString& modelVersion = {});
    static RetrievalAssessment assess(const RetrievalSignals& retrievalSignals,
                                      const GatingBucketRule& rule);
    static GatingEvaluation evaluate(const QVector<GatingSample>& samples,
                                     const GatingBucketRule& rule);
    static GatingCalibration calibrate(const QVector<GatingSample>& calibration,
                                       const QVector<GatingSample>& validation,
                                       GatingBucketRule bucket,
                                       const QString& calibrationDataset,
                                       const QString& validationDataset);
    static QJsonObject rulesToJson(const GatingBucketRule& rule);
    static GatingBucketRule rulesFromJson(const QJsonObject& object,
                                          QString* error = nullptr);
    // Accept a standalone rule or a schema_version 3 report. Invalid entries
    // and duplicate keys reject the whole set rather than depend on ordering.
    // Legacy lexical-only versions normalize to an empty model version.
    static QVector<GatingBucketRule> ruleSetFromJson(const QJsonObject& object,
                                                     QString* error = nullptr);
    // Select after retrieval. Unavailable vectors require an explicit lexical
    // bucket; hybrid thresholds are never reused for lexical-only retrieval.
    static GatingBucketRule selectBucket(const QVector<GatingBucketRule>& rules,
                                         const QString& language,
                                         const QString& modelId,
                                         const QString& modelVersion,
                                         bool vectorAvailable,
                                         QString* error = nullptr);
    static QJsonObject signalsToJson(const RetrievalSignals& retrievalSignals);
    static QJsonObject assessmentToJson(const RetrievalAssessment& assessment);
    static QJsonObject evaluationToJson(const GatingEvaluation& evaluation);
};

}  // namespace Rag
