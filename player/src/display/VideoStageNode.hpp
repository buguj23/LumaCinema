#pragma once

#include "display/VideoViewportItem.hpp"

#include <QSGNode>
#include <QSizeF>

#include <memory>

class QQuickWindow;

namespace luma {

QSGNode *syncVideoStageNode(QSGNode *oldNode,
                            const std::shared_ptr<VideoRenderBridge> &bridge,
                            QQuickWindow *win,
                            const QSizeF &logicalSize,
                            qreal dpr,
                            const VideoPostParams &params);

} // namespace luma
