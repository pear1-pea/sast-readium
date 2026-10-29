#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QtConcurrent>
#include <QtTest/QtTest>

#include "rag/domain/RagTypes.h"
#include "rag/extract/PdfChunker.h"
#include "rag/index/RagIndexStore.h"
#include "rag/retrieve/LexicalRetriever.h"
#include "rag_test_identity.h"

using namespace Rag;

class TestRagP1 : public QObject {
    Q_OBJECT

private slots:
    void testLexicalRetrieverUsesPersistentIndex();
    void testIndexCancellationDoesNotCommit();
    void testReplacingPathRemovesOldDocumentVersion();
    void testSharedContentKeepsOtherPathIndex();
    void testSchemaMigratesLegacyDocuments();
    void testChunkerPolicyInvalidatesIndex();
    void testCachedDocumentInfoAndCancelledPathRegistration();
    void testRetargetDocumentPathPrunesStaleContent();
    void testVectorIdentityIsolation();
    void testPruneInvalidVectors();
    void testLegacyVectorSchemaIsDropped();
    void testV5VectorRowsAreDropped();
    void testStagedBuildIsInvisibleUntilPublished();
    void testAbandonedBuildStaysUnreadable();
    void testKilledProcessLeavesUnreadableBuild();
    void testFailedBuildKeepsPublishedVectors();
    void testDimensionConflictDoesNotDeleteExistingSet();
    void testTextReplacementInvalidatesVectorBuilds();
    void testCleanupRemovesOnlyAbortedAndStaleBuilds();
    void testIndexFileIsOwnerOnly();
    void testClearAllRemovesTextBytes();
    void testConcurrentWritersAreSerialized();
};

void TestRagP1::testLexicalRetrieverUsesPersistentIndex() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());

    const QString databasePath =
        directory.filePath(QStringLiteral("rag.sqlite"));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/rag-p1.pdf");
    document.contentHash = QStringLiteral("rag-p1-document");
    document.pageCount = 1;

    PdfChunk chunk;
    chunk.id = QStringLiteral("rag-p1-chunk");
    chunk.document = document;
    chunk.pageStart = 0;
    chunk.pageEnd = 0;
    chunk.text = QStringLiteral("Persistent lexical evidence");
    chunk.chunkHash = QStringLiteral("rag-p1-chunk-hash");
    chunk.locations = {
        {0, 0, static_cast<int>(chunk.text.size()), {QRectF(10, 20, 100, 12)}}};

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    QVERIFY2(store.replaceDocument(document, {chunk}, &error),
             qPrintable(error));
    QCOMPARE(store.documentChunkCount(document, &error), 1);

    const LexicalRetriever retriever(databasePath);
    const QVector<RagEvidence> evidence =
        retriever.retrieve(document, QStringLiteral("lexical"), 5, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(evidence.size(), 1);
    QCOMPARE(evidence.first().chunkId, chunk.id);
    QCOMPARE(evidence.first().locations.first().boundingRects.first(),
             QRectF(10, 20, 100, 12));
}

void TestRagP1::testIndexCancellationDoesNotCommit() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());

    const QString databasePath =
        directory.filePath(QStringLiteral("rag.sqlite"));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/rag-p1-cancel.pdf");
    document.contentHash = QStringLiteral("rag-p1-cancel-document");

    PdfChunk chunk;
    chunk.id = QStringLiteral("rag-p1-cancel-chunk");
    chunk.document = document;
    chunk.pageStart = 0;
    chunk.pageEnd = 0;
    chunk.text = QStringLiteral("Cancelled evidence");
    chunk.chunkHash = QStringLiteral("rag-p1-cancel-hash");

    RagCancellationToken cancellation;
    cancellation.cancel();
    RagIndexStore store;
    QString error;
    QVERIFY(store.open(databasePath, &error));
    QVERIFY(!store.replaceDocument(document, {chunk}, &error, &cancellation));
    QCOMPARE(error, QStringLiteral("Indexing cancelled"));
    QVERIFY(!store.containsDocument(document));
}

void TestRagP1::testReplacingPathRemovesOldDocumentVersion() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());

    const QString databasePath =
        directory.filePath(QStringLiteral("rag.sqlite"));
    DocumentKey oldDocument;
    oldDocument.canonicalPath = QStringLiteral("/tmp/versioned.pdf");
    oldDocument.contentHash = QStringLiteral("old-hash");
    DocumentKey newDocument = oldDocument;
    newDocument.contentHash = QStringLiteral("new-hash");

    auto makeChunk = [](const DocumentKey& document, const QString& id) {
        PdfChunk chunk;
        chunk.id = id;
        chunk.document = document;
        chunk.pageStart = 0;
        chunk.pageEnd = 0;
        chunk.text = id + QStringLiteral(" evidence");
        chunk.chunkHash = id + QStringLiteral("-hash");
        return chunk;
    };

    RagIndexStore store;
    QString error;
    QVERIFY(store.open(databasePath, &error));
    QVERIFY(store.replaceDocument(
        oldDocument, {makeChunk(oldDocument, "old-chunk")}, &error));
    QVERIFY(store.replaceDocument(
        newDocument, {makeChunk(newDocument, "new-chunk")}, &error));
    QVERIFY(!store.containsDocument(oldDocument));
    QVERIFY(store.containsDocument(newDocument));
}

