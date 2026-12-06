#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMutex>
#include <QPageSize>
#include <QPainter>
#include <QPdfWriter>
#include <QPointer>
#include <QSemaphore>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <atomic>
#include <memory>
#include <utility>

#include "model/DocumentModel.h"
#include "rag/chat/ChatProvider.h"
#include "rag/config/RagSettings.h"
#include "rag/controller/RagConversationModel.h"
#include "rag/controller/RagDocumentCoordinator.h"
#include "rag/conversation/RagConversationStore.h"
#include "rag/domain/RagConversation.h"
#include "rag/extract/PdfTextExtractor.h"
#include "rag/index/RagIndexStore.h"
#include "rag/retrieve/RetrievalGating.h"
#include "rag_test_identity.h"

namespace {

class FakeChatTask : public Rag::ChatTask {
public:
    using Rag::ChatTask::ChatTask;

    void start() override {}

    void cancel() override {
        m_cancelled = true;
        emit cancelled();
    }

    bool isCancelled() const { return m_cancelled; }

    void finish(const QString& answer) {
        emit deltaReceived(QStringLiteral("partial "));
        emit completed(answer);
    }

    void fail(const QString& error) {
        emit failed(Rag::RagChatFailure::Rejected, error);
    }

private:
    bool m_cancelled = false;
};

struct FakeChatState {
    QPointer<FakeChatTask> task;
    Rag::ChatRequest lastRequest;
    int requestCount = 0;
};

class FakeChatProvider : public Rag::ChatProvider {
public:
    explicit FakeChatProvider(std::shared_ptr<FakeChatState> state)
        : m_state(std::move(state)) {}

    Rag::ChatTask* generate(const Rag::ChatRequest& request,
                            QObject* parent) override {
        auto* task = new FakeChatTask(parent);
        m_state->task = task;
        m_state->lastRequest = request;
        ++m_state->requestCount;
        return task;
    }

private:
    std::shared_ptr<FakeChatState> m_state;
};

QString writePdf(const QString& path, const QString& text) {
    QPdfWriter writer(path);
    writer.setPageSize(QPageSize(QPageSize::A4));
    writer.setResolution(72);

    QPainter painter(&writer);
    painter.setFont(QFont(QStringLiteral("Helvetica"), 14));
    painter.drawText(QRectF(50, 50, 500, 200),
                     Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, text);
    painter.end();
    return path;
}

struct FakeEmbeddingState {
    QHash<QString, int> embedCalls;
    QStringList models;
    QStringList revisions;
    QString endpoint;
};

class FakeEmbeddingProvider : public Rag::EmbeddingProvider {
public:
    FakeEmbeddingProvider(Rag::RagEmbeddingIdentity identity,
                          std::shared_ptr<FakeEmbeddingState> state)
        : m_identity(std::move(identity)), m_state(std::move(state)) {}

    Rag::RagEmbeddingIdentity identity() const override { return m_identity; }

    QVector<QVector<float>> embed(const QStringList& texts,
                                  const Rag::RagCancellationToken&,
                                  QString*) override {
        ++m_state->embedCalls[m_identity.model];
        m_state->revisions.append(m_identity.revision);
        QVector<QVector<float>> vectors;
        vectors.reserve(texts.size());
        for (int i = 0; i < texts.size(); ++i) {
            vectors.append({1.0f, 0.0f, 0.0f});
        }
        return vectors;
    }

private:
    Rag::RagEmbeddingIdentity m_identity;
    std::shared_ptr<FakeEmbeddingState> m_state;
};

struct GatedEmbeddingState {
    QSemaphore gate;
    std::atomic_bool blockFirst{true};
    QMutex mutex;
    QStringList endpoints;
};

class GatedEmbeddingProvider : public Rag::EmbeddingProvider {
public:
    GatedEmbeddingProvider(Rag::RagEmbeddingIdentity identity,
                           std::shared_ptr<GatedEmbeddingState> state)
        : m_identity(std::move(identity)), m_state(std::move(state)) {}

    Rag::RagEmbeddingIdentity identity() const override { return m_identity; }

    QVector<QVector<float>> embed(const QStringList& texts,
                                  const Rag::RagCancellationToken&,
                                  QString*) override {
        {
            QMutexLocker lock(&m_state->mutex);
            m_state->endpoints.append(m_identity.endpoint);
        }
        if (m_state->blockFirst.exchange(false)) {
            m_state->gate.tryAcquire(1, 5000);
        }
        QVector<QVector<float>> vectors;
        vectors.reserve(texts.size());
        for (int i = 0; i < texts.size(); ++i) {
            vectors.append({1.0f, 0.0f, 0.0f});
        }
        return vectors;
    }

private:
    Rag::RagEmbeddingIdentity m_identity;
    std::shared_ptr<GatedEmbeddingState> m_state;
};

bool waitUntil(const std::function<bool()>& predicate, int timeoutMs = 20000) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (predicate())
            return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QTest::qWait(10);
    }
    return predicate();
}

struct IndexCounters {
    std::atomic_int identify{0};
    std::atomic_int extract{0};
    std::atomic_bool mutateAfterExtract{false};
    std::atomic_bool blockExtraction{false};
    QString blockedPath;
    QSemaphore* extractionEntered = nullptr;
    QSemaphore* extractionRelease = nullptr;
    QSemaphore* blockedExtractionFinished = nullptr;
};

/** Production extractor with optional deterministic worker checkpoints. */
Rag::RagIndexJobHooks indexHooksFor(std::shared_ptr<IndexCounters> counters) {
    Rag::RagIndexJobHooks hooks;
    hooks.identify = [counters](const QString& path,
                                const Rag::RagJobContext& context) {
        ++counters->identify;
        return Rag::PdfTextExtractor::identifyFile(path, context);
    };
    hooks.extract = [counters](const QString& path,
                               const Rag::RagJobContext& context,
                               const Rag::PdfIdentityCheckResult& identity) {
        ++counters->extract;
        if (counters->blockExtraction.load() && path == counters->blockedPath &&
            counters->extractionEntered != nullptr) {
            counters->extractionEntered->release();
            counters->extractionRelease->tryAcquire(1, 30000);
        }
        auto result =
            Rag::PdfTextExtractor::extractFile(path, context, identity);
        if (path == counters->blockedPath &&
            counters->blockedExtractionFinished != nullptr) {
            counters->blockedExtractionFinished->release();
        }
        if (counters->mutateAfterExtract.load()) {
            QFile file(path);
            if (file.open(QIODevice::Append)) {
                file.write("x");
            }
        }
        return result;
    };
    return hooks;
}

bool waitForSnapshot(
    Rag::RagDocumentCoordinator* coordinator,
    const std::function<bool(const Rag::RagDocumentSnapshot&)>& predicate,
    int timeoutMs = 20000) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (predicate(coordinator->currentSnapshot())) {
            return true;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QTest::qWait(10);
    }
    return false;
}

bool waitForReady(Rag::RagDocumentCoordinator* coordinator,
                  int timeoutMs = 20000) {
    return waitForSnapshot(
        coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.isReady();
        },
        timeoutMs);
}

int documentPathCount(const QString& databasePath, const QString& contentHash) {
    const QString connectionName = QStringLiteral("rag-path-count");
    int count = -1;
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), connectionName);
        database.setDatabaseName(databasePath);
        if (database.open()) {
            QSqlQuery query(database);
            query.prepare(QStringLiteral(
                "SELECT COUNT(*) FROM document_paths WHERE document_hash = ?"));
            query.addBindValue(contentHash);
            if (query.exec() && query.next()) {
                count = query.value(0).toInt();
            }
        }
        database.close();
    }
    QSqlDatabase::removeDatabase(connectionName);
    return count;
}

void runSql(const QString& databasePath, const QString& statement,
            const QString& contentHash) {
    const QString connectionName = QStringLiteral("rag-test-sql");
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), connectionName);
        database.setDatabaseName(databasePath);
        if (database.open()) {
            QSqlQuery query(database);
            query.prepare(statement);
            query.addBindValue(contentHash);
            query.exec();
        }
        database.close();
    }
    QSqlDatabase::removeDatabase(connectionName);
}

Rag::RagIndexJobHooks fakeEmbeddingHooks(
    QString revisionPrefix = QStringLiteral("rev")) {
    Rag::RagIndexJobHooks hooks;
    hooks.resolveEmbedding = [revisionPrefix](
                                 const QString& endpoint, const QString& model,
                                 int, const Rag::RagCancellationToken&, bool) {
        Rag::EmbeddingResolution resolution;
        resolution.success = true;
        resolution.identity = testEmbeddingIdentity(
            model, revisionPrefix + QLatin1Char('-') + model, 3, endpoint,
            QStringLiteral("test-embed-v1"));
        return resolution;
    };
    return hooks;
}

struct ResolverState {
    QString revision = QStringLiteral("rev-1");
    int calls = 0;
    bool fail = false;
    bool unsupported = false;
    bool updateAfterFirst = false;
    int changeAtCall = 0;
};

Rag::RagIndexJobHooks mutableEmbeddingHooks(
    std::shared_ptr<ResolverState> state) {
    Rag::RagIndexJobHooks hooks;
    hooks.resolveEmbedding = [state](const QString& endpoint,
                                     const QString& model, int,
                                     const Rag::RagCancellationToken&, bool) {
        ++state->calls;
        Rag::EmbeddingResolution resolution;
        if (state->fail) {
            resolution.error = QStringLiteral("service unavailable");
            return resolution;
        }
        if (state->unsupported) {
            resolution.unsupported = true;
            resolution.error = QStringLiteral("模型不支持 embedding");
            return resolution;
        }
        const bool changed =
            (state->updateAfterFirst && state->calls > 1) ||
            (state->changeAtCall > 0 && state->calls >= state->changeAtCall);
        const QString revision =
            changed ? QStringLiteral("rev-2") : state->revision;
        resolution.success = true;
        resolution.identity = testEmbeddingIdentity(
            model, revision, 3, endpoint, QStringLiteral("test-embed-v1"));
        return resolution;
    };
    return hooks;
}

Rag::RagSettings settingsWith(QString chatModel, bool answerEnabled,
                              QString embedModel = {},
                              QString embedVersion = QStringLiteral("1")) {
    Rag::RagSettings settings;
    settings.chatModel = std::move(chatModel);
    settings.answerEnabled = answerEnabled;
    settings.embedModel = std::move(embedModel);
    settings.embedVersion = std::move(embedVersion);
    settings.fullDocumentModeEnabled = false;
    return settings;
}

}  // namespace

class TestRagCoordinator : public QObject {
    Q_OBJECT

private slots:
    void staleAnswersAreDropped();
    void clearFailureIsReported();
    void embeddingSettingsFollowModel();
    void chatSettingsKeepAnswerCitations();
    void endpointChangeRestartsActiveEmbedding();
    void answerDisabledStillReturnsEvidence();
    void zeroEvidenceDoesNotGenerateAnswer();
    void retryAnswerUsesLastEvidence();
    void retryQueryRerunsSearch();
    void indexProgressAndStats();
    void cacheHitSkipsExtraction();
    void limitedPageCoverageSurvivesCachedReopen();
    void forceRebuildExtractsWhenCached();
    void sameContentAtNewPathReusesIndex();
    void cacheHitRetargetsStalePath();
    void cacheHitFileChangeIsNotRegistered();
    void missingFtsRowsRebuilds();
    void changedContentWithSameSizeAndMtimeRebuilds();
    void policyMismatchRebuilds();
    void extractorPolicyMismatchRebuilds();
    void incompleteCacheRebuilds();
    void databaseFailureIsNotCacheMiss();
    void cancelledIdentitySkipsExtraction();
    void fileChangeDuringExtractionKeepsOldIndex();
    void clearDuringIndexingDropsOldWrite();
    void deleteCurrentDocumentIndex();
    void conversationHistoryOnlyUsesCompletedTurns();
    void conversationModelNotifications();
    void regenerateRejectsStaleGeneration();
    void conversationIsPerDocument();
    void chatSettingsCancelGeneratingTurn();
    void historyEpochFiltersTurns();
    void retryQueryAfterRegenerateCompletes();
    void restoredTurnRegenerateRerunsRetrieval();
    void restoredConversationNewModelStartsNewEpoch();
    void jsonConversationStoreRoundTrip();
    void embeddingFailureKeepsLexicalEvidence();
    void fullDocumentRoutingIncludesAllChunks();
    void lowConfidenceWaitsForSingleForce();
    void requestDeadlineFailsActiveTurn();
    void awaitingApprovalOutlivesRequestDeadline();
    void rewriteKeepsPrimaryEvidenceWhenAlternateIsEmpty();
    void invalidGatingRulesAreReportedOnTurn();
    void failedVisionProbeKeepsTextOnly_data();
    void failedVisionProbeKeepsTextOnly();
    void embeddingResolutionFailureKeepsLexicalEvidence();
    void embeddingDigestChangeRebuildsVectors();
    void embeddingModelChangeDuringBuildFails();
    void queryFallsBackWhenIdentityChanges();
    void queryDiscardsVectorsChangedDuringEmbedding();
    void chatModelChangeKeepsEmbedding();
};

