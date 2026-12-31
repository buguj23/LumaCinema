#include "video/native/NativeMediaDecoder.hpp"
#include "video/native/NativePlaybackClock.hpp"
#include "video/native/NativeVideoBridge.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <cmath>
#include <iostream>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace {
int checks = 0;
int failures = 0;
void expect(bool condition, const char *description) {
    ++checks;
    if (!condition) { ++failures; std::cerr << "FAIL: " << description << '\n'; }
}

bool makeFixture(const QString &path, const QStringList &extra) {
    QProcess process;
    QProcessEnvironment environment;
    environment.insert(QStringLiteral("PATH"), QStringLiteral("/usr/local/bin:/usr/bin:/bin"));
    process.setProcessEnvironment(environment);
    QStringList arguments{QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-nostdin"),
        QStringLiteral("-y"), QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
        QStringLiteral("testsrc2=size=96x64:rate=24:duration=2"), QStringLiteral("-f"), QStringLiteral("lavfi"),
        QStringLiteral("-i"), QStringLiteral("sine=frequency=440:sample_rate=48000:duration=2")};
    arguments += extra;
    arguments += QStringList{QStringLiteral("-c:v"), QStringLiteral("ffv1"), QStringLiteral("-threads"),
        QStringLiteral("1"), QStringLiteral("-c:a"), QStringLiteral("pcm_s16le"), path};
    process.start(QStringLiteral("ffmpeg"), arguments);
    if (!process.waitForFinished(30000) || process.exitCode() != 0) {
        std::cerr << process.readAllStandardError().constData();
        return false;
    }
    return true;
}

void testClockAndBridge() {
    luma::NativePlaybackClock clock;
    const auto origin = luma::NativePlaybackClock::TimePoint{};
    clock.reset(3.0, true, origin);
    expect(clock.position(origin + std::chrono::seconds(2)) == 3.0, "Paused clock stays fixed");
    clock.setPaused(false, origin + std::chrono::seconds(2));
    expect(clock.position(origin + std::chrono::seconds(3)) == 4.0, "Clock advances from resume anchor");
    expect(clock.setSpeed(2.0, origin + std::chrono::seconds(3)), "Clock accepts finite speed");
    expect(clock.position(origin + std::chrono::seconds(4)) == 6.0, "Speed change preserves continuity");
    expect(!clock.setSpeed(NAN) && !clock.setSpeed(0.0), "Clock rejects nonfinite/zero speed");
    clock.setPaused(true, origin + std::chrono::seconds(4));
    expect(clock.position(origin + std::chrono::hours(2)) == 6.0, "Long pause causes no drift");
    luma::NativeVideoBridge bridge;
    expect(!bridge.surfaceCapability().enabled && !bridge.surfaceCapability().available, "Native surface capability defaults disabled, not dependency-based availability");
    int capabilityChanges = 0;
    bridge.setSurfaceCapabilityCallback([&](const luma::NativeSurfaceCapability &capability) {
        ++capabilityChanges;
        expect(bridge.surfaceCapability().revision == capability.revision, "Capability callback can reenter the bridge without holding its mutex");
    });
    bridge.setProbeEnabled(true);
    const auto probeRevision = bridge.snapshot().probeRevision;
    expect(capabilityChanges == 1 && !bridge.surfaceCapability().probed, "Opt-in requests a real probe, not immediate availability");
    expect(bridge.reportSurfaceCapability(probeRevision, true, luma::VideoEngineKind::PlaceboOpenGlNative, {}), "Current probe revision can publish a result");
    expect(bridge.surfaceCapability().available && !bridge.renderReady() && !bridge.snapshot().active, "Capability availability never means playback or presentation is active");
    bridge.invalidateSurfaceCapability();
    expect(!bridge.surfaceCapability().probed && !bridge.surfaceCapability().available, "Surface invalidation revokes prior availability");
    expect(!bridge.reportSurfaceCapability(probeRevision, true, luma::VideoEngineKind::PlaceboOpenGlNative, {}), "Late capability result cannot revive an invalidated surface");
    bridge.setProbeEnabled(false);
    const auto changesBefore = capabilityChanges;
    bridge.invalidateSurfaceCapability();
    expect(capabilityChanges == changesBefore && !bridge.surfaceCapability().enabled, "Disabled probe has no invalidation notifications or availability");
    bridge.reset(2, true);
    auto stale = std::make_shared<luma::NativeVideoFrame>();
    stale->generation = 1;
    bridge.setFrame(stale);
    expect(!bridge.snapshot().frame, "Stale generation is never presented");
    stale->generation = 2;
    bridge.setFrame(stale);
    expect(bridge.snapshot().frame == stale, "Current generation retains shared frame");
    bridge.reset(3, false);
    bridge.setFrame(stale);
    expect(!bridge.snapshot().active && !bridge.snapshot().frame, "Stop drops retained frame and rejects old producer");
}