void TestRagP1::testSharedContentKeepsOtherPathIndex() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("rag.sqlite"));

    auto makeChunk = [](const DocumentKey& document, const QString& id) {
        PdfChunk chunk;
        chunk.id = id;
        chunk.document = document;
        chunk.pageStart = 0;
        chunk.pageEnd = 0;
        chunk.text = id + QStringLiteral(" evidence");
        chunk.chunkHash = id + QStringLiteral("-hash");
        return chunk;
    };

    DocumentKey first;
    first.canonicalPath = directory.filePath(QStringLiteral("first.pdf"));
    first.contentHash = QStringLiteral("shared-hash");
    DocumentKey second = first;
    second.canonicalPath = directory.filePath(QStringLiteral("second.pdf"));

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    QVERIFY2(
        store.replaceDocument(
            first, {makeChunk(first, QStringLiteral("first-chunk"))}, &error),
        qPrintable(error));
    // This is the cache-hit path used when a byte-identical copy is opened.
    QVERIFY2(store.registerDocumentPath(second, &error), qPrintable(error));
    QCOMPARE(store.documentChunkCount(second, &error), 1);

    DocumentKey changed = first;
    changed.contentHash = QStringLiteral("changed-hash");
    QVERIFY2(store.replaceDocument(
                 changed, {makeChunk(changed, QStringLiteral("changed-chunk"))},
                 &error),
             qPrintable(error));

    QCOMPARE(store.documentChunkCount(second, &error), 1);
    QCOMPARE(store.search(second, QStringLiteral("evidence"), 5, &error).size(),
             1);
    QVERIFY(store.containsDocument(second));
    QVERIFY(store.containsDocument(changed));

    QVERIFY2(store.clearAll(&error), qPrintable(error));
    QVERIFY(!store.containsDocument(second));
    QVERIFY(!store.containsDocument(changed));
    QCOMPARE(store.documentChunkCount(second, &error), 0);
}

void TestRagP1::testSchemaMigratesLegacyDocuments() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("legacy.sqlite"));

    const QString connectionName = QStringLiteral("legacy-schema-test");
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), connectionName);
        database.setDatabaseName(databasePath);
        QVERIFY(database.open());
        QSqlQuery query(database);
        QVERIFY(
            query.exec(QStringLiteral("CREATE TABLE documents ("
                                      "document_hash TEXT PRIMARY KEY,"
                                      "canonical_path TEXT NOT NULL,"
                                      "file_size INTEGER NOT NULL,"
                                      "modified_time TEXT NOT NULL,"
                                      "page_count INTEGER NOT NULL"
                                      ")")));
        QVERIFY(query.exec(QStringLiteral(
            "INSERT INTO documents VALUES('legacy-hash', '/tmp/legacy.pdf', "
            "1, '2024-01-01T00:00:00', 1)")));
        QVERIFY(query.exec(QStringLiteral(
            "CREATE TABLE chunks ("
            "chunk_id TEXT PRIMARY KEY,"
            "document_hash TEXT NOT NULL,"
            "page_start INTEGER NOT NULL,"
            "page_end INTEGER NOT NULL,"
            "section_path TEXT,"
            "text TEXT NOT NULL,"
            "chunk_hash TEXT NOT NULL,"
            "char_start INTEGER NOT NULL,"
            "char_length INTEGER NOT NULL,"
            "locations_json TEXT NOT NULL,"
            "FOREIGN KEY(document_hash) REFERENCES documents(document_hash)"
            ")")));
        QVERIFY(query.exec(QStringLiteral(
            "INSERT INTO chunks VALUES('legacy-chunk', 'legacy-hash', 0, 0, "
            "'', 'legacy evidence', 'legacy-chunk-hash', 0, 15, '[]')")));
        database.close();
    }
    QSqlDatabase::removeDatabase(connectionName);

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/legacy.pdf");
    document.contentHash = QStringLiteral("legacy-hash");
    document.pageCount = 1;

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    QVERIFY(store.containsDocument(document));

    RagIndexStore check;
    QVERIFY2(check.open(databasePath, &error), qPrintable(error));
    // The public store API is the contract; the path mapping is exercised by
    // clearAll below.
    QCOMPARE(check.documentChunkCount(document, &error), 1);
    // A migrated index has no recorded strategy, so it never matches and the
    // document is rebuilt once with the current chunker.
    QVERIFY(!check.documentMatchesChunkerPolicy(
        document, PdfChunker::policyId(), &error));
    QVERIFY(check.clearAll(&error));
    QVERIFY(!check.containsDocument(document));
}

void TestRagP1::testChunkerPolicyInvalidatesIndex() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("policy.sqlite"));

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/policy.pdf");
    document.contentHash = QStringLiteral("policy-document");
    document.pageCount = 1;

    PdfChunk chunk;
    chunk.id = QStringLiteral("policy-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("Policy evidence");
    chunk.chunkHash = QStringLiteral("policy-chunk-hash");

    PdfChunkerOptions other;
    other.overlapCharacters = 0;
    const QString current = PdfChunker::policyId();
    const QString changed = PdfChunker::policyId(other);
    QVERIFY(current != changed);

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    QVERIFY2(store.replaceDocument(document, {chunk}, current, &error),
             qPrintable(error));
    QVERIFY(store.documentMatchesChunkerPolicy(document, current, &error));
    QVERIFY(!store.documentMatchesChunkerPolicy(document, changed, &error));

    // Re-indexing with another strategy replaces the recorded policy.
    QVERIFY2(store.replaceDocument(document, {chunk}, changed, &error),
             qPrintable(error));
    QVERIFY(store.documentMatchesChunkerPolicy(document, changed, &error));
    QVERIFY(!store.documentMatchesChunkerPolicy(document, current, &error));
    QCOMPARE(store.documentChunkCount(document, &error), 1);

    // Indexes written without a policy never claim to match a strategy.
    QVERIFY2(store.replaceDocument(document, {chunk}, &error),
             qPrintable(error));
    QVERIFY(!store.documentMatchesChunkerPolicy(document, current, &error));
}

