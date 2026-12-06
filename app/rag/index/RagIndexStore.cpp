#include "RagIndexStore.h"

#include <QChar>
#include <QDataStream>
#include <QDebug>
#include <QFile>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QStringList>
#include <QUuid>
#include <algorithm>
#include <cmath>

namespace Rag {
namespace {

constexpr int kSchemaVersion = 8;

QString databaseError(const QSqlQuery& query) {
    return query.lastError().text();
}

QString databaseError(const QSqlDatabase& database) {
    return database.lastError().text();
}

QMutex& writeMutex() {
    static QMutex mutex;
    return mutex;
}

constexpr int kBuildBuilding = 0;
constexpr int kBuildComplete = 1;
constexpr int kBuildAborted = 2;

bool vectorIsUsable(const QVector<float>& vector) {
    if (vector.isEmpty()) {
        return false;
    }
    double norm = 0.0;
    for (float value : vector) {
        if (!std::isfinite(value)) {
            return false;
        }
        norm += double(value) * double(value);
    }
    return std::isfinite(norm) && norm > 0.0;
}

QByteArray encodeVector(const QVector<float>& vector) {
    QByteArray bytes;
    QDataStream stream(&bytes, QIODevice::WriteOnly);
    stream.setFloatingPointPrecision(QDataStream::SinglePrecision);
    for (float value : vector) {
        stream << value;
    }
    return bytes;
}

bool decodeVector(const QByteArray& bytes, int dimension,
                  QVector<float>* vector) {
    if (!vector || dimension <= 0 || qint64(dimension) * 4 != bytes.size()) {
        return false;
    }
    QDataStream stream(bytes);
    stream.setFloatingPointPrecision(QDataStream::SinglePrecision);
    vector->clear();
    vector->reserve(dimension);
    for (int i = 0; i < dimension; ++i) {
        float value = 0.0f;
        stream >> value;
        vector->append(value);
    }
    return vector->size() == dimension && vectorIsUsable(*vector);
}

bool isCjkCharacter(const QChar character) {
    const ushort code = character.unicode();
    return (code >= 0x3400 && code <= 0x4DBF) ||
           (code >= 0x4E00 && code <= 0x9FFF) ||
           (code >= 0xF900 && code <= 0xFAFF);
}

QStringList ftsTokensFor(const QString& text) {
    QStringList tokens;
    QString token;

    auto flushToken = [&tokens, &token]() {
        if (!token.isEmpty()) {
            tokens.append(token);
            token.clear();
        }
    };

    for (const QChar character : text) {
        if (isCjkCharacter(character)) {
            flushToken();
            tokens.append(QString(character));
            continue;
        }

        if (character.isLetterOrNumber() || character == QChar('_')) {
            token.append(character);
            continue;
        }

        flushToken();
    }
    flushToken();
    return tokens;
}

QString ftsTextFor(const QString& text) {
    return ftsTokensFor(text).join(QChar(' '));
}

bool isEnglishStopword(const QString& token) {
    static const QSet<QString> stopwords = {
        QStringLiteral("a"),      QStringLiteral("an"),
        QStringLiteral("and"),    QStringLiteral("are"),
        QStringLiteral("as"),     QStringLiteral("at"),
        QStringLiteral("be"),     QStringLiteral("been"),
        QStringLiteral("but"),    QStringLiteral("by"),
        QStringLiteral("can"),    QStringLiteral("could"),
        QStringLiteral("did"),    QStringLiteral("do"),
        QStringLiteral("does"),   QStringLiteral("for"),
        QStringLiteral("from"),   QStringLiteral("has"),
        QStringLiteral("have"),   QStringLiteral("he"),
        QStringLiteral("her"),    QStringLiteral("his"),
        QStringLiteral("how"),    QStringLiteral("i"),
        QStringLiteral("if"),     QStringLiteral("in"),
        QStringLiteral("is"),     QStringLiteral("it"),
        QStringLiteral("its"),    QStringLiteral("may"),
        QStringLiteral("me"),     QStringLiteral("might"),
        QStringLiteral("my"),     QStringLiteral("of"),
        QStringLiteral("on"),     QStringLiteral("or"),
        QStringLiteral("our"),    QStringLiteral("she"),
        QStringLiteral("should"), QStringLiteral("than"),
        QStringLiteral("that"),   QStringLiteral("the"),
        QStringLiteral("their"),  QStringLiteral("them"),
        QStringLiteral("then"),   QStringLiteral("there"),
        QStringLiteral("these"),  QStringLiteral("they"),
        QStringLiteral("this"),   QStringLiteral("those"),
        QStringLiteral("to"),     QStringLiteral("was"),
        QStringLiteral("we"),     QStringLiteral("were"),
        QStringLiteral("what"),   QStringLiteral("when"),
        QStringLiteral("where"),  QStringLiteral("which"),
        QStringLiteral("who"),    QStringLiteral("why"),
        QStringLiteral("will"),   QStringLiteral("with"),
        QStringLiteral("would"),  QStringLiteral("you"),
        QStringLiteral("your")};
    return stopwords.contains(token.toLower());
}

bool isCjkStopword(const QChar character) {
    static const QSet<QChar> stopwords = {
        QChar(0x7684),  // 的
        QChar(0x662F),  // 是
        QChar(0x4EC0),  // 什
        QChar(0x4E48),  // 么
        QChar(0x8FD9),  // 这
        QChar(0x90A3),  // 那
        QChar(0x5417),  // 吗
        QChar(0x5462),  // 呢
        QChar(0x4E86),  // 了
        QChar(0x4E0E),  // 与
        QChar(0x8BF7)   // 请
    };
    return stopwords.contains(character);
}

QString quoteFtsTerm(const QString& term) {
    QString escaped = term;
    escaped.replace(QChar('"'), QStringLiteral("\"\""));
    return QStringLiteral("\"%1\"").arg(escaped);
}

void appendTerm(QStringList* terms, QSet<QString>* seen, const QString& term) {
    if (term.isEmpty() || seen->contains(term)) {
        return;
    }
    seen->insert(term);
    terms->append(term);
}

QStringList makeQueryTerms(const QString& query) {
    QStringList terms;
    QSet<QString> seen;
    QString cjkRun;
    QString englishToken;
    QVector<QString> cjkRuns;

    auto flushCjkRun = [&cjkRuns, &cjkRun]() {
        if (!cjkRun.isEmpty()) {
            cjkRuns.append(cjkRun);
            cjkRun.clear();
        }
    };

    auto flushEnglish = [&terms, &seen, &englishToken]() {
        if (englishToken.isEmpty()) {
            return;
        }
        if (!isEnglishStopword(englishToken)) {
            appendTerm(&terms, &seen, englishToken.toLower());
        }
        englishToken.clear();
    };

    for (const QChar character : query) {
        if (isCjkCharacter(character)) {
            flushEnglish();
            if (isCjkStopword(character)) {
                flushCjkRun();
            } else {
                cjkRun.append(character);
            }
            continue;
        }

        flushCjkRun();
        if (character.isLetterOrNumber() || character == QChar('_')) {
            englishToken.append(character);
        } else {
            flushEnglish();
        }
    }
    flushCjkRun();
    flushEnglish();

    bool hasCjkBigram = false;
    for (const QString& run : cjkRuns) {
        if (run.size() >= 2) {
            hasCjkBigram = true;
            break;
        }
    }
    for (const QString& run : cjkRuns) {
        if (run.size() >= 2) {
            // FTS5 phrases match adjacent tokens. Indexing stores CJK text
            // one character per token, so adjacent-character phrases avoid
            // the "every chunk matches" problem of OR-ing single characters.
            for (int i = 0; i + 1 < run.size(); ++i) {
                appendTerm(
                    &terms, &seen,
                    QStringLiteral("%1 %2").arg(run.at(i)).arg(run.at(i + 1)));
            }
        } else if (!hasCjkBigram) {
            appendTerm(&terms, &seen, run);
        }
    }

    if (terms.isEmpty()) {
        // A query consisting only of stopwords still needs a useful fallback.
        for (const QString& token : ftsTokensFor(query)) {
            appendTerm(&terms, &seen, token);
        }
    }
    return terms;
}

}  // namespace

RagIndexStore::RagIndexStore() = default;

RagIndexStore::~RagIndexStore() { close(); }

bool RagIndexStore::open(const QString& databasePath, QString* error) {
    setError(error, QString());
    close();

    m_connectionName =
        QStringLiteral("rag_index_%1")
            .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    m_database =
        QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    if (!databasePath.isEmpty()) {
        // Create the database with owner-only permissions before SQLite writes
        // anything into it. This avoids a window where the file is readable by
        // other local users.
        QFile file(databasePath);
        if (!file.exists()) {
            if (!file.open(QIODevice::WriteOnly)) {
                setError(error, QStringLiteral("Cannot create index database"));
                close();
                return false;
            }
            file.close();
            file.setPermissions(QFileDevice::ReadOwner |
                                QFileDevice::WriteOwner);
        }
    }

    m_database.setDatabaseName(
        databasePath.isEmpty() ? QStringLiteral(":memory:") : databasePath);
    if (!m_database.open()) {
        setError(error, databaseError(m_database));
        close();
        return false;
    }

    QSqlQuery pragma(m_database);
    if (!pragma.exec(QStringLiteral("PRAGMA busy_timeout = 5000"))) {
        setError(error, databaseError(pragma));
        close();
        return false;
    }
    // Migrations rebuild tables, so foreign keys must be disabled until the
    // schema is at the expected version.
    if (!pragma.exec(QStringLiteral("PRAGMA foreign_keys = OFF"))) {
        setError(error, databaseError(pragma));
        close();
        return false;
    }
    if (!initializeSchema(error)) {
        close();
        return false;
    }
    if (!pragma.exec(QStringLiteral("PRAGMA foreign_keys = ON"))) {
        setError(error, databaseError(pragma));
        close();
        return false;
    }
    return true;
}

void RagIndexStore::close() {
    if (m_connectionName.isEmpty()) {
        return;
    }

    if (m_database.isValid()) {
        m_database.close();
    }
    m_database = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connectionName);
    m_connectionName.clear();
}

bool RagIndexStore::isOpen() const {
    return m_database.isValid() && m_database.isOpen();
}

bool RagIndexStore::createSchema(QString* error) {
    const QStringList statements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS documents ("
                       "document_hash TEXT PRIMARY KEY,"
                       "file_size INTEGER NOT NULL,"
                       "modified_time TEXT NOT NULL,"
                       "page_count INTEGER NOT NULL,"
                       "extractor_policy TEXT NOT NULL DEFAULT '',"
                       "chunker_policy TEXT NOT NULL DEFAULT '',"
                       "index_build_id TEXT NOT NULL DEFAULT '',"
                       "link_policy TEXT NOT NULL DEFAULT ''"
                       ")"),
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS document_paths ("
            "document_hash TEXT NOT NULL,"
            "canonical_path TEXT NOT NULL,"
            "PRIMARY KEY(document_hash, canonical_path),"
            "FOREIGN KEY(document_hash) REFERENCES documents(document_hash) "
            "ON DELETE CASCADE"
            ")"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_document_paths_path "
                       "ON document_paths(canonical_path)"),
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS chunks ("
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
            ")"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_chunks_document "
                       "ON chunks(document_hash)"),
        QStringLiteral(
            "CREATE VIRTUAL TABLE IF NOT EXISTS chunks_fts USING fts5("
            "chunk_id UNINDEXED,"
            "document_hash UNINDEXED,"
            "section_path,"
            "text,"
            "tokenize='unicode61'"
            ")"),
        QStringLiteral("SELECT 1"),
        QStringLiteral("CREATE UNIQUE INDEX IF NOT EXISTS idx_chunks_doc_chunk "
                       "ON chunks(document_hash, chunk_id)"),
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS chunk_links ("
            "document_hash TEXT NOT NULL, src_chunk_id TEXT NOT NULL, "
            "dst_chunk_id TEXT NOT NULL, link_type TEXT NOT NULL, "
            "weight REAL NOT NULL, "
            "PRIMARY KEY(document_hash, src_chunk_id, dst_chunk_id, "
            "link_type), "
            "FOREIGN KEY(document_hash, src_chunk_id) "
            "REFERENCES chunks(document_hash, chunk_id) ON DELETE CASCADE, "
            "FOREIGN KEY(document_hash, dst_chunk_id) "
            "REFERENCES chunks(document_hash, chunk_id) ON DELETE CASCADE)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_chunk_links_src "
                       "ON chunk_links(document_hash, src_chunk_id)")};

    for (const QString& statement : statements) {
        QSqlQuery query(m_database);
        if (!query.exec(statement)) {
            setError(error, databaseError(query));
            return false;
        }
    }
    return true;
}