void testDecoder(const QString &fixture) {
    std::atomic<bool> cancelled{false};
    luma::NativeMediaDecoder decoder(cancelled);
    luma::MediaOpenRequest request;
    request.targetUri = fixture;
    expect(decoder.open(request), "Real FFmpeg fixture opens");
    if (!decoder.error().isEmpty()) std::cerr << decoder.error().toStdString() << '\n';
    expect(decoder.info().video.width == 96 && decoder.info().video.height == 64, "Video dimensions match decoded source");
    const auto &videoDecoder = decoder.info().videoDecoder;
    expect(videoDecoder.value(QStringLiteral("name")).toString() == QStringLiteral("ffv1")
        && videoDecoder.value(QStringLiteral("mode")).toString() == QStringLiteral("software")
        && videoDecoder.value(QStringLiteral("hardwareConfigs")).typeId() == QMetaType::QVariantList,
        "Diagnostics identify the opened FFmpeg decoder, software mode and advertised hardware configurations");
    expect(decoder.info().hasAudio && decoder.info().audioTracks.size() == 1, "Real audio stream enumerated");
    expect(std::abs(decoder.info().duration - 2.0) < 0.05, "Demux duration is real");
    int videoFrames = 0;
    size_t audioBytes = 0;
    double lastPts = -1.0;
    std::shared_ptr<AVFrame> retained;
    luma::NativeVideoFrame video;
    luma::NativeAudioChunk audio;
    bool ended = false;
    for (int iteration = 0; iteration < 1024; ++iteration) {
        const auto result = decoder.next(video, audio);
        if (result == luma::NativeMediaDecoder::Result::End) { ended = true; break; }
        if (result == luma::NativeMediaDecoder::Result::Video) {
            expect(video.pts > lastPts, "Decoded presentation timestamps increase");
            expect(video.bytes > 0 && video.bytes <= decoder.maxFrameBytes, "Decoded frame byte accounting bounded");
            expect(video.frame && video.frame->data[0], "AVFrame owns actual pixel buffers");
            if (!retained) retained = video.frame;
            lastPts = video.pts;
            ++videoFrames;
        } else if (result == luma::NativeMediaDecoder::Result::Audio) {
            expect(audio.pcm.size() % decoder.audioBytesPerFrame == 0, "PCM chunks stay sample-aligned");
            expect(std::isfinite(audio.pts), "Decoded audio PTS finite");
            audioBytes += static_cast<size_t>(audio.pcm.size());
        } else {
            std::cerr << decoder.error().toStdString() << '\n';
            expect(false, "No demux/decode errors");
            break;
        }
    }
    expect(ended && videoFrames == 48, "EOF drains all 48 frames");
    expect(audioBytes == 48000 * 2 * 4, "PCM output is complete 48kHz stereo S16");
    expect(retained && retained->data[0][0] != 0, "Retained frame survives subsequent decoder output");
    expect(decoder.seek(1.0), "Real demux seek succeeds");
    bool seekFrame = false;
    for (int iteration = 0; iteration < 200 && !seekFrame; ++iteration) {
        const auto result = decoder.next(video, audio);
        if (result == luma::NativeMediaDecoder::Result::Video && video.pts >= 0.99) seekFrame = true;
        if (result == luma::NativeMediaDecoder::Result::Error || result == luma::NativeMediaDecoder::Result::End) break;
    }
    expect(seekFrame, "Seek produces requested presentation region");
    expect(!decoder.seek(NAN) && !decoder.seek(-1), "Invalid seeks are rejected");
    expect(!decoder.selectAudio(99) && !decoder.selectSubtitle(99), "Invalid track IDs rejected");
    cancelled.store(true);
    expect(decoder.next(video, audio) == luma::NativeMediaDecoder::Result::Cancelled, "Cancellation stops decoder immediately");
}

