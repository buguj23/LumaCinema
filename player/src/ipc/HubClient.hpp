#pragma once

#include "core/QmlSingletonSupport.hpp"

#include "core/IptvChannelModel.hpp"
#include "core/MediaLibraryModel.hpp"
#include "core/SafeDispatch.hpp"

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QLocalSocket>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QVariantList>
#include <QVariantMap>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>

class QTimer;

namespace luma {

struct ResolvedStreamInfo {
    bool ok = false;
    bool proxied = false;
    int sourceId = 0;
    QString originalUrl;
    QString playUrl;
    QStringList httpHeaders;
    QString cacheProfile;
    QString contentType;
    qint64 totalSize = -1;
    bool supportsRanges = false;
    QString proxyToken;
    QString error;

    QVariantMap toVariantMap() const {
        return QVariantMap{
            {QStringLiteral("ok"), ok},
            {QStringLiteral("proxied"), proxied},
            {QStringLiteral("sourceId"), sourceId},
            {QStringLiteral("originalUrl"), originalUrl},
            {QStringLiteral("playUrl"), playUrl},
            {QStringLiteral("httpHeaders"), httpHeaders},
            {QStringLiteral("cacheProfile"), cacheProfile},
            {QStringLiteral("contentType"), contentType},
            {QStringLiteral("totalSize"), totalSize},
            {QStringLiteral("supportsRanges"), supportsRanges},
            {QStringLiteral("proxyToken"), proxyToken},
            {QStringLiteral("error"), error},
        };
    }
};

// Unified monotonic request gate for one RPC domain. Every async response carries the
// generation token issued by begin(); stale or invalidated responses are rejected before
// they can overwrite newer UI state.
class LatestRequest {
public:
    uint64_t begin() { return m_generation.fetch_add(1, std::memory_order_acq_rel) + 1; }
    uint64_t token() const { return m_generation.load(std::memory_order_acquire); }
    bool isCurrent(uint64_t token) const { return token != 0 && token == m_generation.load(std::memory_order_acquire); }
    void invalidate() { m_generation.fetch_add(1, std::memory_order_acq_rel); }

private:
    std::atomic<uint64_t> m_generation{0};
};

// 100% NON-BLOCKING asynchronous HubClient:
// - Uses SafeEmitter (ZERO cross-thread QPointer UAF risk!)
// - Uses wall-clock QElapsedTimer loop (fixes the 1.0s early-break timeout bug!)
// - Tracks per-domain monotonic sequence numbers so slow stale responses NEVER overwrite newer UI state!
// - Polls real `library.thumb_status` until pending == 0 (no blind 1.2s/3.5s timers!)
// - Resolves ephemeral same-origin auth headers via `sources.resolve_headers` for authenticated replay!
class HubClient : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(Hub)
    Q_PROPERTY(bool connected READ connected NOTIFY connectionChanged)
    Q_PROPERTY(QString socketPath READ socketPath CONSTANT)
    Q_PROPERTY(QVariantList libraryItems READ libraryItems NOTIFY libraryChanged)
    Q_PROPERTY(QVariantList allLibraryItems READ allLibraryItems NOTIFY allLibraryChanged)
    Q_PROPERTY(int libraryRevision READ libraryRevision NOTIFY libraryRevisionChanged)
    Q_PROPERTY(luma::MediaLibraryModel *libraryModel READ libraryModel CONSTANT)
    Q_PROPERTY(QVariantList historyItems READ historyItems NOTIFY historyChanged)
    Q_PROPERTY(int historyTotal READ historyTotal NOTIFY historyChanged)
    Q_PROPERTY(bool historyHasMore READ historyHasMore NOTIFY historyChanged)
    Q_PROPERTY(bool historyLoading READ historyLoading NOTIFY historyChanged)
    Q_PROPERTY(QString historyQuery READ historyQuery NOTIFY historyChanged)
    Q_PROPERTY(QString historyStatusFilter READ historyStatusFilter NOTIFY historyChanged)
    Q_PROPERTY(QVariantList favoriteItems READ favoriteItems NOTIFY favoritesChanged)
    Q_PROPERTY(QVariantList folderBookmarks READ folderBookmarks NOTIFY foldersChanged)
    Q_PROPERTY(QVariantList tickets READ tickets NOTIFY ticketsChanged)
    Q_PROPERTY(QVariantList forgeFrames READ forgeFrames NOTIFY forgeFramesChanged)
    Q_PROPERTY(double forgeDurationSec READ forgeDurationSec NOTIFY forgeFramesChanged)
    Q_PROPERTY(bool forgingFrames READ forgingFrames NOTIFY forgeFramesChanged)
    Q_PROPERTY(bool extractingTicketAudio READ extractingTicketAudio NOTIFY ticketAudioStateChanged)
    Q_PROPERTY(QVariantList activeDialogueCues READ activeDialogueCues NOTIFY activeDialogueCuesChanged)
    Q_PROPERTY(QVariantList dialogueHits READ dialogueHits NOTIFY dialogueHitsChanged)
    Q_PROPERTY(bool dialogueSearching READ dialogueSearching NOTIFY dialogueHitsChanged)
    Q_PROPERTY(QVariantList onlineSubtitleResults READ onlineSubtitleResults NOTIFY onlineSubtitlesChanged)
    Q_PROPERTY(bool onlineSubtitleSearching READ onlineSubtitleSearching NOTIFY onlineSubtitlesChanged)
    Q_PROPERTY(bool onlineSubtitleDownloading READ onlineSubtitleDownloading NOTIFY onlineSubtitlesChanged)
    Q_PROPERTY(QString onlineSubtitleError READ onlineSubtitleError NOTIFY onlineSubtitlesChanged)
    Q_PROPERTY(bool onlineSubtitleNeedsSetup READ onlineSubtitleNeedsSetup NOTIFY onlineSubtitlesChanged)
    Q_PROPERTY(QString onlineSubtitleSetupMessage READ onlineSubtitleSetupMessage NOTIFY onlineSubtitlesChanged)
    Q_PROPERTY(bool onlineSubtitleApiKeyConfigured READ onlineSubtitleApiKeyConfigured NOTIFY subtitleProviderConfigChanged)
    Q_PROPERTY(QString onlineSubtitleDerivedQuery READ onlineSubtitleDerivedQuery NOTIFY onlineSubtitlesChanged)
    Q_PROPERTY(QVariantList scrapbookFrames READ scrapbookFrames NOTIFY scrapbookChanged)
    Q_PROPERTY(bool capturingScrapbook READ capturingScrapbook NOTIFY scrapbookChanged)
    Q_PROPERTY(bool stitchingScrapbook READ stitchingScrapbook NOTIFY scrapbookChanged)
    Q_PROPERTY(QVariantList similarColorItems READ similarColorItems NOTIFY similarColorChanged)
    Q_PROPERTY(QVariantList searchResults READ searchResults NOTIFY searchResultsChanged)
    Q_PROPERTY(QString searchResultsQuery READ searchResultsQuery NOTIFY searchResultsChanged)
    Q_PROPERTY(QVariantMap cacheStats READ cacheStats NOTIFY cacheStatsChanged)
    Q_PROPERTY(int libraryTotal READ libraryTotal NOTIFY libraryChanged)
    Q_PROPERTY(bool libraryHasMore READ libraryHasMore NOTIFY libraryPageStateChanged)
    Q_PROPERTY(bool libraryLoading READ libraryLoading NOTIFY libraryPageStateChanged)
    Q_PROPERTY(int libraryLoadedCount READ libraryLoadedCount NOTIFY libraryPageStateChanged)
    Q_PROPERTY(QVariantList sources READ sources NOTIFY sourcesChanged)
    Q_PROPERTY(QVariantList remoteBrowseEntries READ remoteBrowseEntries NOTIFY remoteBrowseChanged)
    Q_PROPERTY(QString remoteBrowseTitle READ remoteBrowseTitle NOTIFY remoteBrowseChanged)
    Q_PROPERTY(QString remoteBrowseSubpath READ remoteBrowseSubpath NOTIFY remoteBrowseChanged)
    Q_PROPERTY(int remoteBrowseSourceId READ remoteBrowseSourceId NOTIFY remoteBrowseChanged)
    Q_PROPERTY(QString remoteBrowseError READ remoteBrowseError NOTIFY remoteBrowseChanged)
    Q_PROPERTY(bool remoteBrowseLoading READ remoteBrowseLoading NOTIFY remoteBrowseChanged)
    Q_PROPERTY(QVariantList iptvChannels READ iptvChannels NOTIFY iptvChanged)
    Q_PROPERTY(luma::IptvChannelModel *iptvModel READ iptvModel CONSTANT)
    Q_PROPERTY(QStringList iptvGroups READ iptvGroups NOTIFY iptvChanged)
    Q_PROPERTY(int iptvTotal READ iptvTotal NOTIFY iptvChanged)
    Q_PROPERTY(bool iptvHasMore READ iptvHasMore NOTIFY iptvPageStateChanged)
    Q_PROPERTY(bool iptvLoading READ iptvLoading NOTIFY iptvPageStateChanged)
    Q_PROPERTY(int iptvLoadedCount READ iptvLoadedCount NOTIFY iptvPageStateChanged)
    Q_PROPERTY(bool iptvEpgRefreshing READ iptvEpgRefreshing NOTIFY iptvEpgRefreshingChanged)
    Q_PROPERTY(luma::IptvChannelModel *playerIptvModel READ playerIptvModel CONSTANT)
    Q_PROPERTY(int playerIptvTotal READ playerIptvTotal NOTIFY playerIptvChanged)
    Q_PROPERTY(bool playerIptvHasMore READ playerIptvHasMore NOTIFY playerIptvChanged)
    Q_PROPERTY(bool playerIptvLoading READ playerIptvLoading NOTIFY playerIptvChanged)
    Q_PROPERTY(QString browsePath READ browsePath NOTIFY browseChanged)
    Q_PROPERTY(QString browseParent READ browseParent NOTIFY browseChanged)
    Q_PROPERTY(QVariantList browseEntries READ browseEntries NOTIFY browseChanged)
    Q_PROPERTY(QVariantMap settings READ settings NOTIFY settingsChanged)
    Q_PROPERTY(int pendingThumbs READ pendingThumbs NOTIFY thumbStatusChanged)
    Q_PROPERTY(bool scanning READ scanning NOTIFY scanningChanged)
    Q_PROPERTY(bool generatingTicket READ generatingTicket NOTIFY ticketGenerationChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusChanged)
    Q_PROPERTY(QString defaultVideosDir READ defaultVideosDir CONSTANT)

public:
    LUMA_QML_SINGLETON_INSTANCE(HubClient)
    using Callback = std::function<void(bool ok, const QVariantMap &result)>;