bool RagIndexStore::migrateSchemaFromVersionZero(QString* error) {
    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }

    auto rollback = [this, error](const QString& message) {
        m_database.rollback();
        setError(error, message);
        return false;
    };

    QSqlQuery createNew(m_database);
    if (!createNew.exec(QStringLiteral("CREATE TABLE documents_new ("
                                       "document_hash TEXT PRIMARY KEY,"
                                       "file_size INTEGER NOT NULL,"
                                       "modified_time TEXT NOT NULL,"
                                       "page_count INTEGER NOT NULL"
                                       ")"))) {
        return rollback(databaseError(createNew));
    }

    QSqlQuery copyDocuments(m_database);
    if (!copyDocuments.exec(QStringLiteral(
            "INSERT INTO documents_new(document_hash, file_size, "
            "modified_time, page_count) "
            "SELECT document_hash, file_size, modified_time, page_count "
            "FROM documents"))) {
        return rollback(databaseError(copyDocuments));
    }
    copyDocuments.finish();

    QSqlQuery createPaths(m_database);
    if (!createPaths.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS document_paths ("
            "document_hash TEXT NOT NULL,"
            "canonical_path TEXT NOT NULL,"
            "PRIMARY KEY(document_hash, canonical_path),"
            "FOREIGN KEY(document_hash) REFERENCES documents(document_hash) "
            "ON DELETE CASCADE"
            ")"))) {
        return rollback(databaseError(createPaths));
    }

    QSqlQuery copyPaths(m_database);
    if (!copyPaths.exec(QStringLiteral(
            "INSERT OR IGNORE INTO document_paths(document_hash, "
            "canonical_path) SELECT document_hash, canonical_path "
            "FROM documents"))) {
        return rollback(databaseError(copyPaths));
    }
    copyPaths.finish();

    QSqlQuery dropOld(m_database);
    if (!dropOld.exec(QStringLiteral("DROP TABLE documents"))) {
        return rollback(databaseError(dropOld));
    }

    QSqlQuery renameNew(m_database);
    if (!renameNew.exec(
            QStringLiteral("ALTER TABLE documents_new RENAME TO documents"))) {
        return rollback(databaseError(renameNew));
    }

    if (!m_database.commit()) {
        setError(error, databaseError(m_database));
        m_database.rollback();
        return false;
    }
    return true;
}

bool RagIndexStore::initializeSchema(QString* error) {
    auto readVersion = [this]() {
        QSqlQuery query(m_database);
        int version = 0;
        if (query.exec(QStringLiteral("PRAGMA user_version")) && query.next()) {
            version = query.value(0).toInt();
        }
        query.finish();
        return version;
    };

    int version = readVersion();
    if (version > kSchemaVersion) {
        setError(error, QStringLiteral("Unsupported index schema version"));
        return false;
    }
    // Fast path: an up-to-date database must not take the global write lock
    // or repeat CREATE/PRAGMA work on every query.
    if (version == kSchemaVersion) {
        return true;
    }

    QMutexLocker schemaLock(&writeMutex());
    version = readVersion();
    if (version > kSchemaVersion) {
        setError(error, QStringLiteral("Unsupported index schema version"));
        return false;
    }
    if (version == kSchemaVersion) {
        return true;
    }

    QSqlQuery tableQuery(m_database);
    tableQuery.prepare(QStringLiteral(
        "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?"));
    tableQuery.addBindValue(QStringLiteral("documents"));
    if (!tableQuery.exec()) {
        setError(error, databaseError(tableQuery));
        return false;
    }
    const bool hasDocuments = tableQuery.next();
    tableQuery.finish();

    if (hasDocuments) {
        QSqlQuery columnsQuery(m_database);
        if (!columnsQuery.exec(
                QStringLiteral("PRAGMA table_info(documents)"))) {
            setError(error, databaseError(columnsQuery));
            return false;
        }
        bool hasLegacyCanonicalPath = false;
        while (columnsQuery.next()) {
            if (columnsQuery.value(1).toString() ==
                QStringLiteral("canonical_path")) {
                hasLegacyCanonicalPath = true;
                break;
            }
        }
        columnsQuery.finish();
        if (hasLegacyCanonicalPath) {
            if (!migrateSchemaFromVersionZero(error)) {
                return false;
            }
        }
    }

    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }
    if (!createSchema(error) || !ensureChunkerPolicyColumn(error) ||
        !ensureGraphColumns(error)) {
        m_database.rollback();
        return false;
    }
    if (!ensureExtractorPolicyColumn(error)) {
        m_database.rollback();
        return false;
    }
    if (!ensureExtractionCoverageColumn(error)) {
        m_database.rollback();
        return false;
    }
    if (version < 6 && !migrateVectorIdentitySchema(error)) {
        m_database.rollback();
        return false;
    }

    QSqlQuery setVersion(m_database);
    if (!setVersion.exec(
            QStringLiteral("PRAGMA user_version = %1").arg(kSchemaVersion))) {
        setError(error, databaseError(setVersion));
        m_database.rollback();
        return false;
    }
    if (!m_database.commit()) {
        setError(error, databaseError(m_database));
        m_database.rollback();
        return false;
    }
    return true;
}

bool RagIndexStore::deleteVectorStateForHash(const QString& documentHash,
                                             QString* error) {
    const QStringList statements = {
        QStringLiteral("DELETE FROM document_vector_state WHERE document_hash "
                       "= ?"),
        QStringLiteral("DELETE FROM vector_builds WHERE document_hash = ?"),
        QStringLiteral("DELETE FROM chunk_vectors WHERE document_hash = ?")};
    for (const QString& sql : statements) {
        QSqlQuery query(m_database);
        query.prepare(sql);
        query.addBindValue(documentHash);
        if (!query.exec()) {
            setError(error, databaseError(query));
            return false;
        }
    }
    return true;
}

bool RagIndexStore::deleteContentForHash(const QString& documentHash,
                                         QString* error) {
    if (!deleteVectorStateForHash(documentHash, error)) {
        return false;
    }
    const QStringList statements = {
        QStringLiteral("DELETE FROM chunk_links WHERE document_hash = ?"),
        QStringLiteral("DELETE FROM chunk_vectors WHERE document_hash = ?"),
        QStringLiteral("DELETE FROM chunks_fts WHERE document_hash = ?"),
        QStringLiteral("DELETE FROM chunks WHERE document_hash = ?"),
        QStringLiteral("DELETE FROM document_paths WHERE document_hash = ?"),
        QStringLiteral("DELETE FROM documents WHERE document_hash = ?")};
    for (const QString& sql : statements) {
        QSqlQuery query(m_database);
        query.prepare(sql);
        query.addBindValue(documentHash);
        if (!query.exec()) {
            setError(error, databaseError(query));
            return false;
        }
    }
    return true;
}

bool RagIndexStore::ensureChunkerPolicyColumn(QString* error) {
    QSqlQuery columns(m_database);
    if (!columns.exec(QStringLiteral("PRAGMA table_info(documents)"))) {
        setError(error, databaseError(columns));
        return false;
    }
    bool hasColumn = false;
    while (columns.next()) {
        if (columns.value(1).toString() == QStringLiteral("chunker_policy")) {
            hasColumn = true;
            break;
        }
    }
    columns.finish();
    if (hasColumn) {
        return true;
    }
    // Version 1 databases predate the policy column. Indexes written before the
    // column existed cannot prove which strategy produced their chunks, so the
    // empty default never matches and the document is rebuilt once.
    QSqlQuery alter(m_database);
    if (!alter.exec(QStringLiteral(
            "ALTER TABLE documents ADD COLUMN chunker_policy TEXT NOT NULL "
            "DEFAULT ''"))) {
        setError(error, databaseError(alter));
        return false;
    }
    return true;
}

bool RagIndexStore::ensureExtractorPolicyColumn(QString* error) {
    QSqlQuery columns(m_database);
    if (!columns.exec(QStringLiteral("PRAGMA table_info(documents)"))) {
        setError(error, databaseError(columns));
        return false;
    }
    bool hasColumn = false;
    while (columns.next()) {
        if (columns.value(1).toString() == QStringLiteral("extractor_policy")) {
            hasColumn = true;
            break;
        }
    }
    columns.finish();
    if (hasColumn) {
        return true;
    }
    // Indexes written before extraction had a policy cannot prove which
    // extractor produced their text; the empty default never matches.
    QSqlQuery alter(m_database);
    if (!alter.exec(QStringLiteral(
            "ALTER TABLE documents ADD COLUMN extractor_policy TEXT NOT NULL "
            "DEFAULT ''"))) {
        setError(error, databaseError(alter));
        return false;
    }
    return true;
}

int RagIndexStore::vectorFormatVersion() { return 1; }

bool RagIndexStore::ensureExtractionCoverageColumn(QString* error) {
    QSqlQuery columns(m_database);
    if (!columns.exec(QStringLiteral("PRAGMA table_info(documents)"))) {
        setError(error, databaseError(columns));
        return false;
    }
    bool found = false;
    while (columns.next()) {
        found = found || columns.value(1).toString() ==
                             QStringLiteral("limited_pages_json");
    }
    columns.finish();
    if (found)
        return true;
    QSqlQuery alter(m_database);
    if (!alter.exec(QStringLiteral(
            "ALTER TABLE documents ADD COLUMN limited_pages_json TEXT"))) {
        setError(error, databaseError(alter));
        return false;
    }
    return true;
}

