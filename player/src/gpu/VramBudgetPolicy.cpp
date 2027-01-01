#include "gpu/VramBudgetPolicy.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace luma {

namespace {

uint64_t bytesPerPixel(RingSurfaceFormat format) {
    switch (format) {
    case RingSurfaceFormat::RGBA16F: return 8ULL;
    case RingSurfaceFormat::RGB10A2: return 4ULL;
    case RingSurfaceFormat::RGBA8: return 4ULL;
    }
    return 4ULL;
}

QSize clampSurfaceSize(const QSize &size) {
    return QSize(std::max(128, size.width()), std::max(128, size.height()));
}

} // namespace

VramHeadroomSnapshot queryVulkanVramHeadroom(VkPhysicalDevice physDev) {
    VramHeadroomSnapshot snap{};
    if (physDev == VK_NULL_HANDLE) {
        return snap;
    }

    uint32_t extCount = 0;
    if (vkEnumerateDeviceExtensionProperties(physDev, nullptr, &extCount, nullptr) != VK_SUCCESS
        || extCount == 0) {
        return snap;
    }
    std::vector<VkExtensionProperties> exts(extCount);
    if (vkEnumerateDeviceExtensionProperties(physDev, nullptr, &extCount, exts.data()) != VK_SUCCESS) {
        return snap;
    }

    bool hasMemoryBudget = false;
    for (const auto &e : exts) {
        if (std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) {
            hasMemoryBudget = true;
            break;
        }
    }
    if (!hasMemoryBudget) {
        return snap;
    }

    VkPhysicalDeviceMemoryBudgetPropertiesEXT budgetProps{};
    budgetProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
    VkPhysicalDeviceMemoryProperties2 memProps2{};
    memProps2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    memProps2.pNext = &budgetProps;
    vkGetPhysicalDeviceMemoryProperties2(physDev, &memProps2);

    const auto &heaps = memProps2.memoryProperties;
    uint64_t totalBytes = 0;
    uint64_t budgetBytes = 0;
    uint64_t usageBytes = 0;
    uint64_t availableBytes = 0;
    for (uint32_t i = 0; i < heaps.memoryHeapCount; ++i) {
        if ((heaps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0) {
            continue;
        }
        totalBytes += heaps.memoryHeaps[i].size;
        const uint64_t heapBudget = budgetProps.heapBudget[i];
        const uint64_t heapUsage = budgetProps.heapUsage[i];
        budgetBytes += heapBudget;
        usageBytes += heapUsage;
        if (heapBudget > heapUsage) {
            availableBytes += (heapBudget - heapUsage);
        }
    }

    if (totalBytes == 0 || budgetBytes == 0) {
        return snap;
    }

    snap.valid = true;
    snap.fromMemoryBudgetExt = true;
    snap.totalBytes = totalBytes;
    snap.budgetBytes = budgetBytes;
    snap.usageBytes = usageBytes;
    snap.availableBytes = availableBytes;
    return snap;
}

uint64_t estimateRingMemoryBytes(const QSize &targetSize, int slotCount, RingSurfaceFormat format) {
    if (slotCount <= 0) return 0;
    const QSize sz = clampSurfaceSize(targetSize);
    const uint64_t pixels = static_cast<uint64_t>(sz.width()) * static_cast<uint64_t>(sz.height());
    const uint64_t rawSlotBytes = pixels * bytesPerPixel(format);
    // Account for 1.25x tiled/DRM-modifier pitch & alignment overhead.
    const uint64_t alignedSlotBytes = rawSlotBytes + (rawSlotBytes / 4ULL);
    return alignedSlotBytes * static_cast<uint64_t>(slotCount);
}

uint64_t estimateSwapchainReserveBytes(const QSize &targetSize) {
    const QSize sz = clampSurfaceSize(targetSize);
    const uint64_t pixels = static_cast<uint64_t>(sz.width()) * static_cast<uint64_t>(sz.height());
    // Reserve for 3 swapchain color buffers + 1 depth-stencil buffer + Qt scenegraph/driver overhead.
    const uint64_t swapchainBuffers = pixels * 4ULL * 4ULL;
    return std::max(192ULL * kVramMiB, swapchainBuffers + 128ULL * kVramMiB);
}

RingAllocationPlan planVulkanRingAllocation(const QSize &targetSize,
                                            const VramHeadroomSnapshot &headroom) {
    RingAllocationPlan plan{};
    const QSize sz = clampSurfaceSize(targetSize);
    const uint64_t est3x16f = estimateRingMemoryBytes(sz, 3, RingSurfaceFormat::RGBA16F);

    if (!headroom.valid) {
        plan.action = RingAllocationAction::Allocate;
        plan.slotCount = 3;
        plan.preferredFormat = RingSurfaceFormat::RGBA16F;
        plan.degraded = false;
        plan.lowVramWarning = false;
        plan.estimatedRingBytes = est3x16f;
        plan.availableVramBytes = 0;
        return plan;
    }

    const uint64_t avail = headroom.availableBytes;
    const uint64_t swapReserve = estimateSwapchainReserveBytes(sz);
    const uint64_t est2x8 = estimateRingMemoryBytes(sz, 2, RingSurfaceFormat::RGBA8);
    const uint64_t est1x8 = estimateRingMemoryBytes(sz, 1, RingSurfaceFormat::RGBA8);
    const int availMiB = static_cast<int>(std::llround(headroom.availableMB()));

    plan.availableVramBytes = avail;

    // Tier 1: Comfortable headroom -> full 3-slot RGBA16F ring.
    if (avail >= kRingHighHeadroomBytes
        && avail >= swapReserve + est3x16f + (512ULL * kVramMiB)) {
        plan.action = RingAllocationAction::Allocate;
        plan.slotCount = 3;
        plan.preferredFormat = RingSurfaceFormat::RGBA16F;
        plan.degraded = false;
        plan.lowVramWarning = false;
        plan.estimatedRingBytes = est3x16f;
        return plan;
    }

    // Tier 2: Low VRAM headroom (e.g., ~1.2 GiB free under heavy background load) ->
    // degrade to 2-slot RGBA8 so Qt swapchain + depth-stencil resize retains safe headroom.
    if (avail >= kRingModerateHeadroomBytes
        && avail >= swapReserve + est2x8 + (256ULL * kVramMiB)) {
        plan.action = RingAllocationAction::Allocate;
        plan.slotCount = 2;
        plan.preferredFormat = RingSurfaceFormat::RGBA8;
        plan.degraded = true;
        plan.lowVramWarning = true;
        plan.estimatedRingBytes = est2x8;
        plan.reason = QStringLiteral("Low VRAM (%1 MiB free): degraded video ring to 2x RGBA8 for %2x%3")
                          .arg(availMiB)
                          .arg(sz.width())
                          .arg(sz.height());
        return plan;
    }

    // Tier 3: Tight VRAM headroom -> degrade to 1-slot RGBA8.
    if (avail >= kRingCriticalHeadroomBytes && avail >= swapReserve + est1x8) {
        plan.action = RingAllocationAction::Allocate;
        plan.slotCount = 1;
        plan.preferredFormat = RingSurfaceFormat::RGBA8;
        plan.degraded = true;
        plan.lowVramWarning = true;
        plan.estimatedRingBytes = est1x8;
        plan.reason = QStringLiteral("Low VRAM (%1 MiB free): degraded video ring to 1x RGBA8 for %2x%3")
                          .arg(availMiB)
                          .arg(sz.width())
                          .arg(sz.height());
        return plan;
    }

    // Tier 4: Critically low VRAM -> avoid exhausting VRAM and fall back cleanly.
    plan.action = RingAllocationAction::FallbackToSoftware;
    plan.slotCount = 0;
    plan.preferredFormat = RingSurfaceFormat::RGBA8;
    plan.degraded = true;
    plan.lowVramWarning = true;
    plan.estimatedRingBytes = 0;
    plan.reason = QStringLiteral("Low VRAM (%1 MiB free): skipping Vulkan ring allocation for %2x%3 to prevent GPU OOM")
                      .arg(availMiB)
                      .arg(sz.width())
                      .arg(sz.height());
    return plan;
}

DirectHdrVramDecision evaluateDirectHdrVramBudget(double availableVramMB,
                                                  bool hasHeavyShaders,
                                                  bool hasInterpolation,
                                                  bool hasDeband) {
    DirectHdrVramDecision decision{};
    decision.availableVramMB = availableVramMB;

    if (availableVramMB < 0.0 || !std::isfinite(availableVramMB)) {
        return decision;
    }
    if (availableVramMB >= kDirectHdrSafeVramMB) {
        return decision;
    }

    decision.lowVram = true;
    decision.shedNeuralShaders = true;
    decision.shedCustomShaders = true;
    decision.shedInterpolation = true;
    decision.shedDeband = true;
    decision.shedDirectPostShader = (availableVramMB < kDirectHdrCriticalVramMB);

    const int freeMiB = static_cast<int>(std::llround(std::max(0.0, availableVramMB)));
    if (hasHeavyShaders || hasInterpolation || hasDeband || decision.shedDirectPostShader) {
        decision.warningMessage = QStringLiteral(
            "Low VRAM (%1 MiB free): disabled heavy shaders, interpolation, and deband in Direct HDR to avoid GPU OOM")
                                      .arg(freeMiB);
    } else {
        decision.warningMessage = QStringLiteral(
            "Low VRAM (%1 MiB free): Direct HDR running in conservative memory mode")
                                      .arg(freeMiB);
    }
    return decision;
}

} // namespace luma
