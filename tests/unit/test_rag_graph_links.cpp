#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QUuid>
#include <QtTest/QtTest>

#include "rag/index/DocumentStructureGraph.h"
#include "rag/index/RagIndexStore.h"
#include "rag/retrieve/EvidenceExpander.h"

using namespace Rag;

namespace {

DocumentKey document(const QString& hash = QStringLiteral("graph-document")) {
    DocumentKey result;
    result.contentHash = hash;
    result.canonicalPath = QStringLiteral("/") + hash + QStringLiteral(".pdf");
    result.pageCount = 12;
    return result;
}

PdfChunk chunk(const DocumentKey& key, const QString& id, const QString& text,
               int page, const QString& section = {}) {
    PdfChunk result;
    result.id = id;
    result.document = key;
    result.text = text;
    result.pageStart = page;
    result.pageEnd = page;
    result.sectionPath = section;
    result.chunkHash = id + QStringLiteral("-hash");
    result.charLength = text.size();
    result.locations = {{page, 0, int(text.size()), {QRectF(10, 20, 50, 12)}}};
    return result;
}

QVector<PdfChunk> fixture(const DocumentKey& key) {
    return {
        chunk(key, "intro", "See Figure 4 and 第 3.1 节 for the proof.", 0,
              "Intro"),
        chunk(key, "sibling", "A local neighbouring introduction.", 1, "Intro"),
        chunk(key, "figure", "Figure 4: Independent rendering pipeline.", 5),
        chunk(key, "section",
              QStringLiteral("第 3.1 节 证明\nThe remote proof."), 8)};
}

class SqlProbe {
public:
    explicit SqlProbe(const QString& path)
        : name(QUuid::createUuid().toString(QUuid::WithoutBraces)),
          db(QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name)) {
        db.setDatabaseName(path);
        db.open();
        QSqlQuery pragma(db);
        pragma.exec(QStringLiteral("PRAGMA foreign_keys = ON"));
    }
    ~SqlProbe() {
        db.close();
        db = QSqlDatabase();
        QSqlDatabase::removeDatabase(name);
    }
    QString name;
    QSqlDatabase db;
};

}  // namespace

class TestRagGraphLinks : public QObject {
    Q_OBJECT
private slots:
    void crossReferencesAndPriority();
    void graphExpansionPreservesRemoteIdentity();
    void rebuildInvalidatesPolicyAndIdentity();
    void stalePublicationCannotSurviveDeleteRecreate();
    void failedPublicationRollsBackExistingGraph();
    void cancelledPublicationPreservesGraph();
    void compositeForeignKeysAndCascade();
    void migrationPreservesVersionThreeContent();
    void zeroEdgesAreStillMarkedBuilt();
    void boundedSiblingEdges();
    void outlineAnchorsBeatProseMentions();
    void queryNormalizationAndSourceOrder();
};

void TestRagGraphLinks::crossReferencesAndPriority() {
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open({}, &error), qPrintable(error));
    const auto key = document();
    QVERIFY2(store.replaceDocument(key, fixture(key), "chunk-v1", &error),
             qPrintable(error));
    QVERIFY2(store.ensureGraphLinks(key, {}, &error), qPrintable(error));
    const auto evidence = store.allEvidence(key, &error);
    QCOMPARE(evidence.size(), 4);
    const auto linked = store.linkedEvidence(key, evidence.first(), 2, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(linked.size(), 2);
    QCOMPARE(linked[0].chunkId, QStringLiteral("figure"));
    QCOMPARE(linked[1].chunkId, QStringLiteral("section"));
    QCOMPARE(linked[0].locations.first().pageIndex, 5);
    QCOMPARE(linked[1].locations.first().pageIndex, 8);
}