bool RagIndexStore::migrateVectorIdentitySchema(QString* error) {
    // Schema v5 stored vectors without a build/publish boundary. Those rows
    // cannot be distinguished from an interrupted build, so they are dropped.
    // Text, chunks, FTS, paths and conversations are untouched.
    // Called from initializeSchema() while it holds the write mutex and the
    // schema transaction; this function must not start its own.
    const QStringList statements = {
        QStringLiteral("DROP TABLE IF EXISTS chunk_vectors"),
        QStringLiteral("DROP TABLE IF EXISTS document_vector_state"),
        QStringLiteral("DROP TABLE IF EXISTS vector_builds"),
        QStringLiteral("DROP TABLE IF EXISTS vector_sets"),
        QStringLiteral("DROP INDEX IF EXISTS idx_vectors_doc_model"),
        QStringLiteral("DROP INDEX IF EXISTS idx_vectors_doc_identity"),
        QStringLiteral("CREATE TABLE vector_sets ("
                       "identity_key TEXT PRIMARY KEY,"
                       "format_version INTEGER NOT NULL,"
                       "provider TEXT NOT NULL,"
                       "endpoint TEXT NOT NULL,"
                       "model TEXT NOT NULL,"
                       "revision TEXT NOT NULL,"
                       "policy TEXT NOT NULL,"
                       "dimension INTEGER NOT NULL DEFAULT 0,"
                       "updated_at TEXT NOT NULL"
                       ")"),
        QStringLiteral("CREATE TABLE vector_builds ("
                       "build_id TEXT PRIMARY KEY,"
                       "document_hash TEXT NOT NULL,"
                       "identity_key TEXT NOT NULL,"
                       "format_version INTEGER NOT NULL,"
                       "status INTEGER NOT NULL,"
                       "expected_chunks INTEGER NOT NULL,"
                       "dimension INTEGER NOT NULL DEFAULT 0,"
                       "created_at TEXT NOT NULL,"
                       "updated_at TEXT NOT NULL"
                       ")"),
        QStringLiteral("CREATE INDEX idx_vector_builds_document "
                       "ON vector_builds(document_hash, identity_key, status)"),
        QStringLiteral("CREATE TABLE chunk_vectors ("
                       "build_id TEXT NOT NULL,"
                       "document_hash TEXT NOT NULL,"
                       "chunk_id TEXT NOT NULL,"
                       "chunk_hash TEXT NOT NULL,"
                       "dimension INTEGER NOT NULL,"
                       "vector BLOB NOT NULL,"
                       "PRIMARY KEY(build_id, chunk_id),"
                       "FOREIGN KEY(build_id) REFERENCES "
                       "vector_builds(build_id) ON DELETE CASCADE,"
                       "FOREIGN KEY(chunk_id) REFERENCES chunks(chunk_id) "
                       "ON DELETE CASCADE"
                       ")"),
        QStringLiteral("CREATE INDEX idx_vectors_document "
                       "ON chunk_vectors(document_hash)"),
        QStringLiteral("CREATE TABLE document_vector_state ("
                       "document_hash TEXT NOT NULL,"
                       "identity_key TEXT NOT NULL,"
                       "published_build_id TEXT NOT NULL,"
                       "format_version INTEGER NOT NULL,"
                       "dimension INTEGER NOT NULL,"
                       "chunk_count INTEGER NOT NULL,"
                       "updated_at TEXT NOT NULL,"
                       "PRIMARY KEY(document_hash, identity_key),"
                       "FOREIGN KEY(published_build_id) REFERENCES "
                       "vector_builds(build_id)"
                       ")")};
    for (const QString& sql : statements) {
        QSqlQuery query(m_database);
        if (!query.exec(sql)) {
            setError(error, databaseError(query));
            return false;
        }
    }
    return true;
}

bool RagIndexStore::replaceDocument(const DocumentKey& document,
                                    const QVector<PdfChunk>& chunks,
                                    QString* error,
                                    const RagCancellationToken* cancellation) {
    // An explicit empty string, not a null QString: the column is NOT NULL and
    // Qt binds a null QString as SQL NULL.
    return replaceDocument(document, chunks, QStringLiteral(""), error,
                           cancellation);
}

bool RagIndexStore::replaceDocument(const DocumentKey& document,
                                    const QVector<PdfChunk>& chunks,
                                    const QString& chunkerPolicy,
                                    QString* error,
                                    const RagCancellationToken* cancellation) {
    // An explicit empty string, not a null QString: the column is NOT NULL
    // and INSERT OR IGNORE would silently drop the row for a NULL.
    return replaceDocument(document, chunks, QStringLiteral(""), chunkerPolicy,
                           error, cancellation);
}

bool RagIndexStore::replaceDocument(const DocumentKey& document,
                                    const QVector<PdfChunk>& chunks,
                                    const QString& extractorPolicy,
                                    const QString& chunkerPolicy,
                                    QString* error,
                                    const RagCancellationToken* cancellation,
                                    const QVector<int>* limitedTextPages) {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (document.contentHash.isEmpty()) {
        setError(error, QStringLiteral("Document content hash is empty"));
        return false;
    }
    if (document.canonicalPath.isEmpty()) {
        setError(error, QStringLiteral("Document canonical path is empty"));
        return false;
    }
    QJsonArray limitedPages;
    if (limitedTextPages) {
        QSet<int> seen;
        for (int page : *limitedTextPages) {
            if (page < 0 || page >= document.pageCount || seen.contains(page)) {
                setError(error,
                         QStringLiteral("Invalid extraction coverage page"));
                return false;
            }
            seen.insert(page);
            limitedPages.append(page);
        }
    }
    if (cancellation && cancellation->isCancelled()) {
        setError(error, QStringLiteral("Indexing cancelled"));
        return false;
    }

    QMutexLocker writeLock(&writeMutex());
    if (cancellation && cancellation->isCancelled()) {
        setError(error, QStringLiteral("Indexing cancelled"));
        return false;
    }

    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }

    auto rollback = [this, error](const QString& message) {
        m_database.rollback();
        setError(error, message);
        return false;
    };

    QStringList oldHashes;
    {
        QSqlQuery query(m_database);
        query.prepare(
            QStringLiteral("SELECT document_hash FROM document_paths WHERE "
                           "canonical_path = ?"));
        query.addBindValue(document.canonicalPath);
        if (!query.exec()) {
            return rollback(databaseError(query));
        }
        while (query.next()) {
            oldHashes.append(query.value(0).toString());
        }
        query.finish();
    }

    for (const QString& oldHash : oldHashes) {
        if (oldHash == document.contentHash) {
            continue;
        }
        QSqlQuery removePath(m_database);
        removePath.prepare(
            QStringLiteral("DELETE FROM document_paths WHERE document_hash = ? "
                           "AND canonical_path = ?"));
        removePath.addBindValue(oldHash);
        removePath.addBindValue(document.canonicalPath);
        if (!removePath.exec()) {
            return rollback(databaseError(removePath));
        }

        QSqlQuery remainingPaths(m_database);
        remainingPaths.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM document_paths WHERE document_hash = ?"));
        remainingPaths.addBindValue(oldHash);
        if (!remainingPaths.exec() || !remainingPaths.next()) {
            return rollback(databaseError(remainingPaths));
        }
        const int remainingPathCount = remainingPaths.value(0).toInt();
        remainingPaths.finish();
        if (remainingPathCount == 0 && !deleteContentForHash(oldHash, error)) {
            return rollback(error ? *error
                                  : QStringLiteral("Cannot delete old index"));
        }
    }

    // Replace the content for the new hash while preserving mappings for
    // other paths that point at the same content.
    QString resultError;
    if (!deleteVectorStateForHash(document.contentHash, &resultError)) {
        m_database.rollback();
        setError(error, resultError);
        return false;
    }
    const QStringList clearStatements = {
        QStringLiteral("DELETE FROM chunk_links WHERE document_hash = ?"),
        QStringLiteral("DELETE FROM chunk_vectors WHERE document_hash = ?"),
        QStringLiteral("DELETE FROM chunks_fts WHERE document_hash = ?"),
        QStringLiteral("DELETE FROM chunks WHERE document_hash = ?")};
    for (const QString& sql : clearStatements) {
        QSqlQuery query(m_database);
        query.prepare(sql);
        query.addBindValue(document.contentHash);
        if (!query.exec()) {
            return rollback(databaseError(query));
        }
    }

    const QString modifiedTime =
        document.modifiedTime.isValid()
            ? document.modifiedTime.toString(Qt::ISODate)
            : QStringLiteral("");

    QSqlQuery insertDocument(m_database);
    insertDocument.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO documents(document_hash, file_size, "
        "modified_time, page_count, extractor_policy, chunker_policy) "
        "VALUES(?, ?, ?, ?, ?, ?)"));
    insertDocument.addBindValue(document.contentHash);
    insertDocument.addBindValue(document.fileSize);
    insertDocument.addBindValue(modifiedTime);
    insertDocument.addBindValue(document.pageCount);
    insertDocument.addBindValue(extractorPolicy);
    insertDocument.addBindValue(chunkerPolicy);
    if (!insertDocument.exec()) {
        return rollback(databaseError(insertDocument));
    }

    QSqlQuery updateDocument(m_database);
    updateDocument.prepare(QStringLiteral(
        "UPDATE documents SET file_size = ?, modified_time = ?, "
        "page_count = ?, extractor_policy = ?, "
        "chunker_policy = ?, limited_pages_json = ?, index_build_id = ?, "
        "link_policy = '' WHERE document_hash = ?"));
    updateDocument.addBindValue(document.fileSize);
    updateDocument.addBindValue(modifiedTime);
    updateDocument.addBindValue(document.pageCount);
    updateDocument.addBindValue(extractorPolicy);
    updateDocument.addBindValue(chunkerPolicy);
    updateDocument.addBindValue(
        limitedTextPages
            ? QString::fromUtf8(
                  QJsonDocument(limitedPages).toJson(QJsonDocument::Compact))
            : QString());
    updateDocument.addBindValue(
        QUuid::createUuid().toString(QUuid::WithoutBraces));
    updateDocument.addBindValue(document.contentHash);
    if (!updateDocument.exec()) {
        return rollback(databaseError(updateDocument));
    }

    QSqlQuery insertPath(m_database);
    insertPath.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO document_paths(document_hash, canonical_path) "
        "VALUES(?, ?)"));
    insertPath.addBindValue(document.contentHash);
    insertPath.addBindValue(document.canonicalPath);
    if (!insertPath.exec()) {
        return rollback(databaseError(insertPath));
    }

    QSqlQuery insertChunk(m_database);
    insertChunk.prepare(QStringLiteral(
        "INSERT INTO chunks(chunk_id, document_hash, page_start, page_end, "
        "section_path, text, chunk_hash, char_start, char_length, "
        "locations_json) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"));

    QSqlQuery insertFts(m_database);
    insertFts.prepare(QStringLiteral(
        "INSERT INTO chunks_fts(chunk_id, document_hash, section_path, text) "
        "VALUES(?, ?, ?, ?)"));

    for (const PdfChunk& chunk : chunks) {
        if (cancellation && cancellation->isCancelled()) {
            return rollback(QStringLiteral("Indexing cancelled"));
        }
        insertChunk.bindValue(0, chunk.id);
        insertChunk.bindValue(1, document.contentHash);
        insertChunk.bindValue(2, chunk.pageStart);
        insertChunk.bindValue(3, chunk.pageEnd);
        insertChunk.bindValue(4, chunk.sectionPath);
        insertChunk.bindValue(5, chunk.text);
        insertChunk.bindValue(6, chunk.chunkHash);
        insertChunk.bindValue(7, chunk.charStart);
        insertChunk.bindValue(8, chunk.charLength);
        insertChunk.bindValue(9, locationsToJson(chunk.locations));
        if (!insertChunk.exec()) {
            return rollback(databaseError(insertChunk));
        }

        insertFts.bindValue(0, chunk.id);
        insertFts.bindValue(1, document.contentHash);
        insertFts.bindValue(2, ftsTextFor(chunk.sectionPath));
        insertFts.bindValue(3, ftsTextFor(chunk.text));
        if (!insertFts.exec()) {
            return rollback(databaseError(insertFts));
        }
    }

    if (cancellation && cancellation->isCancelled()) {
        return rollback(QStringLiteral("Indexing cancelled"));
    }
    if (!m_database.commit()) {
        setError(error, databaseError(m_database));
        m_database.rollback();
        return false;
    }
    return true;
}

bool RagIndexStore::registerDocumentPath(
    const DocumentKey& document, QString* error,
    const RagCancellationToken* cancellation) {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (document.contentHash.isEmpty() || document.canonicalPath.isEmpty()) {
        setError(error, QStringLiteral("Document identity is incomplete"));
        return false;
    }

    QMutexLocker writeLock(&writeMutex());
    // Serialised with clearAll(): a job cancelled by the clear must not add a
    // path back after the database was emptied.
    if (cancellation && cancellation->isCancelled()) {
        setError(error, QStringLiteral("Indexing cancelled"));
        return false;
    }
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO document_paths(document_hash, canonical_path) "
        "VALUES(?, ?)"));
    query.addBindValue(document.contentHash);
    query.addBindValue(document.canonicalPath);
    if (!query.exec()) {
        setError(error, databaseError(query));
        return false;
    }
    return true;
}

