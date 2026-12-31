#pragma once

#include <QString>
#include <QStringList>
#include <optional>

namespace luma {

struct ShaderChainRequest {
    QString preset;                  // "none" | "artcnn" | "artcnn-lite" | "cunny" | "fsrcnnx" | "chroma" | "ssim"
    QStringList customShaderNames;   // User shader filenames inside customShadersDir
    QString customShadersDir;        // e.g. ~/.local/share/lumacinema/shaders
    QStringList searchDirs;          // Built-in shader root directories (containing presets/)
    bool rendererSupportsDp4a = false;
    bool openGlCompat = false;       // Embedded libmpv MPV_RENDER_API_TYPE_OPENGL (no SPIR-V DP4a, strips optional float16 #extension)
    bool includeDirectPostHook = false;
    bool highVramHeadroom = true;
};

struct ResolvedShaderChain {
    QStringList shaderPaths;
    QString scale = QStringLiteral("spline36");
    QString cscale = QStringLiteral("spline36");
    QString dscale = QStringLiteral("mitchell");
    bool linearDownscaling = true;
    bool deband = false;
    bool usedDp4aVariant = false;
    bool neuralScalerActive = false;
};

struct ShaderExtensionManifest {
    QString identifier;
    QString displayName;
    QStringList shaderNames;
};

// Single source of truth for mpv / libplacebo .glsl hook shader chains.
// Fixes the embedded DP4a bug by driving CuNNy-dp4a selection from the ACTIVE renderer's
// probed VkPhysicalDeviceShaderIntegerDotProductFeatures instead of hardcoded `false`.
class ShaderChainManager {
public:
    static bool isSafeShaderFilename(const QString &name);
    static QString findShaderAsset(const QString &relativePath, const QStringList &searchDirs);
    static QStringList defaultSearchDirs(const QString &applicationDirPath);
    static QString ensureOpenGlCompatibleShader(const QString &sourcePath);

    static ResolvedShaderChain resolve(const ShaderChainRequest &req);
    static std::optional<ShaderExtensionManifest> loadExtension(const QString &manifestPath,
        const QString &shaderDirectory, QString *errorOut = nullptr);
};

} // namespace luma