void TestRagGraphLinks::graphExpansionPreservesRemoteIdentity() {
    RagIndexStore store;
    QString error;
    QVERIFY(store.open({}, &error));
    const auto key = document();
    QVERIFY(store.replaceDocument(key, fixture(key), &error));
    QVERIFY(store.ensureGraphLinks(key, {}, &error));
    auto anchor = store.allEvidence(key).first();
    anchor.rank = 0;
    EvidenceExpansion options;
    options.neighborRadius = 0;
    const auto expanded =
        EvidenceExpander::expand({anchor}, store, key, options, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(expanded.size(), 3);
    QHash<QString, RagEvidence> byId;
    for (const auto& item : expanded)
        byId.insert(item.chunkId, item);
    QVERIFY(byId.contains("intro"));
    QCOMPARE(byId.value("figure").pageStart, 5);
    QCOMPARE(byId.value("figure").pageEnd, 5);
    QCOMPARE(byId.value("section").locations.first().boundingRects.first(),
             QRectF(10, 20, 50, 12));
    options.graphEnabled = false;
    QCOMPARE(EvidenceExpander::expand({anchor}, store, key, options).size(), 1);
}

void TestRagGraphLinks::rebuildInvalidatesPolicyAndIdentity() {
    RagIndexStore store;
    QString error;
    QVERIFY(store.open({}, &error));
    const auto key = document();
    QVERIFY(store.replaceDocument(key, fixture(key), "chunk-v1", &error));
    QVERIFY(store.ensureGraphLinks(key, {}, &error));
    RagIndexStore::GraphSnapshot old;
    QVERIFY(store.graphSnapshot(key, &old, {}, &error));
    QCOMPARE(old.linkPolicy, DocumentStructureGraph::policyId());
    QVERIFY(!old.indexBuildId.isEmpty());
    QVERIFY(store.replaceDocument(key, fixture(key), "chunk-v2", &error));
    RagIndexStore::GraphSnapshot fresh;
    QVERIFY(store.graphSnapshot(key, &fresh, {}, &error));
    QVERIFY(old.indexBuildId != fresh.indexBuildId);
    QVERIFY(fresh.linkPolicy.isEmpty());
    QVERIFY(store.linkedEvidence(key, fresh.chunks.first()).isEmpty());
    QVERIFY(!store.publishGraphLinks(
        old, DocumentStructureGraph::build(old.chunks), {}, &error));
    QVERIFY(error.contains("identity"));
    QVERIFY(store.ensureGraphLinks(key, {}, &error));
    QCOMPARE(store.linkedEvidence(key, fresh.chunks.first()).size(), 2);
}

void TestRagGraphLinks::stalePublicationCannotSurviveDeleteRecreate() {
    RagIndexStore store;
    QString error;
    QVERIFY(store.open({}, &error));
    const auto key = document();
    QVERIFY(store.replaceDocument(key, fixture(key), &error));
    RagIndexStore::GraphSnapshot old;
    QVERIFY(store.graphSnapshot(key, &old, {}, &error));
    QVERIFY(store.removeDocumentPath(key.canonicalPath, &error));
    QVERIFY(store.replaceDocument(key, fixture(key), &error));
    QVERIFY(!store.publishGraphLinks(
        old, DocumentStructureGraph::build(old.chunks), {}, &error));
    QVERIFY(error.contains("identity"));
    RagIndexStore::GraphSnapshot fresh;
    QVERIFY(store.graphSnapshot(key, &fresh, {}, &error));
    QVERIFY(fresh.linkPolicy.isEmpty());
    QVERIFY(old.indexBuildId != fresh.indexBuildId);
}

void TestRagGraphLinks::failedPublicationRollsBackExistingGraph() {
    RagIndexStore store;
    QString error;
    QVERIFY(store.open({}, &error));
    const auto key = document();
    QVERIFY(store.replaceDocument(key, fixture(key), &error));
    QVERIFY(store.ensureGraphLinks(key, {}, &error));
    RagIndexStore::GraphSnapshot snapshot;
    QVERIFY(store.graphSnapshot(key, &snapshot, {}, &error));
    const QVector<DocumentStructureLink> invalid{
        {"intro", "figure", "cross_ref", 1.0},
        {"intro", "does-not-exist", "cross_ref", 1.0}};
    QVERIFY(!store.publishGraphLinks(snapshot, invalid, {}, &error));
    QVERIFY(!error.isEmpty());
    const auto remaining =
        store.linkedEvidence(key, snapshot.chunks.first(), 2, &error);
    QCOMPARE(remaining.size(), 2);
    QCOMPARE(remaining[1].chunkId, QStringLiteral("section"));
    RagIndexStore::GraphSnapshot unchanged;
    QVERIFY(store.graphSnapshot(key, &unchanged));
    QCOMPARE(unchanged.linkPolicy, DocumentStructureGraph::policyId());
}

void TestRagGraphLinks::cancelledPublicationPreservesGraph() {
    RagIndexStore store;
    QString error;
    QVERIFY(store.open({}, &error));
    const auto key = document();
    QVERIFY(store.replaceDocument(key, fixture(key), &error));
    QVERIFY(store.ensureGraphLinks(key, {}, &error));
    RagIndexStore::GraphSnapshot snapshot;
    QVERIFY(store.graphSnapshot(key, &snapshot));
    RagCancellationToken cancellation;
    cancellation.cancel();
    QVERIFY(!store.publishGraphLinks(snapshot, {}, cancellation, &error));
    QCOMPARE(store.linkedEvidence(key, snapshot.chunks.first()).size(), 2);
    QVERIFY(!store.graphSnapshot(key, &snapshot, cancellation, &error));
}

void TestRagGraphLinks::compositeForeignKeysAndCascade() {
    QTemporaryDir dir;
    const QString path = dir.filePath("graph.sqlite");
    RagIndexStore store;
    QString error;
    QVERIFY(store.open(path, &error));
    const auto key = document();
    const auto other = document("other-document");
    QVERIFY(store.replaceDocument(key, fixture(key), &error));
    QVERIFY(store.replaceDocument(
        other, {chunk(other, "other-chunk", "Different source", 0)}, &error));
    QVERIFY(store.ensureGraphLinks(key, {}, &error));
    SqlProbe probe(path);
    QSqlQuery invalid(probe.db);
    QVERIFY(!invalid.exec(QStringLiteral(
        "INSERT INTO chunk_links VALUES "
        "('graph-document', 'intro', 'other-chunk', 'cross_ref', 1.0)")));
    QVERIFY(!invalid.exec(QStringLiteral(
        "INSERT INTO chunk_links VALUES "
        "('graph-document', 'missing', 'figure', 'cross_ref', 1.0)")));
    QVERIFY(invalid.exec(
        QStringLiteral("DELETE FROM chunks WHERE chunk_id = 'figure'")));
    QSqlQuery count(probe.db);
    QVERIFY(count.exec(QStringLiteral(
        "SELECT COUNT(*) FROM chunk_links "
        "WHERE src_chunk_id = 'figure' OR dst_chunk_id = 'figure'")));
    QVERIFY(count.next());
    QCOMPARE(count.value(0).toInt(), 0);
    count.finish();
    QVERIFY(store.clearAll(&error));
    QVERIFY(count.exec(QStringLiteral("SELECT COUNT(*) FROM chunk_links")));
    QVERIFY(count.next());
    QCOMPARE(count.value(0).toInt(), 0);
}

void TestRagGraphLinks::migrationPreservesVersionThreeContent() {
    QTemporaryDir dir;
    const QString path = dir.filePath("legacy.sqlite");
    {
        SqlProbe legacy(path);
        QSqlQuery query(legacy.db);
        QVERIFY(query.exec(QStringLiteral(
            "CREATE TABLE documents("
            "document_hash TEXT PRIMARY KEY, file_size INTEGER NOT NULL, "
            "modified_time TEXT NOT NULL, page_count INTEGER NOT NULL, "
            "chunker_policy TEXT NOT NULL DEFAULT '')")));
        QVERIFY(query.exec(QStringLiteral(
            "CREATE TABLE chunks("
            "chunk_id TEXT PRIMARY KEY, document_hash TEXT NOT NULL, "
            "page_start INTEGER NOT NULL, page_end INTEGER NOT NULL, "
            "section_path TEXT, text TEXT NOT NULL, chunk_hash TEXT NOT NULL, "
            "char_start INTEGER NOT NULL, char_length INTEGER NOT NULL, "
            "locations_json TEXT NOT NULL)")));
        QVERIFY(query.exec(
            QStringLiteral("INSERT INTO documents VALUES('old',0,'',1,'v1')")));
        QVERIFY(query.exec(
            QStringLiteral("INSERT INTO chunks VALUES('old-chunk','old',0,0,'',"
                           "'Original content','old-hash',0,16,'[]')")));
        QVERIFY(query.exec(QStringLiteral("PRAGMA user_version = 3")));
    }
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(path, &error), qPrintable(error));
    const auto key = document("old");
    const auto content = store.allEvidence(key, &error);
    QCOMPARE(content.size(), 1);
    QCOMPARE(content.first().text, QStringLiteral("Original content"));
    RagIndexStore::GraphSnapshot snapshot;
    QVERIFY2(store.graphSnapshot(key, &snapshot, {}, &error),
             qPrintable(error));
    QVERIFY(!snapshot.indexBuildId.isEmpty());
    QVERIFY(snapshot.linkPolicy.isEmpty());
    QVERIFY2(store.ensureGraphLinks(key, {}, &error), qPrintable(error));
    QVERIFY(store.graphSnapshot(key, &snapshot));
    QCOMPARE(snapshot.linkPolicy, DocumentStructureGraph::policyId());
}