bool RagIndexStore::retargetDocumentPath(
    const DocumentKey& document, QString* error,
    const RagCancellationToken* cancellation) {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (document.contentHash.isEmpty() || document.canonicalPath.isEmpty()) {
        setError(error, QStringLiteral("Document identity is incomplete"));
        return false;
    }
    if (cancellation && cancellation->isCancelled()) {
        setError(error, QStringLiteral("Indexing cancelled"));
        return false;
    }

    QMutexLocker writeLock(&writeMutex());
    if (cancellation && cancellation->isCancelled()) {
        setError(error, QStringLiteral("Indexing cancelled"));
        return false;
    }

    QStringList staleHashes;
    bool targetMapped = false;
    {
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral(
            "SELECT document_hash FROM document_paths WHERE canonical_path = "
            "?"));
        query.addBindValue(document.canonicalPath);
        if (!query.exec()) {
            setError(error, databaseError(query));
            return false;
        }
        while (query.next()) {
            const QString hash = query.value(0).toString();
            if (hash == document.contentHash) {
                targetMapped = true;
            } else {
                staleHashes.append(hash);
            }
        }
    }
    // Reopening a path that already points at the cached content is a read-only
    // no-op; avoid a write transaction on the common path.
    if (staleHashes.isEmpty() && targetMapped) {
        return true;
    }

    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }
    auto rollback = [this, error](const QString& message) {
        m_database.rollback();
        setError(error, message);
        return false;
    };

    // The cache decision may have raced a clear or a delete.
    {
        QSqlQuery target(m_database);
        target.prepare(
            QStringLiteral("SELECT 1 FROM documents WHERE document_hash = ?"));
        target.addBindValue(document.contentHash);
        if (!target.exec()) {
            return rollback(databaseError(target));
        }
        if (!target.next()) {
            return rollback(QStringLiteral("Cached index is missing"));
        }
    }

    for (const QString& hash : staleHashes) {
        QSqlQuery removePath(m_database);
        removePath.prepare(
            QStringLiteral("DELETE FROM document_paths WHERE document_hash = ? "
                           "AND canonical_path = ?"));
        removePath.addBindValue(hash);
        removePath.addBindValue(document.canonicalPath);
        if (!removePath.exec()) {
            return rollback(databaseError(removePath));
        }

        QSqlQuery remainingPaths(m_database);
        remainingPaths.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM document_paths WHERE document_hash = ?"));
        remainingPaths.addBindValue(hash);
        if (!remainingPaths.exec() || !remainingPaths.next()) {
            return rollback(databaseError(remainingPaths));
        }
        const int remaining = remainingPaths.value(0).toInt();
        remainingPaths.finish();
        if (remaining == 0 && !deleteContentForHash(hash, error)) {
            return rollback(error && !error->isEmpty()
                                ? *error
                                : QStringLiteral("Cannot delete stale index"));
        }
    }

    QSqlQuery insertPath(m_database);
    insertPath.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO document_paths(document_hash, canonical_path) "
        "VALUES(?, ?)"));
    insertPath.addBindValue(document.contentHash);
    insertPath.addBindValue(document.canonicalPath);
    if (!insertPath.exec()) {
        return rollback(databaseError(insertPath));
    }

    if (!m_database.commit()) {
        return rollback(databaseError(m_database));
    }
    return true;
}

bool RagIndexStore::removeDocumentPath(const QString& canonicalPath,
                                       QString* error) {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (canonicalPath.isEmpty()) {
        setError(error, QStringLiteral("Document canonical path is empty"));
        return false;
    }

    QMutexLocker writeLock(&writeMutex());
    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }
    auto rollback = [this, error](const QString& message) {
        m_database.rollback();
        setError(error, message);
        return false;
    };

    QStringList hashes;
    {
        QSqlQuery query(m_database);
        query.prepare(
            QStringLiteral("SELECT document_hash FROM document_paths WHERE "
                           "canonical_path = ?"));
        query.addBindValue(canonicalPath);
        if (!query.exec()) {
            return rollback(databaseError(query));
        }
        while (query.next()) {
            hashes.append(query.value(0).toString());
        }
        query.finish();
    }

    for (const QString& hash : hashes) {
        QSqlQuery removePath(m_database);
        removePath.prepare(
            QStringLiteral("DELETE FROM document_paths WHERE document_hash = ? "
                           "AND canonical_path = ?"));
        removePath.addBindValue(hash);
        removePath.addBindValue(canonicalPath);
        if (!removePath.exec()) {
            return rollback(databaseError(removePath));
        }

        QSqlQuery remainingPaths(m_database);
        remainingPaths.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM document_paths WHERE document_hash = ?"));
        remainingPaths.addBindValue(hash);
        if (!remainingPaths.exec() || !remainingPaths.next()) {
            return rollback(databaseError(remainingPaths));
        }
        const int remaining = remainingPaths.value(0).toInt();
        remainingPaths.finish();
        if (remaining == 0 && !deleteContentForHash(hash, error)) {
            return rollback(
                error && !error->isEmpty()
                    ? *error
                    : QStringLiteral("Cannot delete document index"));
        }
    }

    if (!m_database.commit()) {
        return rollback(databaseError(m_database));
    }
    return true;
}

bool RagIndexStore::documentStats(const DocumentKey& document,
                                  RagDocumentIndexStats* stats,
                                  QString* error) const {
    setError(error, QString());
    if (stats) {
        *stats = {};
    }
    if (!stats) {
        setError(error, QStringLiteral("Stats output is null"));
        return false;
    }
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (document.contentHash.isEmpty()) {
        setError(error, QStringLiteral("Document content hash is empty"));
        return false;
    }

    QSqlQuery chunks(m_database);
    chunks.prepare(QStringLiteral(
        "SELECT COUNT(*), COALESCE(SUM(LENGTH(CAST(text AS BLOB))), 0) "
        "FROM chunks WHERE document_hash = ?"));
    chunks.addBindValue(document.contentHash);
    if (!chunks.exec() || !chunks.next()) {
        setError(error, databaseError(chunks));
        return false;
    }
    stats->chunkCount = chunks.value(0).toInt();
    stats->textBytes = chunks.value(1).toLongLong();
    chunks.finish();

    QSqlQuery vectors(m_database);
    vectors.prepare(QStringLiteral(
        "SELECT COALESCE(SUM(s.chunk_count), 0), "
        "COALESCE(SUM((SELECT COALESCE(SUM(LENGTH(v.vector)), 0) "
        "FROM chunk_vectors v WHERE v.build_id = s.published_build_id)), 0) "
        "FROM document_vector_state s JOIN vector_builds b "
        "ON b.build_id = s.published_build_id "
        "WHERE s.document_hash = ? AND b.status = ? "
        "AND s.format_version = ?"));
    vectors.addBindValue(document.contentHash);
    vectors.addBindValue(kBuildComplete);
    vectors.addBindValue(vectorFormatVersion());
    if (!vectors.exec() || !vectors.next()) {
        setError(error, databaseError(vectors));
        return false;
    }
    stats->vectorCount = vectors.value(0).toInt();
    stats->vectorBytes = vectors.value(1).toLongLong();
    vectors.finish();

    stats->present = stats->chunkCount > 0;
    return true;
}

int RagIndexStore::documentCount(QString* error) const {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return 0;
    }
    QSqlQuery query(m_database);
    if (!query.exec(QStringLiteral("SELECT COUNT(*) FROM documents")) ||
        !query.next()) {
        setError(error, databaseError(query));
        return 0;
    }
    return query.value(0).toInt();
}

bool RagIndexStore::clearAll(QString* error) {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }

    QMutexLocker writeLock(&writeMutex());

    QSqlQuery secureDelete(m_database);
    if (!secureDelete.exec(QStringLiteral("PRAGMA secure_delete = ON"))) {
        setError(error, databaseError(secureDelete));
        return false;
    }

    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        QSqlQuery disableSecureDelete(m_database);
        disableSecureDelete.exec(QStringLiteral("PRAGMA secure_delete = OFF"));
        return false;
    }

    const QStringList statements = {
        QStringLiteral("DELETE FROM chunk_links"),
        QStringLiteral("DELETE FROM chunk_vectors"),
        QStringLiteral("DELETE FROM document_vector_state"),
        QStringLiteral("DELETE FROM vector_builds"),
        QStringLiteral("DELETE FROM vector_sets"),
        QStringLiteral("DELETE FROM chunks_fts"),
        QStringLiteral("DELETE FROM chunks"),
        QStringLiteral("DELETE FROM document_paths"),
        QStringLiteral("DELETE FROM documents")};
    for (const QString& sql : statements) {
        QSqlQuery query(m_database);
        if (!query.exec(sql)) {
            m_database.rollback();
            QSqlQuery disableSecureDelete(m_database);
            disableSecureDelete.exec(
                QStringLiteral("PRAGMA secure_delete = OFF"));
            setError(error, databaseError(query));
            return false;
        }
    }
    if (!m_database.commit()) {
        setError(error, databaseError(m_database));
        m_database.rollback();
        QSqlQuery disableSecureDelete(m_database);
        disableSecureDelete.exec(QStringLiteral("PRAGMA secure_delete = OFF"));
        return false;
    }

    // VACUUM must run outside a transaction. Content is already zeroed by
    // secure_delete, so a busy VACUUM is only a warning.
    QSqlQuery vacuum(m_database);
    if (!vacuum.exec(QStringLiteral("VACUUM"))) {
        qWarning() << "RAG: VACUUM after clear failed:"
                   << databaseError(vacuum);
    }
    QSqlQuery disableSecureDelete(m_database);
    if (!disableSecureDelete.exec(
            QStringLiteral("PRAGMA secure_delete = OFF"))) {
        qWarning() << "RAG: cannot disable secure_delete:"
                   << databaseError(disableSecureDelete);
    }
    return true;
}

bool RagIndexStore::cachedDocumentInfo(const QString& contentHash,
                                       CachedDocumentInfo* info,
                                       QString* error) const {
    setError(error, QString());
    if (info) {
        *info = {};
    }
    if (!info) {
        setError(error, QStringLiteral("Cache info output is null"));
        return false;
    }
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (contentHash.isEmpty()) {
        setError(error, QStringLiteral("Document content hash is empty"));
        return false;
    }

    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT d.page_count, d.extractor_policy, "
        "d.chunker_policy, "
        "(SELECT COUNT(*) FROM chunks c "
        " WHERE c.document_hash = d.document_hash), "
        "(SELECT COUNT(*) FROM chunks_fts f "
        " WHERE f.document_hash = d.document_hash), d.limited_pages_json "
        "FROM documents d WHERE d.document_hash = ?"));
    query.addBindValue(contentHash);
    if (!query.exec()) {
        setError(error, databaseError(query));
        return false;
    }
    if (!query.next()) {
        return true;
    }
    info->found = true;
    info->pageCount = query.value(0).toInt();
    info->extractorPolicy = query.value(1).toString();
    info->chunkerPolicy = query.value(2).toString();
    info->chunkCount = query.value(3).toInt();
    info->ftsChunkCount = query.value(4).toInt();
    if (!query.value(5).isNull()) {
        QJsonParseError parseError;
        const auto coverage =
            QJsonDocument::fromJson(query.value(5).toByteArray(), &parseError);
        if (parseError.error != QJsonParseError::NoError ||
            !coverage.isArray()) {
            setError(error,
                     QStringLiteral("Invalid cached extraction coverage"));
            return false;
        }
        for (const auto& value : coverage.array()) {
            const int page = value.toInt(-1);
            if (!value.isDouble() || value.toDouble() != page || page < 0 ||
                page >= info->pageCount ||
                info->limitedTextPages.contains(page)) {
                setError(error, QStringLiteral(
                                    "Invalid cached extraction coverage page"));
                return false;
            }
            info->limitedTextPages.append(page);
        }
        info->extractionCoverageKnown = true;
    }
    return true;
}