void TestRagCoordinator::staleAnswersAreDropped() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());

    const QString documentA =
        writePdf(directory.filePath(QStringLiteral("alpha.pdf")),
                 QStringLiteral("alpha evidence from document one"));
    const QString documentB =
        writePdf(directory.filePath(QStringLiteral("beta.pdf")),
                 QStringLiteral("beta evidence from document two"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    int embeddingFactoryCalls = 0;
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        [&embeddingFactoryCalls](const Rag::RagEmbeddingIdentity&, int)
            -> std::unique_ptr<Rag::EmbeddingProvider> {
            ++embeddingFactoryCalls;
            return nullptr;
        },
        settingsWith(QStringLiteral("fake-chat"), true));

    auto waitReady = [&coordinator]() {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            const Rag::RagDocumentSnapshot snapshot =
                coordinator.currentSnapshot();
            if (snapshot.isReady()) {
                return true;
            }
            if (snapshot.state == Rag::RagIndexState::Failed ||
                snapshot.state == Rag::RagIndexState::Unsupported) {
                qWarning() << "Indexing failed:" << snapshot.error;
                return false;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    auto startAnswer = [&coordinator, &fake](const QString& query) {
        fake->task = nullptr;
        coordinator.queryCurrentDocument(query);
        QElapsedTimer timer;
        timer.start();
        while (!fake->task && timer.elapsed() < 15000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return fake->task.data();
    };

    int answerCount = 0;
    int resetCount = 0;
    Rag::RagAnswer lastAnswer;
    connect(&coordinator, &Rag::RagDocumentCoordinator::answerReady, this,
            [&answerCount, &lastAnswer](const Rag::RagAnswer& answer) {
                ++answerCount;
                lastAnswer = answer;
            });
    connect(&coordinator, &Rag::RagDocumentCoordinator::answerReset, this,
            [&resetCount]() { ++resetCount; });

    QSignalSpy openedA(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(documentA));
    QTRY_COMPARE_WITH_TIMEOUT(openedA.count(), 1, 20000);
    QVERIFY2(waitReady(), "document A was not indexed");

    QSignalSpy openedB(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(documentB));
    QTRY_COMPARE_WITH_TIMEOUT(openedB.count(), 1, 20000);
    QVERIFY2(waitReady(), "document B was not indexed");
    QCOMPARE(model.getDocumentCount(), 2);

    QVERIFY(model.getCurrentFilePath().endsWith(QStringLiteral("beta.pdf")));
    model.switchToDocument(0);
    QVERIFY2(waitReady(), "document A was not restored");

    auto* task = startAnswer(QStringLiteral("alpha"));
    QVERIFY(task);
    QVERIFY(!fake->lastRequest.evidence.isEmpty());

    const QString chunkId = fake->lastRequest.evidence.first().chunkId;
    const int pageStart = fake->lastRequest.evidence.first().pageStart;
    task->finish(QStringLiteral("Answer [[cite:%1]]").arg(chunkId));
    QTRY_COMPARE_WITH_TIMEOUT(answerCount, 1, 5000);
    QCOMPARE(lastAnswer.citations.size(), 1);
    QCOMPARE(lastAnswer.citations.first().chunkId, chunkId);
    QCOMPARE(lastAnswer.citations.first().pageStart, pageStart);
    QVERIFY(!lastAnswer.citations.first().snippet.isEmpty());

    int citationCount = 0;
    Rag::RagEvidence activatedEvidence;
    connect(
        &coordinator, &Rag::RagDocumentCoordinator::citationReady, this,
        [&citationCount, &activatedEvidence](const Rag::RagEvidence& evidence) {
            ++citationCount;
            activatedEvidence = evidence;
        });
    coordinator.activateCitation(chunkId);
    QCOMPARE(citationCount, 1);
    QCOMPARE(activatedEvidence.chunkId, chunkId);
    QVERIFY(!activatedEvidence.locations.isEmpty());

    const int answerCountBeforeSwitch = answerCount;
    task = startAnswer(QStringLiteral("alpha"));
    QVERIFY(task);
    model.switchToDocument(1);
    task->finish(QStringLiteral("stale answer"));
    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
    QCOMPARE(answerCount, answerCountBeforeSwitch);

    model.switchToDocument(0);
    QVERIFY2(waitReady(), "document A was not restored after tab switch");
    const int answerCountBeforeCancel = answerCount;
    const int resetCountBeforeCancel = resetCount;
    task = startAnswer(QStringLiteral("alpha"));
    QVERIFY(task);
    coordinator.cancelAnswer();
    QVERIFY(resetCount > resetCountBeforeCancel);
    task->finish(QStringLiteral("cancelled answer"));
    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
    QCOMPARE(answerCount, answerCountBeforeCancel);

    const int answerCountBeforeClose = answerCount;
    task = startAnswer(QStringLiteral("alpha"));
    QVERIFY(task);
    QVERIFY(model.closeDocument(0));
    task->finish(QStringLiteral("closed document answer"));
    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
    QCOMPARE(answerCount, answerCountBeforeClose);

    // Embedding state is Disabled throughout this fixture; the query path must
    // not attempt to create an embedding provider.
    QCOMPARE(embeddingFactoryCalls, 0);
}

void TestRagCoordinator::clearFailureIsReported() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString invalidDatabase = directory.filePath("database-dir");
    QVERIFY(QDir().mkpath(invalidDatabase));

    Rag::RagDocumentCoordinator coordinator(nullptr, invalidDatabase);
    QSignalSpy failed(&coordinator,
                      &Rag::RagDocumentCoordinator::indexClearFailed);
    QSignalSpy cleared(&coordinator,
                       &Rag::RagDocumentCoordinator::indexCleared);

    coordinator.clearAllIndexes();
    QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 3000);
    QCOMPARE(cleared.count(), 0);
    QVERIFY(!failed.first().first().toString().isEmpty());
}

void TestRagCoordinator::embeddingSettingsFollowModel() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("embed.pdf")),
                 QStringLiteral("alpha evidence for embeddings"));

    DocumentModel model;
    auto embeddingState = std::make_shared<FakeEmbeddingState>();
    Rag::RagSettings settings =
        settingsWith({}, false, QStringLiteral("model-a"));

    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        Rag::RagDocumentCoordinator::ChatProviderFactory{},
        [embeddingState](const Rag::RagEmbeddingIdentity& identity,
                         int) -> std::unique_ptr<Rag::EmbeddingProvider> {
            embeddingState->models.append(identity.model);
            embeddingState->endpoint = identity.endpoint;
            return std::make_unique<FakeEmbeddingProvider>(identity,
                                                           embeddingState);
        },
        settings, {}, fakeEmbeddingHooks());

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };
    auto waitIndex = [&]() {
        return waitFor([&coordinator]() {
            return coordinator.currentSnapshot().isReady();
        });
    };
    auto waitEmbedding = [&](const QString& modelId) {
        return waitFor([&coordinator, &modelId]() {
            const auto snapshot = coordinator.currentSnapshot();
            return snapshot.embeddingState == Rag::RagEmbeddingState::Ready &&
                   snapshot.embeddingIdentity.model == modelId;
        });
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitIndex());
    QVERIFY(waitEmbedding(QStringLiteral("model-a")));

    auto snapshot = coordinator.currentSnapshot();
    QCOMPARE(snapshot.embeddingIdentity.model, QStringLiteral("model-a"));
    QCOMPARE(snapshot.embeddingIdentity.revision,
             QStringLiteral("rev-model-a"));
    QCOMPARE(snapshot.embeddingIdentity.dimension, 3);
    QCOMPARE(embeddingState->endpoint,
             QStringLiteral("http://127.0.0.1:11434"));
    QVERIFY(embeddingState->embedCalls.value(QStringLiteral("model-a")) > 0);
    const int callsForA =
        embeddingState->embedCalls.value(QStringLiteral("model-a"));

    Rag::RagSettings next = settings;
    next.embedModel = QStringLiteral("model-b");
    coordinator.applySettings(next);
    QVERIFY(waitEmbedding(QStringLiteral("model-b")));
    QVERIFY(embeddingState->embedCalls.value(QStringLiteral("model-b")) > 0);

    next.embedModel = QStringLiteral("model-a");
    coordinator.applySettings(next);
    QVERIFY(waitEmbedding(QStringLiteral("model-a")));
    // Switching back reuses the vectors stored for the same resolved identity.
    QCOMPARE(embeddingState->embedCalls.value(QStringLiteral("model-a")),
             callsForA);

    // An endpoint change is part of the identity and must rebuild vectors.
    next.endpoint = QStringLiteral("http://127.0.0.1:11435");
    coordinator.applySettings(next);
    QVERIFY(waitFor([&coordinator]() {
        const auto value = coordinator.currentSnapshot();
        return value.embeddingState == Rag::RagEmbeddingState::Ready &&
               value.embeddingIdentity.endpoint ==
                   QStringLiteral("http://127.0.0.1:11435");
    }));
    QCOMPARE(coordinator.currentSnapshot().embeddingIdentity.model,
             QStringLiteral("model-a"));

    next.embedModel.clear();
    next.embedVersion.clear();
    coordinator.applySettings(next);
    QVERIFY(waitFor([&coordinator]() {
        return coordinator.currentSnapshot().embeddingState ==
               Rag::RagEmbeddingState::Disabled;
    }));
    QVERIFY(coordinator.currentSnapshot().embeddingIdentity.isEmpty());
}

void TestRagCoordinator::chatSettingsKeepAnswerCitations() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("chat.pdf")),
                 QStringLiteral("alpha evidence for chat settings"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagSettings settings = settingsWith(QStringLiteral("fake-chat"), true);

    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settings);

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    int answerCount = 0;
    QString chunkId;
    Rag::RagEvidence citation;
    connect(&coordinator, &Rag::RagDocumentCoordinator::answerReady, this,
            [&answerCount](const Rag::RagAnswer&) { ++answerCount; });

    fake->task = nullptr;
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    QVERIFY(!fake->lastRequest.evidence.isEmpty());
    chunkId = fake->lastRequest.evidence.first().chunkId;
    fake->task->finish(QStringLiteral("Answer [[cite:%1]]").arg(chunkId));
    QTRY_COMPARE_WITH_TIMEOUT(answerCount, 1, 5000);

    int resetCount = 0;
    int citationCount = 0;
    connect(&coordinator, &Rag::RagDocumentCoordinator::answerReset, this,
            [&resetCount]() { ++resetCount; });
    connect(&coordinator, &Rag::RagDocumentCoordinator::citationReady, this,
            [&citationCount](const Rag::RagEvidence& evidence) {
                ++citationCount;
                Q_UNUSED(evidence);
            });

    // A chat-only change keeps the completed answer and its citations.
    Rag::RagSettings next = settings;
    next.chatModel = QStringLiteral("another-chat");
    coordinator.applySettings(next);
    QCOMPARE(resetCount, 0);
    QCOMPARE(coordinator.currentConversationModel()->count(), 1);
    coordinator.activateCitation(chunkId);
    QCOMPARE(citationCount, 1);

    // A chat-only change must not cancel an evidence query already running,
    // and the new query gets an empty conversation context.
    fake->task = nullptr;
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    const int resetAfterQueryStart = resetCount;
    Rag::RagSettings other = next;
    other.chatModel = QStringLiteral("third-chat");
    coordinator.applySettings(other);
    QCOMPARE(resetCount, resetAfterQueryStart);
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    QVERIFY(fake->lastRequest.conversation.isEmpty());
}

