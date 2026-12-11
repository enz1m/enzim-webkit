/*
 * Copyright (C) 2024, 2025 Igalia S.L.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "ImageBufferSkiaAcceleratedBackend.h"

#if USE(SKIA)
#include "FontRenderOptions.h"
#include "GLContext.h"
#include "GLFence.h"
#include "GraphicsContextSkia.h"
#include "IntRect.h"
#include "NativeImage.h"
#include "PixelBuffer.h"
#include "PixelBufferConversion.h"
#include "PlatformDisplay.h"
#include "ProcessCapabilities.h"
#include "SkiaCanvasPolicy.h"
#include "SkiaRecordingResult.h"
#include "SkiaUtilities.h"
#include <atomic>
#include <wtf/DataLog.h>
#include <wtf/Function.h>
#include <wtf/SetForScope.h>
#include <wtf/text/StringView.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkPixmap.h>
#include <skia/core/SkShader.h>
#include <skia/gpu/ganesh/GrBackendSurface.h>
#include <skia/gpu/ganesh/SkSurfaceGanesh.h>
#include <skia/private/chromium/GrSurfaceCharacterization.h>
#include <skia/utils/SkNWayCanvas.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <wtf/TZoneMallocInlines.h>

#if USE(COORDINATED_GRAPHICS)
#if USE(TEXTURE_MAPPER)
#include "CoordinatedPlatformLayerBufferNativeImage.h"
#else
#include "CoordinatedPlatformLayerBufferSkiaImage.h"
#endif
#include "GraphicsLayerContentsDisplayDelegateCoordinated.h"
#endif

#if USE(COORDINATED_GRAPHICS) && !USE(TEXTURE_MAPPER) && USE(GBM)
#include "BitmapTexture.h"
#include "CoordinatedPlatformLayerBufferDMABuf.h"
#include "DMABufBuffer.h"
#include "DRMDeviceManager.h"
#include "GBMDevice.h"
#include "GBMVersioning.h"
#include <drm_fourcc.h>
#include <poll.h>
#include <wtf/MainThread.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPaint.h>
#include <skia/gpu/ganesh/gl/GrGLBackendSurface.h>
#include <skia/gpu/ganesh/gl/GrGLTypes.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#if USE(LIBEPOXY)
#include <epoxy/gl.h>
#else
#include <GLES3/gl3.h>
#endif
#endif

namespace WebCore {

#if USE(COORDINATED_GRAPHICS) && !USE(TEXTURE_MAPPER) && USE(GBM)
// A web process that composites in the GPU process has no compositor of its
// own to draw a canvas texture. The canvas keeps drawing into its texture, and
// each displayed frame is copied on the GPU into a DMA-BUF the GPU process
// imports. A buffer is reused once the layer no longer holds it, after the
// GPU process has finished reading it.
class CanvasDMABufSwapchain {
    WTF_MAKE_TZONE_ALLOCATED(CanvasDMABufSwapchain);
    WTF_MAKE_NONCOPYABLE(CanvasDMABufSwapchain);
public:
    static bool isSupported();

    CanvasDMABufSwapchain() = default;

    std::unique_ptr<CoordinatedPlatformLayerBuffer> present(GrDirectContext&, SkSurface& source);

private:
    struct Buffer {
        // The DMA-BUF given to the layer; another reference means it is shown.
        RefPtr<DMABufBuffer> exported;
        RefPtr<BitmapTexture> texture;
        sk_sp<SkSurface> surface;
    };

    Buffer* acquire(GrDirectContext&, const SkImageInfo&);
    static std::optional<Buffer> allocate(GrDirectContext&, const SkImageInfo&);

    static constexpr size_t maximumBufferCount = 3;
    Vector<Buffer, maximumBufferCount> m_buffers;
};

WTF_MAKE_TZONE_ALLOCATED_IMPL(CanvasDMABufSwapchain);

bool CanvasDMABufSwapchain::isSupported()
{
    if (!isMainThread())
        return false;

    static const bool supported = [] {
        const char* disable = getenv("WEBKIT_CANVAS_DISABLE_GBM");
        if (disable && *disable != '0')
            return false;
        auto& display = PlatformDisplay::sharedDisplay();
        if (display.type() != PlatformDisplay::Type::GBM)
            return false;
        const auto& extensions = display.eglExtensions();
        if (!extensions.KHR_image_base || !extensions.EXT_image_dma_buf_import)
            return false;
        return !!DRMDeviceManager::singleton().mainGBMDevice(DRMDeviceManager::NodeType::Render);
    }();
    return supported;
}

auto CanvasDMABufSwapchain::allocate(GrDirectContext& grContext, const SkImageInfo& info) -> std::optional<Buffer>
{
    auto device = DRMDeviceManager::singleton().mainGBMDevice(DRMDeviceManager::NodeType::Render);
    if (!device)
        return std::nullopt;

    // RGBA in memory, as the canvas texture.
    const uint32_t fourcc = DRM_FORMAT_ABGR8888;
    Vector<uint64_t, 1> modifiers;
    for (const auto& format : PlatformDisplay::sharedDisplay().bufferFormats()) {
        if (format.fourcc.value == fourcc) {
            modifiers = format.modifiers;
            break;
        }
    }
    auto enableModifiers = modifiers.isEmpty() || (modifiers.size() == 1 && modifiers[0] == DRM_FORMAT_MOD_INVALID)
        ? DMABufBufferAttributes::EnableModifiers::No : DMABufBufferAttributes::EnableModifiers::Yes;

    struct gbm_bo* bo = nullptr;
    if (enableModifiers == DMABufBufferAttributes::EnableModifiers::Yes)
        bo = gbm_bo_create_with_modifiers2(device->device(), info.width(), info.height(), fourcc, modifiers.span().data(), modifiers.size(), GBM_BO_USE_RENDERING);
    if (!bo) {
        enableModifiers = DMABufBufferAttributes::EnableModifiers::No;
        bo = gbm_bo_create(device->device(), info.width(), info.height(), fourcc, GBM_BO_USE_RENDERING);
    }
    if (!bo)
        return std::nullopt;

    auto attributes = DMABufBufferAttributes::fromGBMBufferObject(bo, enableModifiers);
    gbm_bo_destroy(bo);
    if (!attributes)
        return std::nullopt;

    auto& display = PlatformDisplay::sharedDisplay();
    auto image = DMABufBuffer::createEGLImage(display.glDisplay(), *attributes);
    if (!image)
        return std::nullopt;
    Ref texture = BitmapTexture::create(image, { info.width(), info.height() });
    display.destroyEGLImage(image);
    // Creating the texture changed GL state behind Skia.
    grContext.resetContext();

    GrGLTextureInfo textureInfo;
    textureInfo.fTarget = GL_TEXTURE_2D;
    textureInfo.fID = texture->id();
    textureInfo.fFormat = GL_RGBA8;
    auto backendTexture = GrBackendTextures::MakeGL(info.width(), info.height(), skgpu::Mipmapped::kNo, textureInfo);
    SkSurfaceProps properties;
    // The GPU process imports the buffer as sRGB, so the copy converts canvases in other color spaces.
    auto surface = SkSurfaces::WrapBackendTexture(&grContext, backendTexture, kTopLeft_GrSurfaceOrigin, 0, kRGBA_8888_SkColorType, SkColorSpace::MakeSRGB(), &properties);
    if (!surface)
        return std::nullopt;

    return Buffer { DMABufBuffer::create(WTF::move(*attributes)), WTF::move(texture), WTF::move(surface) };
}

auto CanvasDMABufSwapchain::acquire(GrDirectContext& grContext, const SkImageInfo& info) -> Buffer*
{
    for (auto& buffer : m_buffers) {
        if (!buffer.exported->hasOneRef())
            continue;
        // The copy into the buffer waits on the GPU for the last frame that
        // showed it, unless that frame has already finished, as it usually has.
        if (auto releaseFence = buffer.exported->takeReleaseFence()) {
            struct pollfd descriptor { releaseFence.value(), POLLIN, 0 };
            if (poll(&descriptor, 1, 0) != 1) {
                if (auto fence = GLFence::importFD(PlatformDisplay::sharedDisplay().glDisplay(), WTF::move(releaseFence)))
                    fence->serverWait();
            }
        }
        return &buffer;
    }
    if (m_buffers.size() == maximumBufferCount)
        return nullptr;
    auto buffer = allocate(grContext, info);
    if (!buffer)
        return nullptr;
    m_buffers.append(WTF::move(*buffer));
    return &m_buffers.last();
}

std::unique_ptr<CoordinatedPlatformLayerBuffer> CanvasDMABufSwapchain::present(GrDirectContext& grContext, SkSurface& source)
{
    auto info = source.imageInfo();
    auto* buffer = acquire(grContext, info);
    if (!buffer)
        return nullptr;

    // The snapshot is released before the canvas draws again, so the copy
    // does not make Skia duplicate the canvas texture.
    {
        auto snapshot = source.makeImageSnapshot();
        if (!snapshot)
            return nullptr;
        SkPaint paint;
        paint.setBlendMode(SkBlendMode::kSrc);
        buffer->surface->getCanvas()->drawImage(snapshot, 0, 0, SkSamplingOptions(), &paint);
    }
    // The GPU process waits for an exported fence; any other fence makes this thread wait for the copy.
    grContext.flush(buffer->surface.get());
    grContext.submit(GrSyncCpu::kNo);
    auto fence = GLFence::createExportable(PlatformDisplay::sharedDisplay().glDisplay());
    if (!fence)
        fence = SkiaUtilities::flushAndSubmitSurfaceWithFence(&grContext, buffer->surface.get());
    auto alphaMode = info.isOpaque() ? CoordinatedPlatformLayerBuffer::AlphaMode::Opaque : CoordinatedPlatformLayerBuffer::AlphaMode::Premultiplied;
    return CoordinatedPlatformLayerBufferDMABuf::create(Ref { *buffer->exported }, alphaMode, CoordinatedPlatformLayerBuffer::Origin::TopLeft, WTF::move(fence), nullptr);
}
#endif

// GraphicsContextSkia retains this canvas reference across recording/surface target changes.
class SkiaSwitchableCanvas final : public SkNWayCanvas {
WTF_MAKE_TZONE_ALLOCATED(SkiaSwitchableCanvas);
public:
    explicit SkiaSwitchableCanvas(const IntSize& size)
        : SkNWayCanvas(size.width(), size.height())
    {
    }

    void switchToCanvas(SkCanvas* canvas)
    {
        SkNWayCanvas::removeAll();
        if (canvas)
            SkNWayCanvas::addCanvas(canvas);
    }
#if PLATFORM(WPE)
    void setFullClearHandler(Function<void()>&& handler)
    {
        m_fullClearHandler = WTF::move(handler);
    }

private:
    void onDrawRect(const SkRect& rect, const SkPaint& paint) final
    {
        // CanvasRenderingContext2DBase retains one initial save for reset().
        if (m_fullClearHandler && paint.getBlendMode_or(SkBlendMode::kSrcOver) == SkBlendMode::kClear
            && paint.getStyle() == SkPaint::kFill_Style && !paint.getImageFilter()
            && !paint.getMaskFilter() && !paint.getColorFilter() && getSaveCount() <= 2
            && !m_baseHasClip && isClipRect() && rect.isFinite()
            && getTotalMatrix().isFinite() && getTotalMatrix().rectStaysRect()) {
            auto dimensions = getBaseLayerSize();
            auto bounds = SkRect::MakeIWH(dimensions.width(), dimensions.height());
            SkIRect clip;
            SkRect cleared;
            getTotalMatrix().mapRect(&cleared, rect);
            if (cleared.isFinite() && getDeviceClipBounds(&clip)
                && SkRect::Make(clip).contains(bounds) && cleared.contains(bounds))
                m_fullClearHandler();
        }
        SkNWayCanvas::onDrawRect(rect, paint);
    }

    void noteClip()
    {
        if (getSaveCount() <= 2)
            m_baseHasClip = true;
    }

    void onClipRect(const SkRect& rect, SkClipOp op, ClipEdgeStyle edge) final
    {
        noteClip();
        SkNWayCanvas::onClipRect(rect, op, edge);
    }

    void onClipRRect(const SkRRect& rect, SkClipOp op, ClipEdgeStyle edge) final
    {
        noteClip();
        SkNWayCanvas::onClipRRect(rect, op, edge);
    }

    void onClipPath(const SkPath& path, SkClipOp op, ClipEdgeStyle edge) final
    {
        noteClip();
        SkNWayCanvas::onClipPath(path, op, edge);
    }

    void onClipShader(sk_sp<SkShader> shader, SkClipOp op) final
    {
        noteClip();
        SkNWayCanvas::onClipShader(WTF::move(shader), op);
    }

    void onClipRegion(const SkRegion& region, SkClipOp op) final
    {
        noteClip();
        SkNWayCanvas::onClipRegion(region, op);
    }

    Function<void()> m_fullClearHandler;
    // Integer device clip bounds do not prove full coverage for fractional antialiased clips.
    bool m_baseHasClip { false };
#endif

};

WTF_MAKE_TZONE_ALLOCATED_IMPL(ImageBufferSkiaAcceleratedBackend);

static inline bool shouldEnableDynamicMSAA()
{
    static std::once_flag onceFlag;
    static bool enableDynamicMSAA = false;
    std::call_once(onceFlag, [] {
        if (const char* enableDynamicMSAAEnv = getenv("WEBKIT_SKIA_ENABLE_DYNAMIC_MSAA")) {
            enableDynamicMSAA = *enableDynamicMSAAEnv != '0';
            return;
        }

        enableDynamicMSAA = defaultEnableDynamicCanvasMSAA();
    });
    return enableDynamicMSAA;
}

static bool shouldUseAnalyticCanvasAA()
{
    static const bool enabled = [] {
        if (const char* value = getenv("WPE_CANVAS_ANALYTIC_AA"))
            return *value != '0';
#if PLATFORM(WPE)
        if (const char* sampleCount = getenv("WEBKIT_SKIA_MSAA_SAMPLE_COUNT"); sampleCount && *sampleCount)
            return false;
        if (getenv("WEBKIT_SKIA_ENABLE_DYNAMIC_MSAA"))
            return false;
        return defaultEnableDynamicCanvasMSAA();
#else
        return false;
#endif
    }();
    return enabled;
}

std::unique_ptr<ImageBufferSkiaAcceleratedBackend> ImageBufferSkiaAcceleratedBackend::create(const ImageBufferParameters& parameters, const ImageBufferCreationContext& creationContext)
{
    IntSize backendSize = calculateSafeBackendSize(parameters);
    if (backendSize.isEmpty())
        return nullptr;

    // We always want to accelerate the canvas when Accelerated2DCanvas setting is true, even if skia CPU is enabled.
    if (parameters.purpose != RenderingPurpose::Canvas && !ProcessCapabilities::canUseAcceleratedBuffers())
        return nullptr;

    if (ProcessCapabilities::compositesInGPUProcess()) {
#if USE(COORDINATED_GRAPHICS) && !USE(TEXTURE_MAPPER) && USE(GBM)
        // A canvas is drawn with the GPU only when its frames can reach the
        // GPU process as DMA-BUFs; other buffers stay on the CPU.
        if (parameters.purpose != RenderingPurpose::Canvas || !CanvasDMABufSwapchain::isSupported())
            return nullptr;
#else
        return nullptr;
#endif
    }

#if !PLATFORM(WIN)
    if (!PlatformDisplay::sharedDisplayIfExists())
        return nullptr;
#endif

    auto* glContext = PlatformDisplay::sharedDisplay().skiaGLContext();
    if (!glContext || !glContext->makeContextCurrent())
        return nullptr;

    auto* grContext = PlatformDisplay::sharedDisplay().skiaGrContext();
    RELEASE_ASSERT(grContext);

    auto imageInfo = SkImageInfo::Make(backendSize.width(), backendSize.height(), kRGBA_8888_SkColorType, kPremul_SkAlphaType, parameters.colorSpace.platformColorSpace());
    auto msaaSampleCount = PlatformDisplay::sharedDisplay().msaaSampleCount();
    uint32_t flags = 0;
    if (parameters.purpose == RenderingPurpose::Canvas && shouldUseAnalyticCanvasAA())
        msaaSampleCount = 0;
    else if (parameters.purpose == RenderingPurpose::Canvas && msaaSampleCount && shouldEnableDynamicMSAA()) {
        flags |= SkSurfaceProps::kDynamicMSAA_Flag;
        msaaSampleCount = 1;
    }
    SkSurfaceProps properties = FontRenderOptions::singleton().createSurfaceProps(flags);
    // A process that composites in the GPU process bounds its cache for the
    // scratch resources of canvas drawing; the canvases themselves live as
    // long as their elements, so they are not counted against it.
    auto budgeted = ProcessCapabilities::compositesInGPUProcess() ? skgpu::Budgeted::kNo : skgpu::Budgeted::kYes;
    auto surface = SkSurfaces::RenderTarget(grContext, budgeted, imageInfo, msaaSampleCount, kTopLeft_GrSurfaceOrigin, &properties);
    if (!surface || !surface->getCanvas())
        return nullptr;

    static const bool trace = StringView::fromLatin1(getenv("WPE_SKIA_CANVAS_MSAA_TRACE")) == "1"_s;
    static thread_local unsigned traceBudget = 32;
    if (trace && traceBudget && parameters.purpose == RenderingPurpose::Canvas) {
        --traceBudget;
        dataLogLn("WPE_SKIA_CANVAS_MSAA dynamic=", !!(surface->props().flags() & SkSurfaceProps::kDynamicMSAA_Flag), " samples=", msaaSampleCount);
    }
    return create(parameters, creationContext, WTF::move(surface));
}

std::unique_ptr<ImageBufferSkiaAcceleratedBackend> ImageBufferSkiaAcceleratedBackend::create(const ImageBufferParameters& parameters, const ImageBufferCreationContext&, sk_sp<SkSurface>&& surface)
{
    ASSERT(surface);
    ASSERT(surface->getCanvas());
    return std::unique_ptr<ImageBufferSkiaAcceleratedBackend>(new ImageBufferSkiaAcceleratedBackend(parameters, WTF::move(surface)));
}

ImageBufferSkiaAcceleratedBackend::ImageBufferSkiaAcceleratedBackend(const ImageBufferParameters& parameters, sk_sp<SkSurface>&& surface)
    : ImageBufferSkiaSurfaceBackend(parameters, WTF::move(surface), RenderingMode::Accelerated)
{
#if USE(COORDINATED_GRAPHICS)
    // Use a content layer for canvas.
    if (parameters.purpose == RenderingPurpose::Canvas)
        lazyInitialize(m_layerContentsDisplayDelegate, GraphicsLayerContentsDisplayDelegateCoordinated::create());
#endif
#if USE(COORDINATED_GRAPHICS) && !USE(TEXTURE_MAPPER) && USE(GBM)
    if (parameters.purpose == RenderingPurpose::Canvas && ProcessCapabilities::compositesInGPUProcess())
        m_dmabufSwapchain = makeUnique<CanvasDMABufSwapchain>();
#endif
}

ImageBufferSkiaAcceleratedBackend::~ImageBufferSkiaAcceleratedBackend()
{
    PlatformDisplay::makeSkiaGLContextCurrentIfExists();

    // Unwind the surface context's save/restore stack before destruction
    if (m_canvasRecordingContext)
        m_canvasRecordingContext->unwindStateStack();
}

GraphicsContext& ImageBufferSkiaAcceleratedBackend::context()
{
    if (purpose() != RenderingPurpose::Canvas)
        return ImageBufferSkiaSurfaceBackend::context();

    ensureCanvasRecordingContext();
    return *m_canvasRecordingContext;
}

GrDirectContext* ImageBufferSkiaAcceleratedBackend::grContext() const
{
    auto* recordingContext = m_surface->recordingContext();
    return recordingContext ? recordingContext->asDirectContext() : nullptr;
}

void ImageBufferSkiaAcceleratedBackend::ensureCanvasRecordingContext()
{
    if (m_canvasRecordingContext)
        return;

    // Create a switchable canvas that will delegate to either recording or surface canvas.
    // GraphicsContextSkia holds a reference to this canvas, which never changes - only the
    // target canvas it delegates to changes.
    lazyInitialize(m_switchableCanvas, makeUnique<SkiaSwitchableCanvas>(size()));

    auto* recordingCanvas = m_pictureRecorder.beginRecording(size().width(), size().height());
    m_switchableCanvas->switchToCanvas(recordingCanvas);

    lazyInitialize(m_canvasRecordingContext, makeUnique<GraphicsContextSkia>(static_cast<SkCanvas&>(*m_switchableCanvas), RenderingMode::Accelerated, RenderingPurpose::Canvas));
    m_canvasRecordingContext->applyDeviceScaleFactor(resolutionScale());
    m_canvasRecordingContext->beginRecording(GraphicsContextSkia::RecordingMode::Canvas);
    m_hasActiveRecording = true;

#if PLATFORM(WPE)
    static const bool discardFullClears = [] {
        if (const char* value = getenv("WPE_CANVAS_FULL_CLEAR_DISCARD"))
            return *value != '0';
        return true;
    }();
    if (discardFullClears) {
        m_switchableCanvas->setFullClearHandler([this] {
            if (!m_hasActiveRecording || m_canvasRecordingContext->isInTransparencyLayer())
                return;
            m_switchableCanvas->switchToCanvas(nullptr);
            {
                auto discarded = m_pictureRecorder.finishRecordingAsPicture();
                static const bool trace = StringView::fromLatin1(getenv("WPE_CANVAS_FULL_CLEAR_TRACE")) == "1"_s;
                static thread_local unsigned traceBudget = 32;
                if (trace && traceBudget) {
                    --traceBudget;
                    dataLogLn("WPE canvas full clear discarded ops=", discarded->approximateOpCount());
                }
            }
            auto* recordingCanvas = m_pictureRecorder.beginRecording(size().width(), size().height());
            m_switchableCanvas->switchToCanvas(recordingCanvas);
            m_canvasRecordingContext->replayStateOnCanvas(*recordingCanvas);
        });
    }
#endif
}

void ImageBufferSkiaAcceleratedBackend::replayCanvasRecordingContextIfNeeded()
{
    if (!m_canvasRecordingContext || !m_hasActiveRecording)
        return;

    auto* grContext = this->grContext();
    if (!grContext)
        return;

    if (!PlatformDisplay::sharedDisplay().skiaGLContext()->makeContextCurrent())
        return;

    ASSERT(grContext == PlatformDisplay::sharedDisplay().skiaGrContext());

    IntRect recordRect(IntPoint(), size());
    auto recordingData = m_canvasRecordingContext->endRecording();
    auto picture = m_pictureRecorder.finishRecordingAsPicture();

    RefPtr<SkiaRecordingResult> recording = SkiaRecordingResult::create(WTF::move(picture), WTF::move(recordingData), recordRect, RenderingMode::Accelerated, false, 1.0);

    // Save the surface canvas save count before playback so we can undo any
    // unbalanced saves that the picture introduces.
    auto* surfaceCanvas = m_surface->getCanvas();
    auto surfaceSaveCount = surfaceCanvas->getSaveCount();

#if USE(TEXTURE_MAPPER)
    ASSERT(!recording->hasFences());
#endif
    recording->picture()->playback(surfaceCanvas);

    // Undo unbalanced saves from the picture playback on the surface canvas.
    surfaceCanvas->restoreToCount(surfaceSaveCount);

    // Switch the switchable canvas to target the surface canvas, then replay
    // state-replay state to bring the surface into the correct save/clip/CTM nesting.
    m_switchableCanvas->switchToCanvas(surfaceCanvas);
    m_canvasRecordingContext->replayStateOnCanvas(*surfaceCanvas);

    m_hasActiveRecording = false;
}

#if USE(COORDINATED_GRAPHICS)
static thread_local bool tracingCanvasPreparation;
#endif

void ImageBufferSkiaAcceleratedBackend::flushContext()
{
    replayCanvasRecordingContextIfNeeded();

    auto* grContext = this->grContext();
    if (!grContext)
        return;

    if (!PlatformDisplay::sharedDisplay().skiaGLContext()->makeContextCurrent())
        return;

    ASSERT(grContext == PlatformDisplay::sharedDisplay().skiaGrContext());
    grContext->flushAndSubmit(m_surface.get(), GrSyncCpu::kNo);
#if USE(COORDINATED_GRAPHICS)
    static std::atomic<unsigned> traces { 0 };
    auto count = tracingCanvasPreparation ? traces.load(std::memory_order_relaxed) : 32;
    if (count < 32 && traces.compare_exchange_strong(count, count + 1, std::memory_order_relaxed))
        dataLogLn("WPE canvas eager submit executed");
#endif
}

void ImageBufferSkiaAcceleratedBackend::prepareForDisplay()
{
#if USE(COORDINATED_GRAPHICS)
    static const bool tracePreparation = StringView::fromLatin1(getenv("WPE_CANVAS_DEFER_SUBMIT_TRACE")) == "1"_s;
    SetForScope preparingScope(tracingCanvasPreparation, tracePreparation && purpose() == RenderingPurpose::Canvas);
#endif
#if USE(COORDINATED_GRAPHICS) && !USE(TEXTURE_MAPPER)
    auto threadSafeGrContext = m_layerContentsDisplayDelegate ? m_layerContentsDisplayDelegate->threadSafeGrContext() : nullptr;
    static const bool coalescingEnabled = [] {
        if (const char* value = getenv("WPE_CANVAS_DEFER_SUBMIT"))
            return *value != '0';
#if PLATFORM(WPE)
        return true;
#else
        return false;
#endif
    }();
    // Promise-image creation submits all pending work and fences it before cross-context use.
    bool coalesceSubmission = coalescingEnabled && threadSafeGrContext;
    if (!coalesceSubmission)
        flushContext();
#else
    flushContext();
#endif

#if USE(COORDINATED_GRAPHICS)
    if (!m_layerContentsDisplayDelegate)
        return;

    auto* grContext = this->grContext();
    if (!grContext)
        return;

    if (!PlatformDisplay::sharedDisplay().skiaGLContext()->makeContextCurrent())
        return;

    ASSERT(grContext == PlatformDisplay::sharedDisplay().skiaGrContext());

    auto image = createNativeImageReference();
    if (!image) {
#if !USE(TEXTURE_MAPPER)
        if (coalesceSubmission)
            flushContext();
#endif
        return;
    }

#if USE(TEXTURE_MAPPER)
    m_layerContentsDisplayDelegate->setDisplayBuffer(CoordinatedPlatformLayerBufferNativeImage::create(image.releaseNonNull(),
        SkiaUtilities::flushAndSubmitSurfaceWithFence(grContext, m_surface.get())));
#else
#if USE(GBM)
    if (m_dmabufSwapchain) {
        image = nullptr;
        if (auto buffer = m_dmabufSwapchain->present(*grContext, *m_surface))
            m_layerContentsDisplayDelegate->setDisplayBuffer(WTF::move(buffer));
        else if (auto snapshot = m_surface->makeImageSnapshot()) {
            // Without a free buffer the frame goes as pixels.
            if (auto raster = snapshot->makeRasterImage(grContext))
                m_layerContentsDisplayDelegate->setDisplayBuffer(CoordinatedPlatformLayerBufferSkiaImage::create(raster, nullptr));
        }
    } else
#endif
    if (threadSafeGrContext) {
        if (coalesceSubmission && !image->platformImage()->isTextureBacked())
            flushContext();
        m_layerContentsDisplayDelegate->setDisplayBuffer(CoordinatedPlatformLayerBufferSkiaImage::create(image->platformImage(), threadSafeGrContext));
        static const bool trace = StringView::fromLatin1(getenv("WPE_CANVAS_DEFER_SUBMIT_TRACE")) == "1"_s;
        static std::atomic<unsigned> traces { 0 };
        auto count = trace ? traces.load(std::memory_order_relaxed) : 32;
        if (count < 32 && traces.compare_exchange_strong(count, count + 1, std::memory_order_relaxed))
            dataLogLn("WPE canvas prepare coalesced=", coalesceSubmission, " texture=", image->platformImage()->isTextureBacked());
    }
#endif

    // Re-enable recording mode for subsequent drawing operations.
    // This allows batching to occur again after each prepareForDisplay() cycle.
    if (m_canvasRecordingContext) {
        // Clean up state-replayed saves on the surface canvas before switching away.
        m_surface->getCanvas()->restoreToCount(1);

        auto* recordingCanvas = m_pictureRecorder.beginRecording(size().width(), size().height());
        m_switchableCanvas->switchToCanvas(recordingCanvas);

        // Replay state onto the new recording canvas to give it the exact same save/clip/CTM nesting.
        m_canvasRecordingContext->replayStateOnCanvas(*recordingCanvas);
        m_canvasRecordingContext->beginRecording(GraphicsContextSkia::RecordingMode::Canvas);
        m_hasActiveRecording = true;
    }
#endif
}

RefPtr<NativeImage> ImageBufferSkiaAcceleratedBackend::copyNativeImage()
{
    // SkSurface uses a copy-on-write mechanism for makeImageSnapshot(), so it's
    // always safe to return the SkImage without copying.
    return createNativeImageReference();
}

RefPtr<NativeImage> ImageBufferSkiaAcceleratedBackend::createNativeImageReference()
{
    replayCanvasRecordingContextIfNeeded();

    auto* grContext = this->grContext();

    // If we're using MSAA, we need to flush the surface before calling makeImageSnapshot(),
    // because that call doesn't force the MSAA resolution, which can produce outdated results
    // in the resulting SkImage.
    auto& display = PlatformDisplay::sharedDisplay();
    bool needsResolve = display.msaaSampleCount() > 0;
    if (needsResolve && purpose() == RenderingPurpose::Canvas && shouldUseAnalyticCanvasAA()) {
        GrSurfaceCharacterization characterization;
        if (m_surface->characterize(&characterization) && characterization.sampleCount() <= 1 && !(m_surface->props().flags() & SkSurfaceProps::kDynamicMSAA_Flag))
            needsResolve = false;
    }
    if (grContext && needsResolve && display.skiaGLContext()->makeContextCurrent()) {
        ASSERT(grContext == display.skiaGrContext());
        grContext->flush(m_surface.get());
    }

    return NativeImage::create(m_surface->makeImageSnapshot(), grContext);
}

void ImageBufferSkiaAcceleratedBackend::getPixelBuffer(const IntRect& srcRect, PixelBuffer& destination)
{
    if (!PlatformDisplay::sharedDisplay().skiaGLContext()->makeContextCurrent())
        return;

    // CPU needs to read pixels now, replay the recording.
    replayCanvasRecordingContextIfNeeded();

    ImageBufferSkiaSurfaceBackend::getPixelBuffer(srcRect, destination);
}

void ImageBufferSkiaAcceleratedBackend::putPixelBuffer(const PixelBufferSourceView& pixelBuffer, const IntRect& srcRect, const IntPoint& destPoint, AlphaPremultiplication destFormat)
{
    if (!PlatformDisplay::sharedDisplay().skiaGLContext()->makeContextCurrent())
        return;

    // CPU needs to write pixels now, replay the recording.
    replayCanvasRecordingContextIfNeeded();

    ImageBufferSkiaSurfaceBackend::putPixelBuffer(pixelBuffer, srcRect, destPoint, destFormat);
}

#if USE(COORDINATED_GRAPHICS)
RefPtr<GraphicsLayerContentsDisplayDelegate> ImageBufferSkiaAcceleratedBackend::layerContentsDisplayDelegate()
{
    return m_layerContentsDisplayDelegate;
}
#endif

} // namespace WebCore

#endif // USE(SKIA)