void TestRagP1::testCachedDocumentInfoAndCancelledPathRegistration() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("cache-info.sqlite"));

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/cache-info.pdf");
    document.contentHash = QStringLiteral("cache-info");
    document.pageCount = 3;

    PdfChunk chunk;
    chunk.id = QStringLiteral("cache-info-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("cache metadata evidence");
    chunk.chunkHash = QStringLiteral("cache-info-chunk-hash");

    QVERIFY2(store.replaceDocument(document, {chunk},
                                   QStringLiteral("extractor-alpha"),
                                   QStringLiteral("policy-alpha"), &error),
             qPrintable(error));

    RagIndexStore::CachedDocumentInfo info;
    QVERIFY(store.cachedDocumentInfo(document.contentHash, &info, &error));
    QVERIFY(info.found);
    QCOMPARE(info.pageCount, 3);
    QCOMPARE(info.chunkCount, 1);
    QCOMPARE(info.extractorPolicy, QStringLiteral("extractor-alpha"));
    QCOMPARE(info.chunkerPolicy, QStringLiteral("policy-alpha"));
    QCOMPARE(info.ftsChunkCount, 1);

    // A missing hash is a normal miss, not a database error.
    QVERIFY(store.cachedDocumentInfo(QStringLiteral("missing"), &info, &error));
    QVERIFY(!info.found);
    QVERIFY(error.isEmpty());

    // A cancelled registration must not add a second path.
    DocumentKey second = document;
    second.canonicalPath = QStringLiteral("/tmp/cache-info-b.pdf");
    RagCancellationToken cancelled;
    cancelled.cancel();
    QVERIFY(!store.registerDocumentPath(second, &error, &cancelled));
    QCOMPARE(error, QStringLiteral("Indexing cancelled"));

    const QString connectionName = QStringLiteral("rag-cache-info-count");
    int paths = -1;
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), connectionName);
        database.setDatabaseName(databasePath);
        QVERIFY(database.open());
        QSqlQuery query(database);
        query.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM document_paths WHERE document_hash = ?"));
        query.addBindValue(document.contentHash);
        QVERIFY(query.exec());
        QVERIFY(query.next());
        paths = query.value(0).toInt();
        database.close();
    }
    QSqlDatabase::removeDatabase(connectionName);
    QCOMPARE(paths, 1);

    store.close();
    QVERIFY(!store.cachedDocumentInfo(document.contentHash, &info, &error));
    QVERIFY(!error.isEmpty());
}

void TestRagP1::testRetargetDocumentPathPrunesStaleContent() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("retarget.sqlite"));

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));

    DocumentKey first;
    first.canonicalPath = QStringLiteral("/tmp/retarget-a.pdf");
    first.contentHash = QStringLiteral("retarget-a");
    first.pageCount = 1;
    PdfChunk firstChunk;
    firstChunk.id = QStringLiteral("retarget-a-chunk");
    firstChunk.document = first;
    firstChunk.text = QStringLiteral("alpha content at the old path");
    firstChunk.chunkHash = QStringLiteral("retarget-a-chunk-hash");
    QVERIFY2(
        store.replaceDocument(first, {firstChunk}, QStringLiteral("extractor"),
                              QStringLiteral("chunker"), &error),
        qPrintable(error));

    DocumentKey second;
    second.canonicalPath = QStringLiteral("/tmp/retarget-b.pdf");
    second.contentHash = QStringLiteral("retarget-b");
    second.pageCount = 1;
    PdfChunk secondChunk;
    secondChunk.id = QStringLiteral("retarget-b-chunk");
    secondChunk.document = second;
    secondChunk.text = QStringLiteral("bravo content at the cached path");
    secondChunk.chunkHash = QStringLiteral("retarget-b-chunk-hash");
    QVERIFY2(store.replaceDocument(second, {secondChunk},
                                   QStringLiteral("extractor"),
                                   QStringLiteral("chunker"), &error),
             qPrintable(error));
    QCOMPARE(store.documentCount(&error), 2);

    DocumentKey claim = second;
    claim.canonicalPath = first.canonicalPath;
    RagCancellationToken cancelled;
    cancelled.cancel();
    QVERIFY(!store.retargetDocumentPath(claim, &error, &cancelled));
    QCOMPARE(error, QStringLiteral("Indexing cancelled"));
    QCOMPARE(store.documentCount(&error), 2);

    QVERIFY2(store.retargetDocumentPath(claim, &error), qPrintable(error));
    // The old content lost its only path and was pruned.
    QCOMPARE(store.documentCount(&error), 1);
    RagIndexStore::CachedDocumentInfo info;
    QVERIFY(store.cachedDocumentInfo(first.contentHash, &info, &error));
    QVERIFY(!info.found);
    QVERIFY(store.cachedDocumentInfo(second.contentHash, &info, &error));
    QVERIFY(info.found);

    const QString connectionName = QStringLiteral("rag-retarget-count");
    int oldPaths = -1;
    int cachedPaths = -1;
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), connectionName);
        database.setDatabaseName(databasePath);
        QVERIFY(database.open());
        QSqlQuery query(database);
        query.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM document_paths WHERE document_hash = ?"));
        query.addBindValue(first.contentHash);
        QVERIFY(query.exec());
        QVERIFY(query.next());
        oldPaths = query.value(0).toInt();
        query.finish();
        query.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM document_paths WHERE document_hash = ?"));
        query.addBindValue(second.contentHash);
        QVERIFY(query.exec());
        QVERIFY(query.next());
        cachedPaths = query.value(0).toInt();
        database.close();
    }
    QSqlDatabase::removeDatabase(connectionName);
    QCOMPARE(oldPaths, 0);
    QCOMPARE(cachedPaths, 2);
}