void TestRagCoordinator::endpointChangeRestartsActiveEmbedding() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("endpoint.pdf")),
                 QStringLiteral("alpha evidence for endpoint switch"));

    DocumentModel model;
    auto state = std::make_shared<GatedEmbeddingState>();
    Rag::RagSettings settings =
        settingsWith({}, false, QStringLiteral("model-a"));

    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        Rag::RagDocumentCoordinator::ChatProviderFactory{},
        [state](const Rag::RagEmbeddingIdentity& identity,
                int) -> std::unique_ptr<Rag::EmbeddingProvider> {
            return std::make_unique<GatedEmbeddingProvider>(identity, state);
        },
        settings, {}, fakeEmbeddingHooks());

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));
    QVERIFY(waitFor([&state]() {
        QMutexLocker lock(&state->mutex);
        return state->endpoints.size() == 1;
    }));

    Rag::RagSettings next = settings;
    next.endpoint = QStringLiteral("http://127.0.0.1:11435");
    coordinator.applySettings(next);
    state->gate.release();

    QVERIFY(waitFor([&coordinator, &state]() {
        QMutexLocker lock(&state->mutex);
        return coordinator.currentSnapshot().embeddingState ==
                   Rag::RagEmbeddingState::Ready &&
               state->endpoints.contains(
                   QStringLiteral("http://127.0.0.1:11435"));
    }));
    QStringList endpoints;
    {
        QMutexLocker lock(&state->mutex);
        endpoints = state->endpoints;
    }
    QVERIFY(endpoints.first() == QStringLiteral("http://127.0.0.1:11434"));
    QCOMPARE(coordinator.currentSnapshot().embeddingIdentity.model,
             QStringLiteral("model-a"));
}

void TestRagCoordinator::answerDisabledStillReturnsEvidence() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("evidence.pdf")),
                 QStringLiteral("alpha evidence without an answer"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagSettings settings = settingsWith(QStringLiteral("fake-chat"), true);

    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settings);

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    Rag::RagSettings next = settings;
    next.answerEnabled = false;
    coordinator.applySettings(next);

    int evidenceCount = 0;
    connect(&coordinator, &Rag::RagDocumentCoordinator::evidenceReady, this,
            [&evidenceCount](const QVector<Rag::RagEvidence>& evidence) {
                if (!evidence.isEmpty()) {
                    ++evidenceCount;
                }
            });

    fake->task = nullptr;
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitFor([&evidenceCount]() { return evidenceCount == 1; }));
    QVERIFY(fake->task.isNull());
}

void TestRagCoordinator::embeddingFailureKeepsLexicalEvidence() {
    class OverContextEmbedding : public Rag::EmbeddingProvider {
    public:
        Rag::RagEmbeddingIdentity identity() const override {
            return testEmbeddingIdentity(QStringLiteral("fixture"),
                                         QStringLiteral("rev-fixture"), 3);
        }
        QVector<QVector<float>> embed(const QStringList&,
                                      const Rag::RagCancellationToken&,
                                      QString* error) override {
            if (error)
                *error = QStringLiteral(
                    "Embedding request failed (HTTP 400): input length exceeds "
                    "maximum context length");
            return {};
        }
    };

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("embedding-failed.pdf")),
                 QStringLiteral("alpha evidence remains available"));
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr, {},
        [](const Rag::RagEmbeddingIdentity&,
           int) -> std::unique_ptr<Rag::EmbeddingProvider> {
            return std::make_unique<OverContextEmbedding>();
        },
        settingsWith({}, false, QStringLiteral("fixture")), {},
        fakeEmbeddingHooks());

    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(coordinator.currentSnapshot().embeddingState,
                              Rag::RagEmbeddingState::Failed, 20000);
    const auto snapshot = coordinator.currentSnapshot();
    QVERIFY(snapshot.isReady());
    QCOMPARE(snapshot.embeddedChunkCount, 0);
    QVERIFY(snapshot.embeddingError.contains("maximum context length"));

    QVector<Rag::RagEvidence> found;
    connect(&coordinator, &Rag::RagDocumentCoordinator::evidenceReady, this,
            [&found](const QVector<Rag::RagEvidence>& evidence) {
                found = evidence;
            });
    QSignalSpy failed(&coordinator, &Rag::RagDocumentCoordinator::queryFailed);
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QTRY_VERIFY_WITH_TIMEOUT(!found.isEmpty(), 15000);
    QCOMPARE(failed.count(), 0);
    QVERIFY(found.first().text.contains("alpha"));
    QCOMPARE(coordinator.currentSnapshot().embeddingState,
             Rag::RagEmbeddingState::Failed);
    const auto& assessment =
        coordinator.currentConversationModel()->turns().last().assessment;
    QCOMPARE(assessment.bucketKey,
             Rag::RetrievalGating::bucketKey(QStringLiteral("en"), {}, {}));
    QVERIFY(assessment.retrievalSignals.vectorConfigured);
    QVERIFY(!assessment.retrievalSignals.vectorAvailable);
}

void TestRagCoordinator::zeroEvidenceDoesNotGenerateAnswer() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("empty.pdf")),
                 QStringLiteral("alpha evidence for the empty query"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settingsWith(QStringLiteral("fake-chat"), true));

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    bool busy = false;
    connect(&coordinator, &Rag::RagDocumentCoordinator::answerBusyChanged, this,
            [&busy](bool value) { busy = value; });
    QVector<Rag::RagEvidence> lastEvidence;
    connect(&coordinator, &Rag::RagDocumentCoordinator::evidenceReady, this,
            [&lastEvidence](const QVector<Rag::RagEvidence>& evidence) {
                lastEvidence = evidence;
            });

    fake->task = nullptr;
    coordinator.queryCurrentDocument(QStringLiteral("zzzzzznotfound"));
    QVERIFY(waitFor([&busy]() { return !busy; }));
    QVERIFY(lastEvidence.isEmpty());
    QVERIFY(fake->task.isNull());
}

void TestRagCoordinator::retryAnswerUsesLastEvidence() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("retry.pdf")),
                 QStringLiteral("alpha evidence for retrying answers"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settingsWith(QStringLiteral("fake-chat"), true));

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    fake->task = nullptr;
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    QVERIFY(!fake->lastRequest.evidence.isEmpty());
    const QString chunkId = fake->lastRequest.evidence.first().chunkId;

    int failedCount = 0;
    connect(&coordinator, &Rag::RagDocumentCoordinator::answerFailed, this,
            [&failedCount](const QString&) { ++failedCount; });
    fake->task->fail(QStringLiteral("boom"));
    QTRY_COMPARE_WITH_TIMEOUT(failedCount, 1, 5000);

    fake->task = nullptr;
    coordinator.retryAnswer();
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    QCOMPARE(fake->lastRequest.evidence.first().chunkId, chunkId);
}

void TestRagCoordinator::retryQueryRerunsSearch() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("requery.pdf")),
                 QStringLiteral("alpha evidence for retrying queries"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settingsWith(QStringLiteral("fake-chat"), true));

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    fake->task = nullptr;
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));

    fake->task = nullptr;
    coordinator.retryQuery();
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    QVERIFY(!fake->lastRequest.evidence.isEmpty());
}

void TestRagCoordinator::indexProgressAndStats() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("stats.pdf")),
                 QStringLiteral("alpha evidence for index statistics"));

    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")));

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));
    QVERIFY(coordinator.currentSnapshot().totalPages >= 1);

    bool statsReady = false;
    Rag::RagIndexStats stats;
    connect(&coordinator, &Rag::RagDocumentCoordinator::indexStatsReady, this,
            [&statsReady, &stats](const Rag::RagIndexStats& value) {
                stats = value;
                statsReady = true;
            });
    coordinator.requestIndexStats();
    QVERIFY(waitFor([&statsReady]() { return statsReady; }));
    QVERIFY(stats.documentCount >= 1);
    QVERIFY(stats.current.chunkCount > 0);
    QVERIFY(stats.current.textBytes > 0);
    QVERIFY(stats.databaseBytes > 0);
}

void TestRagCoordinator::cacheHitSkipsExtraction() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("cache.pdf")),
                 QStringLiteral("alpha evidence for the cache hit path"));
    const QString databasePath =
        directory.filePath(QStringLiteral("cache.sqlite"));
    const Rag::RagSettings settings = settingsWith(QString(), false);

    QString firstHash;
    int firstChunks = 0;
    int firstPages = 0;
    {
        auto counters = std::make_shared<IndexCounters>();
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr,
                                                {}, {}, settings, {},
                                                indexHooksFor(counters));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(pdf));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY2(waitForReady(&coordinator), "first index did not finish");
        QCOMPARE(counters->identify.load(), 1);
        QCOMPARE(counters->extract.load(), 1);
        firstHash = coordinator.currentSnapshot().key.contentHash;
        firstChunks = coordinator.currentSnapshot().chunkCount;
        firstPages = coordinator.currentSnapshot().totalPages;
        QVERIFY(!firstHash.isEmpty());
        QVERIFY(firstChunks > 0);
        QVERIFY(firstPages > 0);
    }

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settings, {},
                                            indexHooksFor(counters));
    QVector<Rag::RagIndexState> states;
    connect(&coordinator,
            &Rag::RagDocumentCoordinator::currentDocumentStateChanged, this,
            [&states](const Rag::RagDocumentSnapshot& snapshot) {
                states.append(snapshot.state);
            });
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY2(waitForReady(&coordinator), "cached reopen did not finish");

    // The cache must be resolved without Poppler extraction.
    QCOMPARE(counters->identify.load(), 1);
    QCOMPARE(counters->extract.load(), 0);
    const Rag::RagDocumentSnapshot snapshot = coordinator.currentSnapshot();
    QCOMPARE(snapshot.key.contentHash, firstHash);
    QCOMPARE(snapshot.chunkCount, firstChunks);
    QCOMPARE(snapshot.totalPages, firstPages);
    QVERIFY(!states.isEmpty());
    QCOMPARE(states.first(), Rag::RagIndexState::CheckingCache);
    QVERIFY(!states.contains(Rag::RagIndexState::Extracting));
    QVERIFY(!states.contains(Rag::RagIndexState::Chunking));
    QVERIFY(!states.contains(Rag::RagIndexState::Indexing));
}

void TestRagCoordinator::limitedPageCoverageSurvivesCachedReopen() {
    QTemporaryDir directory;
    const QString pdf = directory.filePath("mixed.pdf");
    {
        QPdfWriter writer(pdf);
        QPainter painter(&writer);
        painter.drawText(
            80, 80,
            "A readable page containing enough text for indexed evidence.");
        QVERIFY(writer.newPage());
        painter.end();
    }
    const QString database = directory.filePath("mixed.sqlite");
    const auto settings = settingsWith(QString(), false);
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto counters = std::make_shared<IndexCounters>();
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(&model, database, nullptr, {},
                                                {}, settings, {},
                                                indexHooksFor(counters));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(pdf));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY(waitForReady(&coordinator));
        QCOMPARE(coordinator.currentSnapshot().limitedTextPages,
                 QVector<int>{1});
        QCOMPARE(counters->extract.load(), attempt == 0 ? 1 : 0);
    }
}

void TestRagCoordinator::forceRebuildExtractsWhenCached() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("rebuild.pdf")),
                 QStringLiteral("alpha evidence for forced rebuild"));
    const QString databasePath =
        directory.filePath(QStringLiteral("rebuild.sqlite"));

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settingsWith(QString(), false),
                                            {}, indexHooksFor(counters));

    QVector<Rag::RagIndexState> states;
    connect(&coordinator,
            &Rag::RagDocumentCoordinator::currentDocumentStateChanged, this,
            [&states](const Rag::RagDocumentSnapshot& snapshot) {
                states.append(snapshot.state);
            });
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY2(waitForReady(&coordinator), "first index did not finish");
    QCOMPARE(counters->extract.load(), 1);

    states.clear();
    coordinator.rebuildCurrentDocument();
    QVERIFY2(waitForReady(&coordinator, 30000), "rebuild did not finish");
    // A forced rebuild skips the cache even though the content still matches.
    QCOMPARE(counters->extract.load(), 2);
    QVERIFY(states.contains(Rag::RagIndexState::Extracting));
    QVERIFY(states.contains(Rag::RagIndexState::Chunking));
    QVERIFY(states.contains(Rag::RagIndexState::Indexing));
}

void TestRagCoordinator::sameContentAtNewPathReusesIndex() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString firstPath =
        writePdf(directory.filePath(QStringLiteral("copy-a.pdf")),
                 QStringLiteral("shared evidence for two paths"));
    const QString secondPath = directory.filePath(QStringLiteral("copy-b.pdf"));
    QVERIFY(QFile::copy(firstPath, secondPath));
    const QString databasePath =
        directory.filePath(QStringLiteral("copy.sqlite"));
    const Rag::RagSettings settings = settingsWith(QString(), false);

    QString contentHash;
    QString firstCanonicalPath;
    int chunks = 0;
    {
        auto counters = std::make_shared<IndexCounters>();
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr,
                                                {}, {}, settings, {},
                                                indexHooksFor(counters));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(firstPath));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY(waitForReady(&coordinator));
        contentHash = coordinator.currentSnapshot().key.contentHash;
        firstCanonicalPath = coordinator.currentSnapshot().key.canonicalPath;
        chunks = coordinator.currentSnapshot().chunkCount;
    }

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settings, {},
                                            indexHooksFor(counters));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(secondPath));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForReady(&coordinator));

    QCOMPARE(counters->identify.load(), 1);
    QCOMPARE(counters->extract.load(), 0);
    QCOMPARE(coordinator.currentSnapshot().key.contentHash, contentHash);
    QCOMPARE(coordinator.currentSnapshot().chunkCount, chunks);
    QVERIFY(coordinator.currentSnapshot().key.canonicalPath.endsWith(
        QStringLiteral("copy-b.pdf")));
    QCOMPARE(documentPathCount(databasePath, contentHash), 2);

    Rag::RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    Rag::DocumentKey document;
    document.contentHash = contentHash;
    QVERIFY2(store.removeDocumentPath(firstCanonicalPath, &error),
             qPrintable(error));
    // Content is shared, so removing the first path keeps the second usable.
    QVERIFY(store.containsDocument(document, &error));
}

