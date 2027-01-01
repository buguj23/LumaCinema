#include "video/ShaderChainManager.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <algorithm>

namespace luma {

bool ShaderChainManager::isSafeShaderFilename(const QString &name) {
    if (name.isEmpty() || name.size() > 160) return false;
    if (name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\'))
        || name.contains(QStringLiteral("..")) || name.contains(QChar(0))
        || name.contains(QLatin1Char(':')) || name.contains(QLatin1Char('\n'))
        || name.contains(QLatin1Char('\r'))) {
        return false;
    }
    return name.endsWith(QStringLiteral(".glsl"), Qt::CaseInsensitive)
           || name.endsWith(QStringLiteral(".hook"), Qt::CaseInsensitive);
}

QStringList ShaderChainManager::defaultSearchDirs(const QString &applicationDirPath) {
    QStringList dirs;
    if (!applicationDirPath.isEmpty()) {
        dirs << (applicationDirPath + QStringLiteral("/shaders"))
             << (applicationDirPath + QStringLiteral("/../share/lumacinema/shaders"))
             << (applicationDirPath + QStringLiteral("/../../shaders"));
    }
    dirs << QStringLiteral("/app/share/lumacinema/shaders")
         << QStringLiteral("/usr/local/share/lumacinema/shaders")
         << QStringLiteral("/usr/share/lumacinema/shaders");
    return dirs;
}

QString ShaderChainManager::findShaderAsset(const QString &relativePath,
                                            const QStringList &searchDirs) {
    for (const QString &dir : searchDirs) {
        const QString full = dir + QLatin1Char('/') + relativePath;
        if (QFileInfo::exists(full)) {
            const QString canon = QFileInfo(full).canonicalFilePath();
            return canon.isEmpty() ? full : canon;
        }
    }
    return {};
}

ResolvedShaderChain ShaderChainManager::resolve(const ShaderChainRequest &req) {
    ResolvedShaderChain out;
    const QString preset = req.preset.trimmed().toLower();

    auto appendIfFound = [&](const QString &rel) -> bool {
        const QString path = findShaderAsset(rel, req.searchDirs);
        if (!path.isEmpty() && !out.shaderPaths.contains(path)) {
            out.shaderPaths.append(path);
            return true;
        }
        return false;
    };

    if (preset == QLatin1String("artcnn")) {
        const QString model = req.highVramHeadroom
                                  ? QStringLiteral("presets/ArtCNN_C4F32.glsl")
                                  : QStringLiteral("presets/ArtCNN_C4F16.glsl");
        appendIfFound(model);
        appendIfFound(QStringLiteral("presets/CfL_Prediction.glsl"));
        appendIfFound(QStringLiteral("presets/SSimDownscaler.glsl"));
        out.neuralScalerActive = true;
        out.deband = true;
    } else if (preset == QLatin1String("artcnn-lite")) {
        appendIfFound(QStringLiteral("presets/ArtCNN_C4F16.glsl"));
        appendIfFound(QStringLiteral("presets/SSimDownscaler.glsl"));
        out.neuralScalerActive = true;
        out.deband = true;
    } else if (preset == QLatin1String("cunny")) {
        if (req.rendererSupportsDp4a && !req.openGlCompat
            && appendIfFound(QStringLiteral("presets/CuNNy-dp4a-4x32-DS.glsl"))) {
            out.usedDp4aVariant = true;
        } else {
            appendIfFound(QStringLiteral("presets/CuNNy-4x32-DS.glsl"));
        }
        appendIfFound(QStringLiteral("presets/CfL_Prediction.glsl"));
        appendIfFound(QStringLiteral("presets/SSimDownscaler.glsl"));
        out.neuralScalerActive = true;
        out.deband = true;
    } else if (preset == QLatin1String("fsrcnnx")) {
        appendIfFound(QStringLiteral("presets/FSRCNNX_x2_16-0-4-1.glsl"));
        appendIfFound(QStringLiteral("presets/SSimDownscaler.glsl"));
        out.neuralScalerActive = true;
    } else if (preset == QLatin1String("chroma")) {
        appendIfFound(QStringLiteral("presets/CfL_Prediction.glsl"));
        appendIfFound(QStringLiteral("presets/SSimDownscaler.glsl"));
        out.deband = true;
    } else if (preset == QLatin1String("ssim")) {
        appendIfFound(QStringLiteral("presets/SSimDownscaler.glsl"));
    }

    // Append validated user custom shaders from customShadersDir
    if (!req.customShadersDir.isEmpty()) {
        const QDir baseDir(req.customShadersDir);
        const QString canonBase = baseDir.canonicalPath();
        if (!canonBase.isEmpty()) {
            for (const QString &name : req.customShaderNames) {
                if (!isSafeShaderFilename(name)) continue;
                const QFileInfo fi(baseDir.filePath(name));
                if (!fi.exists() || !fi.isFile()) continue;
                const QString canon = fi.canonicalFilePath();
                if (canon.startsWith(canonBase + QLatin1Char('/')) && !out.shaderPaths.contains(canon)) {
                    out.shaderPaths.append(canon);
                }
            }
        }
    }

    if (req.includeDirectPostHook) {
        appendIfFound(QStringLiteral("luma_direct_pipeline.glsl"));
    }

    if (req.openGlCompat) {
        for (QString &path : out.shaderPaths) {
            path = ensureOpenGlCompatibleShader(path);
        }
    }

    out.scale = out.neuralScalerActive ? QStringLiteral("ewa_lanczos") : QStringLiteral("spline36");
    out.cscale = QStringLiteral("spline36");
    out.dscale = QStringLiteral("mitchell");

    // SSimDownscaler requires linear-downscaling=no per upstream author specification
    const bool hasSsim = std::any_of(out.shaderPaths.cbegin(), out.shaderPaths.cend(), [](const QString &p) {
        return p.contains(QStringLiteral("SSimDownscaler"), Qt::CaseInsensitive);
    });
    out.linearDownscaling = !hasSsim;
    return out;
}

QString ShaderChainManager::ensureOpenGlCompatibleShader(const QString &sourcePath) {
    // Embedded libmpv (MPV_RENDER_API_TYPE_OPENGL / vo=gpu) has two OpenGL-specific
    // incompatibilities with upstream libplacebo-targeted neural shaders (ArtCNN/CuNNy):
    // 1. libmpv prepends helper #define lines before each hook body, so NVIDIA's strict
    //    OpenGL Cg GLSL compiler rejects mid-file optional
    //    `#extension GL_EXT_shader_explicit_arithmetic_types_float16 : enable` directives
    //    with error C7621.
    // 2. ArtCNN's final Depth-To-Space pass uses `//!HOOK LUMA` (without `//!SAVE`) and
    //    declares `//!COMPONENTS 4` even though it only writes channel `.x` for LUMA.
    //    libmpv's vo=gpu `copy_image()` asserts `*offset + count < sizeof(dst)` when a
    //    1-channel LUMA plane is replaced with 4 components and combined with CHROMA.
    // Rewrite both into a cached OpenGL-compatible copy without altering upstream files.
    static constexpr const char *kOptFp16Ext =
        "#extension GL_EXT_shader_explicit_arithmetic_types_float16 : enable";
    QFile src(sourcePath);
    if (!src.open(QIODevice::ReadOnly)) return sourcePath;
    const QByteArray raw = src.readAll();

    QList<QByteArray> lines = raw.split('\n');
    bool modified = false;

    // Pass 1: normalize //!COMPONENTS >1 -> //!COMPONENTS 1 on final //!HOOK LUMA passes
    // (passes that hook LUMA and do not declare //!SAVE).
    int i = 0;
    while (i < lines.size()) {
        if (!lines[i].trimmed().startsWith("//!")) {
            ++i;
            continue;
        }
        const int blockStart = i;
        bool hooksLuma = false;
        bool hasSave = false;
        int componentsLine = -1;
        while (i < lines.size() && lines[i].trimmed().startsWith("//!")) {
            const QByteArray trimmed = lines[i].trimmed();
            if (trimmed == "//!HOOK LUMA") {
                hooksLuma = true;
            } else if (trimmed.startsWith("//!SAVE ")) {
                hasSave = true;
            } else if (trimmed.startsWith("//!COMPONENTS ")) {
                componentsLine = i;
            }
            ++i;
        }
        if (hooksLuma && !hasSave && componentsLine >= blockStart) {
            const QByteArray compVal = lines[componentsLine].trimmed().mid(14).trimmed();
            if (compVal != "1") {
                lines[componentsLine] = QByteArrayLiteral("//!COMPONENTS 1");
                modified = true;
            }
        }
    }

    // Pass 2: strip mid-file optional float16 #extension directive.
    QByteArray filtered;
    filtered.reserve(raw.size());
    for (int idx = 0; idx < lines.size(); ++idx) {
        if (lines[idx].trimmed() == kOptFp16Ext) {
            modified = true;
            continue;
        }
        filtered.append(lines[idx]);
        if (idx + 1 < lines.size()) filtered.append('\n');
    }

    if (!modified) return sourcePath;

    QString cacheBase = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (cacheBase.isEmpty()) cacheBase = QDir::tempPath() + QStringLiteral("/lumacinema-cache");
    const QString cacheDirPath = cacheBase + QStringLiteral("/opengl-shaders");
    QDir cacheDir(cacheDirPath);
    if (!cacheDir.exists() && !cacheDir.mkpath(QStringLiteral("."))) return sourcePath;

    const QFileInfo fi(sourcePath);
    QCryptographicHash hasher(QCryptographicHash::Sha256);
    hasher.addData(QByteArrayView("glcompat-v2\n"));
    hasher.addData(raw);
    const QByteArray digest = hasher.result().toHex().left(16);
    const QString outPath = cacheDir.filePath(
        QStringLiteral("%1.%2.glcompat.glsl").arg(fi.completeBaseName(), QString::fromLatin1(digest)));
    if (QFileInfo::exists(outPath)) return outPath;

    QSaveFile out(outPath);
    if (!out.open(QIODevice::WriteOnly)) return sourcePath;
    if (out.write(filtered) != filtered.size() || !out.commit()) return sourcePath;
    return outPath;
}

std::optional<ShaderExtensionManifest> ShaderChainManager::loadExtension(
    const QString &manifestPath, const QString &shaderDirectory, QString *errorOut) {
    const auto reject = [errorOut](const QString &error) -> std::optional<ShaderExtensionManifest> {
        if (errorOut) *errorOut = error;
        return std::nullopt;
    };
    const QString root = QDir(shaderDirectory).canonicalPath();
    const QFileInfo manifestInfo(manifestPath);
    const QString canonical = manifestInfo.canonicalFilePath();
    if (root.isEmpty() || canonical.isEmpty() || !canonical.startsWith(root + QLatin1Char('/'))
        || !manifestInfo.isFile() || manifestInfo.size() > 65536) {
        return reject(QStringLiteral("Manifest must be a bounded file inside the shader directory"));
    }
    QFile manifest(canonical);
    if (!manifest.open(QIODevice::ReadOnly)) return reject(QStringLiteral("Cannot read shader manifest"));
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(manifest.read(65537), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return reject(QStringLiteral("Invalid shader manifest JSON"));
    }
    const auto object = document.object();
    if (object.value(QStringLiteral("schemaVersion")).toDouble(-1.0) != 1.0
        || object.value(QStringLiteral("kind")).toString() != QLatin1String("shader-chain")
        || object.value(QStringLiteral("permissions")).toArray() != QJsonArray{QStringLiteral("gpu-shader")}) {
        return reject(QStringLiteral("Only schema v1 shader-chain with gpu-shader permission is supported"));
    }
    ShaderExtensionManifest extension;
    extension.identifier = object.value(QStringLiteral("id")).toString();
    extension.displayName = object.value(QStringLiteral("name")).toString();
    static const QRegularExpression identifierPattern(QStringLiteral("\\A[a-z0-9][a-z0-9._-]{0,63}\\z"));
    if (!identifierPattern.match(extension.identifier).hasMatch() || extension.displayName.isEmpty()
        || extension.displayName.size() > 128 || extension.displayName.contains(QChar(0))) {
        return reject(QStringLiteral("Invalid shader extension identity"));
    }
    const QJsonArray shaders = object.value(QStringLiteral("shaders")).toArray();
    if (shaders.isEmpty() || shaders.size() > 32) return reject(QStringLiteral("Expected 1 to 32 shaders"));
    for (const auto &entry : shaders) {
        const QString name = entry.toString();
        const QFileInfo shader(QDir(root).filePath(name));
        if (!isSafeShaderFilename(name) || !shader.isFile() || !shader.isReadable()
            || shader.size() > 16 * 1024 * 1024
            || !shader.canonicalFilePath().startsWith(root + QLatin1Char('/'))
            || extension.shaderNames.contains(name)) {
            return reject(QStringLiteral("Shader assets must be distinct, readable and confined to the shader directory"));
        }
        extension.shaderNames.append(name);
    }
    if (errorOut) errorOut->clear();
    return extension;
}

} // namespace luma