void testRejectedInputs(const QString &directory) {
    std::atomic<bool> cancelled{false};
    for (const auto &target : {QStringLiteral("https://example.org/movie.mkv"),
                              QStringLiteral("concat:secret|private"), QStringLiteral("file:///missing-native-media")}) {
        luma::NativeMediaDecoder decoder(cancelled);
        luma::MediaOpenRequest request;
        request.targetUri = target;
        expect(!decoder.open(request) && !decoder.error().isEmpty(), "Unsupported input fails with a diagnostic");
    }
    QFile playlist(directory + QStringLiteral("/playlist.m3u8"));
    expect(playlist.open(QIODevice::WriteOnly), "Playlist rejection fixture writable");
    playlist.write("#EXTM3U\n#EXT-X-TARGETDURATION:10\n#EXTINF:10,\nfile:///etc/passwd\n#EXT-X-ENDLIST\n");
    playlist.close();
    luma::NativeMediaDecoder decoder(cancelled);
    luma::MediaOpenRequest request;
    request.targetUri = playlist.fileName();
    expect(!decoder.open(request), "Nested playlist rejected by demux whitelist");
}

void testAllocationBudget(const QString &directory) {
    const QString oversized = directory + QStringLiteral("/oversized.mkv");
    expect(makeFixture(oversized, {QStringLiteral("-vf"), QStringLiteral("scale=8192:3072:flags=neighbor"),
        QStringLiteral("-frames:v"), QStringLiteral("1"), QStringLiteral("-pix_fmt"), QStringLiteral("bgr0"),
        QStringLiteral("-an")}), "Real oversized RGB fixture encodes");
    std::atomic<bool> cancelled{false};
    luma::NativeMediaDecoder decoder(cancelled);
    luma::MediaOpenRequest request;
    request.targetUri = oversized;
    expect(decoder.open(request), "Oversized fixture has an otherwise admitted real media header");
    luma::NativeVideoFrame video;
    luma::NativeAudioChunk audio;
    expect(decoder.next(video, audio) == luma::NativeMediaDecoder::Result::Error
        && decoder.error().contains(QStringLiteral("frame allocation exceeds")), "Decoder get_buffer2 rejects oversized allocation before default frame storage");
}
void testSubtitles(const QString &directory) {
    QFile subtitle(directory + QStringLiteral("/caption.srt"));
    expect(subtitle.open(QIODevice::WriteOnly), "Subtitle fixture writable");
    subtitle.write("1\n00:00:00,200 --> 00:00:01,800\nNative subtitle ownership\n");
    subtitle.close();
    const QString fixture = directory + QStringLiteral("/subtitled.mkv");
    expect(makeFixture(fixture, {QStringLiteral("-i"), subtitle.fileName(),
        QStringLiteral("-map"), QStringLiteral("0:v"), QStringLiteral("-map"), QStringLiteral("1:a"),
        QStringLiteral("-map"), QStringLiteral("2:s"), QStringLiteral("-c:s"), QStringLiteral("ass"),
        QStringLiteral("-disposition:s"), QStringLiteral("default")}), "ASS fixture generated with FFmpeg");
    std::atomic<bool> cancelled{false};
    luma::NativeMediaDecoder decoder(cancelled);
    luma::MediaOpenRequest request;
    request.targetUri = fixture;
    expect(decoder.open(request), "Native libass media opens");
    expect(decoder.info().subtitleTracks.size() == 1 && decoder.info().subtitleTrack >= 0, "Default subtitle track enumerated and selected");
    luma::NativeVideoFrame video;
    luma::NativeAudioChunk audio;
    int captionedFrames = 0;
    for (int iteration = 0; iteration < 1024; ++iteration) {
        const auto result = decoder.next(video, audio);
        if (result == luma::NativeMediaDecoder::Result::Video && !video.subtitle.isNull()) {
            ++captionedFrames;
            expect(video.subtitleRect.width() == video.subtitle.width(), "Subtitle geometry retains actual bitmap width");
            expect(video.bytes >= static_cast<size_t>(video.subtitle.sizeInBytes()), "Subtitle pixels included in frame accounting");
        }
        if (result == luma::NativeMediaDecoder::Result::End) break;
        if (result == luma::NativeMediaDecoder::Result::Error) {
            std::cerr << decoder.error().toStdString() << '\n';
            expect(false, "Subtitle decode/rasterization succeeds");
            break;
        }
    }
    expect(captionedFrames > 10, "Actual libass subtitle pixels rendered for timed interval");
    expect(decoder.selectSubtitle(-1), "Native subtitle disable succeeds");
}