void TestRagCoordinator::cacheHitRetargetsStalePath() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString firstPath =
        writePdf(directory.filePath(QStringLiteral("retarget-a.pdf")),
                 QStringLiteral("alpha content that will be replaced"));
    const QString secondPath =
        writePdf(directory.filePath(QStringLiteral("retarget-b.pdf")),
                 QStringLiteral("bravo content that is already cached"));
    const QString databasePath =
        directory.filePath(QStringLiteral("retarget.sqlite"));
    const Rag::RagSettings settings = settingsWith(QString(), false);

    QString firstHash;
    QString secondHash;
    {
        auto counters = std::make_shared<IndexCounters>();
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr,
                                                {}, {}, settings, {},
                                                indexHooksFor(counters));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(firstPath));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY(waitForReady(&coordinator));
        firstHash = coordinator.currentSnapshot().key.contentHash;
        QVERIFY(model.openFromFile(secondPath));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 2, 20000);
        QVERIFY(waitForReady(&coordinator));
        secondHash = coordinator.currentSnapshot().key.contentHash;
    }
    QVERIFY(!firstHash.isEmpty());
    QVERIFY(!secondHash.isEmpty());
    QVERIFY(firstHash != secondHash);

    // Replace the first file with the already cached content.
    QVERIFY(QFile::remove(firstPath));
    QVERIFY(QFile::copy(secondPath, firstPath));

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settings, {},
                                            indexHooksFor(counters));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(firstPath));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForReady(&coordinator));

    QCOMPARE(counters->extract.load(), 0);
    QCOMPARE(coordinator.currentSnapshot().key.contentHash, secondHash);
    QCOMPARE(documentPathCount(databasePath, secondHash), 2);

    Rag::RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    // The replaced content lost its only path and was pruned.
    QCOMPARE(store.documentCount(&error), 1);
    Rag::RagIndexStore::CachedDocumentInfo info;
    QVERIFY(store.cachedDocumentInfo(firstHash, &info, &error));
    QVERIFY(!info.found);
}

void TestRagCoordinator::cacheHitFileChangeIsNotRegistered() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("cache-change.pdf")),
                 QStringLiteral("alpha evidence with an unchanged snapshot"));
    const QString databasePath =
        directory.filePath(QStringLiteral("cache-change.sqlite"));
    const Rag::RagSettings settings = settingsWith(QString(), false);

    QString contentHash;
    {
        auto counters = std::make_shared<IndexCounters>();
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr,
                                                {}, {}, settings, {},
                                                indexHooksFor(counters));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(pdf));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY(waitForReady(&coordinator));
        contentHash = coordinator.currentSnapshot().key.contentHash;
    }

    auto counters = std::make_shared<IndexCounters>();
    Rag::RagIndexJobHooks hooks = indexHooksFor(counters);
    hooks.identify = [](const QString& path,
                        const Rag::RagJobContext& context) {
        const Rag::PdfIdentityCheckResult identity =
            Rag::PdfTextExtractor::identifyFile(path, context);
        // Mutate after the hash but before the cache lookup.
        QFile file(path);
        if (file.open(QIODevice::Append)) {
            file.write("x");
        }
        return identity;
    };
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settings, {}, hooks);
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.state == Rag::RagIndexState::Failed ||
                   snapshot.isReady();
        },
        30000));

    QCOMPARE(counters->extract.load(), 0);
    QCOMPARE(coordinator.currentSnapshot().state, Rag::RagIndexState::Failed);
    QCOMPARE(coordinator.currentSnapshot().failureReason,
             Rag::RagIndexFailureReason::FileChanged);
    // The stale content stays indexed but must not gain the changed path.
    QCOMPARE(documentPathCount(databasePath, contentHash), 1);
}

void TestRagCoordinator::missingFtsRowsRebuilds() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("fts.pdf")),
                 QStringLiteral("alpha evidence for a searchable cache"));
    const QString databasePath =
        directory.filePath(QStringLiteral("fts.sqlite"));
    const Rag::RagSettings settings = settingsWith(QString(), false);

    QString contentHash;
    int chunks = 0;
    {
        auto counters = std::make_shared<IndexCounters>();
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr,
                                                {}, {}, settings, {},
                                                indexHooksFor(counters));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(pdf));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY(waitForReady(&coordinator));
        contentHash = coordinator.currentSnapshot().key.contentHash;
        chunks = coordinator.currentSnapshot().chunkCount;
        QVERIFY(chunks > 0);
    }
    runSql(databasePath,
           QStringLiteral("DELETE FROM chunks_fts WHERE document_hash = ?"),
           contentHash);

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settings, {},
                                            indexHooksFor(counters));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForReady(&coordinator, 30000));

    QCOMPARE(counters->extract.load(), 1);
    Rag::RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    Rag::RagIndexStore::CachedDocumentInfo info;
    QVERIFY(store.cachedDocumentInfo(contentHash, &info, &error));
    QVERIFY(info.found);
    QCOMPARE(info.ftsChunkCount, chunks);
}

void TestRagCoordinator::changedContentWithSameSizeAndMtimeRebuilds() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("changed.pdf")),
                 QStringLiteral("alpha evidence for the cache change test"));
    const QString databasePath =
        directory.filePath(QStringLiteral("changed.sqlite"));
    const Rag::RagSettings settings = settingsWith(QString(), false);

    QString oldHash;
    {
        auto counters = std::make_shared<IndexCounters>();
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr,
                                                {}, {}, settings, {},
                                                indexHooksFor(counters));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(pdf));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY(waitForReady(&coordinator));
        oldHash = coordinator.currentSnapshot().key.contentHash;
    }

    const qint64 originalSize = QFileInfo(pdf).size();
    const QDateTime originalModified = QFileInfo(pdf).lastModified();

    // A valid but different PDF, padded to the exact original byte size.
    const QString replacement =
        directory.filePath(QStringLiteral("replacement.pdf"));
    writePdf(replacement, QStringLiteral("bravo"));
    {
        QFile file(replacement);
        QVERIFY(file.open(QIODevice::Append));
        const qint64 current = file.size();
        QVERIFY(current < originalSize);
        QCOMPARE(file.write("%"), qint64(1));
        file.write(QByteArray(originalSize - current - 1, 'A'));
        file.close();
    }
    QCOMPARE(QFileInfo(replacement).size(), originalSize);
    QVERIFY(QFile::remove(pdf));
    QVERIFY(QFile::rename(replacement, pdf));
    {
        QFile target(pdf);
        QVERIFY(target.open(QIODevice::ReadWrite));
        QVERIFY(target.setFileTime(originalModified,
                                   QFileDevice::FileModificationTime));
        target.close();
    }
    QCOMPARE(QFileInfo(pdf).size(), originalSize);
    QCOMPARE(QFileInfo(pdf).lastModified(), originalModified);

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settings, {},
                                            indexHooksFor(counters));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.isReady() ||
                   snapshot.state == Rag::RagIndexState::Failed ||
                   snapshot.state == Rag::RagIndexState::Unsupported;
        },
        30000));

    // The hash changed even though size and mtime were preserved.
    QCOMPARE(counters->identify.load(), 1);
    QCOMPARE(counters->extract.load(), 1);
    QVERIFY(coordinator.currentSnapshot().isReady());
    QVERIFY(coordinator.currentSnapshot().key.contentHash != oldHash);
}

void TestRagCoordinator::policyMismatchRebuilds() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("policy.pdf")),
                 QStringLiteral("alpha evidence for a stale chunker policy"));
    const QString databasePath =
        directory.filePath(QStringLiteral("policy.sqlite"));
    const Rag::RagSettings settings = settingsWith(QString(), false);

    QString contentHash;
    {
        auto counters = std::make_shared<IndexCounters>();
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr,
                                                {}, {}, settings, {},
                                                indexHooksFor(counters));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(pdf));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY(waitForReady(&coordinator));
        contentHash = coordinator.currentSnapshot().key.contentHash;
    }
    runSql(databasePath,
           QStringLiteral("UPDATE documents SET chunker_policy = 'stale' "
                          "WHERE document_hash = ?"),
           contentHash);

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settings, {},
                                            indexHooksFor(counters));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForReady(&coordinator, 30000));

    QCOMPARE(counters->extract.load(), 1);
    QCOMPARE(coordinator.currentSnapshot().key.contentHash, contentHash);
}

void TestRagCoordinator::extractorPolicyMismatchRebuilds() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("extractor-policy.pdf")),
                 QStringLiteral("alpha evidence for a stale extractor policy"));
    const QString databasePath =
        directory.filePath(QStringLiteral("extractor-policy.sqlite"));
    const Rag::RagSettings settings = settingsWith(QString(), false);

    QString contentHash;
    {
        auto counters = std::make_shared<IndexCounters>();
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr,
                                                {}, {}, settings, {},
                                                indexHooksFor(counters));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(pdf));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY(waitForReady(&coordinator));
        contentHash = coordinator.currentSnapshot().key.contentHash;
    }
    runSql(databasePath,
           QStringLiteral("UPDATE documents SET extractor_policy = 'stale' "
                          "WHERE document_hash = ?"),
           contentHash);

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settings, {},
                                            indexHooksFor(counters));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForReady(&coordinator, 30000));

    QCOMPARE(counters->extract.load(), 1);
    QCOMPARE(coordinator.currentSnapshot().key.contentHash, contentHash);
}

void TestRagCoordinator::incompleteCacheRebuilds() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("incomplete.pdf")),
                 QStringLiteral("alpha evidence for an incomplete cache"));
    const QString databasePath =
        directory.filePath(QStringLiteral("incomplete.sqlite"));
    const Rag::RagSettings settings = settingsWith(QString(), false);

    QString contentHash;
    int chunks = 0;
    {
        auto counters = std::make_shared<IndexCounters>();
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr,
                                                {}, {}, settings, {},
                                                indexHooksFor(counters));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(pdf));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY(waitForReady(&coordinator));
        contentHash = coordinator.currentSnapshot().key.contentHash;
        chunks = coordinator.currentSnapshot().chunkCount;
        QVERIFY(chunks > 0);
    }
    runSql(databasePath,
           QStringLiteral("DELETE FROM chunks WHERE document_hash = ?"),
           contentHash);

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settings, {},
                                            indexHooksFor(counters));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForReady(&coordinator, 30000));

    // A documents row without chunks is not a cache hit.
    QCOMPARE(counters->extract.load(), 1);
    QCOMPARE(coordinator.currentSnapshot().chunkCount, chunks);
}

void TestRagCoordinator::databaseFailureIsNotCacheMiss() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("database.pdf")),
                 QStringLiteral("alpha evidence for a database failure"));
    // A directory at the database path makes SQLite refuse to open it.
    const QString databasePath =
        directory.filePath(QStringLiteral("not-a-database"));
    QVERIFY(QDir().mkpath(databasePath));

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settingsWith(QString(), false),
                                            {}, indexHooksFor(counters));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.state == Rag::RagIndexState::Failed ||
                   snapshot.state == Rag::RagIndexState::Unsupported;
        },
        30000));

    QCOMPARE(coordinator.currentSnapshot().state, Rag::RagIndexState::Failed);
    QCOMPARE(coordinator.currentSnapshot().failureReason,
             Rag::RagIndexFailureReason::Database);
    QCOMPARE(counters->identify.load(), 1);
    // Database errors must stop the task before extraction.
    QCOMPARE(counters->extract.load(), 0);
}

