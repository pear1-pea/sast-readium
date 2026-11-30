#include "PDFContinuousImageCache.h"

#include <QMutexLocker>
#include <QtGlobal>

#include <algorithm>
#include <cmath>

namespace {
qint64 quantize(double value) {
    if (std::isnan(value)) {
        return 0;
    }
    const double scaled = value * 10000.0;
    if (scaled >= double(std::numeric_limits<qint64>::max())) {
        return std::numeric_limits<qint64>::max();
    }
    if (scaled <= double(std::numeric_limits<qint64>::min())) {
        return std::numeric_limits<qint64>::min();
    }
    return std::llround(scaled);
}

QSize orientedSize(const PDFContinuousRenderKey& source, const QImage& image,
                   const PDFContinuousRenderKey& target) {
    if (source.documentToken != target.documentToken ||
        source.pageIndex != target.pageIndex) {
        return {};
    }
    const int difference =
        (target.rotation % 360 - source.rotation % 360) % 360;
    const int delta = (difference + 360) % 360;
    if (delta % 90 != 0) {
        return {};
    }
    return delta % 180 == 90 ? image.size().transposed() : image.size();
}

bool covers(const QSize& source, const QSize& target) {
    return source.width() >= target.width() &&
           source.height() >= target.height();
}

bool sufficientPixels(const QSize& source, const QSize& target) {
    return !source.isEmpty() && !target.isEmpty() &&
           qint64(source.width()) + 1 >= target.width() &&
           qint64(source.height()) + 1 >= target.height();
}

qint64 pixelArea(const QSize& size) {
    return qint64(size.width()) * size.height();
}
}  // namespace

bool PDFContinuousCachedImage::isSufficient(
    const PDFContinuousRenderKey& target, const QSize& targetPixelSize) const {
    const QSize size = orientedSize(key, image, target);
    return !image.isNull() && !size.isEmpty() && !targetPixelSize.isEmpty() &&
           sufficientPixels(size, targetPixelSize);
}

bool PDFContinuousRenderKey::operator==(
    const PDFContinuousRenderKey& other) const {
    return documentToken == other.documentToken &&
           pageIndex == other.pageIndex &&
           quantize(zoom) == quantize(other.zoom) &&
           rotation == other.rotation &&
           quantize(devicePixelRatio) == quantize(other.devicePixelRatio);
}

size_t qHash(const PDFContinuousRenderKey& key, size_t seed) {
    return qHashMulti(seed, key.documentToken, key.pageIndex,
                      quantize(key.zoom), key.rotation,
                      quantize(key.devicePixelRatio));
}

bool PDFContinuousPendingKey::operator==(
    const PDFContinuousPendingKey& other) const {
    return generation == other.generation && renderKey == other.renderKey;
}

size_t qHash(const PDFContinuousPendingKey& key, size_t seed) {
    return qHashMulti(seed, key.generation, key.renderKey);
}

PDFContinuousImageCache::PDFContinuousImageCache(qint64 maxCostBytes)
    : m_maxCostBytes(std::max(qint64(0), maxCostBytes)) {}

bool PDFContinuousImageCache::insert(const PDFContinuousRenderKey& key,
                                     const QImage& image,
                                     qint64 perPageBudget) {
    if (image.isNull()) {
        return false;
    }

    QMutexLocker locker(&m_mutex);
    const qint64 cost = imageCost(image);
    if (cost > m_maxCostBytes || cost > perPageBudget) {
        return false;
    }
    const auto exceedsPageBudget = [&](const PDFContinuousRenderKey& existing) {
        return existing.documentToken == key.documentToken &&
               existing.pageIndex == key.pageIndex &&
               imageCost(m_images.value(existing)) > perPageBudget;
    };
    for (auto it = m_images.cbegin(); it != m_images.cend(); ++it) {
        const QSize size = orientedSize(it.key(), it.value(), key);
        if (!size.isEmpty() && covers(size, image.size()) &&
            !exceedsPageBudget(it.key())) {
            return false;
        }
    }

    // In-flight accounting covers the completed image until this transaction
    // ends.
    QList<PDFContinuousRenderKey> victims;
    qint64 remaining = m_currentCostBytes;
    for (const auto& existing : m_lruOrder) {
        const QSize size =
            orientedSize(existing, m_images.value(existing), key);
        if (existing == key || exceedsPageBudget(existing) ||
            (isRetained(existing) && !size.isEmpty() &&
             covers(image.size(), size))) {
            victims.push_back(existing);
            remaining -= imageCost(m_images.value(existing));
        }
    }
    for (const auto& existing : m_lruOrder) {
        if (remaining <= m_maxCostBytes - cost) {
            break;
        }
        if (!isRetained(existing) && !victims.contains(existing)) {
            victims.push_back(existing);
            remaining -= imageCost(m_images.value(existing));
        }
    }
    if (remaining > m_maxCostBytes - cost) {
        return false;
    }

    for (const auto& victim : victims) {
        remove(victim);
    }
    m_images.insert(key, image);
    m_lruOrder.push_back(key);
    m_currentCostBytes += cost;
    return true;
}

QImage PDFContinuousImageCache::get(const PDFContinuousRenderKey& key) const {
    QMutexLocker locker(&m_mutex);
    auto it = m_images.find(key);
    if (it == m_images.end()) {
        ++m_missCount;
        return QImage();
    }

    ++m_hitCount;
    m_lruOrder.removeAll(key);
    m_lruOrder.push_back(key);
    return it.value();
}

