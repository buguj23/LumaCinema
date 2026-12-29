#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace luma {

struct DrmDeviceNumber {
    int64_t major = -1;
    int64_t minor = -1;
    constexpr bool known() const { return major >= 0 && minor >= 0; }
    constexpr bool operator==(const DrmDeviceNumber &) const = default;
};

struct GpuDeviceIdentity {
    std::array<uint8_t, 16> uuid{};
    DrmDeviceNumber renderNode;
    DrmDeviceNumber primaryNode;

    constexpr bool hasUuid() const {
        return std::any_of(uuid.begin(), uuid.end(), [](uint8_t byte) { return byte != 0; });
    }
};

enum class GpuIdentityMatch { Unverified, Conflicting, Uuid, RenderNode, PrimaryNode };

// Names/vendors are not device identity. Any comparable contradictory evidence
// rejects sharing, even if another identifier happens to match. Missing evidence
// permits a known UUID or the same DRM node to establish the pairing.
constexpr GpuIdentityMatch matchGpuDeviceIdentity(const GpuDeviceIdentity &a,
                                                const GpuDeviceIdentity &b) {
    const bool uuidKnown = a.hasUuid() && b.hasUuid();
    const bool renderKnown = a.renderNode.known() && b.renderNode.known();
    const bool primaryKnown = a.primaryNode.known() && b.primaryNode.known();
    if ((uuidKnown && a.uuid != b.uuid)
        || (renderKnown && a.renderNode != b.renderNode)
        || (primaryKnown && a.primaryNode != b.primaryNode)) {
        return GpuIdentityMatch::Conflicting;
    }
    if (uuidKnown) return GpuIdentityMatch::Uuid;
    if (renderKnown) return GpuIdentityMatch::RenderNode;
    if (primaryKnown) return GpuIdentityMatch::PrimaryNode;
    return GpuIdentityMatch::Unverified;
}

} // namespace luma