void TestRagCoordinator::cancelledIdentitySkipsExtraction() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("cancel-identity.pdf")),
                 QStringLiteral("alpha evidence cancelled during identity"));
    const QString databasePath =
        directory.filePath(QStringLiteral("cancel-identity.sqlite"));

    auto counters = std::make_shared<IndexCounters>();
    Rag::RagIndexJobHooks hooks = indexHooksFor(counters);
    hooks.identify = [counters](const QString& path,
                                const Rag::RagJobContext& context) {
        ++counters->identify;
        const Rag::PdfIdentityCheckResult identity =
            Rag::PdfTextExtractor::identifyFile(path, context);
        context.cancellation.cancel();
        return identity;
    };

    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settingsWith(QString(), false),
                                            {}, hooks);
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.state == Rag::RagIndexState::Cancelled ||
                   snapshot.state == Rag::RagIndexState::Failed;
        },
        30000));

    QCOMPARE(coordinator.currentSnapshot().state,
             Rag::RagIndexState::Cancelled);
    QCOMPARE(counters->extract.load(), 0);
    QVERIFY(!QFileInfo::exists(databasePath));
}

void TestRagCoordinator::fileChangeDuringExtractionKeepsOldIndex() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("changing.pdf")),
                 QStringLiteral("alpha evidence for a changing file"));
    const QString databasePath =
        directory.filePath(QStringLiteral("changing.sqlite"));

    auto counters = std::make_shared<IndexCounters>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settingsWith(QString(), false),
                                            {}, indexHooksFor(counters));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForReady(&coordinator));
    const QString oldHash = coordinator.currentSnapshot().key.contentHash;
    const int oldChunks = coordinator.currentSnapshot().chunkCount;
    QVERIFY(oldChunks > 0);

    counters->mutateAfterExtract.store(true);
    coordinator.rebuildCurrentDocument();
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.state == Rag::RagIndexState::Failed ||
                   snapshot.isReady();
        },
        30000));

    QCOMPARE(counters->extract.load(), 2);
    QCOMPARE(coordinator.currentSnapshot().state, Rag::RagIndexState::Failed);
    QCOMPARE(coordinator.currentSnapshot().failureReason,
             Rag::RagIndexFailureReason::FileChanged);

    // The failed rebuild must leave the previous index intact.
    Rag::RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    Rag::DocumentKey document;
    document.contentHash = oldHash;
    QVERIFY(store.containsDocument(document, &error));
    QCOMPARE(store.documentChunkCount(document, &error), oldChunks);
}

void TestRagCoordinator::clearDuringIndexingDropsOldWrite() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdfA =
        writePdf(directory.filePath(QStringLiteral("clear-a.pdf")),
                 QStringLiteral("alpha evidence survives the clear"));
    const QString pdfB =
        writePdf(directory.filePath(QStringLiteral("clear-b.pdf")),
                 QStringLiteral("bravo evidence must not come back"));
    const QString databasePath =
        directory.filePath(QStringLiteral("clear.sqlite"));

    auto counters = std::make_shared<IndexCounters>();
    QSemaphore extractionEntered;
    QSemaphore extractionRelease;
    QSemaphore extractionFinished;
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(&model, databasePath, nullptr, {},
                                            {}, settingsWith(QString(), false),
                                            {}, indexHooksFor(counters));

    QHash<QString, Rag::RagDocumentSnapshot> states;
    connect(&coordinator, &Rag::RagDocumentCoordinator::documentStateChanged,
            this, [&states](const Rag::RagDocumentSnapshot& snapshot) {
                states.insert(snapshot.filePath, snapshot);
            });

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdfA));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForReady(&coordinator, 30000));
    QVERIFY(model.openFromFile(pdfB));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 2, 20000);
    QVERIFY(waitForReady(&coordinator, 30000));

    const QString hashB = coordinator.currentSnapshot().key.contentHash;
    const QString pathB = coordinator.currentSnapshot().key.canonicalPath;
    QVERIFY(!hashB.isEmpty());

    counters->blockedPath = pathB;
    counters->extractionEntered = &extractionEntered;
    counters->extractionRelease = &extractionRelease;
    counters->blockedExtractionFinished = &extractionFinished;
    counters->blockExtraction.store(true);
    coordinator.rebuildCurrentDocument();
    QVERIFY2(extractionEntered.tryAcquire(1, 30000),
             "blocked extraction never started");

    // Switch away, clear every index, then let the old task continue.
    model.switchToDocument(0);
    QSignalSpy cleared(&coordinator,
                       &Rag::RagDocumentCoordinator::indexCleared);
    coordinator.clearAllIndexes();
    QVERIFY2(cleared.wait(30000), "clear did not finish");
    extractionRelease.release(1);
    QVERIFY2(extractionFinished.tryAcquire(1, 30000),
             "blocked extraction never returned");
    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);

    // The current document is rebuilt after a clear; the old B task must not
    // add its path back.
    QVERIFY(waitForReady(&coordinator, 30000));
    Rag::RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    Rag::RagIndexStore::CachedDocumentInfo info;
    QVERIFY(store.cachedDocumentInfo(hashB, &info, &error));
    QVERIFY(!info.found);
    QCOMPARE(states.value(pathB).state, Rag::RagIndexState::NotIndexed);
}

void TestRagCoordinator::embeddingResolutionFailureKeepsLexicalEvidence() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("resolve-failed.pdf")),
                 QStringLiteral("alpha evidence without a model identity"));
    const QString databasePath =
        directory.filePath(QStringLiteral("resolve-failed.sqlite"));

    auto resolver = std::make_shared<ResolverState>();
    resolver->fail = true;
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(
        &model, databasePath, nullptr, {}, {},
        settingsWith({}, false, QStringLiteral("model-a")), {},
        mutableEmbeddingHooks(resolver));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.isReady() &&
                   snapshot.embeddingState == Rag::RagEmbeddingState::Failed;
        },
        30000));
    QVERIFY(coordinator.currentSnapshot().embeddingError.contains(
        QStringLiteral("service unavailable")));
    QVERIFY(!coordinator.currentSnapshot().embeddingIdentity.isResolved());

    bool evidenceReceived = false;
    int nonZeroVectorScores = 0;
    connect(&coordinator, &Rag::RagDocumentCoordinator::evidenceReady, this,
            [&evidenceReceived,
             &nonZeroVectorScores](const QVector<Rag::RagEvidence>& evidence) {
                if (evidence.isEmpty()) {
                    return;
                }
                evidenceReceived = true;
                for (const auto& item : evidence) {
                    if (item.vectorScore > 0.0) {
                        ++nonZeroVectorScores;
                    }
                }
            });
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitForSnapshot(
        &coordinator,
        [&evidenceReceived](const Rag::RagDocumentSnapshot&) {
            return evidenceReceived;
        },
        30000));
    QCOMPARE(nonZeroVectorScores, 0);
}

void TestRagCoordinator::embeddingDigestChangeRebuildsVectors() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("digest.pdf")),
                 QStringLiteral("alpha evidence for embedding digest"));
    const QString databasePath =
        directory.filePath(QStringLiteral("digest.sqlite"));
    const Rag::RagSettings settings =
        settingsWith({}, false, QStringLiteral("model-a"));

    auto resolver = std::make_shared<ResolverState>();
    auto firstState = std::make_shared<FakeEmbeddingState>();
    {
        DocumentModel model;
        Rag::RagDocumentCoordinator coordinator(
            &model, databasePath, nullptr, {},
            [firstState](const Rag::RagEmbeddingIdentity& identity,
                         int) -> std::unique_ptr<Rag::EmbeddingProvider> {
                return std::make_unique<FakeEmbeddingProvider>(identity,
                                                               firstState);
            },
            settings, {}, mutableEmbeddingHooks(resolver));
        QSignalSpy opened(&model, &DocumentModel::documentOpened);
        QVERIFY(model.openFromFile(pdf));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
        QVERIFY(waitForSnapshot(
            &coordinator,
            [](const Rag::RagDocumentSnapshot& snapshot) {
                return snapshot.embeddingState == Rag::RagEmbeddingState::Ready;
            },
            30000));
        QCOMPARE(coordinator.currentSnapshot().embeddingIdentity.revision,
                 QStringLiteral("rev-1"));
        QVERIFY(firstState->embedCalls.value(QStringLiteral("model-a")) > 0);
    }

    resolver->revision = QStringLiteral("rev-2");
    auto secondState = std::make_shared<FakeEmbeddingState>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(
        &model, databasePath, nullptr, {},
        [secondState](const Rag::RagEmbeddingIdentity& identity,
                      int) -> std::unique_ptr<Rag::EmbeddingProvider> {
            return std::make_unique<FakeEmbeddingProvider>(identity,
                                                           secondState);
        },
        settings, {}, mutableEmbeddingHooks(resolver));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.embeddingState == Rag::RagEmbeddingState::Ready;
        },
        30000));
    QCOMPARE(coordinator.currentSnapshot().embeddingIdentity.revision,
             QStringLiteral("rev-2"));
    // The new digest starts a new vector set instead of reusing rev-1.
    QVERIFY(secondState->embedCalls.value(QStringLiteral("model-a")) > 0);

    Rag::RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    Rag::DocumentKey document;
    document.contentHash = coordinator.currentSnapshot().key.contentHash;
    const Rag::RagEmbeddingIdentity oldIdentity = testEmbeddingIdentity(
        QStringLiteral("model-a"), QStringLiteral("rev-1"), 3,
        Rag::RagSettings::defaultEndpoint());
    const Rag::RagEmbeddingIdentity newIdentity = testEmbeddingIdentity(
        QStringLiteral("model-a"), QStringLiteral("rev-2"), 3,
        Rag::RagSettings::defaultEndpoint());
    QVERIFY(store.vectorCount(document, oldIdentity, &error) > 0);
    QVERIFY(store.vectorCount(document, newIdentity, &error) > 0);
}

void TestRagCoordinator::embeddingModelChangeDuringBuildFails() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("mid-build.pdf")),
                 QStringLiteral("alpha evidence for a changing model"));
    const QString databasePath =
        directory.filePath(QStringLiteral("mid-build.sqlite"));

    auto resolver = std::make_shared<ResolverState>();
    resolver->updateAfterFirst = true;
    auto embeddingState = std::make_shared<FakeEmbeddingState>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(
        &model, databasePath, nullptr, {},
        [embeddingState](const Rag::RagEmbeddingIdentity& identity,
                         int) -> std::unique_ptr<Rag::EmbeddingProvider> {
            return std::make_unique<FakeEmbeddingProvider>(identity,
                                                           embeddingState);
        },
        settingsWith({}, false, QStringLiteral("model-a")), {},
        mutableEmbeddingHooks(resolver));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.embeddingState == Rag::RagEmbeddingState::Failed ||
                   snapshot.embeddingState == Rag::RagEmbeddingState::Ready;
        },
        30000));
    QCOMPARE(coordinator.currentSnapshot().embeddingState,
             Rag::RagEmbeddingState::Failed);
    QVERIFY(coordinator.currentSnapshot().embeddingError.contains(
        QStringLiteral("模型在生成期间已更新")));
    QVERIFY(!coordinator.currentSnapshot().embeddingIdentity.isResolved());

    Rag::RagIndexStore store;
    QString storeError;
    QVERIFY2(store.open(databasePath, &storeError), qPrintable(storeError));
    const Rag::RagEmbeddingIdentity started = testEmbeddingIdentity(
        QStringLiteral("model-a"), QStringLiteral("rev-1"), 3,
        Rag::RagSettings::defaultEndpoint());
    Rag::RagIndexStore::PublishedVectorInfo published;
    QVERIFY(store.publishedVectorInfo(coordinator.currentSnapshot().key,
                                      started, &published, &storeError));
    QVERIFY(!published.found);
}

void TestRagCoordinator::queryFallsBackWhenIdentityChanges() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("query-change.pdf")),
                 QStringLiteral("alpha evidence for a changed query model"));
    const QString databasePath =
        directory.filePath(QStringLiteral("query-change.sqlite"));

    auto resolver = std::make_shared<ResolverState>();
    auto embeddingState = std::make_shared<FakeEmbeddingState>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(
        &model, databasePath, nullptr, {},
        [embeddingState](const Rag::RagEmbeddingIdentity& identity,
                         int) -> std::unique_ptr<Rag::EmbeddingProvider> {
            return std::make_unique<FakeEmbeddingProvider>(identity,
                                                           embeddingState);
        },
        settingsWith({}, false, QStringLiteral("model-a")), {},
        mutableEmbeddingHooks(resolver));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.embeddingState == Rag::RagEmbeddingState::Ready;
        },
        30000));
    const int embedCallsBefore =
        embeddingState->embedCalls.value(QStringLiteral("model-a"));

    // The cached document vectors belong to rev-1, but the service now reports
    // rev-2. The query must use lexical evidence only.
    resolver->revision = QStringLiteral("rev-2");
    bool evidenceReceived = false;
    int vectorScoreCount = 0;
    connect(&coordinator, &Rag::RagDocumentCoordinator::evidenceReady, this,
            [&evidenceReceived,
             &vectorScoreCount](const QVector<Rag::RagEvidence>& evidence) {
                evidenceReceived = true;
                for (const auto& item : evidence) {
                    if (item.vectorScore > 0.0) {
                        ++vectorScoreCount;
                    }
                }
            });
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitForSnapshot(
        &coordinator,
        [&evidenceReceived](const Rag::RagDocumentSnapshot&) {
            return evidenceReceived;
        },
        30000));
    QCOMPARE(embeddingState->embedCalls.value(QStringLiteral("model-a")),
             embedCallsBefore);
    QCOMPARE(vectorScoreCount, 0);
}

