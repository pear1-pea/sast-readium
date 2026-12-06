#pragma once

#include "rag/domain/RagTypes.h"

namespace Rag {

/**
 * Result of a file identity check.
 *
 * The document key is filled from a file snapshot that was verified before and
 * after the hash was computed. `pageCount` is intentionally left at zero: the
 * identity check does not parse the PDF, so only extraction or the cached
 * index can supply it.
 */
struct PdfIdentityCheckResult {
    bool success = false;
    RagIndexFailureReason reason = RagIndexFailureReason::None;
    QString error;
    DocumentKey document;
};

struct PdfTextExtractionResult {
    bool success = false;
    bool hasText = false;
    RagIndexFailureReason reason = RagIndexFailureReason::None;
    QString error;
    DocumentKey document;
    QVector<PdfPageText> pages;
};

class PdfTextExtractor {
public:
    /**
     * Bump when extraction semantics change (ordering, line joining, section
     * paths); stored indexes built with another policy are not reused.
     */
    static QString policyId();
    /**
     * Read the file once and compute its SHA-256 without loading Poppler.
     *
     * The initial size and modification time are captured before hashing and
     * compared afterwards; a change aborts the check with `FileChanged`.
     */
    static PdfIdentityCheckResult identifyFile(const QString& filePath,
                                               const RagJobContext& context);

    /** Identify and extract in one call. */
    static PdfTextExtractionResult extractFile(const QString& filePath,
                                               const RagJobContext& context);

    /**
     * Extract using an identity that was just verified for the same path.
     *
     * `identity` must come from identifyFile(); the hash is not recomputed, so
     * a task never scans the file twice on the normal path.
     */
    static PdfTextExtractionResult extractFile(
        const QString& filePath, const RagJobContext& context,
        const PdfIdentityCheckResult& identity);
};

}  // namespace Rag