bool RagIndexStore::containsDocument(const DocumentKey& document,
                                     QString* error) const {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (document.contentHash.isEmpty()) {
        setError(error, QStringLiteral("Document content hash is empty"));
        return false;
    }
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT 1 FROM documents d "
        "JOIN document_paths p ON p.document_hash = d.document_hash "
        "WHERE d.document_hash = ? LIMIT 1"));
    query.addBindValue(document.contentHash);
    if (!query.exec()) {
        setError(error, databaseError(query));
        return false;
    }
    return query.next();
}

bool RagIndexStore::documentMatchesChunkerPolicy(const DocumentKey& document,
                                                 const QString& policy,
                                                 QString* error) const {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (document.contentHash.isEmpty()) {
        setError(error, QStringLiteral("Document content hash is empty"));
        return false;
    }
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT chunker_policy FROM documents d "
        "JOIN document_paths p ON p.document_hash = d.document_hash "
        "WHERE d.document_hash = ? LIMIT 1"));
    query.addBindValue(document.contentHash);
    if (!query.exec()) {
        setError(error, databaseError(query));
        return false;
    }
    if (!query.next()) {
        return false;
    }
    return query.value(0).toString() == policy;
}

int RagIndexStore::documentChunkCount(const DocumentKey& document,
                                      QString* error) const {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return -1;
    }
    if (document.contentHash.isEmpty()) {
        setError(error, QStringLiteral("Document content hash is empty"));
        return -1;
    }

    QSqlQuery query(m_database);
    query.prepare(
        QStringLiteral("SELECT COUNT(*) FROM chunks WHERE document_hash = ?"));
    query.addBindValue(document.contentHash);
    if (!query.exec() || !query.next()) {
        setError(error, databaseError(query));
        return -1;
    }
    return query.value(0).toInt();
}

QVector<RagEvidence> RagIndexStore::search(const DocumentKey& document,
                                           const QString& queryText, int limit,
                                           QString* error) const {
    setError(error, QString());
    QVector<RagEvidence> results;
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return results;
    }
    if (document.contentHash.isEmpty() || queryText.trimmed().isEmpty()) {
        return results;
    }

    const QString ftsQuery = ftsQueryFor(queryText);
    if (ftsQuery.isEmpty()) {
        return results;
    }

    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT c.chunk_id, c.document_hash, c.page_start, c.page_end, "
        "c.section_path, c.text, c.locations_json, bm25(chunks_fts) "
        "FROM chunks_fts JOIN chunks c ON c.chunk_id = chunks_fts.chunk_id "
        "WHERE chunks_fts.document_hash = ? AND chunks_fts MATCH ? "
        "ORDER BY bm25(chunks_fts) LIMIT ?"));
    query.addBindValue(document.contentHash);
    query.addBindValue(ftsQuery);
    query.addBindValue(qMax(1, limit));
    if (!query.exec()) {
        setError(error, databaseError(query));
        return results;
    }

    int rank = 0;
    while (query.next()) {
        RagEvidence evidence;
        evidence.chunkId = query.value(0).toString();
        evidence.documentHash = query.value(1).toString();
        evidence.pageStart = query.value(2).toInt();
        evidence.pageEnd = query.value(3).toInt();
        evidence.sectionPath = query.value(4).toString();
        evidence.text = query.value(5).toString();
        evidence.locations = locationsFromJson(query.value(6).toString());
        // SQLite FTS5 returns a negative bm25 value where more negative is
        // more relevant. Convert it to a monotonic score in [0, 1).
        evidence.rawBm25 = query.value(7).toDouble();
        const double relevance = qMax(0.0, -*evidence.rawBm25);
        evidence.lexicalScore = relevance / (1.0 + relevance);
        evidence.finalScore = evidence.lexicalScore;
        evidence.rank = rank++;
        results.append(std::move(evidence));
    }
    return results;
}

int RagIndexStore::vectorCount(const DocumentKey& document,
                               const RagEmbeddingIdentity& identity,
                               QString* error) const {
    PublishedVectorInfo info;
    if (!publishedVectorInfo(document, identity, &info, error)) {
        return 0;
    }
    return info.found ? info.chunkCount : 0;
}

int RagIndexStore::publishedVectorCount(QString* error) const {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return 0;
    }
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT COALESCE(SUM(s.chunk_count), 0) FROM document_vector_state s "
        "JOIN vector_builds b ON b.build_id = s.published_build_id "
        "WHERE b.status = ? AND s.format_version = ?"));
    query.addBindValue(kBuildComplete);
    query.addBindValue(vectorFormatVersion());
    if (!query.exec() || !query.next()) {
        setError(error, databaseError(query));
        return 0;
    }
    return query.value(0).toInt();
}

bool RagIndexStore::publishedVectorInfo(const DocumentKey& document,
                                        const RagEmbeddingIdentity& identity,
                                        PublishedVectorInfo* info,
                                        QString* error) const {
    setError(error, QString());
    if (info) {
        *info = {};
    }
    if (!info) {
        setError(error, QStringLiteral("Published vector info output is null"));
        return false;
    }
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (document.contentHash.isEmpty() || !identity.isResolved()) {
        return true;
    }
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT s.published_build_id, s.dimension, s.chunk_count, "
        "s.format_version FROM document_vector_state s "
        "JOIN vector_builds b ON b.build_id = s.published_build_id "
        "WHERE s.document_hash = ? AND s.identity_key = ? "
        "AND b.status = ? AND b.document_hash = s.document_hash "
        "AND b.identity_key = s.identity_key"));
    query.addBindValue(document.contentHash);
    query.addBindValue(identity.key());
    query.addBindValue(kBuildComplete);
    if (!query.exec()) {
        setError(error, databaseError(query));
        return false;
    }
    if (!query.next()) {
        return true;
    }
    const int formatVersion = query.value(3).toInt();
    if (formatVersion != vectorFormatVersion()) {
        // Unknown vector formats are never readable or counted as available.
        return true;
    }
    info->found = true;
    info->buildId = query.value(0).toString();
    info->dimension = query.value(1).toInt();
    info->chunkCount = query.value(2).toInt();
    info->formatVersion = formatVersion;
    return true;
}

int RagIndexStore::vectorSetDimension(const DocumentKey& document,
                                      const RagEmbeddingIdentity& identity,
                                      QString* error) const {
    PublishedVectorInfo info;
    if (!publishedVectorInfo(document, identity, &info, error) || !info.found) {
        return 0;
    }
    return info.dimension;
}

int RagIndexStore::pruneAndCountVectors(const DocumentKey& document,
                                        const RagEmbeddingIdentity& identity,
                                        QString* error) {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return 0;
    }
    PublishedVectorInfo info;
    if (!publishedVectorInfo(document, identity, &info, error) || !info.found) {
        return 0;
    }
    const QString identityKey = identity.key();
    QMutexLocker lock(&writeMutex());
    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return 0;
    }
    auto rollback = [this, error]() {
        m_database.rollback();
        if (error && error->isEmpty()) {
            *error = QStringLiteral("Cannot validate vectors");
        }
        return 0;
    };

    QVector<QString> invalidChunkIds;
    int valid = 0;
    {
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral(
            "SELECT v.chunk_id, v.dimension, v.vector "
            "FROM chunk_vectors v JOIN chunks c ON c.chunk_id = v.chunk_id "
            "WHERE v.build_id = ? AND v.document_hash = ? "
            "AND c.document_hash = ? AND c.chunk_hash = v.chunk_hash"));
        query.addBindValue(info.buildId);
        query.addBindValue(document.contentHash);
        query.addBindValue(document.contentHash);
        if (!query.exec()) {
            setError(error, databaseError(query));
            m_database.rollback();
            return 0;
        }
        while (query.next()) {
            const int dimension = query.value(1).toInt();
            QVector<float> vector;
            if (dimension == info.dimension &&
                decodeVector(query.value(2).toByteArray(), dimension,
                             &vector)) {
                ++valid;
            } else {
                invalidChunkIds.append(query.value(0).toString());
            }
        }
    }
    for (const QString& chunkId : invalidChunkIds) {
        QSqlQuery remove(m_database);
        remove.prepare(QStringLiteral(
            "DELETE FROM chunk_vectors WHERE build_id = ? AND chunk_id = ?"));
        remove.addBindValue(info.buildId);
        remove.addBindValue(chunkId);
        if (!remove.exec()) {
            setError(error, databaseError(remove));
            return rollback();
        }
    }
    if (valid != info.chunkCount) {
        QSqlQuery unpublish(m_database);
        unpublish.prepare(QStringLiteral(
            "DELETE FROM document_vector_state WHERE document_hash = ? "
            "AND identity_key = ? AND published_build_id = ?"));
        unpublish.addBindValue(document.contentHash);
        unpublish.addBindValue(identityKey);
        unpublish.addBindValue(info.buildId);
        if (!unpublish.exec()) {
            setError(error, databaseError(unpublish));
            return rollback();
        }
        QSqlQuery abort(m_database);
        abort.prepare(QStringLiteral(
            "UPDATE vector_builds SET status = ? WHERE build_id = ?"));
        abort.addBindValue(kBuildAborted);
        abort.addBindValue(info.buildId);
        if (!abort.exec()) {
            setError(error, databaseError(abort));
            return rollback();
        }
    }
    if (!m_database.commit()) {
        setError(error, databaseError(m_database));
        m_database.rollback();
        return 0;
    }
    return valid;
}

bool RagIndexStore::beginVectorBuild(const DocumentKey& document,
                                     const RagEmbeddingIdentity& identity,
                                     int expectedChunks, QString* buildId,
                                     QString* error) {
    setError(error, QString());
    if (buildId) {
        buildId->clear();
    }
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (document.contentHash.isEmpty() || !identity.isResolved()) {
        setError(error, QStringLiteral(
                            "Document or embedding identity is incomplete"));
        return false;
    }
    if (expectedChunks < 0) {
        setError(error, QStringLiteral("Expected chunk count is invalid"));
        return false;
    }
    const QString newBuildId =
        QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString now =
        QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    QMutexLocker lock(&writeMutex());
    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }
    auto rollback = [this, error](const QString& message) {
        m_database.rollback();
        setError(error, message);
        return false;
    };
    QSqlQuery set(m_database);
    set.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO vector_sets(identity_key, format_version, "
        "provider, endpoint, model, revision, policy, dimension, updated_at) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, 0, ?)"));
    set.addBindValue(identity.key());
    set.addBindValue(vectorFormatVersion());
    set.addBindValue(identity.provider);
    set.addBindValue(identity.endpoint);
    set.addBindValue(identity.model);
    set.addBindValue(identity.revision);
    set.addBindValue(identity.policy);
    set.addBindValue(now);
    if (!set.exec()) {
        return rollback(databaseError(set));
    }
    QSqlQuery build(m_database);
    build.prepare(QStringLiteral(
        "INSERT INTO vector_builds(build_id, document_hash, identity_key, "
        "format_version, status, expected_chunks, dimension, created_at, "
        "updated_at) VALUES(?, ?, ?, ?, ?, ?, 0, ?, ?)"));
    build.addBindValue(newBuildId);
    build.addBindValue(document.contentHash);
    build.addBindValue(identity.key());
    build.addBindValue(vectorFormatVersion());
    build.addBindValue(kBuildBuilding);
    build.addBindValue(expectedChunks);
    build.addBindValue(now);
    build.addBindValue(now);
    if (!build.exec()) {
        return rollback(databaseError(build));
    }
    if (!m_database.commit()) {
        return rollback(databaseError(m_database));
    }
    if (buildId) {
        *buildId = newBuildId;
    }
    return true;
}