void TestRagCoordinator::queryDiscardsVectorsChangedDuringEmbedding() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("query-mid.pdf")),
                 QStringLiteral("alpha evidence for a mid-query model change"));
    const QString databasePath =
        directory.filePath(QStringLiteral("query-mid.sqlite"));

    auto resolver = std::make_shared<ResolverState>();
    auto embeddingState = std::make_shared<FakeEmbeddingState>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(
        &model, databasePath, nullptr, {},
        [embeddingState](const Rag::RagEmbeddingIdentity& identity,
                         int) -> std::unique_ptr<Rag::EmbeddingProvider> {
            return std::make_unique<FakeEmbeddingProvider>(identity,
                                                           embeddingState);
        },
        settingsWith({}, false, QStringLiteral("model-a")), {},
        mutableEmbeddingHooks(resolver));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.embeddingState == Rag::RagEmbeddingState::Ready;
        },
        30000));

    // Build used calls 1 (resolve) and 2 (confirm). The query's preliminary
    // resolution is call 3 (rev-1), its post-embedding confirmation call 4
    // (rev-2), so the vector contribution must be discarded.
    resolver->changeAtCall = 4;
    const int embedCallsBefore =
        embeddingState->embedCalls.value(QStringLiteral("model-a"));
    bool evidenceReceived = false;
    int nonZeroVectorScores = 0;
    connect(&coordinator, &Rag::RagDocumentCoordinator::evidenceReady, this,
            [&evidenceReceived,
             &nonZeroVectorScores](const QVector<Rag::RagEvidence>& evidence) {
                if (evidence.isEmpty()) {
                    return;
                }
                evidenceReceived = true;
                for (const auto& item : evidence) {
                    if (item.vectorScore > 0.0) {
                        ++nonZeroVectorScores;
                    }
                }
            });
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitForSnapshot(
        &coordinator,
        [&evidenceReceived](const Rag::RagDocumentSnapshot&) {
            return evidenceReceived;
        },
        30000));
    QCOMPARE(embeddingState->embedCalls.value(QStringLiteral("model-a")),
             embedCallsBefore + 1);
    QCOMPARE(resolver->calls, 4);
    QCOMPARE(nonZeroVectorScores, 0);
}

void TestRagCoordinator::chatModelChangeKeepsEmbedding() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("chat-only.pdf")),
                 QStringLiteral("alpha evidence for chat settings"));
    const QString databasePath =
        directory.filePath(QStringLiteral("chat-only.sqlite"));
    Rag::RagSettings settings =
        settingsWith({}, false, QStringLiteral("model-a"));

    auto resolver = std::make_shared<ResolverState>();
    auto embeddingState = std::make_shared<FakeEmbeddingState>();
    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(
        &model, databasePath, nullptr, {},
        [embeddingState](const Rag::RagEmbeddingIdentity& identity,
                         int) -> std::unique_ptr<Rag::EmbeddingProvider> {
            return std::make_unique<FakeEmbeddingProvider>(identity,
                                                           embeddingState);
        },
        settings, {}, mutableEmbeddingHooks(resolver));
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitForSnapshot(
        &coordinator,
        [](const Rag::RagDocumentSnapshot& snapshot) {
            return snapshot.embeddingState == Rag::RagEmbeddingState::Ready;
        },
        30000));
    const int embedCalls =
        embeddingState->embedCalls.value(QStringLiteral("model-a"));

    settings.chatModel = QStringLiteral("another-chat");
    settings.answerEnabled = true;
    coordinator.applySettings(settings);
    QTest::qWait(200);
    QCOMPARE(coordinator.currentSnapshot().embeddingState,
             Rag::RagEmbeddingState::Ready);
    QCOMPARE(coordinator.currentSnapshot().embeddingIdentity.revision,
             QStringLiteral("rev-1"));
    QCOMPARE(embeddingState->embedCalls.value(QStringLiteral("model-a")),
             embedCalls);
}

void TestRagCoordinator::deleteCurrentDocumentIndex() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("delete.pdf")),
                 QStringLiteral("alpha evidence for deleting the index"));

    DocumentModel model;
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")));

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    bool deleted = false;
    QString deleteError;
    connect(&coordinator, &Rag::RagDocumentCoordinator::documentIndexDeleted,
            this, [&deleted]() { deleted = true; });
    connect(&coordinator,
            &Rag::RagDocumentCoordinator::documentIndexDeleteFailed, this,
            [&deleteError](const QString& error) { deleteError = error; });

    coordinator.deleteCurrentDocumentIndex();
    QVERIFY(waitFor([&deleted, &deleteError]() {
        return deleted || !deleteError.isEmpty();
    }));
    QVERIFY2(deleteError.isEmpty(), qPrintable(deleteError));
    QVERIFY(deleted);
    QCOMPARE(coordinator.currentSnapshot().state,
             Rag::RagIndexState::NotIndexed);
    QCOMPARE(coordinator.currentSnapshot().chunkCount, 0);
}

void TestRagCoordinator::conversationHistoryOnlyUsesCompletedTurns() {
    Rag::RagConversationTurn ready;
    ready.id = QStringLiteral("ready");
    ready.state = Rag::RagTurnState::Ready;
    ready.question = QStringLiteral("question");
    ready.answerText = QStringLiteral("answer");

    Rag::RagConversationTurn failed;
    failed.id = QStringLiteral("failed");
    failed.state = Rag::RagTurnState::Failed;
    failed.question = QStringLiteral("failed question");
    failed.answerText = QStringLiteral("failed answer");

    Rag::RagConversationTurn generating;
    generating.id = QStringLiteral("generating");
    generating.state = Rag::RagTurnState::Generating;
    generating.question = QStringLiteral("generating question");
    generating.answerText = QStringLiteral("partial");

    const QStringList history =
        Rag::conversationFromTurns({ready, failed, generating});
    QCOMPARE(history, (QStringList{QStringLiteral("question"),
                                   QStringLiteral("answer")}));
}

void TestRagCoordinator::conversationModelNotifications() {
    Rag::RagConversationModel model;
    QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);

    Rag::RagConversationTurn first;
    first.id = QStringLiteral("first");
    first.question = QStringLiteral("q1");
    QCOMPARE(model.appendTurn(first), 0);
    QCOMPARE(inserted.count(), 1);

    model.appendAnswerDelta(QStringLiteral("first"), QStringLiteral("hello"));
    QCOMPARE(model.turn(QStringLiteral("first"))->answerText,
             QStringLiteral("hello"));
    QVERIFY(changed.count() >= 1);

    Rag::RagConversationTurn second;
    second.id = QStringLiteral("second");
    second.question = QStringLiteral("q2");
    model.appendTurn(second);
    QCOMPARE(model.count(), 2);

    model.truncateAfter(0);
    QCOMPARE(model.count(), 1);
    QCOMPARE(removed.count(), 1);
    QCOMPARE(model.turns().first().id, QStringLiteral("first"));

    model.clear();
    QVERIFY(model.isEmpty());

    for (int i = 0; i < 25; ++i) {
        Rag::RagConversationTurn turn;
        turn.id = QStringLiteral("cap-%1").arg(i);
        turn.question = QStringLiteral("q");
        model.appendTurn(turn);
    }
    QCOMPARE(model.count(), 20);
    QCOMPARE(model.turns().first().id, QStringLiteral("cap-5"));
    model.clear();
}

void TestRagCoordinator::regenerateRejectsStaleGeneration() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("stale.pdf")),
                 QStringLiteral("alpha evidence for stale generation"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settingsWith(QStringLiteral("fake-chat"), true));

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    fake->task = nullptr;
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    const QString chunkId = fake->lastRequest.evidence.first().chunkId;
    fake->task->finish(QStringLiteral("first [[cite:%1]]").arg(chunkId));
    QVERIFY(waitFor([&coordinator]() {
        const auto* conversation = coordinator.currentConversationModel();
        return conversation && !conversation->isEmpty() &&
               conversation->turns().last().state == Rag::RagTurnState::Ready;
    }));
    const auto* conversation = coordinator.currentConversationModel();
    QVERIFY(conversation);
    const QString turnId = conversation->turns().last().id;

    fake->task = nullptr;
    coordinator.regenerateTurn(turnId);
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    QPointer<FakeChatTask> stale = fake->task;

    fake->task = nullptr;
    coordinator.regenerateTurn(turnId);
    // Deliver the old callback while the replacement request is preparing,
    // before deferred deletion destroys the cancelled task.
    QVERIFY(stale);
    stale->fail(QStringLiteral("stale failure"));
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);

    const auto* current = coordinator.currentConversationModel();
    QVERIFY(current);
    QCOMPARE(current->turn(turnId)->state, Rag::RagTurnState::Generating);
    QCOMPARE(current->turn(turnId)->answerText, QString());

    fake->task->finish(QStringLiteral("second"));
    QVERIFY(waitFor([&coordinator, &turnId]() {
        const auto* conversation = coordinator.currentConversationModel();
        const auto* turn = conversation ? conversation->turn(turnId) : nullptr;
        return turn && turn->state == Rag::RagTurnState::Ready;
    }));
    QCOMPARE(coordinator.currentConversationModel()->turn(turnId)->answerText,
             QStringLiteral("second"));
}

void TestRagCoordinator::conversationIsPerDocument() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString documentA =
        writePdf(directory.filePath(QStringLiteral("conv-a.pdf")),
                 QStringLiteral("alpha evidence for document a"));
    const QString documentB =
        writePdf(directory.filePath(QStringLiteral("conv-b.pdf")),
                 QStringLiteral("beta evidence for document b"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settingsWith(QStringLiteral("fake-chat"), true));

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };
    auto waitReady = [&coordinator, &waitFor]() {
        return waitFor([&coordinator]() {
            return coordinator.currentSnapshot().isReady();
        });
    };
    auto askAndFinish = [&coordinator, &fake, &waitFor](const QString& query) {
        fake->task = nullptr;
        coordinator.queryCurrentDocument(query);
        if (!waitFor([&fake]() { return !fake->task.isNull(); })) {
            return false;
        }
        fake->task->finish(QStringLiteral("answer"));
        return waitFor([&coordinator]() {
            const auto* conversation = coordinator.currentConversationModel();
            return conversation && !conversation->isEmpty() &&
                   conversation->turns().last().state ==
                       Rag::RagTurnState::Ready;
        });
    };

    QSignalSpy openedA(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(documentA));
    QTRY_COMPARE_WITH_TIMEOUT(openedA.count(), 1, 20000);
    QVERIFY(waitReady());
    QVERIFY(askAndFinish(QStringLiteral("alpha")));

    QSignalSpy openedB(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(documentB));
    QTRY_COMPARE_WITH_TIMEOUT(openedB.count(), 1, 20000);
    QVERIFY(waitReady());
    QVERIFY(askAndFinish(QStringLiteral("beta")));

    model.switchToDocument(0);
    QVERIFY(waitFor([&coordinator]() {
        return coordinator.currentConversationModel() != nullptr;
    }));
    QCOMPARE(coordinator.currentConversationModel()->count(), 1);
    QCOMPARE(coordinator.currentConversationModel()->turns().first().question,
             QStringLiteral("alpha"));

    model.switchToDocument(1);
    QVERIFY(waitFor([&coordinator]() {
        return coordinator.currentConversationModel() != nullptr;
    }));
    QCOMPARE(coordinator.currentConversationModel()->count(), 1);
    QCOMPARE(coordinator.currentConversationModel()->turns().first().question,
             QStringLiteral("beta"));

    coordinator.clearConversation();
    QVERIFY(coordinator.currentConversationModel()->isEmpty());
}