    explicit HubClient(QObject *parent);
    ~HubClient() override;

    void setSocketPath(const QString &path);
    void setWatchdogIntervalForTest(int intervalMs);
    int watchdogIntervalMsForTest() const { return m_watchdogIntervalMs; }
    void setPingTimeoutForTest(int timeoutMs);
    bool isWatchdogTimerActiveForTest() const;
    bool isThumbPollTimerActiveForTest() const;
    void callRpcRawForTest(const QString &method, const QVariantMap &params, int timeoutMs, Callback cb);
    int pendingDirtyProgressCount() const { return static_cast<int>(m_dirtyProgress.size()); }
    int staleDroppedPreParseCountForTest() const { return m_staleDroppedPreParseCount; }
    void setAsyncParseThresholdForTest(qsizetype bytes);
    qsizetype asyncParseThresholdBytes() const { return m_asyncParseThresholdBytes; }
    int workerParsedCountForTest() const { return m_workerParsedCount.load(std::memory_order_acquire); }
    int workerStaleDroppedCountForTest() const { return m_workerStaleDroppedCount.load(std::memory_order_acquire); }
    void setThumbPollIntervalForTest(int intervalMs);
    void setScrapbookOutputDirForTest(const QString &dir);

    bool connected() const { return m_connected; }
    QString socketPath() const { return m_socketPath; }
    QVariantList libraryItems() const { return m_libraryModel ? m_libraryModel->rawItems() : QVariantList{}; }
    QVariantList allLibraryItems() const;
    int libraryRevision() const { return m_libraryRevision; }
    MediaLibraryModel *libraryModel() const { return m_libraryModel; }
    QVariantList historyItems() const { return m_historyItems; }
    int historyTotal() const { return m_historyTotal; }
    bool historyHasMore() const { return m_historyHasMore; }
    bool historyLoading() const { return m_historyLoading; }
    QString historyQuery() const { return m_lastHistQuery; }
    QString historyStatusFilter() const { return m_lastHistStatus; }
    QVariantList favoriteItems() const { return m_favoriteItems; }
    QVariantList folderBookmarks() const { return m_folderBookmarks; }
    QVariantList tickets() const { return m_tickets; }
    QVariantList forgeFrames() const { return m_forgeFrames; }
    double forgeDurationSec() const { return m_forgeDurationSec; }
    bool forgingFrames() const { return m_forgingFrames; }
    bool extractingTicketAudio() const { return m_extractingTicketAudio; }
    QVariantList activeDialogueCues() const { return m_activeDialogueCues; }
    QVariantList dialogueHits() const { return m_dialogueHits; }
    bool dialogueSearching() const { return m_dialogueSearching; }
    QVariantList onlineSubtitleResults() const { return m_onlineSubtitleResults; }
    bool onlineSubtitleSearching() const { return m_onlineSubtitleSearching; }
    bool onlineSubtitleDownloading() const { return m_onlineSubtitleDownloading; }
    QString onlineSubtitleError() const { return m_onlineSubtitleError; }
    bool onlineSubtitleNeedsSetup() const { return m_onlineSubtitleNeedsSetup; }
    QString onlineSubtitleSetupMessage() const { return m_onlineSubtitleSetupMessage; }
    bool onlineSubtitleApiKeyConfigured() const { return m_onlineSubtitleApiKeyConfigured; }
    QString onlineSubtitleDerivedQuery() const { return m_onlineSubtitleDerivedQuery; }
    QVariantList scrapbookFrames() const { return m_scrapbookFrames; }
    bool capturingScrapbook() const { return m_capturingScrapbook; }
    bool stitchingScrapbook() const { return m_stitchingScrapbook; }
    QVariantList similarColorItems() const { return m_similarColorItems; }
    QVariantList searchResults() const { return m_searchResults; }
    QString searchResultsQuery() const { return m_searchResultsQuery; }
    QVariantMap cacheStats() const { return m_cacheStats; }
    int libraryTotal() const { return m_libraryTotal > 0 ? m_libraryTotal : libraryLoadedCount(); }
    bool libraryHasMore() const { return m_libraryHasMore; }
    bool libraryLoading() const { return m_libraryLoading; }
    int libraryLoadedCount() const { return m_libraryModel ? m_libraryModel->rawCount() : 0; }
    QVariantList sources() const { return m_sources; }
    QVariantList remoteBrowseEntries() const { return m_remoteBrowseEntries; }
    QString remoteBrowseTitle() const { return m_remoteBrowseTitle; }
    QString remoteBrowseSubpath() const { return m_remoteBrowseSubpath; }
    int remoteBrowseSourceId() const { return m_remoteBrowseSourceId; }
    QString remoteBrowseError() const { return m_remoteBrowseError; }
    bool remoteBrowseLoading() const { return m_remoteBrowseLoading; }
    QVariantList iptvChannels() const { return m_iptvModel ? m_iptvModel->toVariantList() : QVariantList{}; }
    IptvChannelModel *iptvModel() const { return m_iptvModel; }
    QStringList iptvGroups() const { return m_iptvGroups; }
    int iptvTotal() const { return m_iptvPager.total; }
    bool iptvHasMore() const { return m_iptvPager.hasMore; }
    bool iptvLoading() const { return m_iptvPager.loading; }
    int iptvLoadedCount() const { return m_iptvModel ? m_iptvModel->rowCount() : 0; }
    bool iptvEpgRefreshing() const { return m_iptvEpgRefreshing; }
    IptvChannelModel *playerIptvModel() const { return m_playerIptvModel; }
    int playerIptvTotal() const { return m_playerIptvPager.total; }
    bool playerIptvHasMore() const { return m_playerIptvPager.hasMore; }
    bool playerIptvLoading() const { return m_playerIptvPager.loading; }
    QString browsePath() const { return m_browsePath; }
    QString browseParent() const { return m_browseParent; }
    QVariantList browseEntries() const { return m_browseEntries; }
    QVariantMap settings() const { return m_settings; }
    int pendingThumbs() const { return m_pendingThumbs; }
    bool scanning() const { return m_scanning; }
    bool generatingTicket() const { return m_generatingTicket; }
    QString statusMessage() const { return m_statusMessage; }
    QString defaultVideosDir() const { return m_defaultVideosDir; }

