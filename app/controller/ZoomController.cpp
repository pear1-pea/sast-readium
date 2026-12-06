#include "ZoomController.h"
#include <QSettings>
#include <QtGlobal>
#include <cmath>

ZoomController::ZoomController(QObject* parent) : QObject(parent) {
    m_timer = new QTimer(this);
    m_timer->setSingleShot(true);
    m_timer->setInterval(150);
    connect(m_timer, &QTimer::timeout, this,
            &ZoomController::onDebounceTimeout);
}

void ZoomController::setZoom(double factor, ZoomType type) {
    if (!std::isfinite(factor)) {
        return;
    }
    factor = qBound(MIN_ZOOM, factor, MAX_ZOOM);
    const bool factorChanged = qAbs(factor - m_factor) >= 0.001;
    if (factorChanged) {
        m_factor = factor;
    }
    if (m_type != type) {
        m_type = type;
        emit zoomTypeChanged(m_type);
    }
    if (!factorChanged) {
        return;
    }

    // Apply immediately so the view reflects the input, and only debounce the
    // settled notification used for expensive final rendering.
    emit zoomChanged(m_factor);
    m_pendingFactor = factor;
    m_isPending = true;
    m_timer->start();
}

void ZoomController::zoomIn() {
    setZoom(m_factor + ZOOM_STEP, ZoomType::FixedValue);
}

void ZoomController::zoomOut() {
    setZoom(m_factor - ZOOM_STEP, ZoomType::FixedValue);
}

void ZoomController::setFromPercentage(int percentage) {
    setZoom(percentage / 100.0, ZoomType::FixedValue);
}

void ZoomController::onDebounceTimeout() {
    if (m_isPending) {
        m_isPending = false;
        emit zoomSettled(m_pendingFactor);
    }
}

void ZoomController::saveSettings() const {
    QSettings settings;
    settings.beginGroup("PDFViewer");
    settings.setValue("defaultZoom", m_factor);
    settings.setValue("zoomType", static_cast<int>(m_type));
    settings.endGroup();
}

void ZoomController::loadSettings() {
    QSettings settings;
    settings.beginGroup("PDFViewer");

    double savedZoom = settings.value("defaultZoom", DEFAULT_ZOOM).toDouble();
    int savedZoomType =
        settings.value("zoomType", static_cast<int>(ZoomType::FixedValue))
            .toInt();

    settings.endGroup();

    m_factor = std::isfinite(savedZoom) ? qBound(MIN_ZOOM, savedZoom, MAX_ZOOM)
                                        : DEFAULT_ZOOM;
    m_type = savedZoomType >= static_cast<int>(ZoomType::FixedValue) &&
                     savedZoomType <= static_cast<int>(ZoomType::FitPage)
                 ? static_cast<ZoomType>(savedZoomType)
                 : ZoomType::FixedValue;
}
