#include "NativeVulkanRing.hpp"

#include <algorithm>

namespace luma {

NativeVulkanRing::NativeVulkanRing(std::shared_ptr<NativeVulkanContext> context) : m_context(std::move(context)) {
    RingSyncOps operations;
    operations.pollFrameReadFence = [this](int index) { return pollReadFence(index); };
    operations.submitFrameReadFence = [this](int index) { return submitReadFence(index); };
    operations.pollSlotProducerFence = [this](int) {
        return m_context && m_context->ready() ? RingFenceStatus::Signaled : RingFenceStatus::DeviceLost;
    };
    operations.onDeviceLost = [this](const QString &reason) {
        m_error = reason;
        if (m_context) m_context->markDeviceLost(reason);
    };
    m_lifecycle.setSyncOps(std::move(operations));
}

NativeVulkanRing::~NativeVulkanRing() { shutdown(); }

bool NativeVulkanRing::fail(const QString &reason, bool deviceLost) {
    m_error = reason.left(512);
    if (deviceLost) m_lifecycle.latchDeviceLost(m_error);
    return false;
}

bool NativeVulkanRing::ready() const { return m_context && m_context->ready() && m_lifecycle.isReady(); }

VkResult NativeVulkanRing::submit(const VkSubmitInfo &info, VkFence fence) {
    const auto vulkan = m_context->vulkan();
    vulkan->lock_queue(vulkan, vulkan->queue_graphics.index, 0);
    const auto result = vkQueueSubmit(m_context->queue(), 1, &info, fence);
    vulkan->unlock_queue(vulkan, vulkan->queue_graphics.index, 0);
    return result;
}

bool NativeVulkanRing::waitIdle() {
    if (!m_context || !m_context->ready()) return false;
    pl_gpu_flush(m_context->gpu());
    const auto vulkan = m_context->vulkan();
    vulkan->lock_queue(vulkan, vulkan->queue_graphics.index, 0);
    const auto result = vkQueueWaitIdle(m_context->queue());
    vulkan->unlock_queue(vulkan, vulkan->queue_graphics.index, 0);
    return result == VK_SUCCESS || fail(QStringLiteral("Native Vulkan resize/teardown queue wait failed (%1)").arg(result), true);
}

void NativeVulkanRing::destroySlots() {
    if (!m_context || !m_context->vulkan()) return;
    for (auto &slot : m_slots) {
        pl_tex_destroy(m_context->gpu(), &slot.texture);
        if (slot.semaphore) vkDestroySemaphore(m_context->vulkan()->device, slot.semaphore, nullptr);
        slot = {};
    }
}

bool NativeVulkanRing::ensure(const QSize &size, int maxFramesInFlight) {
    if (!m_context || !m_context->ready()) return fail(QStringLiteral("Native Vulkan device unavailable"));
    if (ready() && m_size == size) return true;
    if (size.width() < 1 || size.height() < 1 || size.width() > 8192 || size.height() > 8192
        || static_cast<uint64_t>(size.width()) * size.height() * 8 * slotCount > 192ULL * 1024 * 1024)
        return fail(QStringLiteral("Native Vulkan RGBA16F ring exceeds 192 MiB surface budget"));
    if (!m_size.isEmpty() && !waitIdle()) return false;
    destroySlots();
    const auto gpu = m_context->gpu();
    const auto format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 0,
        static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
    if (!format || format->texel_size != 8) return fail(QStringLiteral("Native Vulkan RGBA16F render/sample format unavailable"));
    pl_tex_params parameters{};
    parameters.w = size.width();
    parameters.h = size.height();
    parameters.format = format;
    parameters.renderable = true;
    parameters.sampleable = true;
    VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto &slot : m_slots) {
        slot.texture = pl_tex_create(gpu, &parameters);
        if (!slot.texture) { destroySlots(); return fail(QStringLiteral("Native Vulkan ring texture allocation failed")); }
        VkFormat actualFormat = VK_FORMAT_UNDEFINED;
        slot.image = pl_vulkan_unwrap(gpu, slot.texture, &actualFormat, nullptr);
        if (!slot.image || actualFormat != VK_FORMAT_R16G16B16A16_SFLOAT) {
            destroySlots(); return fail(QStringLiteral("Native Vulkan target format differs from Qt RGBA16F"));
        }
        const auto result = vkCreateSemaphore(m_context->vulkan()->device, &semaphoreInfo, nullptr, &slot.semaphore);
        if (result != VK_SUCCESS) { destroySlots(); return fail(QStringLiteral("Native Vulkan producer semaphore allocation failed (%1)").arg(result), result == VK_ERROR_DEVICE_LOST); }
    }
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (auto &fence : m_readFences) {
        if (fence) continue;
        const auto result = vkCreateFence(m_context->vulkan()->device, &fenceInfo, nullptr, &fence);
        if (result != VK_SUCCESS) return fail(QStringLiteral("Native Vulkan read fence allocation failed (%1)").arg(result), result == VK_ERROR_DEVICE_LOST);
    }
    m_lifecycle.setMaxFramesInFlight(std::max(2, maxFramesInFlight));
    if (m_generation == 0) m_lifecycle.resetForInitialize();
    else m_lifecycle.resetSlotsForResize();
    m_size = size;
    ++m_generation;
    return true;
}

