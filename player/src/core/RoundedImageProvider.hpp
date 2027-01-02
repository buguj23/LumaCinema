#pragma once

#include <QColorSpace>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QPainter>
#include <QPainterPath>
#include <QQuickImageProvider>
#include <QUrl>
#include <algorithm>
#include <atomic>
#include <cmath>

namespace luma {

/**
 * Asynchronous, zero-FBO, zero-ShaderEffect native rounded-corner image provider.
 *
 * URL format:
 *   image://rounded/<radiusLogical>/<logicalW>x<logicalH>/<percentEncodedLocalPath>?v=<revision>-<colorGen>
 * The optional query string is ignored by the provider but keeps Qt Quick's pixmap cache
 * keyed to file revision and active artwork color target.
 *
 * Runs entirely off the GUI thread (ForceAsynchronousImageLoading), performs fast
 * libjpeg DCT downscaling when possible, center-crops (PreserveAspectCrop), and
 * clips with an anti-aliased QPainterPath rounded rectangle. Qt Quick then draws
 * all poster cards via its built-in batched QSGSimpleTextureNode — eliminating
 * MultiEffect FBOs AND NVIDIA's ~80 MB GLSL shader compiler heap spike.
 */
class RoundedImageProvider final : public QQuickImageProvider {
public:
    static constexpr int kMaxDecodeDim = 960;

    RoundedImageProvider()
        : QQuickImageProvider(QQuickImageProvider::Image,
                              QQmlImageProviderBase::ForceAsynchronousImageLoading) {}

    // Called from GUI thread when active display color space changes:
    // true = preserve/target Display P3 for unmanaged wide-gamut panels; false = standard sRGB (or Wayland sRGB compositor surface)
    void setTargetDisplayP3(bool enableP3) {
        m_targetDisplayP3.store(enableP3, std::memory_order_release);
    }