void TestRagP1::testVectorIdentityIsolation() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(directory.filePath(QStringLiteral("isolation.sqlite")),
                        &error),
             qPrintable(error));

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/isolation.pdf");
    document.contentHash = QStringLiteral("isolation");
    document.pageCount = 1;
    PdfChunk chunk;
    chunk.id = QStringLiteral("isolation-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("identity isolation evidence");
    chunk.chunkHash = QStringLiteral("isolation-chunk-hash");
    QVERIFY2(store.replaceDocument(document, {chunk}, &error),
             qPrintable(error));

    const RagEmbeddingIdentity alpha = testEmbeddingIdentity(
        QStringLiteral("same-model"), QStringLiteral("revision-a"), 2);
    const RagEmbeddingIdentity beta = testEmbeddingIdentity(
        QStringLiteral("same-model"), QStringLiteral("revision-b"), 2);
    QVERIFY(alpha.key() != beta.key());
    // Dimension is not proof of compatibility: model and policy are separate.
    const RagEmbeddingIdentity otherModel = testEmbeddingIdentity(
        QStringLiteral("other-model"), QStringLiteral("revision-a"), 2);
    const RagEmbeddingIdentity otherPolicy = testEmbeddingIdentity(
        QStringLiteral("same-model"), QStringLiteral("revision-a"), 2,
        QStringLiteral("http://127.0.0.1:11434"),
        QStringLiteral("other-policy"));
    QVERIFY(otherModel.key() != alpha.key());
    QVERIFY(otherPolicy.key() != alpha.key());
    RagCancellationToken cancel;
    QVERIFY2(store.storeVectors(document, alpha,
                                {{chunk.id, chunk.chunkHash, {}, {1.0f, 0.0f}}},
                                cancel, &error),
             qPrintable(error));
    QCOMPARE(store.vectorCount(document, alpha, &error), 1);
    QCOMPARE(store.vectorCount(document, beta, &error), 0);
    QCOMPARE(store.chunksMissingVectors(document, beta, 0, &error).size(), 1);

    QVERIFY2(store.storeVectors(document, beta,
                                {{chunk.id, chunk.chunkHash, {}, {0.0f, 1.0f}}},
                                cancel, &error),
             qPrintable(error));
    const auto alphaVectors = store.loadVectors(document, alpha, &error);
    const auto betaVectors = store.loadVectors(document, beta, &error);
    QCOMPARE(alphaVectors.size(), 1);
    QCOMPARE(betaVectors.size(), 1);
    QCOMPARE(alphaVectors.first().vector.first(), 1.0f);
    QCOMPARE(betaVectors.first().vector.first(), 0.0f);

    // Removing one identity leaves the other untouched.
    QVERIFY(store.invalidateVectors(document, alpha, &error));
    QCOMPARE(store.vectorCount(document, alpha, &error), 0);
    QCOMPARE(store.vectorCount(document, beta, &error), 1);

    RagCancellationToken cancelled;
    cancelled.cancel();
    const RagEmbeddingIdentity unused = testEmbeddingIdentity(
        QStringLiteral("unused-model"), QStringLiteral("r"), 2);
    QVERIFY(!store.storeVectors(document, unused,
                                {{chunk.id, chunk.chunkHash, {}, {1.0f, 0.0f}}},
                                cancelled, &error));
    QCOMPARE(store.vectorCount(document, unused, &error), 0);
}

void TestRagP1::testPruneInvalidVectors() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("prune.sqlite"));
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/prune.pdf");
    document.contentHash = QStringLiteral("prune");
    document.pageCount = 1;
    PdfChunk first;
    first.id = QStringLiteral("prune-a");
    first.document = document;
    first.text = QStringLiteral("first prune chunk");
    first.chunkHash = QStringLiteral("prune-a-hash");
    PdfChunk second = first;
    second.id = QStringLiteral("prune-b");
    second.chunkHash = QStringLiteral("prune-b-hash");
    second.text = QStringLiteral("second prune chunk");
    QVERIFY2(store.replaceDocument(document, {first, second}, &error),
             qPrintable(error));

    const RagEmbeddingIdentity identity = testEmbeddingIdentity(
        QStringLiteral("prune-model"), QStringLiteral("r1"), 2);
    RagCancellationToken cancel;
    QVERIFY2(
        store.storeVectors(document, identity,
                           {{first.id, first.chunkHash, {}, {1.0f, 0.0f}},
                            {second.id, second.chunkHash, {}, {0.0f, 1.0f}}},
                           cancel, &error),
        qPrintable(error));

    const QString connectionName = QStringLiteral("rag-prune-sql");
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), connectionName);
        database.setDatabaseName(databasePath);
        QVERIFY(database.open());
        QSqlQuery query(database);
        // Wrong byte length for dimension 2.
        query.prepare(QStringLiteral(
            "UPDATE chunk_vectors SET vector = ? WHERE chunk_id = ?"));
        query.addBindValue(QByteArray(4, '\0'));
        query.addBindValue(first.id);
        QVERIFY(query.exec());
        // Zero-norm vector of the correct length.
        query.prepare(QStringLiteral(
            "UPDATE chunk_vectors SET vector = ? WHERE chunk_id = ?"));
        query.addBindValue(QByteArray(8, '\0'));
        query.addBindValue(second.id);
        QVERIFY(query.exec());
        database.close();
    }
    QSqlDatabase::removeDatabase(connectionName);

    QCOMPARE(store.pruneAndCountVectors(document, identity, &error), 0);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(store.vectorCount(document, identity, &error), 0);
    QCOMPARE(store.chunksMissingVectors(document, identity, 0, &error).size(),
             2);
    QCOMPARE(store.loadVectors(document, identity, &error).size(), 0);
}

