#pragma once

namespace luma {

// Stock libmpv (mpv 0.37) packs separable scaler taps into 4-channel RGBA16F
// LUT rows without zero-initializing unused padding channels, which can become
// NaN under MALLOC_PERTURB_=1 on software GL / llvmpipe.
//
// Meanwhile, running polar ewa_lanczos (or any multi-pass LUT filter) on
// cscale/dscale forces full-source-resolution (7680x4320 on 8K) intermediate
// FBO passes and O(ratio^2) downscale texel reads, saturating desktop GPUs.
//
// Policy for embedded vo_gpu:
// - scale  : ewa_lanczos (scalar radial LUT -> no RGBA padding, fixed radius on upscale)
// - cscale : bilinear (hardware GL_LINEAR -> 0 LUT padding, no full-res 8K FBO pass)
// - dscale : bilinear with correct-downscaling=no (hardware GL_LINEAR -> 0 LUT padding,
//            O(1) cost on 4K/8K downscaling; high-quality neural chroma/luma shaders
//            override via glsl-shaders when selected)
// External gpu-next and native libplacebo use their own Vulkan pipelines.
inline constexpr char kEmbeddedScalingKernel[] = "ewa_lanczos";
inline constexpr char kEmbeddedChromaScalingKernel[] = "bilinear";
inline constexpr char kEmbeddedDownscalingKernel[] = "bilinear";

} // namespace luma