    Q_INVOKABLE void ping();
    Q_INVOKABLE void setBackgroundIdle(bool idle);
    bool isBackgroundIdle() const { return m_backgroundIdle; }
    Q_INVOKABLE void evictRouteCache(const QString &route);
    Q_INVOKABLE QVariantMap lookupLibraryItem(const QString &path) const;
    Q_INVOKABLE void flushPending(int maxWaitMs = 800);
    Q_INVOKABLE void refreshAll();
    Q_INVOKABLE void refreshLibrary(const QString &query = QString(),
                                    const QString &filter = QStringLiteral("all"),
                                    const QString &folder = QString());
    Q_INVOKABLE void refreshCurrentLibrary();
    Q_INVOKABLE void loadMoreLibrary();
    Q_INVOKABLE void fetchMediaDetails(const QString &path);
    Q_INVOKABLE void deleteMediaItem(const QString &path);
    Q_INVOKABLE void scanFolder(const QString &folderPath);
    Q_INVOKABLE void browseFolder(const QString &folderPath);
    Q_INVOKABLE void addFolderBookmark(const QString &name, const QString &path);
    Q_INVOKABLE void removeFolderBookmark(const QString &path, bool deleteItems = true);
    Q_INVOKABLE void refreshFolders();

    Q_INVOKABLE void saveProgress(const QString &path, const QString &title, double position, double duration, int sourceId = 0, bool completed = false);
    Q_INVOKABLE void refreshHistory(const QString &query = QString(), const QString &statusFilter = QStringLiteral("all"));
    Q_INVOKABLE void loadMoreHistory();
    Q_INVOKABLE void removeHistory(const QString &path);
    Q_INVOKABLE void restoreHistory(const QVariantMap &snapshot);
    Q_INVOKABLE void clearHistory();