void TestRagP1::testLegacyVectorSchemaIsDropped() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("legacy-vectors.sqlite"));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/legacy-vectors.pdf");
    document.contentHash = QStringLiteral("legacy-vectors");
    document.pageCount = 1;
    PdfChunk chunk;
    chunk.id = QStringLiteral("legacy-vector-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("text survives vector migration");
    chunk.chunkHash = QStringLiteral("legacy-vector-hash");
    {
        RagIndexStore store;
        QString error;
        QVERIFY2(store.open(databasePath, &error), qPrintable(error));
        QVERIFY2(store.replaceDocument(document, {chunk}, &error),
                 qPrintable(error));
    }

    const QString connectionName = QStringLiteral("rag-legacy-vector-sql");
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), connectionName);
        database.setDatabaseName(databasePath);
        QVERIFY(database.open());
        QSqlQuery query(database);
        QVERIFY(query.exec(QStringLiteral("DROP TABLE chunk_vectors")));
        QVERIFY(query.exec(QStringLiteral(
            "CREATE TABLE chunk_vectors ("
            "document_hash TEXT NOT NULL, chunk_id TEXT NOT NULL, "
            "chunk_hash TEXT NOT NULL, model_id TEXT NOT NULL, "
            "model_version TEXT NOT NULL, dimension INTEGER NOT NULL, "
            "vector BLOB NOT NULL, "
            "PRIMARY KEY(chunk_id, model_id, model_version))")));
        query.prepare(QStringLiteral(
            "INSERT INTO chunk_vectors VALUES(?, ?, ?, ?, ?, ?, ?)"));
        query.addBindValue(document.contentHash);
        query.addBindValue(chunk.id);
        query.addBindValue(chunk.chunkHash);
        query.addBindValue(QStringLiteral("old-model"));
        query.addBindValue(QStringLiteral("1"));
        query.addBindValue(2);
        query.addBindValue(QByteArray(8, '\0'));
        QVERIFY(query.exec());
        QVERIFY(query.exec(QStringLiteral("PRAGMA user_version = 4")));
        database.close();
    }
    QSqlDatabase::removeDatabase(connectionName);

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    QCOMPARE(store.documentCount(&error), 1);
    QCOMPARE(store.documentChunkCount(document, &error), 1);
    const RagEmbeddingIdentity identity = testEmbeddingIdentity();
    QCOMPARE(store.vectorCount(document, identity, &error), 0);
    QCOMPARE(store.loadVectors(document, identity, &error).size(), 0);
    QCOMPARE(store.chunksMissingVectors(document, identity, 0, &error).size(),
             1);
}

void TestRagP1::testV5VectorRowsAreDropped() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("v5-vectors.sqlite"));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/v5-vectors.pdf");
    document.contentHash = QStringLiteral("v5-vectors");
    document.pageCount = 1;
    PdfChunk chunk;
    chunk.id = QStringLiteral("v5-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("text survives v5 vector migration");
    chunk.chunkHash = QStringLiteral("v5-chunk-hash");
    {
        RagIndexStore store;
        QString error;
        QVERIFY2(store.open(databasePath, &error), qPrintable(error));
        QVERIFY2(store.replaceDocument(document, {chunk}, &error),
                 qPrintable(error));
    }

    const QString connectionName = QStringLiteral("rag-v5-vector-sql");
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), connectionName);
        database.setDatabaseName(databasePath);
        QVERIFY(database.open());
        QSqlQuery query(database);
        QVERIFY(query.exec(QStringLiteral("DROP TABLE chunk_vectors")));
        QVERIFY(query.exec(QStringLiteral(
            "CREATE TABLE chunk_vectors ("
            "document_hash TEXT NOT NULL, chunk_id TEXT NOT NULL, "
            "chunk_hash TEXT NOT NULL, identity_key TEXT NOT NULL, "
            "dimension INTEGER NOT NULL, vector BLOB NOT NULL, "
            "PRIMARY KEY(chunk_id, identity_key))")));
        query.prepare(QStringLiteral(
            "INSERT INTO chunk_vectors VALUES(?, ?, ?, ?, ?, ?)"));
        query.addBindValue(document.contentHash);
        query.addBindValue(chunk.id);
        query.addBindValue(chunk.chunkHash);
        query.addBindValue(QStringLiteral("old-identity"));
        query.addBindValue(2);
        query.addBindValue(QByteArray(8, '\0'));
        QVERIFY(query.exec());
        QVERIFY(query.exec(QStringLiteral("PRAGMA user_version = 5")));
        database.close();
    }
    QSqlDatabase::removeDatabase(connectionName);

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    QCOMPARE(store.documentChunkCount(document, &error), 1);
    const RagEmbeddingIdentity identity = testEmbeddingIdentity();
    QCOMPARE(store.loadVectors(document, identity, &error).size(), 0);
    QCOMPARE(store.vectorCount(document, identity, &error), 0);
    QCOMPARE(store.chunksMissingVectors(document, identity, 0, &error).size(),
             1);
}

