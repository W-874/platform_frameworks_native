/*
 * Copyright 2025 The Android Open Source Project
 * Copyright 2025-2026 AxionOS
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define ATRACE_TAG ATRACE_TAG_GRAPHICS

// Algorithm and SkSL from AxionAOSP/android_axion_sdk@7f12002f4b24fb6f6cfd02b6b73a11f5e118b897 (ax_blur_native).
// Adapted to this branch's temporary-image and color-space contracts.

#include "GlassBlurFilter.h"

#include <SkColorSpace.h>
#include <SkAlphaType.h>
#include <SkBlendMode.h>
#include <SkCanvas.h>
#include <SkData.h>
#include <SkPaint.h>
#include <SkRuntimeEffect.h>
#include <SkShader.h>
#include <SkString.h>
#include <SkSurface.h>
#include <SkTileMode.h>
#include <SkSamplingOptions.h>
#include <utils/Trace.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace android {
namespace renderengine {
namespace skia {

const SkString kEffectSource_GlassBlurFilter_UpSampleEffect(
        "uniform shader child;\n"
        "uniform float4 in_offsets;\n"
        "half4 main(float2 xy) {\n"
        "    float2 d0 = in_offsets.xy;\n"
        "    float2 d1 = in_offsets.zw;\n"
        "    half3 c = child." "ev" "al(xy).rgb * half(4.0);\n"
        "    c += child." "ev" "al(xy + d0).rgb;\n"
        "    c += child." "ev" "al(xy - d0).rgb;\n"
        "    c += child." "ev" "al(xy + d1).rgb;\n"
        "    c += child." "ev" "al(xy - d1).rgb;\n"
        "    return half4(c * half(0.125), half(1.0));\n"
        "}");

const SkString kEffectSource_GlassBlurFilter_FinalUpSampleEffect(
        "uniform shader child;\n"
        "uniform float4 in_offsets;\n"
        "uniform float4 in_colorCurve;\n"
        "half4 main(float2 xy) {\n"
        "    float2 d0 = in_offsets.xy;\n"
        "    float2 d1 = in_offsets.zw;\n"
        "    half3 c = child." "ev" "al(xy).rgb * half(4.0);\n"
        "    c += child." "ev" "al(xy + d0).rgb;\n"
        "    c += child." "ev" "al(xy - d0).rgb;\n"
        "    c += child." "ev" "al(xy + d1).rgb;\n"
        "    c += child." "ev" "al(xy - d1).rgb;\n"
        "    c *= half(0.125);\n"
        "    half luma = dot(c, half3(0.2126, 0.7152, 0.0722));\n"
        "    c = clamp(c + half(in_colorCurve.x) * (c - half3(luma)), half(0.0), half(1.0));\n"
        "    half3 t = clamp((c - half(in_colorCurve.y)) * half(in_colorCurve.z), half(0.0), half(1.0));\n"
        "    half3 curved = t * t * (half(3.0) - half(2.0) * t);\n"
        "    half curveWeight = clamp(half(in_colorCurve.x) * half(4.0), half(0.0), half(1.0));\n"
        "    t = mix(t, curved, curveWeight);\n"
        "    half minY = half(in_colorCurve.x) * half(0.54);\n"
        "    c = minY + t * half(in_colorCurve.w);\n"
        "    return half4(c, half(1.0));\n"
        "}");

GlassBlurFilter::GlassBlurFilter(RuntimeEffectManager& effectManager)
      : BlurFilter(effectManager, kDefaultCrossFadeRadius) {
    mHalfResDownSampleBlurEffect =
            effectManager.mKnownEffects[kKawaseBlurDualFilterV2_HalfResDownSampleBlurEffect];
    mUpSampleBlurEffect = effectManager.mKnownEffects[kGlassBlurFilter_UpSampleEffect];
    mRotatedUpSampleBlurEffect = effectManager.mKnownEffects[kGlassBlurFilter_FinalUpSampleEffect];

    struct FinalUniforms {
        float offsets[4];
        float colorCurve[4];
    };

    for (size_t r = 0; r <= kMaxCachedRadius; ++r) {
        const float scaledRadius = static_cast<float>(r) * kRadiusToScaledRadius;
        const float step = (scaledRadius < 1.0f)
                ? std::max(0.1f, scaledRadius)
                : std::min(kMaxStep, 1.0f + scaledRadius * 0.35f);
        const float axisOffsets[4] = {step, 0.0f, 0.0f, step};
        const float d = step * 0.70710678f;
        const float diagOffsets[4] = {d, d, d, -d};
        mPrecomputedUniformsAxis[r] = SkData::MakeWithCopy(axisOffsets, sizeof(axisOffsets));
        mPrecomputedUniformsDiag[r] = SkData::MakeWithCopy(diagOffsets, sizeof(diagOffsets));

        const float maxR = 120.0f;
        const float f = std::min(1.0f, static_cast<float>(r) / maxR);
        const float satBoost = 0.25f * f;
        const float minX = 0.0588f * f;
        const float invRangeX = 1.0f / std::max(0.001f, 1.0f - minX);
        const float minY = 0.135f * f;
        const float maxY = 1.0f - 0.315f * f;
        const float rangeY = maxY - minY;

        FinalUniforms fu;
        fu.offsets[0] = step;
        fu.offsets[1] = 0.0f;
        fu.offsets[2] = 0.0f;
        fu.offsets[3] = step;
        fu.colorCurve[0] = satBoost;
        fu.colorCurve[1] = minX;
        fu.colorCurve[2] = invRangeX;
        fu.colorCurve[3] = rangeY;
        mPrecomputedFinalUniforms[r] = SkData::MakeWithCopy(&fu, sizeof(fu));
    }
}

SkSize GlassBlurFilter::getOutputScale(const SkImage& image, const SkRect& blurRect) const {
    // The first pass fits the whole rectangle to tile-aligned dimensions, independently per axis.
    return {blurRect.width() / image.width(), blurRect.height() / image.height()};
}

sk_sp<SkSurface> GlassBlurFilter::obtainSurface(SkiaGpuContext* context, const SkImageInfo& info,
                                                int index, size_t slotOffset) const {
    if (index < 0 || index >= kMaxSurfaces || !context) {
        return nullptr;
    }

    auto& pool = mPools[index];
    size_t& count = mCounts[index];

    const size_t preferredIndex = slotOffset % kPoolCapacity;
    if (preferredIndex < count) {
        auto& slot = pool[preferredIndex];
        if (slot.surface && slot.context == context && slot.info == info) {
            slot.lastUsedFrame = mFrameCounter;
            return slot.surface;
        }
    }

    for (size_t i = 0; i < count; ++i) {
        auto& slot = pool[i];
        if (!slot.surface || slot.context != context) continue;
        if (slot.info == info && slot.lastUsedFrame < mFrameCounter) {
            slot.lastUsedFrame = mFrameCounter;
            return slot.surface;
        }
    }

    if (count < kPoolCapacity) {
        ATRACE_NAME("GlassBlurSurfaceCreate");
        sk_sp<SkSurface> surface = context->createRenderTarget(info);
        if (!surface) {
            return nullptr;
        }
        pool[count] = {info, context, surface, mFrameCounter};
        ++count;
        return surface;
    }

    size_t lruIndex = 0;
    uint64_t oldest = pool[0].lastUsedFrame;
    for (size_t i = 1; i < count; ++i) {
        if (pool[i].lastUsedFrame < oldest) {
            oldest = pool[i].lastUsedFrame;
            lruIndex = i;
        }
    }

    if (pool[lruIndex].info == info && pool[lruIndex].surface && pool[lruIndex].context == context) {
        pool[lruIndex].lastUsedFrame = mFrameCounter;
        return pool[lruIndex].surface;
    }

    ATRACE_NAME("GlassBlurSurfaceCreate");
    sk_sp<SkSurface> surface = context->createRenderTarget(info);
    if (!surface) {
        return nullptr;
    }
    pool[lruIndex] = {info, context, surface, mFrameCounter};
    return surface;
}

static const SkSamplingOptions kLinearSampling(SkFilterMode::kLinear, SkMipmapMode::kNone);
static const SkMatrix kDownscaleMatrix = SkMatrix::Scale(0.5f, 0.5f);
static const SkMatrix kUpscaleMatrix = SkMatrix::Scale(2.0f, 2.0f);

bool GlassBlurFilter::blurInto(const sk_sp<SkSurface>& drawSurface,
                                sk_sp<SkShader> input,
                                const sk_sp<const SkData>& uniforms,
                                const float alpha,
                                const sk_sp<SkRuntimeEffect>& blurEffect) const {
    if (!input) return false;
    sk_sp<SkShader> children[1] = {std::move(input)};
    sk_sp<SkShader> shader = blurEffect->makeShader(uniforms, children, 1);
    if (!shader) return false;
    SkPaint paint;
    paint.setShader(std::move(shader));
    SkCanvas* canvas = drawSurface->getCanvas();
    if (alpha != 1.0f) {
        paint.setAlphaf(alpha);
        paint.setBlendMode(SkBlendMode::kSrcOver);
    } else {
        paint.setBlendMode(SkBlendMode::kSrc);
        canvas->discard();
    }
    canvas->drawPaint(paint);
    return true;
}

sk_sp<SkImage> GlassBlurFilter::generateTemporaryImage(SkiaGpuContext* context,
                                                       const DisplaySettings&,
                                                       uint32_t blurRadius, sk_sp<SkImage> input,
                                                       const SkRect& blurRect) const {
    if (!context || !input || blurRadius == 0 || blurRect.isEmpty()) {
        return nullptr;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto elapsedUs =
            std::chrono::duration_cast<std::chrono::microseconds>(now - mLastCallTime).count();
    mLastCallTime = now;

    if (elapsedUs > kInterFrameThresholdUs) {
        ++mFrameCounter;
        mLayerInFrameIndex = 0;
    } else {
        ++mLayerInFrameIndex;
    }

    const float scaledRadius = blurRadius * kRadiusToScaledRadius;

    SkIRect targetBlurRect;
    blurRect.roundOut(&targetBlurRect);

    const int rawW0 = std::max(1, static_cast<int>(std::round(targetBlurRect.width() * kDefaultScale)));
    const int rawH0 = std::max(1, static_cast<int>(std::round(targetBlurRect.height() * kDefaultScale)));
    const int w0 = std::max(32, (rawW0 + 31) & ~31);
    const int h0 = std::max(32, (rawH0 + 31) & ~31);

    int maxPasses = kMaxSurfaces - 1;
    while (maxPasses > 1 && ((w0 >> maxPasses) < 16 || (h0 >> maxPasses) < 16)) {
        --maxPasses;
    }

    const float filterDepth = std::min(static_cast<float>(maxPasses), std::max(1.0f, scaledRadius / 2.7f));
    const int filterPasses = std::min(maxPasses, static_cast<int>(ceilf(filterDepth)));

    // Axion's SDR color curve clips to [0, 1]. Keep the compositor's high-precision and
    // non-sRGB surfaces in their original color space and use the ungraded upsample there.
    const auto& inputInfo = input->imageInfo();
    const bool applySdrCurve = inputInfo.colorType() != kRGBA_F16_SkColorType &&
            (!inputInfo.colorSpace() || inputInfo.colorSpace()->isSRGB());

    auto makeSurface = [&](int index) -> sk_sp<SkSurface> {
        const int newW = w0 >> index;
        const int newH = h0 >> index;
        SkImageInfo info = inputInfo.makeWH(newW, newH).makeAlphaType(kOpaque_SkAlphaType);
        return obtainSurface(context, info, index, mLayerInFrameIndex);
    };

    std::array<sk_sp<SkSurface>, kMaxSurfaces> surfaces = {};
    for (int i = 0; i <= filterPasses; i++) {
        surfaces[i] = makeSurface(i);
        if (!surfaces[i]) {
            return nullptr;
        }
    }

    {
        SkPaint paint;
        paint.setBlendMode(SkBlendMode::kSrc);
        SkCanvas* canvas = surfaces[0]->getCanvas();
        canvas->discard();
        canvas->drawImageRect(input, blurRect,
                              SkRect::MakeIWH(w0, h0),
                              kLinearSampling, &paint,
                              SkCanvas::SrcRectConstraint::kStrict_SrcRectConstraint);
    }

    for (int i = 0; i < filterPasses; i++) {
        sk_sp<SkImage> tempImg = surfaces[i]->makeTemporaryImage();
        if (!tempImg) {
            return nullptr;
        }
        if (!blurInto(surfaces[i + 1],
                 tempImg->makeShader(SkTileMode::kClamp, SkTileMode::kClamp,
                                     kLinearSampling, kDownscaleMatrix),
                 nullptr, 1.0f, mHalfResDownSampleBlurEffect)) {
            return nullptr;
        }
    }

    const size_t uIndex = std::min(static_cast<size_t>(blurRadius), kMaxCachedRadius);
    const auto& uAxis = mPrecomputedUniformsAxis[uIndex];
    const auto& uDiag = mPrecomputedUniformsDiag[uIndex];
    const auto& uFinal = mPrecomputedFinalUniforms[uIndex];

    for (int i = filterPasses - 1; i >= 0; i--) {
        sk_sp<SkImage> tempImg = surfaces[i + 1]->makeTemporaryImage();
        if (!tempImg) return nullptr;
        const float alpha = std::min(1.0f, filterDepth - i);
        if (i == 0 && applySdrCurve) {
            if (!blurInto(surfaces[0],
                     tempImg->makeShader(SkTileMode::kClamp, SkTileMode::kClamp,
                                         kLinearSampling, kUpscaleMatrix),
                     uFinal, alpha, mRotatedUpSampleBlurEffect)) {
                return nullptr;
            }
        } else {
            const auto& u = (i % 2 == 0) ? uAxis : uDiag;
            if (!blurInto(surfaces[i],
                     tempImg->makeShader(SkTileMode::kClamp, SkTileMode::kClamp,
                                         kLinearSampling, kUpscaleMatrix),
                     u, alpha, mUpSampleBlurEffect)) {
                return nullptr;
            }
        }
    }

    return surfaces[0]->makeTemporaryImage();
}

} // namespace skia
} // namespace renderengine
} // namespace android
