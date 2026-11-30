#include <QImage>
#include <QtTest/QtTest>

#include "../../app/ui/continuous/PDFContinuousImageCache.h"

class TestPDFContinuousImageCache : public QObject {
    Q_OBJECT

private slots:
    void testCostBoundedEviction();
    void testHitMissStatistics();
    void testOversizedInsertPreservesCachedImages();
    void testRoundedKeysHaveConsistentIdentity();
    void testCompatibleFallbackAndSmallestSufficientImage();
    void testCompatibleLookupUsesActualPixelsAcrossDpr();
    void testRotation_data();
    void testRotation();
    void testDocumentAndPageIsolation();
    void testLateLowerQualityDoesNotReplaceSharpImage();
    void testExactKeyUpgradePreservesAccounting();
    void testLookupRefreshesLru();
    void testVisiblePageOutlivesPrefetch();
    void testRetainedPagesFollowDocument();
    void testInsufficientReplacementSpacePreservesPreview();
    void testVisibleUpgradeReplacesPreview();
    void testReplacementMakesProgressAtFullBudget();
    void testRejectedInsertionIsAtomic();
    void testReducedBudgetAndEmptyImages();
    void testPerPageDowngradeUnblocksMissingVisiblePage();
    void testPerPageDowngradeUsesRotatedPixels();
    void testPerPageBudgetPreservesBetterImages();
    void testPerPageDowngradeRejectsAtomically();
    void testIncompatibleRotationAndFallbackDensity();
    void testNonFiniteKeysHaveStableHashes();
    void testRetainingPrunesHiddenOversizedVariants();
    void testRetainedPruningRespectsOrientationAndDocument();
    void testRetainedPruningPreservesIncomparableImages();
    void testEvictionFollowsAccessOrder();
    void testReplacingKeyDoesNotDoubleCountCost();
    void testOversizedImageIsRejected();
    void testLoweringBudgetEvictsLeastRecent();
    void testEqualZoomKeysShareOneEntry();
    void testQuantizedKeysAgreeWithHash();
};

static PDFContinuousRenderKey key(int page) {
    PDFContinuousRenderKey result;
    result.documentToken = 1;
    result.pageIndex = page;
    return result;
}

void TestPDFContinuousImageCache::testCostBoundedEviction() {
    QImage image(10, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes() * 2);

    cache.insert(key(0), image);
    cache.insert(key(1), image);
    QVERIFY(cache.contains(key(0)));
    QVERIFY(cache.contains(key(1)));

    cache.insert(key(2), image);
    QVERIFY(!cache.contains(key(0)));
    QVERIFY(cache.contains(key(1)));
    QVERIFY(cache.contains(key(2)));
    QVERIFY(cache.currentCostBytes() <= cache.maxCostBytes());
}

void TestPDFContinuousImageCache::testHitMissStatistics() {
    QImage image(4, 4, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes() * 2);

    QVERIFY(cache.get(key(0)).isNull());
    cache.insert(key(0), image);
    QVERIFY(!cache.get(key(0)).isNull());
    QCOMPARE(cache.hitCount(), quint64(1));
    QCOMPARE(cache.missCount(), quint64(1));

    cache.resetStatistics();
    QCOMPARE(cache.hitCount(), quint64(0));
    QCOMPARE(cache.missCount(), quint64(0));
}

