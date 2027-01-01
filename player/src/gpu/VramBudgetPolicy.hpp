#pragma once

#include <QSize>
#include <QString>
#include <vulkan/vulkan.h>

#include <cstdint>

namespace luma {

enum class RingSurfaceFormat {
    RGBA16F,
    RGB10A2,
    RGBA8,
};

enum class RingAllocationAction {
    Allocate,
    FallbackToSoftware,
};

struct VramHeadroomSnapshot {
    bool valid = false;
    bool fromMemoryBudgetExt = false;
    uint64_t totalBytes = 0;
    uint64_t budgetBytes = 0;
    uint64_t usageBytes = 0;
    uint64_t availableBytes = 0;

    double availableMB() const {
        return static_cast<double>(availableBytes) / (1024.0 * 1024.0);
    }

    double totalMB() const {
        return static_cast<double>(totalBytes) / (1024.0 * 1024.0);
    }
};

struct RingAllocationPlan {
    RingAllocationAction action = RingAllocationAction::Allocate;
    int slotCount = 3;
    RingSurfaceFormat preferredFormat = RingSurfaceFormat::RGBA16F;
    bool degraded = false;
    bool lowVramWarning = false;
    uint64_t estimatedRingBytes = 0;
    uint64_t availableVramBytes = 0;
    QString reason;
};

struct DirectHdrVramDecision {
    bool lowVram = false;
    bool shedNeuralShaders = false;
    bool shedInterpolation = false;
    bool shedDeband = false;
    bool shedCustomShaders = false;
    bool shedDirectPostShader = false;
    double availableVramMB = -1.0;
    QString warningMessage;
};

// VRAM headroom thresholds (bytes / MiB) tuned to avoid NV_ERR_NO_MEMORY during
// fullscreen swapchain rebuilds and libplacebo intermediate texture allocation.
inline constexpr uint64_t kVramMiB = 1024ULL * 1024ULL;
inline constexpr uint64_t kRingHighHeadroomBytes = 1536ULL * kVramMiB;
inline constexpr uint64_t kRingModerateHeadroomBytes = 768ULL * kVramMiB;
inline constexpr uint64_t kRingCriticalHeadroomBytes = 256ULL * kVramMiB;
inline constexpr double kDirectHdrSafeVramMB = 1536.0;
inline constexpr double kDirectHdrCriticalVramMB = 512.0;

// Queries VK_EXT_memory_budget (when advertised by physDev) for DEVICE_LOCAL heaps.
// Returns {valid=false} cleanly when physDev is null or VK_EXT_memory_budget is unavailable.
VramHeadroomSnapshot queryVulkanVramHeadroom(VkPhysicalDevice physDev);

// Estimates total VRAM needed for `slotCount` DMA-BUF ring images of `targetSize` and `format`
// including a 1.25x modifier/tiling alignment factor.
uint64_t estimateRingMemoryBytes(const QSize &targetSize, int slotCount, RingSurfaceFormat format);

// Estimates VRAM reserve needed by Qt's swapchain color images + depth-stencil buffer at `targetSize`.
uint64_t estimateSwapchainReserveBytes(const QSize &targetSize);

// Pure deterministic planner selecting slot count (3 -> 2 -> 1), surface format (RGBA16F -> RGBA8),
// or software fallback given target dimensions and available VRAM headroom.
RingAllocationPlan planVulkanRingAllocation(const QSize &targetSize,
                                            const VramHeadroomSnapshot &headroom);

// Pure deterministic evaluator for Direct HDR external mpv low-VRAM protection.
// `availableVramMB < 0.0` indicates unknown/unprobed VRAM and triggers no degradation.
DirectHdrVramDecision evaluateDirectHdrVramBudget(double availableVramMB,
                                                  bool hasHeavyShaders,
                                                  bool hasInterpolation,
                                                  bool hasDeband);

} // namespace luma