    Q_INVOKABLE void toggleFavorite(const QString &path, int sourceId = 0);
    Q_INVOKABLE void setFavoriteBatch(const QStringList &paths, bool favorite, int sourceId = 0);
    Q_INVOKABLE void toggleWatched(const QString &path);
    Q_INVOKABLE void setWatchedBatch(const QStringList &paths, bool watched);
    Q_INVOKABLE void refreshFavorites();

    Q_INVOKABLE void generateTicket(const QString &path, const QString &title, int rating, const QString &note, const QString &specs = QString(), int sourceId = 0, double timestampSec = -1.0);
    Q_INVOKABLE void generateTicketRich(const QString &path,
                                        const QString &title,
                                        int rating,
                                        const QString &note,
                                        const QString &specs = QString(),
                                        int sourceId = 0,
                                        double timestampSec = -1.0,
                                        const QString &materialTheme = QStringLiteral("classic"),
                                        const QString &stillPath = QString(),
                                        const QVariantList &extraScrapbookFrames = QVariantList());
    Q_INVOKABLE void updateTicket(int id, const QVariantMap &patch);
    Q_INVOKABLE void extractForgeFrames(const QString &path, int count = 10, bool freshDraw = false);
    Q_INVOKABLE void extractSingleFrame(const QString &path, double timestampSec);
    Q_INVOKABLE quint64 beginForgeSession();
    Q_INVOKABLE void invalidateForgeSession();
    Q_INVOKABLE void extractTicketAudioClip(int ticketId,
                                            const QString &path,
                                            const QString &title,
                                            double timestampSec = -1.0,
                                            bool randomMode = false,
                                            double durationSec = 20.0);
    Q_INVOKABLE void fetchDialogueCues(const QString &mediaPath, int limit = 120);
    Q_INVOKABLE void captureStillAsCover(const QString &path, double timestampSec = -1.0);
    Q_INVOKABLE void deleteTicket(int id);
    Q_INVOKABLE void refreshTickets();