void TestPDFContinuousImageCache::testOversizedInsertPreservesCachedImages() {
    QImage preview(10, 10, QImage::Format_RGBA8888);
    QImage oversized(30, 30, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(preview.sizeInBytes() * 2);
    cache.insert(key(0), preview);
    cache.insert(key(1), preview);

    QVERIFY(!cache.insert(key(2), oversized));

    QVERIFY(cache.contains(key(0)));
    QVERIFY(cache.contains(key(1)));
    QVERIFY(!cache.contains(key(2)));
    QCOMPARE(cache.currentCostBytes(), preview.sizeInBytes() * 2);
}

void TestPDFContinuousImageCache::testRoundedKeysHaveConsistentIdentity() {
    auto first = key(0);
    first.zoom = 1.000049;
    first.devicePixelRatio = 1.999951;
    auto equivalent = first;
    equivalent.zoom = 0.999951;
    equivalent.devicePixelRatio = 2.000049;
    QVERIFY(first == equivalent);
    QCOMPARE(qHash(first), qHash(equivalent));

    PDFContinuousImageCache cache;
    QVERIFY(cache.insert(first, QImage(10, 10, QImage::Format_RGBA8888)));
    QVERIFY(cache.contains(equivalent));
    QVERIFY(!cache.get(equivalent).isNull());
    auto distinct = equivalent;
    distinct.zoom = 1.000051;
    QVERIFY(!(first == distinct));
    QVERIFY(!cache.contains(distinct));
    const PDFContinuousPendingKey pending{3, first};
    const PDFContinuousPendingKey samePending{3, equivalent};
    QVERIFY(pending == samePending);
    QCOMPARE(qHash(pending), qHash(samePending));
}

void TestPDFContinuousImageCache::
    testCompatibleFallbackAndSmallestSufficientImage() {
    PDFContinuousImageCache cache;
    auto preview = key(0);
    auto medium = preview;
    medium.zoom = 2;
    auto large = preview;
    large.zoom = 4;
    QVERIFY(cache.insert(preview, QImage(40, 60, QImage::Format_RGBA8888)));
    auto target = preview;
    target.zoom = 3;
    auto found = cache.findCompatible(target, QSize(120, 180));
    QVERIFY(found.key == preview);
    QVERIFY(!found.isSufficient(target, QSize(120, 180)));
    QVERIFY(cache.insert(medium, QImage(80, 120, QImage::Format_RGBA8888)));
    QVERIFY(cache.insert(large, QImage(160, 240, QImage::Format_RGBA8888)));

    found = cache.findCompatible(target, QSize(70, 100));
    QVERIFY(found.key == medium);
    QVERIFY(found.isSufficient(target, QSize(70, 100)));
    found = cache.findCompatible(target, QSize(200, 300));
    QVERIFY(found.key == large);
    QVERIFY(!found.isSufficient(target, QSize(200, 300)));
    QVERIFY(cache.contains(preview));
    QCOMPARE(cache.get(preview).size(), QSize(40, 60));
}

void TestPDFContinuousImageCache::
    testCompatibleLookupUsesActualPixelsAcrossDpr() {
    PDFContinuousImageCache cache;
    auto source = key(0);
    source.devicePixelRatio = 2;
    QImage image(120, 180, QImage::Format_RGBA8888);
    image.setDevicePixelRatio(2);
    QVERIFY(cache.insert(source, image));
    auto target = source;
    target.devicePixelRatio = 3;
    target.zoom = 0.75;
    const auto found = cache.findCompatible(target, QSize(120, 180));
    QVERIFY(found.isSufficient(target, QSize(120, 180)));
    QVERIFY(found.isSufficient(target, QSize(121, 181)));
    QVERIFY(!found.isSufficient(target, QSize(122, 180)));
    QVERIFY(!found.isSufficient(target, QSize(120, 182)));
    QVERIFY(cache.findCompatible(target, QSize(121, 181))
                .isSufficient(target, QSize(121, 181)));
    QCOMPARE(found.image.size(), QSize(120, 180));
    QCOMPARE(found.image.devicePixelRatio(), qreal(2));
    QCOMPARE(found.key.devicePixelRatio, qreal(2));
    QVERIFY(!cache.contains(target));
}

void TestPDFContinuousImageCache::testRotation_data() {
    QTest::addColumn<int>("sourceRotation");
    QTest::addColumn<int>("targetRotation");
    QTest::addColumn<QSize>("targetSize");
    QTest::newRow("quarter-turn") << 0 << 90 << QSize(120, 80);
    QTest::newRow("half-turn") << 0 << 180 << QSize(80, 120);
    QTest::newRow("three-quarter-turn") << 0 << 270 << QSize(120, 80);
    QTest::newRow("full-turn") << 0 << 360 << QSize(80, 120);
    QTest::newRow("rotated-source") << 90 << 0 << QSize(120, 80);
    QTest::newRow("negative-turn") << 270 << -90 << QSize(80, 120);
    QTest::newRow("negative-quarter-turn") << 270 << -180 << QSize(120, 80);
}

void TestPDFContinuousImageCache::testRotation() {
    QFETCH(int, sourceRotation);
    QFETCH(int, targetRotation);
    QFETCH(QSize, targetSize);
    PDFContinuousImageCache cache;
    auto source = key(0);
    source.rotation = sourceRotation;
    QImage image(80, 120, QImage::Format_RGBA8888);
    image.fill(Qt::red);
    QVERIFY(cache.insert(source, image));
    auto target = source;
    target.rotation = targetRotation;
    const auto found = cache.findCompatible(target, targetSize);
    QVERIFY(found.isSufficient(target, targetSize));
    QCOMPARE(found.key.rotation, sourceRotation);
    QCOMPARE(found.image.size(), image.size());
    QCOMPARE(found.image.pixelColor(0, 0), QColor(Qt::red));
    QVERIFY(found.isSufficient(target, targetSize + QSize(1, 1)));
    QVERIFY(!found.isSufficient(target, targetSize + QSize(2, 2)));
}

void TestPDFContinuousImageCache::testDocumentAndPageIsolation() {
    PDFContinuousImageCache cache;
    QVERIFY(cache.insert(key(0), QImage(100, 100, QImage::Format_RGBA8888)));
    QVERIFY(cache.findCompatible(key(1), QSize(10, 10)).image.isNull());
    auto otherDocument = key(0);
    ++otherDocument.documentToken;
    QVERIFY(cache.findCompatible(otherDocument, QSize(10, 10)).image.isNull());
    const auto found = cache.findCompatible(key(0), QSize(10, 10));
    QVERIFY(!found.isSufficient(otherDocument, QSize(10, 10)));
    QVERIFY(!found.isSufficient(key(1), QSize(10, 10)));
    QVERIFY(cache.findCompatible(key(0), QSize()).image.isNull());
}

void TestPDFContinuousImageCache::
    testLateLowerQualityDoesNotReplaceSharpImage() {
    PDFContinuousImageCache cache;
    auto sharp = key(0);
    sharp.zoom = 2;
    sharp.rotation = 90;
    QImage image(120, 80, QImage::Format_RGBA8888);
    image.fill(Qt::blue);
    QVERIFY(cache.insert(sharp, image));
    QVERIFY(!cache.insert(key(0), QImage(40, 60, QImage::Format_RGBA8888)));
    QVERIFY(!cache.insert(sharp, QImage(60, 40, QImage::Format_RGBA8888)));
    const auto found = cache.findCompatible(key(0), QSize(80, 120));
    QVERIFY(found.key == sharp);
    QVERIFY(found.isSufficient(key(0), QSize(80, 120)));
    QCOMPARE(found.image.pixelColor(0, 0), QColor(Qt::blue));
    QCOMPARE(cache.currentCostBytes(), image.sizeInBytes());
}

void TestPDFContinuousImageCache::testExactKeyUpgradePreservesAccounting() {
    PDFContinuousImageCache cache;
    QImage preview(10, 10, QImage::Format_RGBA8888);
    QImage sharp(20, 20, QImage::Format_RGBA8888);
    QVERIFY(cache.insert(key(0), preview));
    QVERIFY(cache.insert(key(0), sharp));
    QCOMPARE(cache.get(key(0)).size(), sharp.size());
    QCOMPARE(cache.currentCostBytes(), sharp.sizeInBytes());
}

void TestPDFContinuousImageCache::testLookupRefreshesLru() {
    const QImage image(10, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes() * 2);
    QVERIFY(cache.insert(key(0), image));
    QVERIFY(cache.insert(key(1), image));
    QVERIFY(!cache.get(key(0)).isNull());
    QVERIFY(cache.insert(key(2), image));
    QVERIFY(!cache.contains(key(1)));
    QVERIFY(!cache.findCompatible(key(0), QSize(20, 20)).image.isNull());
    QVERIFY(cache.insert(key(3), image));
    QVERIFY(cache.contains(key(0)));
    QVERIFY(!cache.contains(key(2)));
    QVERIFY(cache.contains(key(3)));
}

void TestPDFContinuousImageCache::testVisiblePageOutlivesPrefetch() {
    const QImage image(10, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes() * 2);
    QVERIFY(cache.insert(key(0), image));
    QVERIFY(cache.insert(key(1), image));
    cache.setRetainedPages(1, QSet<int>{0});
    QVERIFY(cache.insert(key(2), image));
    QVERIFY(cache.contains(key(0)));
    QVERIFY(!cache.contains(key(1)));
    cache.setRetainedPages(1, QSet<int>{0, 2});
    QVERIFY(!cache.insert(key(3), image));
    QVERIFY(cache.contains(key(0)));
    QVERIFY(cache.contains(key(2)));
    QCOMPARE(cache.currentCostBytes(), image.sizeInBytes() * 2);
}

void TestPDFContinuousImageCache::testRetainedPagesFollowDocument() {
    const QImage image(10, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes() * 2);
    QVERIFY(cache.insert(key(0), image));
    auto current = key(0);
    current.documentToken = 2;
    QVERIFY(cache.insert(current, image));
    cache.setRetainedPages(2, QSet<int>{0});
    QVERIFY(!cache.get(key(0)).isNull());
    auto prefetch = current;
    prefetch.pageIndex = 1;
    QVERIFY(cache.insert(prefetch, image));
    QVERIFY(!cache.contains(key(0)));
    QVERIFY(cache.contains(current));
    cache.setRetainedPages(2, QSet<int>{1});
    prefetch.pageIndex = 2;
    QVERIFY(cache.insert(prefetch, image));
    QVERIFY(!cache.contains(current));
}

void TestPDFContinuousImageCache::
    testInsufficientReplacementSpacePreservesPreview() {
    const QImage preview(10, 10, QImage::Format_RGBA8888);
    const QImage sharp(20, 20, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(sharp.sizeInBytes());
    QVERIFY(cache.insert(key(0), preview));
    QVERIFY(cache.insert(key(1), preview));
    cache.setRetainedPages(1, QSet<int>{0, 1});
    auto upgraded = key(0);
    upgraded.zoom = 2;
    QVERIFY(!cache.insert(upgraded, sharp));
    QCOMPARE(cache.get(key(0)).size(), preview.size());
    QVERIFY(!cache.contains(upgraded));
    QVERIFY(cache.contains(key(1)));
    QCOMPARE(cache.currentCostBytes(), preview.sizeInBytes() * 2);
}

void TestPDFContinuousImageCache::testVisibleUpgradeReplacesPreview() {
    const QImage preview(10, 10, QImage::Format_RGBA8888);
    const QImage sharp(20, 20, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(sharp.sizeInBytes());
    QVERIFY(cache.insert(key(0), preview));
    QVERIFY(cache.insert(key(1), preview));
    cache.setRetainedPages(1, QSet<int>{0});
    auto upgraded = key(0);
    upgraded.zoom = 2;
    QVERIFY(cache.insert(upgraded, sharp));
    QVERIFY(!cache.contains(key(0)));
    QVERIFY(!cache.contains(key(1)));
    QVERIFY(cache.contains(upgraded));
    QVERIFY(cache.findCompatible(key(0), QSize(20, 20))
                .isSufficient(key(0), QSize(20, 20)));
    QCOMPARE(cache.currentCostBytes(), sharp.sizeInBytes());
}

void TestPDFContinuousImageCache::testRejectedInsertionIsAtomic() {
    const QImage preview(10, 10, QImage::Format_RGBA8888);
    const QImage sharp(20, 20, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(sharp.sizeInBytes());
    QVERIFY(cache.insert(key(0), preview));
    QVERIFY(cache.insert(key(1), preview));
    cache.setRetainedPages(1, QSet<int>{0});
    QVERIFY(!cache.insert(key(2), sharp));
    QVERIFY(cache.contains(key(0)));
    QVERIFY(cache.contains(key(1)));
    QCOMPARE(cache.currentCostBytes(), preview.sizeInBytes() * 2);
}

void TestPDFContinuousImageCache::testReplacementMakesProgressAtFullBudget() {
    const QImage preview(10, 10, QImage::Format_RGBA8888);
    const QImage sharp(20, 20, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(sharp.sizeInBytes() + preview.sizeInBytes());
    QVERIFY(cache.insert(key(0), preview));
    auto variant = key(0);
    variant.zoom = 1.5;
    const QImage intermediate(10, 20, QImage::Format_RGBA8888);
    QVERIFY(cache.insert(variant, intermediate));
    QVERIFY(cache.insert(key(2), intermediate));
    QCOMPARE(cache.currentCostBytes(), cache.maxCostBytes());
    cache.setRetainedPages(1, QSet<int>{0, 1});
    auto replacement = key(0);
    replacement.zoom = 2;
    QVERIFY(cache.insert(replacement, sharp));
    QVERIFY(!cache.contains(key(0)));
    QVERIFY(!cache.contains(variant));
    QVERIFY(cache.contains(replacement));
    QVERIFY(cache.insert(key(1), preview));
    QCOMPARE(cache.currentCostBytes(), cache.maxCostBytes());
    for (int i = 0; i < 4; ++i) {
        QVERIFY(!cache.insert(key(0), preview));
        QVERIFY(!cache.insert(replacement, sharp));
        QVERIFY(cache.contains(replacement));
        QVERIFY(cache.contains(key(1)));
        QCOMPARE(cache.currentCostBytes(), cache.maxCostBytes());
    }
}

void TestPDFContinuousImageCache::testNonFiniteKeysHaveStableHashes() {
    const double values[] = {std::numeric_limits<double>::quiet_NaN(),
                             std::numeric_limits<double>::infinity(),
                             -std::numeric_limits<double>::infinity(),
                             std::numeric_limits<double>::max(),
                             std::numeric_limits<double>::lowest()};
    for (double value : values) {
        auto first = key(0);
        first.zoom = value;
        first.devicePixelRatio = value;
        const auto same = first;
        QVERIFY(first == same);
        QCOMPARE(qHash(first, 123), qHash(same, 123));
        const PDFContinuousPendingKey pending{7, first};
        const PDFContinuousPendingKey samePending{7, same};
        QVERIFY(pending == samePending);
        QCOMPARE(qHash(pending, 123), qHash(samePending, 123));
        QHash<PDFContinuousRenderKey, int> keys;
        keys.insert(first, 42);
        QCOMPARE(keys.value(same), 42);
    }
}

void TestPDFContinuousImageCache::testReducedBudgetAndEmptyImages() {
    const QImage image(10, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes() * 2);
    QVERIFY(!cache.insert(key(0), QImage()));
    QCOMPARE(cache.currentCostBytes(), qint64(0));
    QVERIFY(cache.insert(key(0), image));
    QVERIFY(cache.insert(key(1), image));
    cache.setRetainedPages(1, QSet<int>{0});
    cache.setMaxCostBytes(image.sizeInBytes());
    QVERIFY(cache.contains(key(0)));
    QVERIFY(!cache.contains(key(1)));
    cache.setMaxCostBytes(-1);
    QCOMPARE(cache.maxCostBytes(), qint64(0));
    QCOMPARE(cache.currentCostBytes(), qint64(0));
    QVERIFY(!cache.contains(key(0)));
    QVERIFY(!cache.insert(key(0), image));
    cache.clear();
    cache.setMaxCostBytes(image.sizeInBytes());
    QVERIFY(cache.insert(key(0), image));
    QVERIFY(cache.insert(key(1), image));
    QVERIFY(!cache.contains(key(0)));
}

void TestPDFContinuousImageCache::
    testPerPageDowngradeUnblocksMissingVisiblePage() {
    const QImage large(20, 20, QImage::Format_RGBA8888);
    const QImage limited(10, 20, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(large.sizeInBytes());
    QVERIFY(cache.insert(key(0), large));
    cache.setRetainedPages(1, QSet<int>{0, 1});
    QVERIFY(!cache.insert(key(1), limited));
    const qint64 allowance = cache.maxCostBytes() / 2;
    QVERIFY(cache.insert(key(0), limited, allowance));
    QCOMPARE(cache.get(key(0)).size(), limited.size());
    QVERIFY(cache.insert(key(1), limited, allowance));
    QCOMPARE(cache.currentCostBytes(), cache.maxCostBytes());
    // Repeated refreshes must neither evict visible content nor upgrade beyond
    // the fair share and restart the downgrade cycle.
    for (int i = 0; i < 4; ++i) {
        QVERIFY(!cache.insert(key(0), large, allowance));
        QVERIFY(!cache.insert(key(1), limited, allowance));
        QVERIFY(cache.contains(key(0)));
        QVERIFY(cache.contains(key(1)));
        QCOMPARE(cache.currentCostBytes(), cache.maxCostBytes());
    }
}

void TestPDFContinuousImageCache::testPerPageDowngradeUsesRotatedPixels() {
    const QImage large(20, 30, QImage::Format_RGBA8888);
    QImage limited(15, 10, QImage::Format_RGBA8888);
    limited.setDevicePixelRatio(2);
    PDFContinuousImageCache cache(large.sizeInBytes());
    QVERIFY(cache.insert(key(0), large));
    cache.setRetainedPages(1, QSet<int>{0, 1});
    auto replacement = key(0);
    replacement.rotation = 90;
    replacement.devicePixelRatio = 2;
    replacement.zoom = 0.5;
    QVERIFY(cache.insert(replacement, limited, limited.sizeInBytes()));
    QVERIFY(!cache.contains(key(0)));
    QVERIFY(cache.contains(replacement));
    QCOMPARE(cache.currentCostBytes(), limited.sizeInBytes());
    const auto found = cache.findCompatible(key(0), QSize(10, 15));
    QVERIFY(found.isSufficient(key(0), QSize(10, 15)));
    QCOMPARE(found.image.devicePixelRatio(), qreal(2));
}

void TestPDFContinuousImageCache::testPerPageBudgetPreservesBetterImages() {
    const QImage large(20, 20, QImage::Format_RGBA8888);
    const QImage small(10, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(large.sizeInBytes() * 2);
    QVERIFY(cache.insert(key(0), large));
    cache.setRetainedPages(1, QSet<int>{0});
    auto lower = key(0);
    lower.zoom = 0.5;
    QVERIFY(!cache.insert(lower, small));
    QVERIFY(!cache.insert(lower, small, large.sizeInBytes()));
    QVERIFY(!cache.insert(lower, small, 0));
    QVERIFY(!cache.insert(lower, small, -1));
    QCOMPARE(cache.get(key(0)).size(), large.size());
    QCOMPARE(cache.currentCostBytes(), large.sizeInBytes());
    QVERIFY(cache.insert(lower, small, small.sizeInBytes()));
    QVERIFY(!cache.contains(key(0)));
    QCOMPARE(cache.currentCostBytes(), small.sizeInBytes());
}

void TestPDFContinuousImageCache::testPerPageDowngradeRejectsAtomically() {
    const QImage large(20, 20, QImage::Format_RGBA8888);
    const QImage small(10, 10, QImage::Format_RGBA8888);
    const QImage wider(30, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(large.sizeInBytes() + small.sizeInBytes());
    QVERIFY(cache.insert(key(0), large));
    QVERIFY(cache.insert(key(1), small));
    cache.setRetainedPages(1, QSet<int>{0, 1});
    // The over-budget page belongs to another page; it cannot be sacrificed.
    QVERIFY(!cache.insert(key(1), wider, wider.sizeInBytes()));
    QVERIFY(cache.contains(key(0)));
    QCOMPARE(cache.get(key(1)).size(), small.size());
    QCOMPARE(cache.currentCostBytes(), cache.maxCostBytes());
    auto otherDocument = key(0);
    otherDocument.documentToken = 2;
    QVERIFY(!cache.insert(otherDocument, small, small.sizeInBytes()));
    QVERIFY(!cache.contains(otherDocument));
    QVERIFY(cache.contains(key(0)));
    QCOMPARE(cache.currentCostBytes(), cache.maxCostBytes());
}

void TestPDFContinuousImageCache::testIncompatibleRotationAndFallbackDensity() {
    PDFContinuousImageCache cache;
    auto wide = key(0);
    wide.zoom = 2;
    QVERIFY(cache.insert(wide, QImage(200, 20, QImage::Format_RGBA8888)));
    auto balanced = key(0);
    QVERIFY(cache.insert(balanced, QImage(50, 50, QImage::Format_RGBA8888)));
    const auto found = cache.findCompatible(key(0), QSize(100, 100));
    QVERIFY(found.key == balanced);
    QVERIFY(!found.isSufficient(key(0), QSize(100, 100)));
    auto oblique = key(0);
    oblique.rotation = 45;
    QVERIFY(cache.findCompatible(oblique, QSize(10, 10)).image.isNull());
    QVERIFY(!found.isSufficient(oblique, QSize(10, 10)));
    QVERIFY(!found.isSufficient(key(0), QSize(0, 10)));
}

void TestPDFContinuousImageCache::testRetainingPrunesHiddenOversizedVariants() {
    const QImage small(10, 20, QImage::Format_RGBA8888);
    const QImage large(30, 60, QImage::Format_RGBA8888);
    const QImage limited(20, 40, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(10000);
    auto sharp = key(0);
    sharp.zoom = 3;
    QVERIFY(cache.insert(key(0), small));
    QVERIFY(cache.insert(sharp, large));
    QVERIFY(cache.findCompatible(key(0), small.size()).key == key(0));
    QCOMPARE(cache.currentCostBytes(),
             small.sizeInBytes() + large.sizeInBytes());
    cache.setRetainedPages(1, QSet<int>{0, 1});
    QVERIFY(!cache.contains(key(0)));
    QVERIFY(cache.contains(sharp));
    QCOMPARE(cache.currentCostBytes(), large.sizeInBytes());
    const auto found = cache.findCompatible(key(0), small.size());
    QVERIFY(found.key == sharp);
    const qint64 allowance = cache.maxCostBytes() / 2;
    QVERIFY(found.image.sizeInBytes() > allowance);
    QVERIFY(!cache.insert(key(1), limited, allowance));
    auto downgrade = key(0);
    downgrade.zoom = 2;
    QVERIFY(cache.insert(downgrade, limited, allowance));
    QVERIFY(cache.insert(key(1), limited, allowance));
    QCOMPARE(cache.currentCostBytes(), limited.sizeInBytes() * 2);
    cache.setRetainedPages(1, QSet<int>{0, 1});
    QCOMPARE(cache.currentCostBytes(), limited.sizeInBytes() * 2);
    QVERIFY(cache.contains(downgrade));
    QVERIFY(cache.contains(key(1)));
}

void TestPDFContinuousImageCache::
    testRetainedPruningRespectsOrientationAndDocument() {
    const QImage small(10, 20, QImage::Format_RGBA8888);
    const QImage rotated(40, 20, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache;
    auto large = key(0);
    large.zoom = 2;
    large.rotation = 90;
    QVERIFY(cache.insert(key(0), small));
    QVERIFY(cache.insert(large, rotated));
    auto other = key(0);
    other.documentToken = 2;
    QVERIFY(cache.insert(other, small));
    auto oblique = key(0);
    oblique.rotation = 45;
    QVERIFY(cache.insert(oblique, small));
    cache.setRetainedPages(1, QSet<int>{0});
    QVERIFY(!cache.contains(key(0)));
    QVERIFY(cache.contains(large));
    QVERIFY(cache.contains(other));
    QVERIFY(cache.contains(oblique));
    QCOMPARE(cache.currentCostBytes(),
             rotated.sizeInBytes() + 2 * small.sizeInBytes());
}

void TestPDFContinuousImageCache::
    testRetainedPruningPreservesIncomparableImages() {
    const QImage wide(40, 20, QImage::Format_RGBA8888);
    const QImage square(30, 30, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache;
    auto second = key(0);
    second.rotation = 90;
    QVERIFY(cache.insert(key(0), wide));
    QVERIFY(cache.insert(second, square));
    cache.setRetainedPages(1, QSet<int>{0});
    QVERIFY(cache.contains(key(0)));
    QVERIFY(cache.contains(second));
    QCOMPARE(cache.currentCostBytes(),
             wide.sizeInBytes() + square.sizeInBytes());
}

void TestPDFContinuousImageCache::testEvictionFollowsAccessOrder() {
    QImage image(10, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes() * 2);

    cache.insert(key(0), image);
    cache.insert(key(1), image);
    QVERIFY(!cache.get(key(0)).isNull());

    // key(0) was just read, so key(1) is the least recently used entry.
    cache.insert(key(2), image);
    QVERIFY(!cache.contains(key(1)));
    QVERIFY(cache.contains(key(0)));
    QVERIFY(cache.contains(key(2)));
    QCOMPARE(cache.currentCostBytes(), qint64(image.sizeInBytes() * 2));
}

void TestPDFContinuousImageCache::testReplacingKeyDoesNotDoubleCountCost() {
    QImage image(10, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes() * 2);

    cache.insert(key(0), image);
    cache.insert(key(0), image);
    QCOMPARE(cache.currentCostBytes(), qint64(image.sizeInBytes()));

    cache.insert(key(1), image);
    QVERIFY(cache.contains(key(0)));
    QVERIFY(cache.contains(key(1)));
    QCOMPARE(cache.currentCostBytes(), qint64(image.sizeInBytes() * 2));
}

void TestPDFContinuousImageCache::testOversizedImageIsRejected() {
    QImage image(10, 10, QImage::Format_RGBA8888);
    QImage oversized(20, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes());

    cache.insert(key(0), image);
    cache.insert(key(1), oversized);

    QVERIFY(!cache.contains(key(1)));
    QVERIFY(cache.contains(key(0)));
    QCOMPARE(cache.currentCostBytes(), qint64(image.sizeInBytes()));
}

void TestPDFContinuousImageCache::testLoweringBudgetEvictsLeastRecent() {
    QImage image(10, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes() * 3);

    cache.insert(key(0), image);
    cache.insert(key(1), image);
    cache.insert(key(2), image);

    cache.setMaxCostBytes(image.sizeInBytes());
    QCOMPARE(cache.maxCostBytes(), qint64(image.sizeInBytes()));
    QVERIFY(cache.contains(key(2)));
    QVERIFY(!cache.contains(key(0)));
    QVERIFY(!cache.contains(key(1)));
    QCOMPARE(cache.currentCostBytes(), qint64(image.sizeInBytes()));
}

void TestPDFContinuousImageCache::testEqualZoomKeysShareOneEntry() {
    QImage image(10, 10, QImage::Format_RGBA8888);
    PDFContinuousImageCache cache(image.sizeInBytes() * 2);

    PDFContinuousRenderKey first;
    first.documentToken = 1;
    first.pageIndex = 0;
    first.zoom = 1.00007;

    PDFContinuousRenderKey second = first;
    second.zoom = 1.00013;

    QVERIFY(first == second);
    QCOMPARE(qHash(first), qHash(second));

    cache.insert(first, image);
    // The second key quantizes to the same slot, so it must hit and must not
    // add a duplicate entry.
    QVERIFY(!cache.get(second).isNull());
    QCOMPARE(cache.missCount(), quint64(0));
    QCOMPARE(cache.currentCostBytes(), qint64(image.sizeInBytes()));
}

void TestPDFContinuousImageCache::testQuantizedKeysAgreeWithHash() {
    PDFContinuousRenderKey reference;
    reference.documentToken = 3;
    reference.pageIndex = 7;
    reference.zoom = 1.00007;

    PDFContinuousRenderKey sameZoom = reference;
    sameZoom.zoom = 1.00013;
    QVERIFY(reference == sameZoom);
    QCOMPARE(qHash(reference), qHash(sameZoom));

    PDFContinuousRenderKey otherZoom = reference;
    otherZoom.zoom = 1.00022;
    QVERIFY(!(reference == otherZoom));

    PDFContinuousRenderKey dprA;
    dprA.documentToken = 3;
    dprA.pageIndex = 7;
    dprA.devicePixelRatio = 2.00004;
    PDFContinuousRenderKey dprB = dprA;
    dprB.devicePixelRatio = 2.00006;
    QVERIFY(dprA == dprB);
    QCOMPARE(qHash(dprA), qHash(dprB));
}

QTEST_MAIN(TestPDFContinuousImageCache)
#include "test_pdf_continuous_image_cache.moc"