void TestRagGraphLinks::zeroEdgesAreStillMarkedBuilt() {
    RagIndexStore store;
    QString error;
    QVERIFY(store.open({}, &error));
    const auto key = document();
    QVERIFY(store.replaceDocument(
        key, {chunk(key, "plain", "No labels or sections.", 0)}, &error));
    QVERIFY(store.ensureGraphLinks(key, {}, &error));
    RagIndexStore::GraphSnapshot snapshot;
    QVERIFY(store.graphSnapshot(key, &snapshot));
    QCOMPARE(snapshot.linkPolicy, DocumentStructureGraph::policyId());
    QVERIFY(store.linkedEvidence(key, snapshot.chunks.first()).isEmpty());
}

void TestRagGraphLinks::boundedSiblingEdges() {
    QVector<RagEvidence> chunks;
    for (int i = 0; i < 1000; ++i) {
        RagEvidence item;
        item.chunkId = QString::number(i);
        item.documentHash = "same-document";
        item.pageStart = i;
        item.pageEnd = i;
        item.sectionPath = "One big section";
        item.text = "Plain section text";
        chunks.append(item);
    }
    const auto links = DocumentStructureGraph::build(chunks);
    QVERIFY(links.size() <= chunks.size() * 3);
    QVERIFY(links.size() > chunks.size());
    RagCancellationToken cancelled;
    cancelled.cancel();
    QVERIFY(DocumentStructureGraph::build(chunks, cancelled).isEmpty());
}