bool RagIndexStore::storeVectorBatch(const QString& buildId,
                                     const QVector<VectorChunk>& chunks,
                                     const RagCancellationToken& cancel,
                                     QString* error) {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    if (buildId.isEmpty()) {
        setError(error, QStringLiteral("Vector build id is empty"));
        return false;
    }
    if (chunks.isEmpty()) {
        return true;
    }
    int dimension = chunks.first().vector.size();
    if (dimension <= 0) {
        setError(error, QStringLiteral("Empty embedding"));
        return false;
    }
    for (const VectorChunk& chunk : chunks) {
        if (chunk.vector.size() != dimension || !vectorIsUsable(chunk.vector)) {
            setError(error, QStringLiteral("Invalid embedding vector"));
            return false;
        }
    }

    QMutexLocker lock(&writeMutex());
    if (cancel.isCancelled()) {
        setError(error, QStringLiteral("Embedding cancelled"));
        return false;
    }
    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }
    auto rollback = [this, error](const QString& message) {
        m_database.rollback();
        setError(error, message);
        return false;
    };

    QString documentHash;
    int buildDimension = 0;
    int status = kBuildAborted;
    {
        QSqlQuery build(m_database);
        build.prepare(QStringLiteral(
            "SELECT document_hash, status, dimension FROM vector_builds "
            "WHERE build_id = ?"));
        build.addBindValue(buildId);
        if (!build.exec()) {
            return rollback(databaseError(build));
        }
        if (!build.next()) {
            return rollback(QStringLiteral("Vector build does not exist"));
        }
        documentHash = build.value(0).toString();
        status = build.value(1).toInt();
        buildDimension = build.value(2).toInt();
    }
    if (status != kBuildBuilding) {
        return rollback(QStringLiteral("Vector build is not open"));
    }
    if (buildDimension > 0 && buildDimension != dimension) {
        return rollback(QStringLiteral("Embedding dimension changed"));
    }

    if (buildDimension == 0) {
        QSqlQuery update(m_database);
        update.prepare(QStringLiteral(
            "UPDATE vector_builds SET dimension = ?, updated_at = ? "
            "WHERE build_id = ?"));
        update.addBindValue(dimension);
        update.addBindValue(
            QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
        update.addBindValue(buildId);
        if (!update.exec()) {
            return rollback(databaseError(update));
        }
    }

    QSqlQuery chunkCheck(m_database);
    chunkCheck.prepare(QStringLiteral(
        "SELECT 1 FROM chunks WHERE chunk_id = ? AND document_hash = ? "
        "AND chunk_hash = ? LIMIT 1"));
    QSqlQuery insert(m_database);
    insert.prepare(QStringLiteral(
        "INSERT OR REPLACE INTO chunk_vectors(build_id, document_hash, "
        "chunk_id, chunk_hash, dimension, vector) VALUES(?, ?, ?, ?, ?, ?)"));
    for (const VectorChunk& chunk : chunks) {
        if (cancel.isCancelled()) {
            return rollback(QStringLiteral("Embedding cancelled"));
        }
        chunkCheck.bindValue(0, chunk.chunkId);
        chunkCheck.bindValue(1, documentHash);
        chunkCheck.bindValue(2, chunk.chunkHash);
        if (!chunkCheck.exec() || !chunkCheck.next()) {
            return rollback(
                chunkCheck.lastError().isValid()
                    ? databaseError(chunkCheck)
                    : QStringLiteral(
                          "Chunk changed before embedding was saved"));
        }
        insert.bindValue(0, buildId);
        insert.bindValue(1, documentHash);
        insert.bindValue(2, chunk.chunkId);
        insert.bindValue(3, chunk.chunkHash);
        insert.bindValue(4, dimension);
        insert.bindValue(5, encodeVector(chunk.vector));
        if (!insert.exec()) {
            return rollback(databaseError(insert));
        }
    }
    {
        QSqlQuery touch(m_database);
        touch.prepare(QStringLiteral(
            "UPDATE vector_builds SET updated_at = ? WHERE build_id = ?"));
        touch.addBindValue(
            QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
        touch.addBindValue(buildId);
        if (!touch.exec()) {
            return rollback(databaseError(touch));
        }
    }
    if (!m_database.commit()) {
        return rollback(databaseError(m_database));
    }
    return true;
}

bool RagIndexStore::publishVectorBuild(const QString& buildId,
                                       const RagCancellationToken& cancel,
                                       QString* error) {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    QMutexLocker lock(&writeMutex());
    if (cancel.isCancelled()) {
        setError(error, QStringLiteral("Embedding cancelled"));
        return false;
    }
    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }
    auto rollback = [this, error](const QString& message) {
        m_database.rollback();
        setError(error, message);
        return false;
    };

    QString documentHash;
    QString identityKey;
    int expectedChunks = 0;
    int dimension = 0;
    int formatVersion = 0;
    int status = kBuildAborted;
    {
        QSqlQuery build(m_database);
        build.prepare(QStringLiteral(
            "SELECT document_hash, identity_key, expected_chunks, dimension, "
            "format_version, status FROM vector_builds WHERE build_id = ?"));
        build.addBindValue(buildId);
        if (!build.exec()) {
            return rollback(databaseError(build));
        }
        if (!build.next()) {
            return rollback(QStringLiteral("Vector build does not exist"));
        }
        documentHash = build.value(0).toString();
        identityKey = build.value(1).toString();
        expectedChunks = build.value(2).toInt();
        dimension = build.value(3).toInt();
        formatVersion = build.value(4).toInt();
        status = build.value(5).toInt();
    }
    if (status != kBuildBuilding) {
        return rollback(QStringLiteral("Vector build is not open"));
    }
    if (formatVersion != vectorFormatVersion()) {
        return rollback(QStringLiteral("Unsupported vector format"));
    }
    if (dimension <= 0) {
        return rollback(QStringLiteral("Vector build dimension is unknown"));
    }

    int currentChunks = 0;
    {
        QSqlQuery chunks(m_database);
        chunks.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM chunks WHERE document_hash = ?"));
        chunks.addBindValue(documentHash);
        if (!chunks.exec() || !chunks.next()) {
            return rollback(databaseError(chunks));
        }
        currentChunks = chunks.value(0).toInt();
    }
    if (currentChunks != expectedChunks) {
        return rollback(
            QStringLiteral("Document chunks changed before publish"));
    }

    int covered = 0;
    {
        QSqlQuery coverage(m_database);
        coverage.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM chunk_vectors v "
            "JOIN chunks c ON c.chunk_id = v.chunk_id "
            "WHERE v.build_id = ? AND v.document_hash = ? "
            "AND c.document_hash = ? AND c.chunk_hash = v.chunk_hash "
            "AND v.dimension = ?"));
        coverage.addBindValue(buildId);
        coverage.addBindValue(documentHash);
        coverage.addBindValue(documentHash);
        coverage.addBindValue(dimension);
        if (!coverage.exec() || !coverage.next()) {
            return rollback(databaseError(coverage));
        }
        covered = coverage.value(0).toInt();
    }
    if (covered != expectedChunks) {
        return rollback(QStringLiteral("Vector coverage is incomplete"));
    }

    int setDimension = 0;
    int setFormat = 0;
    {
        QSqlQuery set(m_database);
        set.prepare(
            QStringLiteral("SELECT dimension, format_version FROM vector_sets "
                           "WHERE identity_key = ?"));
        set.addBindValue(identityKey);
        if (!set.exec()) {
            return rollback(databaseError(set));
        }
        if (!set.next()) {
            return rollback(
                QStringLiteral("Vector identity metadata is missing"));
        }
        setDimension = set.value(0).toInt();
        setFormat = set.value(1).toInt();
    }
    if (setFormat != vectorFormatVersion()) {
        return rollback(QStringLiteral("Unsupported vector format"));
    }
    if (setDimension != 0 && setDimension != dimension) {
        return rollback(
            QStringLiteral("Embedding dimension conflicts with existing set"));
    }

    const QString now =
        QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    {
        QSqlQuery updateSet(m_database);
        updateSet.prepare(QStringLiteral(
            "UPDATE vector_sets SET dimension = ?, updated_at = ? "
            "WHERE identity_key = ?"));
        updateSet.addBindValue(dimension);
        updateSet.addBindValue(now);
        updateSet.addBindValue(identityKey);
        if (!updateSet.exec()) {
            return rollback(databaseError(updateSet));
        }
    }
    {
        QSqlQuery complete(m_database);
        complete.prepare(
            QStringLiteral("UPDATE vector_builds SET status = ?, dimension = "
                           "?, updated_at = ? "
                           "WHERE build_id = ?"));
        complete.addBindValue(kBuildComplete);
        complete.addBindValue(dimension);
        complete.addBindValue(now);
        complete.addBindValue(buildId);
        if (!complete.exec()) {
            return rollback(databaseError(complete));
        }
    }
    {
        QSqlQuery state(m_database);
        state.prepare(QStringLiteral(
            "INSERT OR REPLACE INTO document_vector_state(document_hash, "
            "identity_key, published_build_id, format_version, dimension, "
            "chunk_count, updated_at) VALUES(?, ?, ?, ?, ?, ?, ?)"));
        state.addBindValue(documentHash);
        state.addBindValue(identityKey);
        state.addBindValue(buildId);
        state.addBindValue(formatVersion);
        state.addBindValue(dimension);
        state.addBindValue(expectedChunks);
        state.addBindValue(now);
        if (!state.exec()) {
            return rollback(databaseError(state));
        }
    }
    if (cancel.isCancelled()) {
        return rollback(QStringLiteral("Embedding cancelled"));
    }
    if (!m_database.commit()) {
        return rollback(databaseError(m_database));
    }
    return true;
}