    // Dialogue Jump (FTS5 trigram subtitle search) & Frame Scrapbook + Multi-Panel Subtitle Stitcher
    Q_INVOKABLE void searchDialogue(const QString &query, int limit = 16);
    Q_INVOKABLE void clearDialogueHits();
    Q_INVOKABLE void indexDialogues(const QString &mediaPath = QString());
    Q_INVOKABLE void searchOnlineSubtitles(const QString &query,
                                           const QString &language = QStringLiteral("all"),
                                           const QString &provider = QStringLiteral("all"),
                                           const QString &mediaPath = QString(),
                                           int sourceId = 0);
    Q_INVOKABLE void downloadOnlineSubtitle(const QVariantMap &candidate, bool asSecondary = false);
    Q_INVOKABLE void clearOnlineSubtitles();
    Q_INVOKABLE void refreshSubtitleProviderConfig();
    Q_INVOKABLE void savePublicSubtitleApiKey(const QString &apiKey, const QString &baseUrl = QString());
    Q_INVOKABLE void captureScrapbookFrame(const QString &mediaPath,
                                           const QString &title,
                                           double timestampSec,
                                           const QString &subtitleText = QString(),
                                           const QString &note = QString());
    Q_INVOKABLE void refreshScrapbook(const QString &mediaPathFilter = QString());
    Q_INVOKABLE void deleteScrapbookFrame(int id);
    Q_INVOKABLE void stitchScrapbookFrames(const QVariantList &frames, const QString &filmTitle = QString());
    Q_INVOKABLE void fetchSimilarColorFilms(const QString &mediaPath, const QString &hex = QString(), int limit = 6);
    Q_INVOKABLE void clearSimilarColorFilms();
    Q_INVOKABLE void searchLibraryFts(const QString &query, int limit = 30);
    Q_INVOKABLE void clearSearchResults();
    Q_INVOKABLE void refreshCacheStats();
    Q_INVOKABLE void clearCache(const QString &scope = QStringLiteral("all"));

