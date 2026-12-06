#pragma once

#include <QSize>
#include <QtGlobal>

#include <algorithm>
#include <cmath>
#include <limits>

struct PDFContinuousRenderPolicy {
    static constexpr int maxConcurrentRenders = 2;
    static constexpr int settleDelayMs = 150;
    static constexpr int refinementIntervalMs = 500;
    static constexpr double fastScrollEnter = 3.0;
    static constexpr double fastScrollExit = 1.0;
    static constexpr qint64 cacheBytes = 200LL * 1024 * 1024;
    static constexpr qint64 inFlightBytes = 128LL * 1024 * 1024;
    static constexpr qint64 singleImageBytes = 128LL * 1024 * 1024;

    static qint64 imageBytes(const QSize& size) {
        if (size.width() <= 0 || size.height() <= 0) {
            return 0;
        }
        const qint64 width = qint64(size.width()) + 2;
        const qint64 height = qint64(size.height()) + 2;
        if (width > std::numeric_limits<qint64>::max() / 4 / height) {
            return std::numeric_limits<qint64>::max();
        }
        // Poppler may round page edges outwards by a pixel.
        return width * height * 4;
    }

    static QSize boundedSize(const QSizeF& size, qint64 budget) {
        if (!std::isfinite(size.width()) || !std::isfinite(size.height()) ||
            size.width() <= 0 || size.height() <= 0 || budget < 36) {
            return {};
        }
        const double scale = std::min(
            1.0,
            std::sqrt(double(budget) / 4.0 / size.width() / size.height()));
        const double maxDimension =
            std::min(double(std::numeric_limits<int>::max() - 2),
                     double(budget / 12 - 2));
        int width = int(
            std::clamp(std::floor(size.width() * scale), 1.0, maxDimension));
        int height = int(
            std::clamp(std::floor(size.height() * scale), 1.0, maxDimension));
        if (imageBytes(QSize(width, height)) > budget) {
            const double correction = std::sqrt(
                double(budget) / double(imageBytes(QSize(width, height))));
            width = std::max(1, int(width * correction) - 2);
            height = std::max(1, int(height * correction) - 2);
        }
        while (imageBytes(QSize(width, height)) > budget) {
            if (width >= height && width > 1) {
                --width;
            } else if (height > 1) {
                --height;
            }
        }
        // Match the single density used by the PDF rasterizer. Independent
        // budget rounding can otherwise leave an unattainable target axis.
        const double density =
            std::min({1.0, width / size.width(), height / size.height()});
        width = int(
            std::clamp(std::floor(size.width() * density), 1.0, double(width)));
        height = int(std::clamp(std::floor(size.height() * density), 1.0,
                                double(height)));
        // Rounding the short axis down can lower the achievable density again.
        // Refit the long axis so that recomputing density loses at most a
        // pixel.
        const double roundedDensity =
            std::min({1.0, width / size.width(), height / size.height()});
        if (size.width() >= size.height()) {
            width = int(std::clamp(std::floor(size.width() * roundedDensity),
                                   1.0, double(width)));
        } else {
            height = int(std::clamp(std::floor(size.height() * roundedDensity),
                                    1.0, double(height)));
        }
        return QSize(width, height);
    }
};