void TestRagP1::testStagedBuildIsInvisibleUntilPublished() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    RagIndexStore store;
    QString error;
    QVERIFY2(
        store.open(directory.filePath(QStringLiteral("staged.sqlite")), &error),
        qPrintable(error));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/staged.pdf");
    document.contentHash = QStringLiteral("staged");
    document.pageCount = 1;
    PdfChunk chunk;
    chunk.id = QStringLiteral("staged-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("staged evidence");
    chunk.chunkHash = QStringLiteral("staged-hash");
    QVERIFY2(store.replaceDocument(document, {chunk}, &error),
             qPrintable(error));
    const RagEmbeddingIdentity identity = testEmbeddingIdentity(
        QStringLiteral("staged-model"), QStringLiteral("rev"), 2);

    QString buildId;
    QVERIFY2(store.beginVectorBuild(document, identity, 1, &buildId, &error),
             qPrintable(error));
    QVERIFY(!buildId.isEmpty());
    RagCancellationToken cancel;
    QVERIFY2(store.storeVectorBatch(
                 buildId, {{chunk.id, chunk.chunkHash, {}, {1.0f, 0.0f}}},
                 cancel, &error),
             qPrintable(error));

    // Staged rows exist but are not query-readable, including from a second
    // connection (crash/restart sees the same Building state).
    QCOMPARE(store.loadVectors(document, identity, &error).size(), 0);
    QCOMPARE(store.vectorCount(document, identity, &error), 0);
    QCOMPARE(store.chunksMissingVectors(document, identity, 0, &error).size(),
             1);
    {
        RagIndexStore reader;
        QString readError;
        QVERIFY2(
            reader.open(directory.filePath(QStringLiteral("staged.sqlite")),
                        &readError),
            qPrintable(readError));
        QCOMPARE(reader.loadVectors(document, identity, &readError).size(), 0);
        RagIndexStore::PublishedVectorInfo staged;
        QVERIFY(reader.publishedVectorInfo(document, identity, &staged,
                                           &readError));
        QVERIFY(!staged.found);
    }

    QVERIFY2(store.publishVectorBuild(buildId, cancel, &error),
             qPrintable(error));
    QCOMPARE(store.loadVectors(document, identity, &error).size(), 1);
    QCOMPARE(store.vectorCount(document, identity, &error), 1);
    RagIndexStore::PublishedVectorInfo info;
    QVERIFY(store.publishedVectorInfo(document, identity, &info, &error));
    QVERIFY(info.found);
    QCOMPARE(info.buildId, buildId);
    QCOMPARE(info.dimension, 2);
}

void TestRagP1::testAbandonedBuildStaysUnreadable() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("abandoned.sqlite"));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/abandoned.pdf");
    document.contentHash = QStringLiteral("abandoned");
    document.pageCount = 1;
    PdfChunk chunk;
    chunk.id = QStringLiteral("abandoned-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("abandoned evidence");
    chunk.chunkHash = QStringLiteral("abandoned-hash");
    const RagEmbeddingIdentity identity = testEmbeddingIdentity(
        QStringLiteral("abandoned-model"), QStringLiteral("rev"), 2);
    RagCancellationToken cancel;
    {
        RagIndexStore store;
        QString error;
        QVERIFY2(store.open(databasePath, &error), qPrintable(error));
        QVERIFY2(store.replaceDocument(document, {chunk}, &error),
                 qPrintable(error));
        QString buildId;
        QVERIFY2(
            store.beginVectorBuild(document, identity, 1, &buildId, &error),
            qPrintable(error));
        QVERIFY2(store.storeVectorBatch(
                     buildId, {{chunk.id, chunk.chunkHash, {}, {1.0f, 0.0f}}},
                     cancel, &error),
                 qPrintable(error));
        // Close without abort/publish, like a killed process.
        store.close();
    }

    RagIndexStore reopened;
    QString error;
    QVERIFY2(reopened.open(databasePath, &error), qPrintable(error));
    QCOMPARE(reopened.documentChunkCount(document, &error), 1);
    QCOMPARE(reopened.loadVectors(document, identity, &error).size(), 0);
    QCOMPARE(reopened.vectorCount(document, identity, &error), 0);
    RagIndexStore::PublishedVectorInfo info;
    QVERIFY(reopened.publishedVectorInfo(document, identity, &info, &error));
    QVERIFY(!info.found);
}

void TestRagP1::testKilledProcessLeavesUnreadableBuild() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("killed.sqlite"));
#ifdef Q_OS_WIN
    const QString helperName = QStringLiteral("rag_build_crash_helper.exe");
#else
    const QString helperName = QStringLiteral("rag_build_crash_helper");
#endif
    const QString helper =
        QDir(QCoreApplication::applicationDirPath()).filePath(helperName);
    QVERIFY2(QFileInfo::exists(helper), qPrintable(helper));
    QProcess process;
    process.setProgram(helper);
    process.setArguments({databasePath});
    process.start();
    QVERIFY(process.waitForStarted(5000));
    QByteArray ready;
    while (!ready.contains("ready") && process.state() == QProcess::Running) {
        process.waitForReadyRead(5000);
        ready += process.readAllStandardOutput();
    }
    QVERIFY2(ready.contains("ready"), ready.constData());
    process.kill();
    QVERIFY(process.waitForFinished(5000));

    RagIndexStore reopened;
    QString error;
    QVERIFY2(reopened.open(databasePath, &error), qPrintable(error));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/crash-helper.pdf");
    document.contentHash = QStringLiteral("crash-helper");
    document.pageCount = 1;
    QCOMPARE(reopened.documentChunkCount(document, &error), 1);
    RagEmbeddingIdentity identity;
    identity.provider = QStringLiteral("ollama");
    identity.endpoint = QStringLiteral("http://127.0.0.1:1");
    identity.model = QStringLiteral("crash-helper:latest");
    identity.revision = QStringLiteral("crash-helper-digest");
    identity.policy = QStringLiteral("ollama-embed-v1");
    QCOMPARE(reopened.loadVectors(document, identity, &error).size(), 0);
    QCOMPARE(reopened.vectorCount(document, identity, &error), 0);
    RagIndexStore::PublishedVectorInfo info;
    QVERIFY(reopened.publishedVectorInfo(document, identity, &info, &error));
    QVERIFY(!info.found);
}