    Q_INVOKABLE void addRemoteSource(const QString &name, const QString &protocol, const QString &url, const QString &username = QString(), const QString &secret = QString());
    Q_INVOKABLE void testRemoteSource(int id);
    Q_INVOKABLE void browseRemoteSource(int id, const QString &subpath = QString());
    Q_INVOKABLE void browseRemoteParent();
    Q_INVOKABLE void closeRemoteBrowser();
    Q_INVOKABLE void deleteRemoteSource(int id);
    Q_INVOKABLE void refreshSources();
    Q_INVOKABLE void resolveAndPlay(const QString &path, double resumeSec = 0.0, const QString &title = QString(), int sourceId = 0, bool directHdr = false);
    void resolveStreamAsync(const QString &path,
                            int sourceId,
                            bool preferProxy,
                            bool liveStream,
                            bool isAudio,
                            std::function<void(const ResolvedStreamInfo &)> cb);
    Q_INVOKABLE void releaseStream(const QString &proxyToken);

    Q_INVOKABLE void importIptv(const QString &sourceOrContent);
    Q_INVOKABLE void refreshIptv(const QString &group = QString(), const QString &query = QString());
    Q_INVOKABLE void loadMoreIptv();
    Q_INVOKABLE void refreshPlayerIptv(const QString &group = QString(), const QString &query = QString());
    Q_INVOKABLE void loadMorePlayerIptv();
    Q_INVOKABLE void refreshIptvEpg();
    Q_INVOKABLE void toggleIptvFavorite(int id);
    Q_INVOKABLE void clearIptv();

    Q_INVOKABLE void refreshSettings();
    Q_INVOKABLE void setSetting(const QString &key, const QString &value);
    Q_INVOKABLE void applyPlaybackProfile(const QString &profile);
    Q_INVOKABLE void resetSettings();
    Q_INVOKABLE QString getSetting(const QString &key, const QString &fallback = QString()) const;
    Q_INVOKABLE void requestFramePreview(const QString &path, double timestampSec);

signals:
    void connectionChanged();
    void libraryChanged();
    void libraryPageStateChanged();
    void libraryRevisionChanged();
    void mediaDetailsReady(const QString &path, const QVariantMap &details);
    void allLibraryChanged();
    void historyChanged();
    void historyRemoved(const QString &path, const QVariantMap &snapshot);
    void progressPatched(const QString &path, double resumeSec, double durationSec, bool completed);
    void progressFlushed(const QString &path, bool ok);
    void favoritesChanged();
    void foldersChanged();
    void ticketsChanged();
    void forgeFramesChanged();
    void forgeFramesReady(bool ok, const QVariantList &frames, double durationSec, quint64 sessionId);
    void singleFrameReady(bool ok, const QString &imagePath, double timestampSec, const QString &accentHex, quint64 sessionId);
    void ticketForged(bool ok, const QVariantMap &ticket, quint64 sessionId);
    void ticketUpdated(bool ok, int ticketId);
    void ticketAudioStateChanged();
    void ticketAudioClipReady(bool ok,
                              int ticketId,
                              const QString &title,
                              const QString &audioPath,
                              double timestampSec,
                              double clipDurationSec,
                              const QVariantList &waveform,
                              const QString &errorMsg);
    void activeDialogueCuesChanged();
    void dialogueHitsChanged();
    void onlineSubtitlesChanged();
    void onlineSubtitleDownloaded(bool ok, const QString &localPath, bool asSecondary, const QString &errorMsg);
    void subtitleProviderConfigChanged();
    void scrapbookChanged();
    void scrapbookCaptured(bool ok, const QVariantMap &frame);
    void scrapbookStitchFinished(const QString &outputPath, bool ok);
    void similarColorChanged();
    void searchResultsChanged();
    void cacheStatsChanged();
    void sourcesChanged();
    void remoteBrowseChanged();
    void iptvChanged();
    void iptvPageStateChanged();
    void playerIptvChanged();
    void iptvEpgRefreshingChanged();
    void browseChanged();
    void settingsChanged();
    void settingsLoaded();
    void settingUpdated(const QString &key, const QString &value);
    void thumbStatusChanged();
    void scanningChanged();
    void ticketGenerationChanged();
    void ticketCreated(bool ok);
    void sourceAdded(bool ok);
    void iptvImported(bool ok);
    void statusChanged();
    void toastMessage(const QString &msg, bool isError);
    void resolvedStreamReady(const QString &path, double resumeSec, const QString &title, const QStringList &httpHeaders, int sourceId, bool directHdr);
    void framePreviewReady(const QString &imagePath, double timestampSec);

private:
    enum class ConnState {
        Disconnected,
        TransportConnecting,
        Ready,
    };

    struct PendingRpc {
        int id = 0;
        QByteArray payload;
        Callback cb;
        std::function<bool()> isStale;
        QTimer *timer = nullptr;
        bool sent = false;
    };

