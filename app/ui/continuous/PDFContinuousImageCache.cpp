#include "PDFContinuousImageCache.h"

#include <QMutexLocker>
#include <QtGlobal>

#include <algorithm>
#include <cmath>

namespace {

constexpr int kZoomQuantize = 10000;
constexpr int kDprQuantize = 100;

// Equality and hashing must agree on the same integer quantization.
// Floating-point tolerances are not transitive and break hash lookup.
int quantizedZoom(double zoom) {
    return std::isfinite(zoom) ? qMax(1, qRound(zoom * kZoomQuantize)) : 1;
}

int quantizedDpr(double devicePixelRatio) {
    return std::isfinite(devicePixelRatio)
               ? qMax(1, qRound(devicePixelRatio * kDprQuantize))
               : kDprQuantize;
}

QSize orientedSize(const PDFContinuousRenderKey& source,
                   const QSize& sourceSize,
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
    return delta % 180 == 90 ? sourceSize.transposed() : sourceSize;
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
    const QSize size = orientedSize(key, image.size(), target);
    return !image.isNull() && !size.isEmpty() && !targetPixelSize.isEmpty() &&
           sufficientPixels(size, targetPixelSize);
}

bool PDFContinuousRenderKey::operator==(
    const PDFContinuousRenderKey& other) const {
    return documentToken == other.documentToken &&
           pageIndex == other.pageIndex &&
           quantizedZoom(zoom) == quantizedZoom(other.zoom) &&
           rotation == other.rotation &&
           quantizedDpr(devicePixelRatio) ==
               quantizedDpr(other.devicePixelRatio);
}

size_t qHash(const PDFContinuousRenderKey& key, size_t seed) {
    return qHashMulti(seed, key.documentToken, key.pageIndex,
                      quantizedZoom(key.zoom), key.rotation,
                      quantizedDpr(key.devicePixelRatio));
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
    if (cost <= 0 || cost > m_maxCostBytes || cost > perPageBudget) {
        return false;
    }
    const QSize imageSize = image.size();
    for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it) {
        const QSize size = orientedSize(it.key(), it.value().image.size(), key);
        if (!size.isEmpty() && it.value().cost <= perPageBudget &&
            covers(size, imageSize)) {
            return false;
        }
    }

    // In-flight accounting covers the completed image until this transaction
    // ends.
    QVector<PDFContinuousRenderKey> victims;
    qint64 remaining = m_currentCostBytes;
    for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it) {
        const QSize size = orientedSize(it.key(), it.value().image.size(), key);
        const bool sameKey = it.key() == key;
        const bool exceedsPageBudget =
            !size.isEmpty() && it.value().cost > perPageBudget;
        const bool coveredRetained =
            isRetained(it.key()) && !size.isEmpty() && covers(imageSize, size);
        if (sameKey || exceedsPageBudget || coveredRetained) {
            victims.push_back(it.key());
            remaining -= it.value().cost;
        }
    }
    if (remaining > m_maxCostBytes - cost) {
        QVector<QPair<quint64, PDFContinuousRenderKey>> candidates;
        for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it) {
            if (!isRetained(it.key()) && !victims.contains(it.key())) {
                candidates.push_back({it.value().lastAccess, it.key()});
            }
        }
        std::sort(candidates.begin(), candidates.end(),
                  [](const auto& left, const auto& right) {
                      return left.first < right.first;
                  });
        for (const auto& candidate : candidates) {
            if (remaining <= m_maxCostBytes - cost) {
                break;
            }
            victims.push_back(candidate.second);
            remaining -= m_entries.value(candidate.second).cost;
        }
    }
    if (remaining > m_maxCostBytes - cost) {
        return false;
    }

    for (const auto& victim : victims) {
        remove(victim);
    }
    m_entries.insert(key, Entry{image, cost, ++m_accessClock});
    m_currentCostBytes += cost;
    return true;
}

QImage PDFContinuousImageCache::get(const PDFContinuousRenderKey& key) const {
    QMutexLocker locker(&m_mutex);
    auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        ++m_missCount;
        return QImage();
    }

    ++m_hitCount;
    it.value().lastAccess = ++m_accessClock;
    return it.value().image;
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
        for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it) {
            const QSize size =
                orientedSize(it.key(), it.value().image.size(), targetKey);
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
                best = {it.key(), it.value().image};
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
        auto it = m_entries.find(best.key);
        if (it != m_entries.end()) {
            it.value().lastAccess = ++m_accessClock;
        }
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
    QVector<PDFContinuousRenderKey> victims;
    for (auto source = m_entries.cbegin(); source != m_entries.cend();
         ++source) {
        if (!isRetained(source.key())) {
            continue;
        }
        const QSize sourceSize = source.value().image.size();
        for (auto other = m_entries.cbegin(); other != m_entries.cend();
             ++other) {
            if (other.key() == source.key()) {
                continue;
            }
            const QSize size = orientedSize(
                other.key(), other.value().image.size(), source.key());
            // Equal-density variants keep the most recently used image.
            if (!size.isEmpty() && covers(size, sourceSize) &&
                (size != sourceSize ||
                 other.value().lastAccess > source.value().lastAccess)) {
                victims.push_back(source.key());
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
    return m_entries.contains(key);
}

void PDFContinuousImageCache::clear() {
    QMutexLocker locker(&m_mutex);
    m_entries.clear();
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
    auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        return;
    }
    m_currentCostBytes -= it.value().cost;
    m_entries.erase(it);
}

void PDFContinuousImageCache::evictIfNeeded() {
    while (m_currentCostBytes > m_maxCostBytes && !m_entries.isEmpty()) {
        auto victim = m_entries.cend();
        for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it) {
            if (isRetained(it.key())) {
                continue;
            }
            if (victim == m_entries.cend() ||
                it.value().lastAccess < victim.value().lastAccess) {
                victim = it;
            }
        }
        if (victim == m_entries.cend()) {
            for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it) {
                if (victim == m_entries.cend() ||
                    it.value().lastAccess < victim.value().lastAccess) {
                    victim = it;
                }
            }
        }
        if (victim == m_entries.cend()) {
            return;
        }
        const PDFContinuousRenderKey key = victim.key();
        remove(key);
    }
}

qint64 PDFContinuousImageCache::imageCost(const QImage& image) {
    return image.sizeInBytes();
}