RingAcquireStatus NativeVulkanRing::acquire(int &slot) {
    if (!ready()) { slot = -1; return m_lifecycle.isDeviceLost() ? RingAcquireStatus::DeviceLost : RingAcquireStatus::NotReady; }
    return m_lifecycle.acquireWriteSlot(&slot);
}

bool NativeVulkanRing::releaseForRender(int index) {
    if (!ready() || index < 0 || index >= slotCount) return false;
    auto &slot = m_slots[static_cast<size_t>(index)];
    if (slot.held) {
        pl_vulkan_release_params parameters{};
        parameters.tex = slot.texture;
        parameters.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        parameters.qf = VK_QUEUE_FAMILY_IGNORED;
        pl_vulkan_release_ex(m_context->gpu(), &parameters);
        slot.held = false;
    }
    return true;
}

bool NativeVulkanRing::finishRender(int index) {
    if (!ready() || index < 0 || index >= slotCount) return false;
    auto &slot = m_slots[static_cast<size_t>(index)];
    pl_vulkan_hold_params hold{};
    hold.tex = slot.texture;
    hold.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    hold.qf = VK_QUEUE_FAMILY_IGNORED;
    hold.semaphore.sem = slot.semaphore;
    if (!pl_vulkan_hold_ex(m_context->gpu(), &hold)) return fail(QStringLiteral("Native Vulkan output hold/transition failed"), pl_gpu_is_failed(m_context->gpu()));
    slot.held = true;
    pl_gpu_flush(m_context->gpu());
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo wait{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    wait.waitSemaphoreCount = 1;
    wait.pWaitSemaphores = &slot.semaphore;
    wait.pWaitDstStageMask = &waitStage;
    const auto result = submit(wait, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) return fail(QStringLiteral("Native Vulkan producer wait submission failed (%1)").arg(result), result == VK_ERROR_DEVICE_LOST);
    return m_lifecycle.commitWriteSlot(index);
}

void NativeVulkanRing::abort(int slot) { m_lifecycle.abortWriteSlot(slot); }
void NativeVulkanRing::markPresented(int slot) { m_lifecycle.markSlotPresented(slot); }
RingFrameEndResult NativeVulkanRing::frameEnded() { return m_lifecycle.onFrameEnded(); }
pl_tex NativeVulkanRing::texture(int slot) const { return slot >= 0 && slot < slotCount ? m_slots[static_cast<size_t>(slot)].texture : nullptr; }
VkImage NativeVulkanRing::image(int slot) const { return slot >= 0 && slot < slotCount ? m_slots[static_cast<size_t>(slot)].image : VK_NULL_HANDLE; }

RingFenceStatus NativeVulkanRing::pollReadFence(int index) {
    if (!m_context || !m_context->ready() || index < 0 || index >= VulkanRingLifecycle::kFrameReadFenceCount)
        return RingFenceStatus::DeviceLost;
    const auto result = vkGetFenceStatus(m_context->vulkan()->device, m_readFences[static_cast<size_t>(index)]);
    if (result == VK_SUCCESS) return RingFenceStatus::Signaled;
    if (result == VK_NOT_READY || result == VK_TIMEOUT) return RingFenceStatus::Busy;
    return RingFenceStatus::DeviceLost;
}

RingSubmitStatus NativeVulkanRing::submitReadFence(int index) {
    if (!m_context || !m_context->ready() || index < 0 || index >= VulkanRingLifecycle::kFrameReadFenceCount)
        return RingSubmitStatus::DeviceLost;
    const auto slot = static_cast<size_t>(index);
    if (m_fenceUsed[slot]) {
        const auto status = pollReadFence(index);
        if (status == RingFenceStatus::Busy) return RingSubmitStatus::Busy;
        if (status == RingFenceStatus::DeviceLost) return RingSubmitStatus::DeviceLost;
        if (vkResetFences(m_context->vulkan()->device, 1, &m_readFences[slot]) != VK_SUCCESS) return RingSubmitStatus::DeviceLost;
    }
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    if (submit(info, m_readFences[slot]) != VK_SUCCESS) return RingSubmitStatus::DeviceLost;
    m_fenceUsed[slot] = true;
    return RingSubmitStatus::Submitted;
}

void NativeVulkanRing::shutdown() {
    if (!m_context || !m_context->vulkan()) return;
    if (m_context->ready() && !m_size.isEmpty()) waitIdle();
    destroySlots();
    for (auto &fence : m_readFences) {
        if (fence) vkDestroyFence(m_context->vulkan()->device, fence, nullptr);
        fence = VK_NULL_HANDLE;
    }
    m_fenceUsed.fill(false);
    m_lifecycle.markNotReady();
    m_size = {};
}

} // namespace luma
