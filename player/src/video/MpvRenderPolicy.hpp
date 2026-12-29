#pragma once

namespace luma {

// Stock libmpv's separable scaler packs taps into RGBA LUT rows without
// initializing unused channels. Linear texture sampling can propagate NaN
// padding even at a texel center. Polar EWA uses a scalar radial LUT, avoiding
// that dependency while retaining high-quality, antialiased scaling. This is
// an embedded vo_gpu policy; external gpu-next has a different implementation.
inline constexpr char kEmbeddedScalingKernel[] = "ewa_lanczos";

} // namespace luma