bool RagIndexStore::abortVectorBuild(const QString& buildId, QString* error) {
    setError(error, QString());
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    QMutexLocker lock(&writeMutex());
    QSqlQuery query(m_database);
    query.prepare(
        QStringLiteral("UPDATE vector_builds SET status = ?, updated_at = ? "
                       "WHERE build_id = ? AND status = ?"));
    query.addBindValue(kBuildAborted);
    query.addBindValue(
        QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    query.addBindValue(buildId);
    query.addBindValue(kBuildBuilding);
    if (!query.exec()) {
        setError(error, databaseError(query));
        return false;
    }
    return true;
}

QVector<RagIndexStore::VectorChunk> RagIndexStore::chunksMissingVectorsForBuild(
    const QString& buildId, int limit, QString* error) const {
    setError(error, {});
    QVector<VectorChunk> chunks;
    QSqlQuery build(m_database);
    build.prepare(QStringLiteral(
        "SELECT document_hash FROM vector_builds WHERE build_id = ?"));
    build.addBindValue(buildId);
    if (!build.exec() || !build.next()) {
        if (build.lastError().isValid()) {
            setError(error, databaseError(build));
        }
        return chunks;
    }
    const QString documentHash = build.value(0).toString();
    QSqlQuery query(m_database);
    QString sql = QStringLiteral(
        "SELECT c.chunk_id, c.chunk_hash, c.text FROM chunks c "
        "LEFT JOIN chunk_vectors v ON v.build_id = ? "
        "AND v.chunk_id = c.chunk_id AND v.chunk_hash = c.chunk_hash "
        "WHERE c.document_hash = ? AND v.chunk_id IS NULL "
        "ORDER BY c.page_start, c.char_start");
    if (limit > 0) {
        sql += QStringLiteral(" LIMIT ?");
    }
    query.prepare(sql);
    query.addBindValue(buildId);
    query.addBindValue(documentHash);
    if (limit > 0) {
        query.addBindValue(limit);
    }
    if (!query.exec()) {
        setError(error, databaseError(query));
        return {};
    }
    while (query.next()) {
        chunks.append({query.value(0).toString(),
                       query.value(1).toString(),
                       query.value(2).toString(),
                       {}});
    }
    return chunks;
}

bool RagIndexStore::storeVectors(const DocumentKey& document,
                                 const RagEmbeddingIdentity& identity,
                                 const QVector<VectorChunk>& chunks,
                                 const RagCancellationToken& cancel,
                                 QString* error) {
    if (chunks.isEmpty()) {
        return true;
    }
    QString buildId;
    if (!beginVectorBuild(document, identity, chunks.size(), &buildId, error)) {
        return false;
    }
    if (!storeVectorBatch(buildId, chunks, cancel, error)) {
        QString abortError;
        abortVectorBuild(buildId, &abortError);
        return false;
    }
    if (!publishVectorBuild(buildId, cancel, error)) {
        QString abortError;
        abortVectorBuild(buildId, &abortError);
        return false;
    }
    return true;
}

QVector<RagIndexStore::VectorChunk> RagIndexStore::loadVectors(
    const DocumentKey& document, const RagEmbeddingIdentity& identity,
    QString* error) const {
    setError(error, {});
    QVector<VectorChunk> chunks;
    PublishedVectorInfo info;
    if (!publishedVectorInfo(document, identity, &info, error) || !info.found) {
        return chunks;
    }
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT v.chunk_id, v.chunk_hash, v.dimension, v.vector "
        "FROM chunk_vectors v JOIN chunks c ON c.chunk_id = v.chunk_id "
        "WHERE v.build_id = ? AND v.document_hash = ? "
        "AND c.document_hash = ? AND c.chunk_hash = v.chunk_hash"));
    query.addBindValue(info.buildId);
    query.addBindValue(document.contentHash);
    query.addBindValue(document.contentHash);
    if (!query.exec()) {
        setError(error, databaseError(query));
        return {};
    }
    while (query.next()) {
        const int dimension = query.value(2).toInt();
        if (dimension != info.dimension) {
            continue;
        }
        QVector<float> vector;
        if (!decodeVector(query.value(3).toByteArray(), dimension, &vector)) {
            continue;
        }
        VectorChunk chunk;
        chunk.chunkId = query.value(0).toString();
        chunk.chunkHash = query.value(1).toString();
        chunk.vector = std::move(vector);
        chunks.append(std::move(chunk));
    }
    return chunks;
}

QVector<RagIndexStore::VectorChunk> RagIndexStore::chunksMissingVectors(
    const DocumentKey& document, const RagEmbeddingIdentity& identity,
    int limit, QString* error) const {
    setError(error, {});
    PublishedVectorInfo info;
    if (!publishedVectorInfo(document, identity, &info, error)) {
        return {};
    }
    if (info.found) {
        return chunksMissingVectorsForBuild(info.buildId, limit, error);
    }
    QVector<VectorChunk> chunks;
    QSqlQuery query(m_database);
    QString sql = QStringLiteral(
        "SELECT chunk_id, chunk_hash, text FROM chunks WHERE document_hash = ? "
        "ORDER BY page_start, char_start");
    if (limit > 0) {
        sql += QStringLiteral(" LIMIT ?");
    }
    query.prepare(sql);
    query.addBindValue(document.contentHash);
    if (limit > 0) {
        query.addBindValue(limit);
    }
    if (!query.exec()) {
        setError(error, databaseError(query));
        return {};
    }
    while (query.next()) {
        chunks.append({query.value(0).toString(),
                       query.value(1).toString(),
                       query.value(2).toString(),
                       {}});
    }
    return chunks;
}

bool RagIndexStore::invalidateVectors(const DocumentKey& document,
                                      const RagEmbeddingIdentity& identity,
                                      QString* error) {
    setError(error, {});
    if (!isOpen() || !identity.isResolved()) {
        setError(error, QStringLiteral("Embedding identity is incomplete"));
        return false;
    }
    QMutexLocker lock(&writeMutex());
    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }
    QSqlQuery state(m_database);
    state.prepare(QStringLiteral(
        "DELETE FROM document_vector_state WHERE document_hash = ? "
        "AND identity_key = ?"));
    state.addBindValue(document.contentHash);
    state.addBindValue(identity.key());
    if (!state.exec()) {
        m_database.rollback();
        setError(error, databaseError(state));
        return false;
    }
    QSqlQuery builds(m_database);
    builds.prepare(
        QStringLiteral("DELETE FROM vector_builds WHERE document_hash = ? "
                       "AND identity_key = ?"));
    builds.addBindValue(document.contentHash);
    builds.addBindValue(identity.key());
    if (!builds.exec()) {
        m_database.rollback();
        setError(error, databaseError(builds));
        return false;
    }
    if (!m_database.commit()) {
        m_database.rollback();
        setError(error, databaseError(m_database));
        return false;
    }
    return true;
}

bool RagIndexStore::cleanupVectorBuilds(QString* error) {
    setError(error, {});
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return false;
    }
    QMutexLocker lock(&writeMutex());
    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }
    const QString staleBefore = QDateTime::currentDateTimeUtc()
                                    .addSecs(-24 * 3600)
                                    .toString(Qt::ISODateWithMs);
    const QString condition =
        QStringLiteral("status = ? OR (status = ? AND updated_at < ?)");
    {
        QSqlQuery vectors(m_database);
        vectors.prepare(
            QStringLiteral("DELETE FROM chunk_vectors WHERE build_id IN "
                           "(SELECT build_id FROM vector_builds WHERE ") +
            condition + QStringLiteral(")"));
        vectors.addBindValue(kBuildAborted);
        vectors.addBindValue(kBuildBuilding);
        vectors.addBindValue(staleBefore);
        if (!vectors.exec()) {
            m_database.rollback();
            setError(error, databaseError(vectors));
            return false;
        }
    }
    {
        QSqlQuery builds(m_database);
        builds.prepare(QStringLiteral("DELETE FROM vector_builds WHERE ") +
                       condition);
        builds.addBindValue(kBuildAborted);
        builds.addBindValue(kBuildBuilding);
        builds.addBindValue(staleBefore);
        if (!builds.exec()) {
            m_database.rollback();
            setError(error, databaseError(builds));
            return false;
        }
    }
    if (!m_database.commit()) {
        m_database.rollback();
        setError(error, databaseError(m_database));
        return false;
    }
    return true;
}

QVector<RagEvidence> RagIndexStore::evidenceByIds(const DocumentKey& document,
                                                  const QStringList& ids,
                                                  QString* error) const {
    setError(error, {});
    QVector<RagEvidence> evidence;
    if (ids.isEmpty())
        return evidence;
    QStringList placeholders;
    for (int i = 0; i < ids.size(); ++i)
        placeholders.append(QStringLiteral("?"));
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral("SELECT chunk_id, document_hash, page_start, "
                                 "page_end, section_path, "
                                 "text, locations_json FROM chunks WHERE "
                                 "document_hash = ? AND chunk_id IN (%1)")
                      .arg(placeholders.join(QStringLiteral(","))));
    query.addBindValue(document.contentHash);
    for (const QString& id : ids)
        query.addBindValue(id);
    if (!query.exec()) {
        setError(error, databaseError(query));
        return {};
    }
    while (query.next()) {
        RagEvidence item;
        item.chunkId = query.value(0).toString();
        item.documentHash = query.value(1).toString();
        item.pageStart = query.value(2).toInt();
        item.pageEnd = query.value(3).toInt();
        item.sectionPath = query.value(4).toString();
        item.text = query.value(5).toString();
        item.locations = locationsFromJson(query.value(6).toString());
        evidence.append(std::move(item));
    }
    return evidence;
}

QVector<RagEvidence> RagIndexStore::adjacentChunks(const DocumentKey& document,
                                                   const RagEvidence& anchor,
                                                   int radius,
                                                   QString* error) const {
    setError(error, {});
    QVector<RagEvidence> result;
    if (radius <= 0 || anchor.chunkId.isEmpty()) {
        return result;
    }
    const int page = anchor.pageStart;
    const int charStart =
        anchor.locations.isEmpty() ? 0 : anchor.locations.first().charStart;

    auto read = [this, &document](QSqlQuery& query, QVector<RagEvidence>& out) {
        while (query.next()) {
            RagEvidence item;
            item.chunkId = query.value(0).toString();
            item.documentHash = document.contentHash;
            item.pageStart = query.value(1).toInt();
            item.pageEnd = query.value(2).toInt();
            item.sectionPath = query.value(3).toString();
            item.text = query.value(4).toString();
            item.locations = locationsFromJson(query.value(5).toString());
            out.append(std::move(item));
        }
    };

    QSqlQuery previous(m_database);
    previous.prepare(QStringLiteral(
        "SELECT chunk_id, page_start, page_end, section_path, text, "
        "locations_json, char_start FROM chunks WHERE document_hash = ? "
        "AND (page_start < ? OR (page_start = ? AND char_start < ?)) "
        "ORDER BY page_start DESC, char_start DESC LIMIT ?"));
    previous.addBindValue(document.contentHash);
    previous.addBindValue(page);
    previous.addBindValue(page);
    previous.addBindValue(charStart);
    previous.addBindValue(radius);
    if (!previous.exec()) {
        setError(error, databaseError(previous));
        return {};
    }
    QVector<RagEvidence> before;
    read(previous, before);
    for (int i = before.size() - 1; i >= 0; --i)
        result.append(before.at(i));

    QSqlQuery next(m_database);
    next.prepare(QStringLiteral(
        "SELECT chunk_id, page_start, page_end, section_path, text, "
        "locations_json, char_start FROM chunks WHERE document_hash = ? "
        "AND (page_start > ? OR (page_start = ? AND char_start > ?)) "
        "ORDER BY page_start ASC, char_start ASC LIMIT ?"));
    next.addBindValue(document.contentHash);
    next.addBindValue(page);
    next.addBindValue(page);
    next.addBindValue(charStart);
    next.addBindValue(radius);
    if (!next.exec()) {
        setError(error, databaseError(next));
        return {};
    }
    read(next, result);
    return result;
}

QString RagIndexStore::ftsQueryFor(const QString& query) {
    QStringList quotedTerms;
    for (const QString& term : queryTermsFor(query)) {
        quotedTerms.append(quoteFtsTerm(term));
    }
    return quotedTerms.join(QStringLiteral(" OR "));
}

QString RagIndexStore::locationsToJson(
    const QVector<ChunkPageLocation>& locations) {
    QJsonArray locationArray;
    for (const ChunkPageLocation& location : locations) {
        QJsonObject locationObject;
        locationObject[QStringLiteral("pageIndex")] = location.pageIndex;
        locationObject[QStringLiteral("charStart")] = location.charStart;
        locationObject[QStringLiteral("charLength")] = location.charLength;

        QJsonArray rectArray;
        for (const QRectF& rect : location.boundingRects) {
            QJsonObject rectObject;
            rectObject[QStringLiteral("x")] = rect.x();
            rectObject[QStringLiteral("y")] = rect.y();
            rectObject[QStringLiteral("width")] = rect.width();
            rectObject[QStringLiteral("height")] = rect.height();
            rectArray.append(rectObject);
        }
        locationObject[QStringLiteral("rects")] = rectArray;
        locationArray.append(locationObject);
    }
    return QString::fromUtf8(
        QJsonDocument(locationArray).toJson(QJsonDocument::Compact));
}