void TestRagCoordinator::historyEpochFiltersTurns() {
    Rag::RagConversationTurn first;
    first.id = QStringLiteral("t1");
    first.historyEpoch = 1;
    first.state = Rag::RagTurnState::Ready;
    first.question = QStringLiteral("q1");
    first.answerText = QStringLiteral("a1");

    Rag::RagConversationTurn second = first;
    second.id = QStringLiteral("t2");

    Rag::RagConversationTurn third = first;
    third.id = QStringLiteral("t3");
    third.historyEpoch = 2;
    third.question = QStringLiteral("q3");
    third.answerText = QStringLiteral("a3");

    Rag::RagConversationTurn current = first;
    current.id = QStringLiteral("current");
    current.historyEpoch = 2;

    const QVector<Rag::RagConversationTurn> turns{first, second, third,
                                                  current};
    QCOMPARE(Rag::historyForPrompt(turns, 2, current.id),
             (QStringList{QStringLiteral("q3"), QStringLiteral("a3")}));
    QCOMPARE(Rag::historyForPrompt(turns, 1, second.id),
             (QStringList{QStringLiteral("q1"), QStringLiteral("a1")}));
    QVERIFY(
        Rag::historyForPrompt(turns, 2, QStringLiteral("missing")).isEmpty());
}

void TestRagCoordinator::retryQueryAfterRegenerateCompletes() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("requery-generation.pdf")),
                 QStringLiteral("alpha evidence for requery generation"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settingsWith(QStringLiteral("fake-chat"), true));

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    fake->task = nullptr;
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    const QString turnId =
        coordinator.currentConversationModel()->turns().last().id;
    fake->task->finish(QStringLiteral("first"));
    QVERIFY(waitFor([&coordinator, &turnId]() {
        const auto* conversation = coordinator.currentConversationModel();
        const auto* turn = conversation ? conversation->turn(turnId) : nullptr;
        return turn && turn->state == Rag::RagTurnState::Ready;
    }));

    fake->task = nullptr;
    coordinator.regenerateTurn(turnId);
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    fake->task->finish(QStringLiteral("second"));
    QVERIFY(waitFor([&coordinator, &turnId]() {
        const auto* conversation = coordinator.currentConversationModel();
        const auto* turn = conversation ? conversation->turn(turnId) : nullptr;
        return turn && turn->state == Rag::RagTurnState::Ready &&
               turn->answerText == QStringLiteral("second");
    }));

    fake->task = nullptr;
    coordinator.retryQuery();
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    fake->task->finish(QStringLiteral("third"));
    QVERIFY(waitFor([&coordinator, &turnId]() {
        const auto* conversation = coordinator.currentConversationModel();
        const auto* turn = conversation ? conversation->turn(turnId) : nullptr;
        return turn && turn->state == Rag::RagTurnState::Ready &&
               turn->answerText == QStringLiteral("third");
    }));
}

void TestRagCoordinator::restoredTurnRegenerateRerunsRetrieval() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("restored.pdf")),
                 QStringLiteral("alpha evidence for a restored turn"));
    const QString canonical = QFileInfo(pdf).canonicalFilePath();

    Rag::RagConversationTurn turn;
    turn.id = QStringLiteral("restored-turn");
    turn.historyEpoch = 1;
    turn.question = QStringLiteral("alpha");
    turn.answerText = QStringLiteral("old answer");
    turn.state = Rag::RagTurnState::Ready;
    turn.evidenceComplete = false;
    Rag::RagEvidence evidence;
    evidence.chunkId = QStringLiteral("chunk_old");
    evidence.pageStart = 0;
    evidence.pageEnd = 0;
    evidence.text = QStringLiteral("old evidence");
    turn.evidence.append(evidence);

    auto store = std::make_shared<Rag::InMemoryConversationStore>();
    Rag::RagConversationState state;
    state.turns = {turn};
    state.historyEpoch = 1;
    state.chatModel = QStringLiteral("fake-chat");
    store->save(canonical, state);

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settingsWith(QStringLiteral("fake-chat"), true), store);

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    fake->task = nullptr;
    coordinator.regenerateTurn(QStringLiteral("restored-turn"));
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    QVERIFY(!fake->lastRequest.evidence.isEmpty());
    fake->task->finish(QStringLiteral("restored answer"));
    QVERIFY(waitFor([&coordinator]() {
        const auto* conversation = coordinator.currentConversationModel();
        const auto* turn =
            conversation ? conversation->turn(QStringLiteral("restored-turn"))
                         : nullptr;
        return turn && turn->state == Rag::RagTurnState::Ready &&
               turn->answerText == QStringLiteral("restored answer");
    }));
}

void TestRagCoordinator::chatSettingsCancelGeneratingTurn() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("cancel-generating.pdf")),
                 QStringLiteral("alpha evidence for cancelling generation"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settingsWith(QStringLiteral("fake-chat"), true));

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    fake->task = nullptr;
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    const QString turnId =
        coordinator.currentConversationModel()->turns().last().id;

    Rag::RagSettings next = settingsWith(QStringLiteral("another-chat"), true);
    coordinator.applySettings(next);
    QVERIFY(waitFor([&coordinator, &turnId]() {
        const auto* conversation = coordinator.currentConversationModel();
        const auto* turn = conversation ? conversation->turn(turnId) : nullptr;
        return turn && turn->state == Rag::RagTurnState::Cancelled;
    }));
    QVERIFY(fake->task.isNull() || fake->task->isCancelled());
}

void TestRagCoordinator::restoredConversationNewModelStartsNewEpoch() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("model-switch.pdf")),
                 QStringLiteral("alpha evidence for a model switch"));
    const QString canonical = QFileInfo(pdf).canonicalFilePath();

    Rag::RagConversationTurn oldTurn;
    oldTurn.id = QStringLiteral("old-turn");
    oldTurn.historyEpoch = 1;
    oldTurn.question = QStringLiteral("alpha");
    oldTurn.answerText = QStringLiteral("old answer");
    oldTurn.state = Rag::RagTurnState::Ready;

    auto store = std::make_shared<Rag::InMemoryConversationStore>();
    Rag::RagConversationState state;
    state.turns = {oldTurn};
    state.historyEpoch = 1;
    state.chatModel = QStringLiteral("old-chat");
    store->save(canonical, state);

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settingsWith(QStringLiteral("new-chat"), true), store);

    auto waitFor = [](auto predicate) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 20000) {
            if (predicate()) {
                return true;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return false;
    };

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitFor([&coordinator]() {
        return coordinator.currentSnapshot().isReady() &&
               coordinator.currentConversationModel() != nullptr;
    }));

    fake->task = nullptr;
    coordinator.queryCurrentDocument(QStringLiteral("alpha"));
    QVERIFY(waitFor([&fake]() { return !fake->task.isNull(); }));
    QVERIFY(fake->lastRequest.conversation.isEmpty());
    QCOMPARE(coordinator.currentConversationModel()->count(), 2);
    fake->task->finish(QStringLiteral("new answer"));
}

void TestRagCoordinator::fullDocumentRoutingIncludesAllChunks() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf = directory.filePath(QStringLiteral("full.pdf"));
    QPdfWriter writer(pdf);
    writer.setPageSize(QPageSize(QPageSize::A4));
    writer.setResolution(72);
    QPainter painter(&writer);
    painter.setFont(QFont(QStringLiteral("Helvetica"), 12));
    for (int page = 0; page < 3; ++page) {
        if (page > 0)
            writer.newPage();
        painter.drawText(QRectF(40, 40, 520, 700),
                         Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap,
                         QStringLiteral("section %1 ").arg(page) +
                             QStringLiteral("alpha evidence ").repeated(40));
    }
    painter.end();

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagSettings settings = settingsWith(QStringLiteral("fake-chat"), true);
    settings.fullDocumentModeEnabled = true;
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settings);

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitUntil(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    coordinator.askQuestion(QStringLiteral("alpha"), 10);
    QVERIFY(waitUntil([&fake]() { return fake->task != nullptr; }));
    QCOMPARE(fake->lastRequest.mode, Rag::RetrievalMode::FullDocument);
    QVERIFY(fake->lastRequest.evidence.size() > 1);
    QCOMPARE(fake->lastRequest.evidence.size(),
             coordinator.currentSnapshot().chunkCount);
    QVERIFY(fake->lastRequest.conversation.isEmpty());
    fake->task->finish(QStringLiteral("full answer"));
    QVERIFY(waitUntil([&coordinator]() {
        const auto* conversation = coordinator.currentConversationModel();
        return conversation && conversation->count() == 1 &&
               conversation->turns().first().state == Rag::RagTurnState::Ready;
    }));
}

void TestRagCoordinator::lowConfidenceWaitsForSingleForce() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("weak.pdf")),
                 QStringLiteral("alpha evidence only for the weak query"));

    Rag::GatingBucketRule rule = Rag::RetrievalGating::defaultBucket(
        QStringLiteral("en"), QString(), QStringLiteral("1"));
    rule.lexicalRule = {true, true, 0.9, std::nullopt};
    rule.validationPassed = true;
    rule.calibrationDataset = QStringLiteral("calibration");
    rule.validationDataset = QStringLiteral("validation");
    const QString rulesPath = directory.filePath(QStringLiteral("rules.json"));
    QFile rulesFile(rulesPath);
    QVERIFY(rulesFile.open(QIODevice::WriteOnly));
    QJsonArray buckets;
    for (const auto& language : {QStringLiteral("en"), QStringLiteral("zh")}) {
        for (const auto& model : {QString(), QStringLiteral("fixture-embed")}) {
            auto entry = rule;
            entry.bucketKey = Rag::RetrievalGating::bucketKey(
                language, model, QStringLiteral("1"));
            buckets.append(
                QJsonObject{{QStringLiteral("rule"),
                             Rag::RetrievalGating::rulesToJson(entry)}});
        }
    }
    rulesFile.write(
        QJsonDocument(QJsonObject{{"schema_version", 3}, {"buckets", buckets}})
            .toJson(QJsonDocument::Compact));
    rulesFile.close();

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagSettings settings = settingsWith(QStringLiteral("fake-chat"), true);
    settings.gatingRulesPath = rulesPath;
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settings);

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitUntil(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    coordinator.askQuestion(QStringLiteral("alpha beta"), 10);
    auto* conversation = coordinator.currentConversationModel();
    QVERIFY(conversation != nullptr);
    QVERIFY(waitUntil([conversation]() {
        return conversation->count() == 1 &&
               conversation->turns().first().state ==
                   Rag::RagTurnState::AwaitingApproval;
    }));
    QVERIFY(fake->task.isNull());
    const Rag::RagConversationTurn turn = conversation->turns().first();
    QVERIFY(!turn.evidence.isEmpty());
    QCOMPARE(turn.assessment.level, Rag::EvidenceConfidence::Low);
    QVERIFY(turn.assessment.hardInterceptionAllowed);

    coordinator.forceAnswer(turn.id, turn.generation + 7);
    QVERIFY(fake->task.isNull());
    coordinator.forceAnswer(turn.id, turn.generation);
    QVERIFY(waitUntil([&fake]() { return fake->task != nullptr; }));
    coordinator.forceAnswer(turn.id, turn.generation);
    QTest::qWait(50);
    QCOMPARE(fake->requestCount, 1);
    fake->task->finish(QStringLiteral("forced answer"));
    QVERIFY(waitUntil([conversation]() {
        return conversation->turns().first().state == Rag::RagTurnState::Ready;
    }));
}

void TestRagCoordinator::requestDeadlineFailsActiveTurn() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("deadline.pdf")),
                 QStringLiteral("alpha evidence for the deadline query"));

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagSettings settings = settingsWith(QStringLiteral("fake-chat"), true);
    settings.requestTimeoutMs = 800;
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settings);

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitUntil(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    coordinator.askQuestion(QStringLiteral("alpha"), 10);
    QVERIFY(waitUntil([&fake]() { return fake->task != nullptr; }, 10000));
    auto* conversation = coordinator.currentConversationModel();
    QVERIFY(waitUntil(
        [conversation]() {
            if (!conversation || conversation->count() == 0)
                return false;
            const auto* turn =
                conversation->turn(conversation->turns().first().id);
            return turn && turn->state == Rag::RagTurnState::Failed &&
                   turn->failure == Rag::RagChatFailure::Timeout;
        },
        8000));
}

