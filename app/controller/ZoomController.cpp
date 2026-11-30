#include "ZoomController.h"
#include <QSettings>
#include <QtGlobal>

ZoomController::ZoomController(QObject* parent) : QObject(parent) {}

void ZoomController::setZoom(double factor, ZoomType type) {
    if (!qIsFinite(factor)) {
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
    emit zoomChanged(m_factor);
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

    m_factor = qIsFinite(savedZoom) ? qBound(MIN_ZOOM, savedZoom, MAX_ZOOM)
                                    : DEFAULT_ZOOM;
    m_type = savedZoomType >= static_cast<int>(ZoomType::FixedValue) &&
                     savedZoomType <= static_cast<int>(ZoomType::FitPage)
                 ? static_cast<ZoomType>(savedZoomType)
                 : ZoomType::FixedValue;
}