QVector<ChunkPageLocation> RagIndexStore::locationsFromJson(
    const QString& json) {
    QVector<ChunkPageLocation> locations;
    QJsonParseError parseError;
    const QJsonDocument document =
        QJsonDocument::fromJson(json.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isArray()) {
        return locations;
    }

    for (const QJsonValue& locationValue : document.array()) {
        const QJsonObject locationObject = locationValue.toObject();
        ChunkPageLocation location;
        location.pageIndex =
            locationObject.value(QStringLiteral("pageIndex")).toInt(-1);
        location.charStart =
            locationObject.value(QStringLiteral("charStart")).toInt();
        location.charLength =
            locationObject.value(QStringLiteral("charLength")).toInt();
        for (const QJsonValue& rectValue :
             locationObject.value(QStringLiteral("rects")).toArray()) {
            const QJsonObject rectObject = rectValue.toObject();
            location.boundingRects.append(
                QRectF(rectObject.value(QStringLiteral("x")).toDouble(),
                       rectObject.value(QStringLiteral("y")).toDouble(),
                       rectObject.value(QStringLiteral("width")).toDouble(),
                       rectObject.value(QStringLiteral("height")).toDouble()));
        }
        locations.append(std::move(location));
    }
    return locations;
}

void RagIndexStore::setError(QString* error, const QString& message) {
    if (error) {
        *error = message;
    }
}

bool RagIndexStore::ensureGraphColumns(QString* error) {
    QSqlQuery columns(m_database);
    if (!columns.exec(QStringLiteral("PRAGMA table_info(documents)"))) {
        setError(error, databaseError(columns));
        return false;
    }
    QSet<QString> names;
    while (columns.next())
        names.insert(columns.value(1).toString());
    columns.finish();
    for (const QString& name :
         {QStringLiteral("index_build_id"), QStringLiteral("link_policy")}) {
        if (names.contains(name))
            continue;
        QSqlQuery add(m_database);
        if (!add.exec(QStringLiteral("ALTER TABLE documents ADD COLUMN %1 "
                                     "TEXT NOT NULL DEFAULT ''")
                          .arg(name))) {
            setError(error, databaseError(add));
            return false;
        }
    }
    QSqlQuery ids(m_database);
    if (!ids.exec(QStringLiteral("SELECT document_hash FROM documents "
                                 "WHERE index_build_id = ''"))) {
        setError(error, databaseError(ids));
        return false;
    }
    QStringList hashes;
    while (ids.next())
        hashes.append(ids.value(0).toString());
    ids.finish();
    for (const auto& hash : hashes) {
        QSqlQuery update(m_database);
        update.prepare(
            QStringLiteral("UPDATE documents SET index_build_id = ? "
                           "WHERE document_hash = ?"));
        update.addBindValue(QUuid::createUuid().toString(QUuid::WithoutBraces));
        update.addBindValue(hash);
        if (!update.exec()) {
            setError(error, databaseError(update));
            return false;
        }
    }
    return true;
}

QStringList RagIndexStore::queryTermsFor(const QString& query) {
    return makeQueryTerms(query);
}

QString RagIndexStore::normalizedFtsQuery(const QString& query) {
    QStringList terms = makeQueryTerms(query);
    std::sort(terms.begin(), terms.end());
    QStringList quoted;
    for (const auto& term : terms)
        quoted.append(quoteFtsTerm(term));
    return quoted.join(QStringLiteral(" OR "));
}

QVector<RagEvidence> RagIndexStore::allEvidence(
    const DocumentKey& document, QString* error,
    const RagCancellationToken* cancellation) const {
    setError(error, {});
    QVector<RagEvidence> result;
    if (!isOpen()) {
        setError(error, QStringLiteral("Index store is not open"));
        return result;
    }
    QSqlQuery query(m_database);
    query.prepare(
        QStringLiteral("SELECT chunk_id, document_hash, page_start, "
                       "page_end, section_path, text, locations_json "
                       "FROM chunks WHERE document_hash = ? "
                       "ORDER BY page_start, char_start, chunk_id"));
    query.addBindValue(document.contentHash);
    if (!query.exec()) {
        setError(error, databaseError(query));
        return {};
    }
    while (query.next()) {
        if (cancellation && cancellation->isCancelled()) {
            setError(error, QStringLiteral("Evidence loading cancelled"));
            return {};
        }
        RagEvidence item;
        item.chunkId = query.value(0).toString();
        item.documentHash = query.value(1).toString();
        item.pageStart = query.value(2).toInt();
        item.pageEnd = query.value(3).toInt();
        item.sectionPath = query.value(4).toString();
        item.text = query.value(5).toString();
        item.locations = locationsFromJson(query.value(6).toString());
        result.append(std::move(item));
    }
    return result;
}

bool RagIndexStore::graphSnapshot(const DocumentKey& document,
                                  GraphSnapshot* snapshot,
                                  const RagCancellationToken& cancellation,
                                  QString* error) {
    setError(error, {});
    if (!snapshot || cancellation.isCancelled()) {
        setError(error, QStringLiteral("Graph snapshot cancelled or invalid"));
        return false;
    }
    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }
    GraphSnapshot pending;
    pending.documentHash = document.contentHash;
    QSqlQuery identity(m_database);
    identity.prepare(
        QStringLiteral("SELECT chunker_policy, index_build_id, "
                       "link_policy FROM documents WHERE document_hash = ?"));
    identity.addBindValue(document.contentHash);
    if (!identity.exec() || !identity.next()) {
        setError(error,
                 identity.lastError().isValid()
                     ? databaseError(identity)
                     : QStringLiteral("Graph document no longer exists"));
        identity.finish();
        m_database.rollback();
        return false;
    }
    pending.chunkerPolicy = identity.value(0).toString();
    pending.indexBuildId = identity.value(1).toString();
    pending.linkPolicy = identity.value(2).toString();
    identity.finish();
    QString readError;
    pending.chunks = allEvidence(document, &readError, &cancellation);
    if (!readError.isEmpty() || cancellation.isCancelled()) {
        m_database.rollback();
        setError(error, readError.isEmpty()
                            ? QStringLiteral("Graph snapshot cancelled")
                            : readError);
        return false;
    }
    if (!m_database.commit()) {
        setError(error, databaseError(m_database));
        m_database.rollback();
        return false;
    }
    *snapshot = std::move(pending);
    return true;
}

bool RagIndexStore::publishGraphLinks(
    const GraphSnapshot& snapshot, const QVector<DocumentStructureLink>& links,
    const RagCancellationToken& cancellation, QString* error) {
    setError(error, {});
    QMutexLocker lock(&writeMutex());
    if (cancellation.isCancelled()) {
        setError(error, QStringLiteral("Graph publication cancelled"));
        return false;
    }
    if (!m_database.transaction()) {
        setError(error, databaseError(m_database));
        return false;
    }
    auto rollback = [&](const QString& message) {
        m_database.rollback();
        setError(error, message);
        return false;
    };
    QSqlQuery identity(m_database);
    identity.prepare(
        QStringLiteral("SELECT chunker_policy, index_build_id "
                       "FROM documents WHERE document_hash = ?"));
    identity.addBindValue(snapshot.documentHash);
    if (!identity.exec())
        return rollback(databaseError(identity));
    const bool sameIdentity =
        identity.next() &&
        identity.value(0).toString() == snapshot.chunkerPolicy &&
        identity.value(1).toString() == snapshot.indexBuildId &&
        !snapshot.indexBuildId.isEmpty();
    identity.finish();
    if (!sameIdentity)
        return rollback(QStringLiteral("Graph index identity changed"));
    QSqlQuery clear(m_database);
    clear.prepare(
        QStringLiteral("DELETE FROM chunk_links WHERE document_hash = ?"));
    clear.addBindValue(snapshot.documentHash);
    if (!clear.exec())
        return rollback(databaseError(clear));
    QSqlQuery insert(m_database);
    insert.prepare(
        QStringLiteral("INSERT INTO chunk_links(document_hash, "
                       "src_chunk_id, dst_chunk_id, link_type, weight) "
                       "VALUES(?, ?, ?, ?, ?)"));
    for (const auto& link : links) {
        if (cancellation.isCancelled())
            return rollback(QStringLiteral("Graph publication cancelled"));
        if (!std::isfinite(link.weight) || link.sourceId == link.targetId ||
            (link.type != QStringLiteral("cross_ref") &&
             link.type != QStringLiteral("section_sibling")))
            return rollback(QStringLiteral("Invalid graph edge"));
        insert.bindValue(0, snapshot.documentHash);
        insert.bindValue(1, link.sourceId);
        insert.bindValue(2, link.targetId);
        insert.bindValue(3, link.type);
        insert.bindValue(4, link.weight);
        if (!insert.exec())
            return rollback(databaseError(insert));
    }
    QSqlQuery policy(m_database);
    policy.prepare(
        QStringLiteral("UPDATE documents SET link_policy = ? "
                       "WHERE document_hash = ?"));
    policy.addBindValue(DocumentStructureGraph::policyId());
    policy.addBindValue(snapshot.documentHash);
    if (!policy.exec())
        return rollback(databaseError(policy));
    if (cancellation.isCancelled())
        return rollback(QStringLiteral("Graph publication cancelled"));
    if (!m_database.commit())
        return rollback(databaseError(m_database));
    return true;
}

bool RagIndexStore::ensureGraphLinks(const DocumentKey& document,
                                     const RagCancellationToken& cancellation,
                                     QString* error) {
    GraphSnapshot snapshot;
    if (!graphSnapshot(document, &snapshot, cancellation, error))
        return false;
    if (snapshot.linkPolicy == DocumentStructureGraph::policyId())
        return true;
    const auto links =
        DocumentStructureGraph::build(snapshot.chunks, cancellation);
    return publishGraphLinks(snapshot, links, cancellation, error);
}

QVector<RagEvidence> RagIndexStore::linkedEvidence(const DocumentKey& document,
                                                   const RagEvidence& anchor,
                                                   int limit,
                                                   QString* error) const {
    setError(error, {});
    QVector<RagEvidence> result;
    if (limit <= 0 || anchor.documentHash != document.contentHash)
        return result;
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT c.chunk_id, c.document_hash, c.page_start, c.page_end, "
        "c.section_path, c.text, c.locations_json FROM chunk_links l "
        "JOIN chunks c ON c.document_hash = l.document_hash AND c.chunk_id = "
        "l.dst_chunk_id "
        "JOIN documents d ON d.document_hash = l.document_hash "
        "WHERE l.document_hash = ? AND l.src_chunk_id = ? AND d.link_policy = "
        "? "
        "GROUP BY c.chunk_id "
        "ORDER BY MIN(CASE l.link_type WHEN 'cross_ref' THEN 0 ELSE 1 END), "
        "MAX(l.weight) DESC, c.page_start, c.char_start, c.chunk_id LIMIT ?"));
    query.addBindValue(document.contentHash);
    query.addBindValue(anchor.chunkId);
    query.addBindValue(DocumentStructureGraph::policyId());
    query.addBindValue(limit);
    if (!query.exec()) {
        setError(error, databaseError(query));
        return {};
    }
    QSet<QString> seen;
    while (query.next()) {
        const QString id = query.value(0).toString();
        if (seen.contains(id))
            continue;
        seen.insert(id);
        RagEvidence item;
        item.chunkId = id;
        item.documentHash = query.value(1).toString();
        item.pageStart = query.value(2).toInt();
        item.pageEnd = query.value(3).toInt();
        item.sectionPath = query.value(4).toString();
        item.text = query.value(5).toString();
        item.locations = locationsFromJson(query.value(6).toString());
        item.rank = anchor.rank;
        result.append(std::move(item));
    }
    return result;
}

}  // namespace Rag