    struct ResponseSlot {
        enum Status : int {
            Pending = 0,
            Ready = 1,
            DroppedStale = 2,
        };
        std::atomic<int> status{Pending};
        std::atomic<bool> wakeOnDrop{false};
        bool hasEntry = false;
        PendingRpc entry;
        int parsedReqId = 0;
        bool parsedValid = false;
        bool ok = false;
        QVariantMap result;
        bool promoteReady = false;
        uint64_t epoch = 0;
    };

    struct CompactCatalogItem {
        QString path;
        QString title;
        QString posterPath;
        QString backdropPath;
        QString accentColor;
        QString seasonEpisode;
        QString container;
        QStringList badges;
        int sourceId = 0;
        double resumeSec = 0.0;
        bool isFavorite = false;

        QVariantMap toVariantMap() const;
    };

    struct DirtyProgressEntry {
        QString path;
        QString title;
        double position = 0.0;
        double duration = 0.0;
        int sourceId = 0;
        bool completed = false;
        uint64_t generation = 0;
        bool inFlight = false;
        int retryCount = 0;
        qint64 nextRetryAtMs = 0;
    };

    void ensureSocket();
    void refreshCatalog();
    void sendPing(bool isWatchdog);
    void scheduleReconnect(int overrideDelayMs = -1);
    void abortSocketAndReconnect(int overrideDelayMs = -1);
    void flushPendingWrites();
    void onSocketConnected();
    void onSocketReadyRead();
    void drainResponseQueue();
    void onSocketDisconnectedOrError();
    void failAllPending();
    void evictAllSecondaryCaches();
    void bumpLibraryRevision();
    void callRpcAsync(const QString &method,
                      const QVariantMap &params,
                      int timeoutMs,
                      Callback cb,
                      std::function<bool()> isStale = {});
    void setConnectedState(bool connected);
    void startThumbPolling(int initialPending);
    void pollThumbStatus();
    void refreshLoadedLibraryArtwork();
    void fetchLibraryPage(uint64_t seq, bool append);
    void fetchHistoryPage(uint64_t seq, bool append);
    void dispatchDirtyProgress();
    struct IptvPagerState {
        QString group;
        QString query;
        int total = 0;
        bool hasMore = false;
        bool loading = false;
        bool loaded = false;
        bool hasCursor = false;
        bool afterFav = false;
        qint64 afterId = 0;
    };

    void fetchIptvPage(bool isPlayerDrawer, uint64_t seq, bool append);
    bool patchLibraryProgressInPlace(const QString &path,
                                     double resumeSec,
                                     double durationSec,
                                     bool clearAll = false,
                                     bool completed = false,
                                     bool emitSignal = true);
    bool patchHistoryProgressInPlace(const QString &path,
                                     const QString &title,
                                     double resumeSec,
                                     double durationSec,
                                     int sourceId,
                                     bool completed,
                                     bool emitSignal = true);
    void patchHistoryFavoritesInPlace(const QSet<QString> &paths, bool favorite);
    void patchFavoritesInPlace(const QStringList &paths, bool favorite);
    void failOversizedRequestFromPrefix(const QByteArray &prefix);

    QString m_socketPath;
    QLocalSocket *m_sock = nullptr;
    QByteArray m_readBuf;
    bool m_discardingOversizedLine = false;
    bool m_abortingSocket = false;
    QHash<int, PendingRpc> m_pending;
    QList<int> m_writeQueue;
    QThreadPool m_parsePool;
    std::atomic<uint64_t> m_connectionEpoch{1};
    std::deque<std::shared_ptr<ResponseSlot>> m_responseQueue;
    qsizetype m_asyncParseThresholdBytes = 32 * 1024;
    std::atomic<int> m_workerParsedCount{0};
    std::atomic<int> m_workerStaleDroppedCount{0};
    QTimer *m_reconnectTimer = nullptr;
    QTimer *m_watchdogTimer = nullptr;
    QTimer *m_progressRetryTimer = nullptr;
    int m_reconnectBackoffMs = 1000;
    int m_watchdogIntervalMs = 120000;
    int m_pingTimeoutMs = 3000;
    bool m_hadConnectedOnce = false;
    bool m_pingInFlight = false;
    bool m_backgroundIdle = false;
    ConnState m_connState = ConnState::Disconnected;
    QString m_defaultVideosDir;
    bool m_connected = false;
    bool m_scanning = false;
    bool m_generatingTicket = false;
    int m_pendingThumbs = 0;
    int m_thumbPollFailures = 0;
    bool m_thumbPollResumeOnReconnect = false;
    QTimer *m_thumbPollTimer = nullptr;
    QTimer *m_sortRefreshTimer = nullptr;
    QTimer *m_iptvImportEpgTimer = nullptr;
    uint64_t m_iptvImportEpgSeq = 0;
    QString m_statusMessage = QStringLiteral("独立模式（luma-hub 未连接）");