PDFContinuousCachedImage PDFContinuousImageCache::findCompatible(
    const PDFContinuousRenderKey& targetKey,
    const QSize& targetPixelSize) const {
    QMutexLocker locker(&m_mutex);
    PDFContinuousCachedImage best;
    qint64 bestArea = 0;
    double bestDensity = 0;
    bool bestSufficient = false;
    if (!targetPixelSize.isEmpty()) {
        for (const auto& sourceKey : m_lruOrder) {
            const QImage& image = m_images.value(sourceKey);
            const QSize size = orientedSize(sourceKey, image, targetKey);
            if (size.isEmpty()) {
                continue;
            }
            const bool sufficient = sufficientPixels(size, targetPixelSize);
            const qint64 area = pixelArea(size);
            const double density =
                std::min(double(size.width()) / targetPixelSize.width(),
                         double(size.height()) / targetPixelSize.height());
            const bool better =
                best.image.isNull() || (sufficient && !bestSufficient) ||
                (sufficient && bestSufficient && area < bestArea) ||
                (!sufficient && !bestSufficient &&
                 (density > bestDensity ||
                  (density == bestDensity && area > bestArea)));
            if (better) {
                best = {sourceKey, image};
                bestArea = area;
                bestDensity = density;
                bestSufficient = sufficient;
            }
        }
    }
    if (best.image.isNull()) {
        ++m_missCount;
    } else {
        ++m_hitCount;
        m_lruOrder.removeAll(best.key);
        m_lruOrder.push_back(best.key);
    }
    return best;
}

void PDFContinuousImageCache::setRetainedPages(std::uint64_t documentToken,
                                               const QSet<int>& pages) {
    QMutexLocker locker(&m_mutex);
    m_retainedDocumentToken = documentToken;
    m_retainedPages = pages;
    // Do not pin stale smaller variants beside the useful preview: a lookup
    // could select the smaller image and conceal an oversized pinned image.
    QList<PDFContinuousRenderKey> victims;
    for (qsizetype i = 0; i < m_lruOrder.size(); ++i) {
        const auto& source = m_lruOrder[i];
        if (!isRetained(source)) {
            continue;
        }
        const QSize sourceSize = m_images.value(source).size();
        for (qsizetype j = 0; j < m_lruOrder.size(); ++j) {
            if (i == j) {
                continue;
            }
            const auto& other = m_lruOrder[j];
            const QSize size =
                orientedSize(other, m_images.value(other), source);
            // Equal-density variants keep the most recently used image.
            if (!size.isEmpty() && covers(size, sourceSize) &&
                (size != sourceSize || j > i)) {
                victims.push_back(source);
                break;
            }
        }
    }
    for (const auto& victim : victims) {
        remove(victim);
    }
}

bool PDFContinuousImageCache::contains(
    const PDFContinuousRenderKey& key) const {
    QMutexLocker locker(&m_mutex);
    return m_images.contains(key);
}

void PDFContinuousImageCache::clear() {
    QMutexLocker locker(&m_mutex);
    m_images.clear();
    m_lruOrder.clear();
    m_currentCostBytes = 0;
    m_retainedDocumentToken = 0;
    m_retainedPages.clear();
}

void PDFContinuousImageCache::setMaxCostBytes(qint64 maxCostBytes) {
    QMutexLocker locker(&m_mutex);
    m_maxCostBytes = std::max(qint64(0), maxCostBytes);
    evictIfNeeded();
}

qint64 PDFContinuousImageCache::maxCostBytes() const {
    QMutexLocker locker(&m_mutex);
    return m_maxCostBytes;
}

qint64 PDFContinuousImageCache::currentCostBytes() const {
    QMutexLocker locker(&m_mutex);
    return m_currentCostBytes;
}

quint64 PDFContinuousImageCache::hitCount() const {
    QMutexLocker locker(&m_mutex);
    return m_hitCount;
}

quint64 PDFContinuousImageCache::missCount() const {
    QMutexLocker locker(&m_mutex);
    return m_missCount;
}

void PDFContinuousImageCache::resetStatistics() {
    QMutexLocker locker(&m_mutex);
    m_hitCount = 0;
    m_missCount = 0;
}

bool PDFContinuousImageCache::isRetained(
    const PDFContinuousRenderKey& key) const {
    return key.documentToken == m_retainedDocumentToken &&
           m_retainedPages.contains(key.pageIndex);
}

void PDFContinuousImageCache::remove(const PDFContinuousRenderKey& key) {
    auto it = m_images.find(key);
    if (it == m_images.end()) {
        return;
    }
    m_currentCostBytes -= imageCost(it.value());
    m_images.erase(it);
    m_lruOrder.removeAll(key);
}

void PDFContinuousImageCache::evictIfNeeded() {
    while (m_currentCostBytes > m_maxCostBytes && !m_lruOrder.isEmpty()) {
        auto victim =
            std::find_if(m_lruOrder.cbegin(), m_lruOrder.cend(),
                         [this](const auto& key) { return !isRetained(key); });
        const auto key =
            victim == m_lruOrder.cend() ? m_lruOrder.first() : *victim;
        remove(key);
    }
}

qint64 PDFContinuousImageCache::imageCost(const QImage& image) {
    return image.sizeInBytes();
}