int countOpenFds() {
    return QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
}

void testVaapiPolicyAndFallback(const QString &directory) {
    // 1. Verify get_format pixel format negotiation logic
    const int vaapiAndSw[] = {AV_PIX_FMT_VAAPI, AV_PIX_FMT_YUV420P, AV_PIX_FMT_NONE};
    expect(luma::NativeMediaDecoder::selectPixelFormat(vaapiAndSw, true) == AV_PIX_FMT_VAAPI,
        "get_format selects AV_PIX_FMT_VAAPI when VA-API is enabled and offered");
    expect(luma::NativeMediaDecoder::selectPixelFormat(vaapiAndSw, false) == AV_PIX_FMT_YUV420P,
        "get_format selects software format when VA-API is disabled");
    const int hwOnlyFallback[] = {AV_PIX_FMT_CUDA, AV_PIX_FMT_VULKAN, AV_PIX_FMT_NV12, AV_PIX_FMT_NONE};
    expect(luma::NativeMediaDecoder::selectPixelFormat(hwOnlyFallback, true) == AV_PIX_FMT_NV12,
        "get_format falls back to first software format when AV_PIX_FMT_VAAPI is absent");
    expect(luma::NativeMediaDecoder::hwdecPolicyName(luma::NativeMediaDecoder::HwdecPolicy::Disabled) == QStringLiteral("no")
        && luma::NativeMediaDecoder::hwdecPolicyName(luma::NativeMediaDecoder::HwdecPolicy::Auto) == QStringLiteral("auto")
        && luma::NativeMediaDecoder::hwdecPolicyName(luma::NativeMediaDecoder::HwdecPolicy::Vaapi) == QStringLiteral("vaapi"),
        "Hardware decode policy names match option contract");

    // 2. Generate a real video fixture (prefer H.264; fall back to patent-free codecs on Fedora/openSUSE free FFmpeg)
    struct FixtureEncoder {
        const char *codec;
        const char *ext;
        bool useUltrafast;
    };
    const FixtureEncoder candidates[] = {
        {"libx264", "mp4", true},
        {"libopenh264", "mp4", false},
        {"libvpx-vp9", "mkv", false},
        {"mpeg4", "mkv", false},
    };
    QProcessEnvironment environment;
    environment.insert(QStringLiteral("PATH"), QStringLiteral("/usr/local/bin:/usr/bin:/bin"));
    QString h264Fixture;
    bool hasH264 = false;
    for (const auto &cand : candidates) {
        const QString outPath = directory + QStringLiteral("/vaapi_fallback.") + QLatin1String(cand.ext);
        QFile::remove(outPath);
        QStringList args = {QStringLiteral("-v"), QStringLiteral("error"),
            QStringLiteral("-nostdin"), QStringLiteral("-y"), QStringLiteral("-f"), QStringLiteral("lavfi"),
            QStringLiteral("-i"), QStringLiteral("testsrc2=size=128x64:rate=24:duration=1"),
            QStringLiteral("-an"), QStringLiteral("-c:v"), QLatin1String(cand.codec)};
        if (cand.useUltrafast) args << QStringLiteral("-preset") << QStringLiteral("ultrafast");
        args << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p") << outPath;
        QProcess process;
        process.setProcessEnvironment(environment);
        process.start(QStringLiteral("ffmpeg"), args);
        if (process.waitForFinished(30000) && process.exitCode() == 0 && QFile::exists(outPath)) {
            h264Fixture = outPath;
            hasH264 = true;
            break;
        }
    }
    expect(hasH264, "Real video fixture encodes for VA-API fallback testing");
    if (!hasH264) return;

    // 3. Verify deterministic software fallback when VA-API device creation fails
    const int fdBaseline = countOpenFds();
    for (const auto policy : {luma::NativeMediaDecoder::HwdecPolicy::Auto, luma::NativeMediaDecoder::HwdecPolicy::Vaapi}) {
        std::atomic<bool> cancelled{false};
        luma::NativeMediaDecoder decoder(cancelled);
        luma::MediaOpenRequest request;
        request.targetUri = h264Fixture;
        luma::NativeMediaDecoder::HwdecOptions hwdec;
        hwdec.policy = policy;
        hwdec.vaapiDevice = QStringLiteral("/nonexistent/dri/renderD999");
        expect(decoder.open(request, hwdec), "VA-API device creation failure falls back deterministically to software decode");
        luma::NativeVideoFrame video;
        luma::NativeAudioChunk audio;
        const auto result = decoder.next(video, audio);
        expect(result == luma::NativeMediaDecoder::Result::Video && video.frame && !video.hardwareSurface && video.bytes > 0,
            "Fallback software decode produces valid CPU AVFrame");
        const auto &vd = decoder.info().videoDecoder;
        expect(vd.value(QStringLiteral("mode")).toString() == QStringLiteral("software"),
            "Fallback decoder diagnostics report software mode");
        expect(!vd.value(QStringLiteral("vaapiActive")).toBool(),
            "Fallback decoder diagnostics report vaapiActive=false");
        expect(!vd.value(QStringLiteral("pixelFormat")).toString().isEmpty()
            && vd.value(QStringLiteral("pixelFormat")).toString() != QStringLiteral("vaapi"),
            "Fallback decoder diagnostics report real software pixel format");
        expect(vd.value(QStringLiteral("fallbackReason")).toString().contains(QStringLiteral("VA-API")),
            "Fallback decoder diagnostics preserve VA-API failure reason");
        expect(vd.value(QStringLiteral("requestedPolicy")).toString() == luma::NativeMediaDecoder::hwdecPolicyName(policy),
            "Decoder diagnostics record requested hardware decode policy");
    }

    // 4. Verify warm open-and-stop cycles leak zero DRM/VA-API file descriptors
    for (int cycle = 0; cycle < 8; ++cycle) {
        std::atomic<bool> cancelled{false};
        luma::NativeMediaDecoder decoder(cancelled);
        luma::MediaOpenRequest request;
        request.targetUri = h264Fixture;
        luma::NativeMediaDecoder::HwdecOptions hwdec;
        hwdec.policy = luma::NativeMediaDecoder::HwdecPolicy::Auto;
        hwdec.vaapiDevice = QStringLiteral("/nonexistent/dri/renderD999");
        expect(decoder.open(request, hwdec), "Warm VA-API fallback open cycle succeeds");
        luma::NativeVideoFrame video;
        luma::NativeAudioChunk audio;
        expect(decoder.next(video, audio) == luma::NativeMediaDecoder::Result::Video, "Warm cycle decodes a real frame");
    }
    expect(countOpenFds() <= fdBaseline, "Warm VA-API open-and-stop cycles leak zero file descriptors");
}
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    QTemporaryDir directory;
    expect(directory.isValid(), "Isolated fixture directory exists");
    const QString fixture = directory.filePath(QStringLiteral("native.mkv"));
    expect(makeFixture(fixture, {}), "Real FFmpeg fixture generated");
    if (QFile::exists(fixture)) testDecoder(fixture);
    const QString resampled = directory.filePath(QStringLiteral("resampled.mkv"));
    expect(makeFixture(resampled, {QStringLiteral("-ar"), QStringLiteral("44100")}), "44.1kHz audio fixture generated");
    if (QFile::exists(resampled)) testDecoder(resampled);
    testSubtitles(directory.path());
    testAllocationBudget(directory.path());
    testVaapiPolicyAndFallback(directory.path());
    testClockAndBridge();
    testRejectedInputs(directory.path());
    std::cout << checks - failures << '/' << checks << " native decoder/clock checks passed\n";
    return failures == 0 ? 0 : 1;
}