    QString m_lastLibQuery;
    QString m_lastLibFilter = QStringLiteral("all");
    QString m_lastLibFolder;
    QString m_lastHistQuery;
    QString m_lastHistStatus = QStringLiteral("all");

    QList<CompactCatalogItem> m_catalogProjection;
    QHash<QString, int> m_catalogPathIndex;
    int m_libraryRevision = 0;
    MediaLibraryModel *m_libraryModel = nullptr;
    QVariantList m_historyItems;
    int m_historyTotal = 0;
    bool m_historyHasMore = false;
    bool m_historyLoading = false;
    QVariantMap m_historyNextCursor;
    QHash<QString, DirtyProgressEntry> m_dirtyProgress;
    uint64_t m_progressGen = 0;
    QString m_lastAckProgressPath;
    double m_lastAckProgressPos = -1.0;
    bool m_lastAckProgressCompleted = false;
    QVariantList m_favoriteItems;
    QVariantList m_folderBookmarks;
    QVariantList m_tickets;
    QVariantList m_forgeFrames;
    double m_forgeDurationSec = 0.0;
    bool m_forgingFrames = false;
    bool m_extractingTicketAudio = false;
    QVariantList m_activeDialogueCues;
    QVariantList m_dialogueHits;
    bool m_dialogueSearching = false;
    QVariantList m_onlineSubtitleResults;
    bool m_onlineSubtitleSearching = false;
    bool m_onlineSubtitleDownloading = false;
    QString m_onlineSubtitleError;
    bool m_onlineSubtitleNeedsSetup = false;
    QString m_onlineSubtitleSetupMessage;
    bool m_onlineSubtitleApiKeyConfigured = false;
    QString m_onlineSubtitleDerivedQuery;
    QVariantList m_scrapbookFrames;
    bool m_capturingScrapbook = false;
    bool m_stitchingScrapbook = false;
    QString m_scrapbookOutputDirOverride;
    QVariantList m_similarColorItems;
    QVariantList m_searchResults;
    QString m_searchResultsQuery;
    QString m_lastSearchKey;
    QElapsedTimer m_lastSearchTimer;
    QVariantMap m_cacheStats;
    int m_libraryTotal = 0;
    bool m_libraryHasMore = false;
    bool m_libraryLoading = false;
    bool m_libraryLoaded = false;
    QVariantMap m_libraryNextCursor;
    LatestRequest m_searchRequest;
    QVariantList m_sources;
    QVariantList m_remoteBrowseEntries;
    QString m_remoteBrowseTitle;
    QString m_remoteBrowseSubpath;
    QStringList m_remoteBrowseStack;
    int m_remoteBrowseSourceId = 0;
    QString m_remoteBrowseError;
    bool m_remoteBrowseLoading = false;
    IptvChannelModel *m_iptvModel = nullptr;
    IptvChannelModel *m_playerIptvModel = nullptr;
    IptvPagerState m_iptvPager;
    IptvPagerState m_playerIptvPager;
    QStringList m_iptvGroups{QStringLiteral("全部")};
    bool m_iptvEpgRefreshing = false;
    QString m_browsePath;
    QString m_browseParent;
    QVariantList m_browseEntries;
    QVariantMap m_settings;

    std::atomic<int> m_nextId{1};
    LatestRequest m_libRequest;
    LatestRequest m_allLibRequest;
    LatestRequest m_foldersRequest;
    LatestRequest m_historyRequest;
    LatestRequest m_favoritesRequest;
    LatestRequest m_ticketsRequest;
    LatestRequest m_sourcesRequest;
    LatestRequest m_settingsRequest;
    LatestRequest m_scrapbookRequest;
    LatestRequest m_cacheStatsRequest;
    LatestRequest m_resolveRequest;
    LatestRequest m_remoteBrowseRequest;
    LatestRequest m_iptvRequest;
    LatestRequest m_playerIptvRequest;
    LatestRequest m_localBrowseRequest;
    LatestRequest m_previewRequest;
    LatestRequest m_dialogueRequest;
    LatestRequest m_dialogueCuesRequest;
    LatestRequest m_onlineSubtitleSearchRequest;
    LatestRequest m_onlineSubtitleDownloadRequest;
    LatestRequest m_subtitleConfigRequest;
    LatestRequest m_similarRequest;
    LatestRequest m_forgeRequest;
    LatestRequest m_singleFrameRequest;
    uint64_t m_forgeSession = 0;
    LatestRequest m_ticketAudioRequest;
    int m_staleDroppedPreParseCount = 0;
    int m_thumbPollBaseIntervalMs = 900;
    std::shared_ptr<SafeEmitter<HubClient>> m_emitter;
};

} // namespace luma