void TestRagP1::testFailedBuildKeepsPublishedVectors() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    RagIndexStore store;
    QString error;
    QVERIFY2(
        store.open(directory.filePath(QStringLiteral("keep.sqlite")), &error),
        qPrintable(error));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/keep.pdf");
    document.contentHash = QStringLiteral("keep");
    document.pageCount = 1;
    PdfChunk chunk;
    chunk.id = QStringLiteral("keep-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("keep evidence");
    chunk.chunkHash = QStringLiteral("keep-hash");
    QVERIFY2(store.replaceDocument(document, {chunk}, &error),
             qPrintable(error));
    const RagEmbeddingIdentity identity = testEmbeddingIdentity(
        QStringLiteral("keep-model"), QStringLiteral("rev"), 2);
    RagCancellationToken cancel;
    QVERIFY2(store.storeVectors(document, identity,
                                {{chunk.id, chunk.chunkHash, {}, {1.0f, 0.0f}}},
                                cancel, &error),
             qPrintable(error));
    RagIndexStore::PublishedVectorInfo before;
    QVERIFY(store.publishedVectorInfo(document, identity, &before, &error));
    QVERIFY(before.found);

    QString buildId;
    QVERIFY(store.beginVectorBuild(document, identity, 1, &buildId, &error));
    QVERIFY2(store.storeVectorBatch(
                 buildId, {{chunk.id, chunk.chunkHash, {}, {0.0f, 1.0f}}},
                 cancel, &error),
             qPrintable(error));
    QVERIFY(store.abortVectorBuild(buildId, &error));

    RagIndexStore::PublishedVectorInfo after;
    QVERIFY(store.publishedVectorInfo(document, identity, &after, &error));
    QVERIFY(after.found);
    QCOMPARE(after.buildId, before.buildId);
    const auto vectors = store.loadVectors(document, identity, &error);
    QCOMPARE(vectors.size(), 1);
    QCOMPARE(vectors.first().vector.first(), 1.0f);
}

void TestRagP1::testDimensionConflictDoesNotDeleteExistingSet() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(directory.filePath(QStringLiteral("dimension.sqlite")),
                        &error),
             qPrintable(error));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/dimension.pdf");
    document.contentHash = QStringLiteral("dimension");
    document.pageCount = 1;
    PdfChunk chunk;
    chunk.id = QStringLiteral("dimension-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("dimension evidence");
    chunk.chunkHash = QStringLiteral("dimension-hash");
    QVERIFY2(store.replaceDocument(document, {chunk}, &error),
             qPrintable(error));
    const RagEmbeddingIdentity identity = testEmbeddingIdentity(
        QStringLiteral("dimension-model"), QStringLiteral("rev"), 2);
    RagCancellationToken cancel;
    QVERIFY2(store.storeVectors(document, identity,
                                {{chunk.id, chunk.chunkHash, {}, {1.0f, 0.0f}}},
                                cancel, &error),
             qPrintable(error));

    // A second build for the same identity with another dimension must fail
    // without deleting the already published rows.
    QVERIFY2(!store.storeVectors(
                 document, identity,
                 {{chunk.id, chunk.chunkHash, {}, {1.0f, 0.0f, 0.0f}}}, cancel,
                 &error),
             "dimension conflict was accepted");
    QVERIFY(!error.isEmpty());
    const auto vectors = store.loadVectors(document, identity, &error);
    QCOMPARE(vectors.size(), 1);
    QCOMPARE(vectors.first().vector.size(), 2);
}

void TestRagP1::testTextReplacementInvalidatesVectorBuilds() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(directory.filePath(QStringLiteral("replace.sqlite")),
                        &error),
             qPrintable(error));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/replace.pdf");
    document.contentHash = QStringLiteral("replace");
    document.pageCount = 1;
    PdfChunk first;
    first.id = QStringLiteral("replace-a");
    first.document = document;
    first.text = QStringLiteral("first generation");
    first.chunkHash = QStringLiteral("replace-a-hash");
    QVERIFY2(store.replaceDocument(document, {first}, &error),
             qPrintable(error));
    const RagEmbeddingIdentity identity = testEmbeddingIdentity(
        QStringLiteral("replace-model"), QStringLiteral("rev"), 2);
    RagCancellationToken cancel;
    QVERIFY2(store.storeVectors(document, identity,
                                {{first.id, first.chunkHash, {}, {1.0f, 0.0f}}},
                                cancel, &error),
             qPrintable(error));
    QCOMPARE(store.loadVectors(document, identity, &error).size(), 1);

    PdfChunk second = first;
    second.id = QStringLiteral("replace-b");
    second.chunkHash = QStringLiteral("replace-b-hash");
    second.text = QStringLiteral("second generation");
    QVERIFY2(store.replaceDocument(document, {second}, &error),
             qPrintable(error));
    QCOMPARE(store.loadVectors(document, identity, &error).size(), 0);
    RagIndexStore::PublishedVectorInfo info;
    QVERIFY(store.publishedVectorInfo(document, identity, &info, &error));
    QVERIFY(!info.found);
}