    QImage requestImage(const QString &id, QSize *size, const QSize &requestedSize) override {
        const int slash1 = id.indexOf(QLatin1Char('/'));
        if (slash1 <= 0) return {};
        const int slash2 = id.indexOf(QLatin1Char('/'), slash1 + 1);
        if (slash2 <= slash1 + 1) return {};

        bool okR = false;
        const double radiusLogical = id.left(slash1).toDouble(&okR);
        const QString dimStr = id.mid(slash1 + 1, slash2 - slash1 - 1);
        const int xPos = dimStr.indexOf(QLatin1Char('x'));
        const int logicalW = xPos > 0 ? dimStr.left(xPos).toInt() : 0;
        const int logicalH = xPos > 0 ? dimStr.mid(xPos + 1).toInt() : 0;

        const QString encodedWithQuery = id.mid(slash2 + 1);
        const int queryPos = encodedWithQuery.indexOf(QLatin1Char('?'));
        const QString encodedPath = queryPos >= 0 ? encodedWithQuery.left(queryPos) : encodedWithQuery;
        const QString localPath = QUrl::fromPercentEncoding(encodedPath.toUtf8());
        if (localPath.isEmpty()) return {};

        const QFileInfo fi(localPath);
        if (!fi.exists() || !fi.isFile()) return {};

        QImageReader reader(localPath);
        reader.setAutoTransform(true);
        const QSize origSize = reader.size();

        int outW = (requestedSize.width() > 0) ? requestedSize.width()
                   : (logicalW > 0 ? logicalW : (origSize.isValid() ? origSize.width() : 320));
        int outH = (requestedSize.height() > 0) ? requestedSize.height()
                   : (logicalH > 0 ? logicalH : (origSize.isValid() ? origSize.height() : 480));
        outW = std::max(16, outW);
        outH = std::max(16, outH);
        const int maxEdge = std::max(outW, outH);
        if (maxEdge > kMaxDecodeDim) {
            const double downScale = static_cast<double>(kMaxDecodeDim) / static_cast<double>(maxEdge);
            outW = std::clamp(static_cast<int>(std::lround(outW * downScale)), 16, kMaxDecodeDim);
            outH = std::clamp(static_cast<int>(std::lround(outH * downScale)), 16, kMaxDecodeDim);
        }

        if (origSize.isValid() && origSize.width() > 0 && origSize.height() > 0) {
            const QSize preScaled = origSize.scaled(outW, outH, Qt::KeepAspectRatioByExpanding);
            const bool isDownscale = preScaled.width() > 0 && preScaled.height() > 0
                                     && preScaled.width() <= origSize.width()
                                     && preScaled.height() <= origSize.height()
                                     && (preScaled.width() < origSize.width()
                                         || preScaled.height() < origSize.height());
            if (isDownscale) {
                reader.setScaledSize(preScaled);
                if (reader.transformation() == QImageIOHandler::TransformationNone) {
                    const int clipW = std::min(outW, preScaled.width());
                    const int clipH = std::min(outH, preScaled.height());
                    const int clipX = std::max(0, (preScaled.width() - clipW) / 2);
                    const int clipY = std::max(0, (preScaled.height() - clipH) / 2);
                    reader.setScaledClipRect(QRect(clipX, clipY, clipW, clipH));
                }
            }
        }

        QImage src = reader.read();
        if (src.isNull() || src.width() <= 0 || src.height() <= 0) {
            return {};
        }
        // Color-manage ICC-tagged artwork into the active UI target space:
        // - Standard sRGB displays OR Wayland compositors managing sRGB surfaces -> sRGB (prevents double-gamut shift!)
        // - Unmanaged Display P3 panels -> Display P3 (prevents Rec.709/sRGB posters from oversaturating AND preserves P3 artwork!)
        const QColorSpace targetCs = m_targetDisplayP3.load(std::memory_order_acquire)
                                         ? QColorSpace(QColorSpace::DisplayP3)
                                         : QColorSpace(QColorSpace::SRgb);
        if (src.colorSpace().isValid()) {
            if (src.colorSpace() != targetCs) {
                src.convertToColorSpace(targetCs);
            }
        } else if (m_targetDisplayP3.load(std::memory_order_acquire)) {
            src.setColorSpace(QColorSpace::SRgb);
            src.convertToColorSpace(QColorSpace::DisplayP3);
        }

        // Exact PreserveAspectCrop center-crop source rectangle
        const double srcAspect = static_cast<double>(src.width()) / static_cast<double>(src.height());
        const double dstAspect = static_cast<double>(outW) / static_cast<double>(outH);
        QRectF srcRect(0.0, 0.0, src.width(), src.height());
        if (srcAspect > dstAspect) {
            const double cropW = src.height() * dstAspect;
            srcRect = QRectF((src.width() - cropW) * 0.5, 0.0, cropW, src.height());
        } else if (srcAspect < dstAspect) {
            const double cropH = src.width() / dstAspect;
            srcRect = QRectF(0.0, (src.height() - cropH) * 0.5, src.width(), cropH);
        }

        const double scale = (logicalW > 0) ? (static_cast<double>(outW) / static_cast<double>(logicalW)) : 1.0;
        const double rPx = okR ? std::clamp(radiusLogical * scale, 0.0, std::min(outW, outH) * 0.5) : 0.0;

        const QRectF fullSrcRect(0.0, 0.0, src.width(), src.height());
        if (rPx <= 0.5 && src.width() == outW && src.height() == outH && srcRect == fullSrcRect) {
            if (size) {
                *size = src.size();
            }
            return src;
        }

        QImage out(outW, outH, QImage::Format_ARGB32_Premultiplied);
        out.fill(Qt::transparent);

        QPainter painter(&out);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
        if (rPx > 0.5) {
            QPainterPath clipPath;
            clipPath.addRoundedRect(QRectF(0.0, 0.0, outW, outH), rPx, rPx);
            painter.setClipPath(clipPath);
        }
        painter.drawImage(QRectF(0.0, 0.0, outW, outH), src, srcRect);
        painter.end();

        if (size) {
            *size = out.size();
        }
        return out;
    }

private:
    std::atomic<bool> m_targetDisplayP3{false};
};

} // namespace luma
