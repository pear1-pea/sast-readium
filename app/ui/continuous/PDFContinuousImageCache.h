#pragma once

#include <QHash>
#include <QImage>
#include <QMutex>
#include <QSet>

#include <cstdint>
#include <limits>

#include "PDFContinuousRenderPolicy.h"

struct PDFContinuousRenderKey {
    std::uint64_t documentToken = 0;
    int pageIndex = -1;
    double zoom = 1.0;
    int rotation = 0;
    qreal devicePixelRatio = 1.0;

    bool operator==(const PDFContinuousRenderKey& other) const;
};

struct PDFContinuousRenderRequest {
    PDFContinuousRenderKey key;
    QSize targetPixelSize;
    std::uint64_t generation = 0;
    int priority = 0;
    bool visible = true;
    qint64 maxImageBytes = PDFContinuousRenderPolicy::singleImageBytes;
    bool budgetLimited = false;
};

struct PDFContinuousRenderResult {
    PDFContinuousRenderRequest request;
    QImage image;
    bool success = false;
    QString error;
    bool cancelled = false;
    bool documentLoadFailed = false;
    qint64 renderTimeMs = 0;
};

struct PDFContinuousCachedImage {
    PDFContinuousRenderKey key;
    QImage image;

    bool isSufficient(const PDFContinuousRenderKey& target,
                      const QSize& targetPixelSize) const;
};

size_t qHash(const PDFContinuousRenderKey& key, size_t seed = 0);

struct PDFContinuousPendingKey {
    std::uint64_t generation = 0;
    PDFContinuousRenderKey renderKey;

    bool operator==(const PDFContinuousPendingKey& other) const;
};

size_t qHash(const PDFContinuousPendingKey& key, size_t seed = 0);

class PDFContinuousImageCache {
public:
    explicit PDFContinuousImageCache(
        qint64 maxCostBytes = PDFContinuousRenderPolicy::cacheBytes);

    // A finite allowance permits replacing oversized same-page previews only
    // once a completed image fits the allowance; rejected inserts are atomic.
    bool insert(const PDFContinuousRenderKey& key, const QImage& image,
                qint64 perPageBudget = std::numeric_limits<qint64>::max());
    QImage get(const PDFContinuousRenderKey& key) const;
    PDFContinuousCachedImage findCompatible(
        const PDFContinuousRenderKey& targetKey,
        const QSize& targetPixelSize) const;
    // Prune dominated variants before pinning; oversized survivors remain
    // discoverable so the caller can schedule a budget-limited replacement.
    void setRetainedPages(std::uint64_t documentToken, const QSet<int>& pages);
    bool contains(const PDFContinuousRenderKey& key) const;
    void clear();
    void setMaxCostBytes(qint64 maxCostBytes);
    qint64 maxCostBytes() const;
    qint64 currentCostBytes() const;
    quint64 hitCount() const;
    quint64 missCount() const;
    void resetStatistics();

private:
    struct Entry {
        QImage image;
        qint64 cost = 0;
        quint64 lastAccess = 0;
    };

    static qint64 imageCost(const QImage& image);
    void remove(const PDFContinuousRenderKey& key);
    void evictIfNeeded();
    bool isRetained(const PDFContinuousRenderKey& key) const;

    mutable QMutex m_mutex;
    // Access stamps keep recency updates O(1); eviction scans only when the
    // budget is exceeded, not on every paint.
    mutable QHash<PDFContinuousRenderKey, Entry> m_entries;
    mutable quint64 m_accessClock = 0;
    qint64 m_maxCostBytes;
    qint64 m_currentCostBytes = 0;
    std::uint64_t m_retainedDocumentToken = 0;
    QSet<int> m_retainedPages;
    mutable quint64 m_hitCount = 0;
    mutable quint64 m_missCount = 0;
};