void TestRagP1::testCleanupRemovesOnlyAbortedAndStaleBuilds() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("cleanup.sqlite"));
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/cleanup.pdf");
    document.contentHash = QStringLiteral("cleanup");
    document.pageCount = 1;
    PdfChunk chunk;
    chunk.id = QStringLiteral("cleanup-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("cleanup evidence");
    chunk.chunkHash = QStringLiteral("cleanup-hash");
    QVERIFY2(store.replaceDocument(document, {chunk}, &error),
             qPrintable(error));
    const RagEmbeddingIdentity identity = testEmbeddingIdentity(
        QStringLiteral("cleanup-model"), QStringLiteral("rev"), 2);
    RagCancellationToken cancel;
    QVERIFY2(store.storeVectors(document, identity,
                                {{chunk.id, chunk.chunkHash, {}, {1.0f, 0.0f}}},
                                cancel, &error),
             qPrintable(error));

    QString abortedId;
    QVERIFY(store.beginVectorBuild(document, identity, 1, &abortedId, &error));
    QVERIFY(store.abortVectorBuild(abortedId, &error));

    QString freshId;
    QVERIFY(store.beginVectorBuild(document, identity, 1, &freshId, &error));
    QVERIFY2(store.storeVectorBatch(
                 freshId, {{chunk.id, chunk.chunkHash, {}, {0.0f, 1.0f}}},
                 cancel, &error),
             qPrintable(error));

    QString staleId;
    QVERIFY(store.beginVectorBuild(document, identity, 1, &staleId, &error));
    QVERIFY2(store.storeVectorBatch(
                 staleId, {{chunk.id, chunk.chunkHash, {}, {0.0f, 1.0f}}},
                 cancel, &error),
             qPrintable(error));

    const QString connectionName = QStringLiteral("rag-cleanup-sql");
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), connectionName);
        database.setDatabaseName(databasePath);
        QVERIFY(database.open());
        QSqlQuery query(database);
        query.prepare(QStringLiteral(
            "UPDATE vector_builds SET updated_at = ? WHERE build_id = ?"));
        query.addBindValue(QStringLiteral("2000-01-01T00:00:00.000Z"));
        query.addBindValue(staleId);
        QVERIFY(query.exec());
        database.close();
    }
    QSqlDatabase::removeDatabase(connectionName);

    QVERIFY2(store.cleanupVectorBuilds(&error), qPrintable(error));
    QCOMPARE(store.publishedVectorCount(&error), 1);
    QCOMPARE(store.loadVectors(document, identity, &error).size(), 1);

    const QString verifyConnection = QStringLiteral("rag-cleanup-verify");
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), verifyConnection);
        database.setDatabaseName(databasePath);
        QVERIFY(database.open());
        QSqlQuery query(database);
        QVERIFY(query.exec(
            QStringLiteral("SELECT build_id, status FROM vector_builds")));
        QStringList kept;
        int complete = 0;
        int building = 0;
        while (query.next()) {
            kept.append(query.value(0).toString());
            const int status = query.value(1).toInt();
            if (status == 1) {
                ++complete;
            } else if (status == 0) {
                ++building;
            }
        }
        QCOMPARE(kept.size(), 2);
        QCOMPARE(complete, 1);
        QCOMPARE(building, 1);
        QCOMPARE(kept.contains(freshId), true);
        QCOMPARE(kept.contains(abortedId), false);
        QCOMPARE(kept.contains(staleId), false);
        database.close();
    }
    QSqlDatabase::removeDatabase(verifyConnection);
}

void TestRagP1::testIndexFileIsOwnerOnly() {
#ifdef Q_OS_WIN
    QSKIP("POSIX permissions are not available on Windows");
#else
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("permissions.sqlite"));

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));

    const auto permissions = QFileInfo(databasePath).permissions();
    QVERIFY(permissions.testFlag(QFileDevice::ReadOwner));
    QVERIFY(permissions.testFlag(QFileDevice::WriteOwner));
    QVERIFY(!permissions.testFlag(QFileDevice::ReadGroup));
    QVERIFY(!permissions.testFlag(QFileDevice::ReadOther));
    QVERIFY(!permissions.testFlag(QFileDevice::WriteGroup));
    QVERIFY(!permissions.testFlag(QFileDevice::WriteOther));
#endif
}

void TestRagP1::testClearAllRemovesTextBytes() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("secure-clear.sqlite"));

    const QString marker = QStringLiteral("SECURE_DELETE_MARKER_9f4a");
    DocumentKey document;
    document.canonicalPath = directory.filePath(QStringLiteral("secure.pdf"));
    document.contentHash = QStringLiteral("secure-hash");

    PdfChunk chunk;
    chunk.id = QStringLiteral("secure-chunk");
    chunk.document = document;
    chunk.pageStart = 0;
    chunk.pageEnd = 0;
    chunk.text = marker;
    chunk.chunkHash = QStringLiteral("secure-chunk-hash");

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(databasePath, &error), qPrintable(error));
    QVERIFY2(store.replaceDocument(document, {chunk}, &error),
             qPrintable(error));
    QFile databaseFile(databasePath);
    QVERIFY(databaseFile.open(QIODevice::ReadOnly));
    QVERIFY(databaseFile.readAll().contains(marker.toUtf8()));
    databaseFile.close();

    QVERIFY2(store.clearAll(&error), qPrintable(error));
    store.close();

    QVERIFY(databaseFile.open(QIODevice::ReadOnly));
    QVERIFY(!databaseFile.readAll().contains(marker.toUtf8()));
}

void TestRagP1::testConcurrentWritersAreSerialized() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
        directory.filePath(QStringLiteral("rag.sqlite"));

    auto writeDocument = [databasePath](const QString& id) {
        RagIndexStore store;
        QString error;
        if (!store.open(databasePath, &error)) {
            return error;
        }
        DocumentKey document;
        document.canonicalPath = QStringLiteral("/tmp/%1.pdf").arg(id);
        document.contentHash = id;
        QVector<PdfChunk> chunks;
        chunks.reserve(100);
        for (int index = 0; index < 100; ++index) {
            PdfChunk chunk;
            chunk.id = QStringLiteral("%1-%2").arg(id).arg(index);
            chunk.document = document;
            chunk.pageStart = index;
            chunk.pageEnd = index;
            chunk.text = QStringLiteral("concurrent evidence %1").arg(index);
            chunk.chunkHash = chunk.id + QStringLiteral("-hash");
            chunks.append(std::move(chunk));
        }
        return store.replaceDocument(document, chunks, &error) ? QString()
                                                               : error;
    };

    QFuture<QString> first =
        QtConcurrent::run(writeDocument, QStringLiteral("document-a"));
    QFuture<QString> second =
        QtConcurrent::run(writeDocument, QStringLiteral("document-b"));
    first.waitForFinished();
    second.waitForFinished();
    QVERIFY2(first.result().isEmpty(), qPrintable(first.result()));
    QVERIFY2(second.result().isEmpty(), qPrintable(second.result()));
}

QTEST_MAIN(TestRagP1)
#include "test_rag_p1.moc"
