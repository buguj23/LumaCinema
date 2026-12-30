#pragma once

#include "NativeVulkanContext.hpp"
#include "gpu/VulkanRingLifecycle.hpp"

#include <QSize>
#include <array>
#include <memory>

namespace luma {

class NativeVulkanRing {
public:
    static constexpr int slotCount = VulkanRingLifecycle::kSlotCount;
    explicit NativeVulkanRing(std::shared_ptr<NativeVulkanContext> context);
    ~NativeVulkanRing();
    NativeVulkanRing(const NativeVulkanRing &) = delete;
    NativeVulkanRing &operator=(const NativeVulkanRing &) = delete;

    bool ensure(const QSize &size, int maxFramesInFlight);
    RingAcquireStatus acquire(int &slot);
    bool releaseForRender(int slot);
    bool finishRender(int slot);
    void abort(int slot);
    void markPresented(int slot);
    RingFrameEndResult frameEnded();
    pl_tex texture(int slot) const;
    VkImage image(int slot) const;
    QSize size() const { return m_size; }
    uint64_t generation() const { return m_generation; }
    RingTelemetry telemetry() const { return m_lifecycle.telemetry(); }
    QString error() const { return m_error; }
    bool ready() const;
    void shutdown();

private:
    struct Slot {
        pl_tex texture = nullptr;
        VkImage image = VK_NULL_HANDLE;
        VkSemaphore semaphore = VK_NULL_HANDLE;
        bool held = false;
    };
    bool fail(const QString &reason, bool deviceLost = false);
    bool waitIdle();
    RingFenceStatus pollReadFence(int index);
    RingSubmitStatus submitReadFence(int index);
    VkResult submit(const VkSubmitInfo &info, VkFence fence);
    void destroySlots();

    std::shared_ptr<NativeVulkanContext> m_context;
    VulkanRingLifecycle m_lifecycle;
    std::array<Slot, slotCount> m_slots{};
    std::array<VkFence, VulkanRingLifecycle::kFrameReadFenceCount> m_readFences{};
    std::array<bool, VulkanRingLifecycle::kFrameReadFenceCount> m_fenceUsed{};
    QSize m_size;
    QString m_error;
    uint64_t m_generation = 0;
};

} // namespace luma
