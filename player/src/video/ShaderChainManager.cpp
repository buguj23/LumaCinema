#include "video/ShaderChainManager.hpp"

#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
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
        if (req.rendererSupportsDp4a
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
