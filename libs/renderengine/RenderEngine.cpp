/*
 * Copyright 2013 The Android Open Source Project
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

#include <renderengine/RenderEngine.h>

#include "renderengine/ExternalTexture.h"
#include "skia/Cache.h"
#include "skia/GaneshVkRenderEngine.h"
#include "skia/GraphiteVkRenderEngine.h"
#include "skia/SkiaGLRenderEngine.h"
#include "threaded/RenderEngineThreaded.h"
#include "ui/GraphicTypes.h"

#include <com_android_graphics_surfaceflinger_flags.h>
#include <cutils/properties.h>
#include <ftl/enum.h>
#include <log/log.h>

namespace android {
namespace renderengine {

// TODO: b/341728634 - Don't compile Ganesh unless requested once Graphite is the stable default.
std::unique_ptr<RenderEngine> RenderEngine::create(const RenderEngineCreationArgs& args) {

    ALOGD("%sRenderEngine with Skia%s Backend (%s)",
          args.threaded == Threaded::Yes ? "Threaded " : "",
          ftl::enum_string(args.graphicsApi).c_str(), ftl::enum_string(args.skiaBackend).c_str());

    threaded::CreateInstanceFactory createInstanceFactory = [args]() -> std::unique_ptr<RenderEngine> {
        auto selected = args;
        if (selected.graphicsApi == GraphicsApi::Vk && canSupport(GraphicsApi::Vk)) {
            if (selected.skiaBackend == SkiaBackend::Graphite) {
                skia::Cache::initializeGraphiteDiskCache();
                if (auto engine = skia::GraphiteVkRenderEngine::create(selected)) {
                    return engine;
                }
                ALOGW("Graphite Vulkan unavailable, trying Ganesh Vulkan");
            }

            selected.skiaBackend = SkiaBackend::Ganesh;
            skia::Cache::initializeGaneshDiskCache();
            if (auto engine = skia::GaneshVkRenderEngine::create(selected)) {
                return engine;
            }
        }

        if (selected.graphicsApi == GraphicsApi::Vk) {
            ALOGW("Vulkan RenderEngine unavailable, using Ganesh GL");
            teardown(GraphicsApi::Vk);
        }
        selected.graphicsApi = GraphicsApi::GL;
        selected.skiaBackend = SkiaBackend::Ganesh;
        skia::Cache::initializeGaneshDiskCache();
        return skia::SkiaGLRenderEngine::create(selected);
    };

    if (args.threaded != Threaded::Yes) {
        ALOGE("Non-threaded RenderEngine not supported, please update or "
              "remove " PROPERTY_DEBUG_RENDERENGINE_BACKEND " to use a supported backend");
    }

    return renderengine::threaded::RenderEngineThreaded::create(createInstanceFactory);
}

RenderEngine::~RenderEngine() = default;

void RenderEngine::validateInputBufferUsage(const sp<GraphicBuffer>& buffer) {
    LOG_ALWAYS_FATAL_IF(!(buffer->getUsage() & GraphicBuffer::USAGE_HW_TEXTURE),
                        "input buffer not gpu readable");
}

void RenderEngine::validateOutputBufferUsage(const sp<GraphicBuffer>& buffer) {
    LOG_ALWAYS_FATAL_IF(!(buffer->getUsage() & GraphicBuffer::USAGE_HW_RENDER),
                        "output buffer not gpu writeable");
}

ftl::Future<FenceResult> RenderEngine::drawLayers(const DisplaySettings& display,
                                                  const std::vector<LayerSettings>& layers,
                                                  const std::shared_ptr<ExternalTexture>& buffer,
                                                  base::unique_fd&& bufferFence) {
    const auto resultPromise = std::make_shared<std::promise<FenceResult>>();
    std::future<FenceResult> resultFuture = resultPromise->get_future();
    updateProtectedContext(layers, {buffer.get()});
    drawLayersInternal(std::move(resultPromise), display, layers, buffer, std::move(bufferFence));
    return resultFuture;
}

ftl::Future<FenceResult> RenderEngine::tonemapAndDrawGainmap(
        const std::shared_ptr<ExternalTexture>& hdr, base::borrowed_fd&& hdrFence,
        float hdrSdrRatio, ui::Dataspace dataspace, const std::shared_ptr<ExternalTexture>& sdr,
        const std::shared_ptr<ExternalTexture>& gainmap) {
    const auto resultPromise = std::make_shared<std::promise<FenceResult>>();
    std::future<FenceResult> resultFuture = resultPromise->get_future();
    updateProtectedContext({}, {sdr.get(), hdr.get(), gainmap.get()});
    tonemapAndDrawGainmapInternal(std::move(resultPromise), hdr, std::move(hdrFence), hdrSdrRatio,
                                  dataspace, sdr, gainmap);
    return resultFuture;
}

void RenderEngine::updateProtectedContext(const std::vector<LayerSettings>& layers,
                                          vector<const ExternalTexture*> buffers) {
    const bool needsProtectedContext =
            std::any_of(layers.begin(), layers.end(),
                        [](const LayerSettings& layer) {
                            const std::shared_ptr<ExternalTexture>& buffer =
                                    layer.source.buffer.buffer;
                            return buffer && (buffer->getUsage() & GRALLOC_USAGE_PROTECTED);
                        }) ||
            std::any_of(buffers.begin(), buffers.end(), [](const ExternalTexture* buffer) {
                return buffer && (buffer->getUsage() & GRALLOC_USAGE_PROTECTED);
            });
    useProtectedContext(needsProtectedContext);
}

} // namespace renderengine
} // namespace android