void TestRagGraphLinks::outlineAnchorsBeatProseMentions() {
    const auto make = [](const QString& id, const QString& text, int page,
                         const QString& section) {
        RagEvidence item;
        item.chunkId = id;
        item.documentHash = QStringLiteral("same-document");
        item.pageStart = item.pageEnd = page;
        item.sectionPath = section;
        item.text = text;
        return item;
    };
    const QVector<RagEvidence> chunks{
        make(QStringLiteral("ref"), QStringLiteral("See Section 3."), 0,
             QStringLiteral("2 Background")),
        make(QStringLiteral("prose"),
             QStringLiteral("Section 3 describes the method"), 1,
             QStringLiteral("1 Intro")),
        make(QStringLiteral("heading"), QStringLiteral("Implementation."), 5,
             QStringLiteral("3 Method"))};
    const auto links = DocumentStructureGraph::build(chunks);
    bool resolved = false;
    for (const auto& link : links) {
        if (link.sourceId == QStringLiteral("ref") &&
            link.type == QStringLiteral("cross_ref")) {
            QCOMPARE(link.targetId, QStringLiteral("heading"));
            resolved = true;
        }
    }
    QVERIFY(resolved);

    // Without an outline, a prose sentence is not a definition.
    const QVector<RagEvidence> bare{
        make(QStringLiteral("bare-ref"), QStringLiteral("See Section 3."), 7,
             {}),
        make(QStringLiteral("bare-prose"),
             QStringLiteral("Section 3 describes the method."), 8, {})};
    QVERIFY(DocumentStructureGraph::build(bare).isEmpty());
}

void TestRagGraphLinks::queryNormalizationAndSourceOrder() {
    QCOMPARE(RagIndexStore::normalizedFtsQuery("beta alpha"),
             RagIndexStore::normalizedFtsQuery("alpha beta"));
    const auto terms =
        RagIndexStore::queryTermsFor(QStringLiteral("这个问题的答案"));
    QVERIFY(terms.contains(QStringLiteral("问 题")));
    RagIndexStore store;
    QString error;
    QVERIFY(store.open({}, &error));
    const auto key = document();
    auto earlier = chunk(key, "early", "Early source", 0);
    auto later = chunk(key, "later", "Later source", 3);
    QVERIFY(store.replaceDocument(key, {later, earlier}, &error));
    QCOMPARE(store.allEvidence(key).first().chunkId, QStringLiteral("early"));
    RagCancellationToken cancelled;
    cancelled.cancel();
    QVERIFY(store.allEvidence(key, &error, &cancelled).isEmpty());
    QVERIFY(!error.isEmpty());
}

QTEST_GUILESS_MAIN(TestRagGraphLinks)
#include "test_rag_graph_links.moc"
