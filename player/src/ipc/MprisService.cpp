#include "ipc/MprisService.hpp"
#include "backend/MpvPlayerController.hpp"

#include <QCoreApplication>

namespace luma {

MprisService::MprisService(MpvPlayerController *player, QObject *parent)
    : QObject(parent),
      m_player(player),
      m_adapter(this) {
    connect(&m_adapter, &Mpris2Adapter::raiseRequested, this, &MprisService::raiseWindow);
    connect(&m_adapter, &Mpris2Adapter::quitRequested, this, &MprisService::quitApplication);
    connect(&m_adapter, &Mpris2Adapter::openUriRequested, this, &MprisService::openUriInPlayer);

    if (m_player) {
        connect(&m_adapter, &Mpris2Adapter::playRequested, m_player, [this]() {
            if (m_player) m_player->setPaused(false);
        });
        connect(&m_adapter, &Mpris2Adapter::pauseRequested, m_player, [this]() {
            if (m_player) m_player->setPaused(true);
        });
        connect(&m_adapter, &Mpris2Adapter::playPauseRequested, m_player, &MpvPlayerController::togglePause);
        connect(&m_adapter, &Mpris2Adapter::stopRequested, m_player, &MpvPlayerController::stop);
        connect(&m_adapter, &Mpris2Adapter::nextRequested, m_player, [this]() {
            if (!m_player) return;
            if (m_player->hasNextInQueue()) m_player->playNextInQueue();
            else m_player->nextChapter();
        });
        connect(&m_adapter, &Mpris2Adapter::previousRequested, m_player, [this]() {
            if (!m_player) return;
            if (m_player->queueCount() > 1 && m_player->queueIndex() > 0) m_player->playPrevInQueue();
            else m_player->prevChapter();
        });
        connect(&m_adapter, &Mpris2Adapter::seekRelativeRequested, m_player, [this](double offsetSec) {
            if (m_player) {
                m_player->seekRelative(offsetSec);
                m_adapter.notifySeeked(std::max(0.0, m_player->position() + offsetSec));
            }
        });
        connect(&m_adapter, &Mpris2Adapter::setPositionRequested, m_player, [this](double posSec) {
            if (m_player) {
                m_player->seekAbsolute(posSec);
                m_adapter.notifySeeked(posSec);
            }
        });
        connect(&m_adapter, &Mpris2Adapter::rateChangeRequested, m_player, &MpvPlayerController::setSpeed);
        connect(&m_adapter, &Mpris2Adapter::volumeChangeRequested, m_player, [this](double vol01) {
            if (m_player) m_player->setVolume(vol01 * 100.0);
        });
        connect(&m_adapter, &Mpris2Adapter::loopStatusChangeRequested, m_player, [this](const QString &loopStatus) {
            if (!m_player) return;
            if (loopStatus == QStringLiteral("Track")) m_player->setQueueLoopMode(QStringLiteral("one"));
            else if (loopStatus == QStringLiteral("Playlist")) m_player->setQueueLoopMode(QStringLiteral("all"));
            else m_player->setQueueLoopMode(QStringLiteral("off"));
        });
        connect(&m_adapter, &Mpris2Adapter::shuffleChangeRequested, m_player, [this](bool shuffle) {
            if (!m_player) return;
            if (shuffle) m_player->setQueueLoopMode(QStringLiteral("shuffle"));
            else if (m_player->queueLoopMode() == QStringLiteral("shuffle")) {
                m_player->setQueueLoopMode(QStringLiteral("off"));
            }
        });

        connect(m_player, &MpvPlayerController::playbackStateChanged, this, &MprisService::syncMprisState);
        connect(m_player, &MpvPlayerController::mediaStateChanged, this, &MprisService::syncMprisState);
        connect(m_player, &MpvPlayerController::mediaInfoChanged, this, &MprisService::syncMprisState);
        connect(m_player, &MpvPlayerController::queueChanged, this, &MprisService::syncMprisState);
        connect(m_player, &MpvPlayerController::tracksChanged, this, &MprisService::syncMprisState);
        connect(m_player, &MpvPlayerController::audioStateChanged, this, &MprisService::syncMprisState);
        connect(m_player, &MpvPlayerController::seekPendingChanged, this, &MprisService::onSeekPendingChanged);
    }

    syncMprisState();
}

MprisService::~MprisService() {
    if (m_idleCoordinator) {
        m_idleCoordinator->setInhibitRequested(false);
    }
}

void MprisService::setIdleInhibitCoordinator(IdleInhibitCoordinator *coordinator) {
    if (m_idleCoordinator == coordinator) return;
    if (m_idleCoordinator) {
        disconnect(m_idleCoordinator, nullptr, this, nullptr);
    }
    m_idleCoordinator = coordinator;
    if (m_idleCoordinator) {
        connect(m_idleCoordinator, &IdleInhibitCoordinator::stateChanged,
                this, [this](bool active, const QString &backend) {
                    setInhibitState(active ? (QStringLiteral("inhibited:") + backend) : QStringLiteral("idle"));
                });
        if (m_window) {
            m_idleCoordinator->setWindow(m_window);
        }
        syncMprisState();
    } else {
        setInhibitState(QStringLiteral("idle"));
    }
}

void MprisService::setWindow(QQuickWindow *window) {
    m_window = window;
    if (m_idleCoordinator) {
        m_idleCoordinator->setWindow(window);
    }
}

void MprisService::raiseWindow() {
    if (m_window) {
        m_window->show();
        m_window->raise();
        m_window->requestActivate();
    }
}

void MprisService::openUriInPlayer(const QString &uri) {
    if (m_window) {
        m_window->setProperty("currentRoute", QStringLiteral("player"));
        raiseWindow();
    }
    if (m_player) {
        m_player->loadMedia(uri);
    }
}

void MprisService::quitApplication() {
    QCoreApplication::quit();
}

void MprisService::setInhibitState(const QString &state) {
    if (m_inhibitState != state) {
        m_inhibitState = state;
        emit screenInhibitStateChanged();
    }
}

MprisPlaybackState MprisService::snapshotPlayerState() const {
    MprisPlaybackState st;
    if (!m_player) return st;

    st.hasMedia = m_player->hasMedia();
    st.paused = m_player->paused();
    st.isLiveStream = m_player->isLiveStream();
    st.positionSec = m_player->position();
    st.durationSec = m_player->duration();
    st.rate = m_player->speed();
    st.volume = m_player->volume() / 100.0;

    const QString loop = m_player->queueLoopMode();
    st.shuffle = (loop == QStringLiteral("shuffle"));
    if (loop == QStringLiteral("one")) st.loopStatus = QStringLiteral("Track");
    else if (loop == QStringLiteral("all")) st.loopStatus = QStringLiteral("Playlist");
    else st.loopStatus = QStringLiteral("None");

    st.canGoNext = m_player->hasNextInQueue() || m_player->chapters().size() > 1
                || (loop == QStringLiteral("all") && m_player->queueCount() > 1)
                || (st.shuffle && m_player->queueCount() > 1);
    st.canGoPrevious = (m_player->queueCount() > 1 && m_player->queueIndex() > 0)
                    || m_player->chapters().size() > 1;
    st.pathOrUri = m_player->currentPath();
    st.title = m_player->mediaTitle();

    const QVariantMap info = m_player->mediaInfo();
    st.artist = info.value(QStringLiteral("audioArtist")).toString();
    st.album = info.value(QStringLiteral("audioAlbum")).toString();
    st.artUrl = info.value(QStringLiteral("artUrl")).toString();
    return st;
}

void MprisService::syncMprisState() {
    const MprisPlaybackState st = snapshotPlayerState();
    m_adapter.updateState(st);

    // Strictly delegate sleep inhibition to the single-owner IdleInhibitCoordinator
    // (NEVER call ScreenSaver D-Bus directly here -> guarantees ADR-001 noDoubleInhibit!).
    if (m_idleCoordinator) {
        const bool playingVideo = m_player && m_player->hasMedia() && !m_player->paused() && !m_player->isAudioOnly();
        m_idleCoordinator->setInhibitRequested(playingVideo, QStringLiteral("Playing video"));
    }
}

void MprisService::onSeekPendingChanged() {
    if (!m_player) return;
    const bool pending = m_player->seekPending();
    if (m_wasSeekPending && !pending) {
        m_adapter.notifySeeked(m_player->position());
    }
    m_wasSeekPending = pending;
}

} // namespace luma