void TestRagCoordinator::awaitingApprovalOutlivesRequestDeadline() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("approval-deadline.pdf")),
                 QStringLiteral("alpha evidence only for the weak query"));

    Rag::GatingBucketRule rule = Rag::RetrievalGating::defaultBucket(
        QStringLiteral("en"), QString(), QStringLiteral("1"));
    rule.lexicalRule = {true, true, 0.9, std::nullopt};
    rule.validationPassed = true;
    rule.calibrationDataset = QStringLiteral("calibration");
    rule.validationDataset = QStringLiteral("validation");
    const QString rulesPath = directory.filePath(QStringLiteral("rules.json"));
    QFile rulesFile(rulesPath);
    QVERIFY(rulesFile.open(QIODevice::WriteOnly));
    rulesFile.write(QJsonDocument(Rag::RetrievalGating::rulesToJson(rule))
                        .toJson(QJsonDocument::Compact));
    rulesFile.close();

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagSettings settings = settingsWith(QStringLiteral("fake-chat"), true);
    settings.gatingRulesPath = rulesPath;
    settings.requestTimeoutMs = 400;
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settings);

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitUntil(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    coordinator.askQuestion(QStringLiteral("alpha beta"), 10);
    auto* conversation = coordinator.currentConversationModel();
    QVERIFY(conversation != nullptr);
    QVERIFY(waitUntil([conversation]() {
        return conversation->count() == 1 &&
               conversation->turns().first().state ==
                   Rag::RagTurnState::AwaitingApproval;
    }));

    // Wait past the original deadline while the approval prompt is open.
    QTest::qWait(900);
    const Rag::RagConversationTurn turn = conversation->turns().first();
    QCOMPARE(turn.state, Rag::RagTurnState::AwaitingApproval);
    QCOMPARE(turn.failure, Rag::RagChatFailure::None);

    coordinator.forceAnswer(turn.id, turn.generation);
    QVERIFY(waitUntil([&fake]() { return fake->task != nullptr; }));
    fake->task->finish(QStringLiteral("forced answer"));
    QVERIFY(waitUntil([conversation]() {
        return conversation->turns().first().state == Rag::RagTurnState::Ready;
    }));
}

void TestRagCoordinator::rewriteKeepsPrimaryEvidenceWhenAlternateIsEmpty() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("rewrite.pdf")),
                 QStringLiteral("deadline evidence only"));

    Rag::GatingBucketRule rule = Rag::RetrievalGating::defaultBucket(
        QStringLiteral("en"), QString(), QStringLiteral("1"));
    rule.lexicalRule = {true, true, 0.9, std::nullopt};
    rule.validationPassed = true;
    rule.calibrationDataset = QStringLiteral("calibration");
    rule.validationDataset = QStringLiteral("validation");
    const QString rulesPath = directory.filePath(QStringLiteral("rules.json"));
    QFile rulesFile(rulesPath);
    QVERIFY(rulesFile.open(QIODevice::WriteOnly));
    rulesFile.write(QJsonDocument(Rag::RetrievalGating::rulesToJson(rule))
                        .toJson(QJsonDocument::Compact));
    rulesFile.close();

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagSettings settings = settingsWith(QStringLiteral("fake-chat"), true);
    settings.gatingRulesPath = rulesPath;
    settings.queryRewriteEnabled = true;
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settings);

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitUntil(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    // The alternate query "due date alpha" finds nothing; the primary hit must
    // survive and still reach the low-confidence approval gate.
    coordinator.askQuestion(QStringLiteral("deadline alpha"), 10);
    auto* conversation = coordinator.currentConversationModel();
    QVERIFY(conversation != nullptr);
    QVERIFY(waitUntil([conversation]() {
        return conversation->count() == 1 &&
               conversation->turns().first().state ==
                   Rag::RagTurnState::AwaitingApproval;
    }));
    const Rag::RagConversationTurn turn = conversation->turns().first();
    QVERIFY(!turn.evidence.isEmpty());
    QCOMPARE(turn.retrievalAttempts, 2);
    QCOMPARE(turn.assessment.level, Rag::EvidenceConfidence::Low);
}

void TestRagCoordinator::invalidGatingRulesAreReportedOnTurn() {
    qunsetenv("READIUM_OLLAMA_EMBED_MODEL");
    qunsetenv("READIUM_OLLAMA_EMBED_VERSION");

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf =
        writePdf(directory.filePath(QStringLiteral("invalid-rules.pdf")),
                 QStringLiteral("alpha evidence"));
    const QString rulesPath = directory.filePath(QStringLiteral("rules.json"));
    QFile rulesFile(rulesPath);
    QVERIFY(rulesFile.open(QIODevice::WriteOnly));
    rulesFile.write("{not json");
    rulesFile.close();

    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagSettings settings = settingsWith(QStringLiteral("fake-chat"), true);
    settings.gatingRulesPath = rulesPath;
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr,
        [fake]() -> std::unique_ptr<Rag::ChatProvider> {
            return std::make_unique<FakeChatProvider>(fake);
        },
        {}, settings);

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    QVERIFY(model.openFromFile(pdf));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 20000);
    QVERIFY(waitUntil(
        [&coordinator]() { return coordinator.currentSnapshot().isReady(); }));

    coordinator.askQuestion(QStringLiteral("alpha"), 10);
    QVERIFY(waitUntil([&fake]() { return fake->task != nullptr; }));
    auto* conversation = coordinator.currentConversationModel();
    QVERIFY(conversation != nullptr);
    const Rag::RagConversationTurn turn = conversation->turns().first();
    QVERIFY(turn.warningReason.contains(QStringLiteral("校准规则")));
    fake->task->finish(QStringLiteral("answer"));
    QVERIFY(waitUntil([conversation]() {
        return conversation->turns().first().state == Rag::RagTurnState::Ready;
    }));
}

void TestRagCoordinator::failedVisionProbeKeepsTextOnly_data() {
    QTest::addColumn<bool>("probeFails");
    QTest::addColumn<bool>("fullDocument");
    QTest::newRow("hybrid-text-model") << false << false;
    QTest::newRow("hybrid-probe-error") << true << false;
    QTest::newRow("full-text-model") << false << true;
    QTest::newRow("full-probe-error") << true << true;
}

void TestRagCoordinator::failedVisionProbeKeepsTextOnly() {
    QFETCH(bool, probeFails);
    QFETCH(bool, fullDocument);
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    int probeRequests = 0;
    connect(&server, &QTcpServer::newConnection, this, [&]() {
        auto* socket = server.nextPendingConnection();
        connect(socket, &QTcpSocket::disconnected, socket,
                &QObject::deleteLater);
        connect(socket, &QTcpSocket::readyRead, socket, [&, socket]() {
            const auto buffer =
                socket->property("buffer").toByteArray() + socket->readAll();
            socket->setProperty("buffer", buffer);
            if (socket->property("responded").toBool() ||
                !buffer.contains("\r\n\r\n"))
                return;
            socket->setProperty("responded", true);
            ++probeRequests;
            const QByteArray body =
                probeFails ? QByteArray("{\"error\":\"vision probe failed\"}")
                           : QByteArray("{\"capabilities\":[\"completion\"]}");
            const QByteArray status =
                probeFails ? "500 Internal Server Error" : "200 OK";
            socket->write(
                "HTTP/1.1 " + status +
                "\r\nContent-Type: application/json\r\nContent-Length: " +
                QByteArray::number(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body);
            socket->disconnectFromHost();
        });
    });
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto pdf =
        writePdf(directory.filePath("vision.pdf"), "alpha evidence");
    auto settings = settingsWith("fake-chat", true);
    settings.fullDocumentModeEnabled = fullDocument;
    settings.visionAttachmentEnabled = true;
    settings.chatVisionCapable = true;
    settings.endpoint =
        QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    DocumentModel model;
    auto fake = std::make_shared<FakeChatState>();
    Rag::RagDocumentCoordinator coordinator(
        &model, directory.filePath("rag.sqlite"), nullptr,
        [fake]() { return std::make_unique<FakeChatProvider>(fake); }, {},
        settings);
    QVERIFY(model.openFromFile(pdf));
    QVERIFY(
        waitUntil([&]() { return coordinator.currentSnapshot().isReady(); }));
    coordinator.askQuestion("alpha");
    QVERIFY(waitUntil([&]() { return fake->task != nullptr; }));
    QCOMPARE(probeRequests, 1);
    QVERIFY(fake->lastRequest.images.isEmpty());
    QVERIFY(!fake->lastRequest.evidence.isEmpty());
    const auto* conversation = coordinator.currentConversationModel();
    QVERIFY(conversation);
    const auto reason = conversation->turns().first().imageFallbackReason;
    if (probeFails)
        QVERIFY2(reason.contains("vision probe failed"), qPrintable(reason));
    else
        QCOMPARE(reason, QStringLiteral("当前模型未确认支持视觉输入"));

    fake->task->finish("answer");
    const auto turnId = conversation->turns().first().id;
    const int requestsBefore = fake->requestCount;
    coordinator.regenerateTurn(turnId);
    coordinator.stopActiveTurn();
    QTest::qWait(100);
    QCOMPARE(fake->requestCount, requestsBefore);
    QCOMPARE(conversation->turns().first().state, Rag::RagTurnState::Cancelled);
}

void TestRagCoordinator::jsonConversationStoreRoundTrip() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path =
        directory.filePath(QStringLiteral("conversations.json"));

    Rag::JsonConversationStore store(path);
    Rag::RagConversationTurn turn;
    turn.id = QStringLiteral("turn-1");
    turn.generation = 2;
    turn.question = QStringLiteral("question");
    turn.answerText = QStringLiteral("answer");
    turn.answerMarkdown = QStringLiteral("answer [1](readium-cite:chunk_1)");
    turn.state = Rag::RagTurnState::Ready;
    turn.estimatedInputTokens = 4321;
    Rag::RagCitation citation;
    citation.chunkId = QStringLiteral("chunk_1");
    citation.pageStart = 2;
    citation.pageEnd = 2;
    citation.sectionPath = QStringLiteral("Methods");
    citation.snippet = QStringLiteral("snippet");
    turn.citations.append(citation);

    Rag::RagEvidence evidence;
    evidence.chunkId = citation.chunkId;
    evidence.documentHash = QStringLiteral("doc-hash");
    evidence.pageStart = citation.pageStart;
    evidence.pageEnd = citation.pageEnd;
    evidence.sectionPath = citation.sectionPath;
    evidence.text = QStringLiteral("evidence text");
    evidence.locations.append(
        Rag::ChunkPageLocation{2, 0, 10, {QRectF(1, 2, 3, 4)}});
    turn.evidence.append(evidence);

    Rag::RagConversationTurn incomplete = turn;
    incomplete.id = QStringLiteral("turn-2");
    incomplete.state = Rag::RagTurnState::Failed;
    incomplete.answerText.clear();

    Rag::RagConversationState state;
    state.turns = {turn, incomplete};
    state.historyEpoch = 3;
    state.chatModel = QStringLiteral("fake-chat");
    store.save(QStringLiteral("doc"), state);
    const auto loaded = store.load(QStringLiteral("doc"));
    QCOMPARE(loaded.turns.size(), 1);
    QCOMPARE(loaded.historyEpoch, quint64(3));
    QCOMPARE(loaded.chatModel, QStringLiteral("fake-chat"));
    QCOMPARE(loaded.turns.first().id, QStringLiteral("turn-1"));
    QCOMPARE(loaded.turns.first().generation, quint64(2));
    QCOMPARE(loaded.turns.first().historyEpoch, quint64(1));
    QCOMPARE(loaded.turns.first().answerText, QStringLiteral("answer"));
    QCOMPARE(loaded.turns.first().answerMarkdown,
             QStringLiteral("answer [1](readium-cite:chunk_1)"));
    QCOMPARE(loaded.turns.first().citations.size(), 1);
    QCOMPARE(loaded.turns.first().citations.first().chunkId,
             QStringLiteral("chunk_1"));
    QCOMPARE(loaded.turns.first().evidence.size(), 1);
    QCOMPARE(loaded.turns.first().evidence.first().chunkId,
             QStringLiteral("chunk_1"));
    QCOMPARE(loaded.turns.first().evidence.first().locations.size(), 1);
    QCOMPARE(loaded.turns.first().state, Rag::RagTurnState::Ready);
    QVERIFY(loaded.turns.first().estimatedInputTokens.has_value());
    QCOMPARE(*loaded.turns.first().estimatedInputTokens, qint64(4321));
    QVERIFY(loaded.turns.first().evidenceComplete);

    Rag::JsonConversationStore reopened(path);
    const auto restored = reopened.load(QStringLiteral("doc"));
    QCOMPARE(restored.turns.size(), 1);
    QCOMPARE(restored.historyEpoch, quint64(3));
    QCOMPARE(restored.chatModel, QStringLiteral("fake-chat"));
    QVERIFY(!restored.turns.first().evidenceComplete);
    QVERIFY(restored.turns.first().estimatedInputTokens.has_value());
    QCOMPARE(*restored.turns.first().estimatedInputTokens, qint64(4321));
    reopened.remove(QStringLiteral("doc"));
    QVERIFY(reopened.load(QStringLiteral("doc")).turns.isEmpty());
}

QTEST_MAIN(TestRagCoordinator)
#include "test_rag_coordinator.moc"
