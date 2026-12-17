// Copyright (C) 2023-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "wrenderhelper.h"
#include "woutputrenderwindow.h"
#include "wtools.h"
#include "wscoplistener.h"
#include "wpointer.h"
#include "wayliblogging.h"
#include "private/wqmlhelper_p.h"
#include "private/wglobal_p.h"
#include "wsgcontext_p.h"
#include "private/wprivateaccessor_p.h"
#include "utils/private/wvulkantrace_p.h"

#include <memory>

#include <QVarLengthArray>

#include <cstring>
#include <unistd.h>

#include <wlr_all.h>
#include <wcontainerof.h>

#include <QSGTexture>
#include <rhi/qrhi_platform.h>
#include <private/qquickrendercontrol_p.h>
#include <private/qquickwindow_p.h>
#include <private/qrhi_p.h>
#include <private/qsgplaintexture_p.h>
#include <private/qsgadaptationlayer_p.h>
#include <private/qsgsoftwarepixmaptexture_p.h>
#include <private/qsgrhisupport_p.h>

#ifdef ENABLE_VULKAN_RENDER
#include <QVulkanFunctions>
#include <QVulkanInstance>
#include <private/qrhivulkan_p.h>
#include <vulkan/vulkan.h>
#endif

#include <drm_fourcc.h>

#include <limits>
#include <type_traits>
#include <utility>

#if QT_VERSION < QT_VERSION_CHECK(6, 12, 0)
#error "Waylib requires Qt 6.12 or newer"
#endif

W_DECLARE_PRIVATE_MEMBER(QRhi_d_tag, QRhi, d, QRhiImplementation *);
using QRhiResourceMap = QHash<QRhiResource *, bool>;
W_DECLARE_PRIVATE_MEMBER(QRhiResources_tag, QRhiImplementation, resources, QRhiResourceMap);

WAYLIB_SERVER_BEGIN_NAMESPACE

struct Q_DECL_HIDDEN RhiRenderEntry {
    const QRhiRenderTarget *renderTarget;
    const QRhiTexture *texture;
    wlr_buffer *buffer;
    bool sampleable = false;
};

Q_GLOBAL_STATIC(QVector<RhiRenderEntry>, s_rhiRenderBuffers)

namespace {

struct VulkanRetirementQueue {
    QVector<QList<std::function<void()>>> slots;
    int currentSlot = -1;
    int lastEndedSlot = -1;
    bool qrhiCleanup = false;
};

QHash<QRhi *, VulkanRetirementQueue *> s_vulkanRetirementQueues;
QList<std::function<void()>> s_deferredVulkanCleanups;
bool s_deferredCleanupPostRoutine = false;

VulkanRetirementQueue *findVulkanRetirementQueue(QRhi *rhi);

VulkanRetirementQueue *ensureVulkanRetirementQueue(QRhi *rhi)
{
    auto it = s_vulkanRetirementQueues.constFind(rhi);
    if (it != s_vulkanRetirementQueues.constEnd())
        return it.value();

    auto *queue = new VulkanRetirementQueue;
    const int framesInFlight = qMax(2, rhi->resourceLimit(QRhi::FramesInFlight));
    queue->slots.resize(framesInFlight);
    s_vulkanRetirementQueues.insert(rhi, queue);
    // Also cover QRhi destruction paths that do not go through
    // ~WOutputRenderWindow. The callback runs before QRhiVulkan::destroy(),
    // so finishVulkanRetirements() can still wait and force native releases.
    rhi->addCleanupCallback(queue, [ ] (QRhi *cleanupRhi) {
        if (auto *cleanupQueue = findVulkanRetirementQueue(cleanupRhi))
            cleanupQueue->qrhiCleanup = true;
        WRenderHelper::finishVulkanRetirements(cleanupRhi);
    });
    return queue;
}

VulkanRetirementQueue *findVulkanRetirementQueue(QRhi *rhi)
{
    return s_vulkanRetirementQueues.value(rhi, nullptr);
}

void runVulkanRetirements(QList<std::function<void()>> &retirements)
{
    const auto callbacks = std::move(retirements);
    retirements.clear();
    for (const auto &cleanup : callbacks) {
        if (cleanup)
            cleanup();
    }
}

void drainVulkanRetirementSlot(VulkanRetirementQueue *queue, int slot)
{
    if (!queue || slot < 0 || slot >= queue->slots.size())
        return;
    runVulkanRetirements(queue->slots[slot]);
}

void appendVulkanRetirement(VulkanRetirementQueue *queue, int slot,
                            std::function<void()> cleanup)
{
    if (!queue || !cleanup)
        return;
    if (slot < 0 || slot >= queue->slots.size()) {
        cleanup();
        return;
    }
    queue->slots[slot].append(std::move(cleanup));
}

void deferVulkanCleanup(std::function<void()> cleanup)
{
    if (!cleanup)
        return;
    s_deferredVulkanCleanups.append(std::move(cleanup));
    if (!s_deferredCleanupPostRoutine) {
        s_deferredCleanupPostRoutine = true;
        qAddPostRoutine([ ] {
            WRenderHelper::flushDeferredVulkanCleanups();
        });
    }
}

} // namespace

#ifdef ENABLE_VULKAN_RENDER
static QString hex32(uint32_t value)
{
    return QStringLiteral("0x%1").arg(value, 8, 16, QLatin1Char('0'));
}

static QString hex64(uint64_t value)
{
    return QStringLiteral("0x%1").arg(value, 16, 16, QLatin1Char('0'));
}

static quint64 vkImageValue(VkImage image)
{
    if constexpr (std::is_pointer_v<VkImage>) {
        return quint64(reinterpret_cast<quintptr>(image));
    } else {
        return quint64(image);
    }
}

static QString vkImageName(VkImage image)
{
    return hex64(vkImageValue(image));
}

static const char *vkImageLayoutName(VkImageLayout layout)
{
    switch (layout) {
    case VK_IMAGE_LAYOUT_UNDEFINED:
        return "UNDEFINED";
    case VK_IMAGE_LAYOUT_GENERAL:
        return "GENERAL";
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        return "COLOR_ATTACHMENT_OPTIMAL";
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        return "SHADER_READ_ONLY_OPTIMAL";
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        return "TRANSFER_SRC_OPTIMAL";
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        return "TRANSFER_DST_OPTIMAL";
    case VK_IMAGE_LAYOUT_PREINITIALIZED:
        return "PREINITIALIZED";
    default:
        return "UNKNOWN";
    }
}

static QSize wlrBufferSize(wlr_buffer *buffer)
{
    return QSize(buffer->width, buffer->height);
}

static QSize wlrTextureSize(wlr_texture *texture)
{
    return QSize(texture->width, texture->height);
}

// wlroots-recorded barriers must never go into an active QRhi pass instance
// (see the checks inside WRenderHelper's barrier recording wrappers below).
static bool qtVulkanPassIsRecording(QRhiCommandBuffer *cb)
{
    if (!cb)
        return false;
    const auto *vkCb = static_cast<const QVkCommandBuffer *>(cb);
    return vkCb->recordingPass != QVkCommandBuffer::NoPass;
}

static bool getVulkanRenderBufferAttribs(wlr_renderer *renderer,
                                         wlr_buffer *buffer,
                                         const char *purpose,
                                         wlr_vk_image_attribs *attribs)
{
    if (!renderer || !buffer || !wlr_renderer_is_vk(renderer))
        return false;

    if (waylib_vk_renderer_get_render_buffer_attribs(renderer, buffer, attribs)) {
        qCDebug(lcWlRenderHelper) << "Got wlroots Vulkan render buffer attributes"
                                  << "purpose" << purpose
                                  << "buffer" << buffer
                                  << "image" << vkImageName(attribs->image)
                                  << "layout" << vkImageLayoutName(attribs->layout)
                                  << "format" << hex32(attribs->format)
                                  << "usage" << hex32(attribs->usage)
                                  << "size" << wlrBufferSize(buffer);
        return true;
    }

    qCWarning(lcWlRenderHelper) << "Failed to get wlroots Vulkan render buffer attributes"
                                << "purpose" << purpose
                                << "buffer" << buffer
                                << "size" << wlrBufferSize(buffer);
    return false;
}
#endif

// Qt's own leak report in ~QRhiImplementation runs after QRhiVulkan::destroy()
// has already aborted the process through the VMA assertion when any
// QRhiResource created on this QRhi outlives it (QML items or scene graph
// nodes that own QRhiBuffer/QRhiTexture objects and are torn down after the
// render control has released the QRhi). A QRhi cleanup callback still runs
// from ~QRhi before destroy(), while the VkDevice is alive, which is the
// only point where the leaked native objects can still be released safely:
// QVkBuffer/QVkTexture/QVkRenderBuffer::destroy() enqueue a deferred release
// that QRhiVulkan::destroy() force-executes (after vkDeviceWaitIdle) before
// it destroys the VmaAllocator. Qt-internal objects (command buffers, swap
// chains) and resources without VMA memory (samplers, pipelines, shader
// resource bindings, render-pass descriptors) are deliberately untouched.
static void forceReleaseVulkanGraphicsResources(QRhi *rhi)
{
    if (!rhi)
        return;

    auto *rhiImplementation = static_cast<QRhiImplementation *>(
        W_PRIVATE_MEMBER(*rhi, QRhi_d_tag {}));
    if (!rhiImplementation)
        return;

    auto &registeredResources = W_PRIVATE_MEMBER(*rhiImplementation, QRhiResources_tag {});
    const auto resources = registeredResources.keys();
    int releasedCount = 0;
    for (QRhiResource *resource : resources) {
        if (!resource)
            continue;
        switch (resource->resourceType()) {
        case QRhiResource::Buffer:
        case QRhiResource::Texture:
        case QRhiResource::RenderBuffer:
            ++releasedCount;
            qCWarning(lcWlRenderHelper)
                << "Force-releasing leaked QRhi graphics resource at teardown"
                << "type" << int(resource->resourceType())
                << "rhi" << Qt::hex << quintptr(rhi) << Qt::dec
                << "name" << (resource->name().isEmpty() ? QByteArrayLiteral("<unnamed>")
                                                         : resource->name());
            resource->destroy();
            break;
        default:
            break;
        }
    }
    if (releasedCount) {
        qCWarning(lcWlRenderHelper)
            << "Force-released leaked QRhi graphics resources before Vulkan allocator teardown"
            << "count" << releasedCount;
    }
}
void WRenderHelper::addVulkanTeardownSweep(QRhi *rhi, const void *key)
{
    if (!rhi || !key || rhi->backend() != QRhi::Vulkan)
        return;
    rhi->addCleanupCallback(key, [ ] (QRhi *cleanupRhi) {
        forceReleaseVulkanGraphicsResources(cleanupRhi);
    });
}

void WRenderHelper::beginVulkanFrame(QRhi *rhi)
{
    if (!rhi || rhi->backend() != QRhi::Vulkan)
        return;

    auto *queue = ensureVulkanRetirementQueue(rhi);
    queue->currentSlot = rhi->currentFrameSlot();
    if (queue->currentSlot < 0 || queue->currentSlot >= queue->slots.size())
        return;

    // beginOffscreenFrame() has waited this slot's previous fence and
    // prepareNewFrame() has run QRhi's executeDeferredReleases(). Any native
    // object recorded in this slot is therefore gone now.
    drainVulkanRetirementSlot(queue, queue->currentSlot);
}

void WRenderHelper::endVulkanFrame(QRhi *rhi)
{
    if (!rhi || rhi->backend() != QRhi::Vulkan)
        return;

    auto *queue = findVulkanRetirementQueue(rhi);
    if (!queue)
        return;

    if (queue->currentSlot >= 0) {
        queue->lastEndedSlot = queue->currentSlot;
        queue->currentSlot = -1;
    }
}

void WRenderHelper::retireVulkanResource(QRhi *rhi,
                                         std::function<void()> cleanup)
{
    if (!cleanup)
        return;
    if (!rhi || rhi->backend() != QRhi::Vulkan) {
        cleanup();
        return;
    }

    auto *queue = findVulkanRetirementQueue(rhi);
    if (!queue) {
        // The queue is removed by finishVulkanRetirements() after the device
        // was waited and QRhi released its native objects. Later retirements
        // (for example from render-helper destructors after the render
        // control is gone) are therefore safe to run immediately.
        cleanup();
        return;
    }

    const int slot = queue->currentSlot >= 0
        ? queue->currentSlot
        : queue->lastEndedSlot;
    appendVulkanRetirement(queue, slot, std::move(cleanup));
}

void WRenderHelper::retireVulkanResourceAfterFrame(QRhi *rhi,
                                                   std::function<void()> cleanup)
{
    if (!cleanup)
        return;
    if (!rhi || rhi->backend() != QRhi::Vulkan) {
        cleanup();
        return;
    }

    auto *queue = findVulkanRetirementQueue(rhi);
    if (!queue) {
        cleanup();
        return;
    }

    appendVulkanRetirement(queue, queue->lastEndedSlot, std::move(cleanup));
}

void WRenderHelper::finishVulkanRetirements(QRhi *rhi)
{
    if (!rhi || rhi->backend() != QRhi::Vulkan)
        return;

    auto it = s_vulkanRetirementQueues.find(rhi);
    if (it == s_vulkanRetirementQueues.end()) {
        // No waylib-side wlroots resources are waiting. Still wait the device
        // so this function has the same postcondition for every caller.
        rhi->finish();
        return;
    }

    VulkanRetirementQueue *queue = it.value();

    // QRhiVulkan::finish() waits the graphics queue and force-executes its
    // deferred release queue. Every QRhi object that aliased a wlroots image
    // is gone after this point, so the wlroots texture/buffer callbacks below
    // cannot leave a dangling VkImage behind an image view.
    rhi->finish();

    if (queue->qrhiCleanup) {
        // We are inside QRhiImplementation::runCleanup(). Destroying a
        // BufferData here would call removeCleanupCallback() and mutate the
        // QHash runCleanup() is iterating. Park the wlroots-side cleanups and
        // run them after the QRhi object is gone; the native image views have
        // already been released by the finish() above.
        for (auto &slot : queue->slots) {
            for (auto &cleanup : slot)
                deferVulkanCleanup(std::move(cleanup));
            slot.clear();
        }
        s_vulkanRetirementQueues.erase(it);
        delete queue;
        return;
    }

    for (auto &slot : queue->slots)
        runVulkanRetirements(slot);
}

void WRenderHelper::flushDeferredVulkanCleanups()
{
    const auto cleanups = std::move(s_deferredVulkanCleanups);
    s_deferredVulkanCleanups.clear();
    for (const auto &cleanup : cleanups) {
        if (cleanup)
            cleanup();
    }
}

#ifdef ENABLE_VULKAN_RENDER
namespace {

struct VulkanFrameFenceState {
    QRhi *rhi = nullptr;
    wlr_drm_syncobj_timeline *timeline = nullptr;
    QVector<VkSemaphore> semaphores;
    int currentSlot = -1;
    quint64 framePoint = 0;
    quint64 probePoint = 0;
    quint64 lastPoint = 0;
    bool lastFrameValid = false;
    bool enabled = false;
    VkDevice dev = VK_NULL_HANDLE;
    QVulkanInstance *instance = nullptr;
    PFN_vkGetSemaphoreFdKHR getSemaphoreFd = nullptr;
    QByteArray deviceName;
};

QHash<QRhi *, VulkanFrameFenceState *> s_vulkanFrameFences;

void destroyVulkanFrameFenceState(VulkanFrameFenceState *state)
{
    if (!state)
        return;

    if (state->dev != VK_NULL_HANDLE && state->instance) {
        if (auto *df = state->instance->deviceFunctions(state->dev)) {
            for (VkSemaphore semaphore : std::as_const(state->semaphores)) {
                if (semaphore != VK_NULL_HANDLE)
                    df->vkDestroySemaphore(state->dev, semaphore, nullptr);
            }
        }
    }
    state->semaphores.clear();

    if (state->timeline) {
        wlr_drm_syncobj_timeline_unref(state->timeline);
        state->timeline = nullptr;
    }

    delete state;
}

VulkanFrameFenceState *findVulkanFrameFenceState(QRhi *rhi)
{
    return s_vulkanFrameFences.value(rhi, nullptr);
}

void logVulkanFrameFenceDisabled(const char *reason, const QByteArray &deviceName)
{
    qCDebug(lcWlRenderHelper).noquote()
        << "Vulkan async fence: disabled"
        << "reason" << reason
        << "device" << deviceName;
}

} // namespace

bool WRenderHelper::ensureVulkanFrameFence(QRhi *rhi, wlr_renderer *renderer)
{
    if (!rhi || rhi->backend() != QRhi::Vulkan || !renderer
        || !wlr_renderer_is_vk(renderer)) {
        logVulkanFrameFenceDisabled("no-vulkan-backend", {});
        return false;
    }

    if (auto *existing = findVulkanFrameFenceState(rhi))
        return existing->enabled;

    const auto *nativeHandles =
        static_cast<const QRhiVulkanNativeHandles *>(rhi->nativeHandles());
    if (!nativeHandles || nativeHandles->dev == VK_NULL_HANDLE
        || nativeHandles->physDev == VK_NULL_HANDLE || !nativeHandles->inst) {
        logVulkanFrameFenceDisabled("no-native-handles", {});
        return false;
    }

    VkPhysicalDeviceProperties properties = {};
    nativeHandles->inst->functions()->vkGetPhysicalDeviceProperties(
        nativeHandles->physDev, &properties);
    const QByteArray deviceName(properties.deviceName);

    if (nativeHandles->dev != wlr_vk_renderer_get_device(renderer)
        || nativeHandles->gfxQueueFamilyIdx
            != wlr_vk_renderer_get_queue_family(renderer)
        || nativeHandles->gfxQueue != waylib_vk_renderer_get_queue(renderer)) {
        logVulkanFrameFenceDisabled("queue-mismatch", deviceName);
        return false;
    }

    auto *deviceFunctions = nativeHandles->inst->deviceFunctions(nativeHandles->dev);
    if (!deviceFunctions) {
        logVulkanFrameFenceDisabled("no-device-functions", deviceName);
        return false;
    }

    auto getSemaphoreFd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
        nativeHandles->inst->functions()->vkGetDeviceProcAddr(
            nativeHandles->dev, "vkGetSemaphoreFdKHR"));
    if (!getSemaphoreFd) {
        logVulkanFrameFenceDisabled("no-vkGetSemaphoreFdKHR", deviceName);
        return false;
    }

    VkPhysicalDeviceExternalSemaphoreInfo externalInfo = {};
    externalInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
    externalInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    VkExternalSemaphoreProperties externalProperties = {};
    externalProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
    nativeHandles->inst->functions()->vkGetPhysicalDeviceExternalSemaphoreProperties(
        nativeHandles->physDev, &externalInfo, &externalProperties);
    if (!(externalProperties.externalSemaphoreFeatures
          & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT)) {
        logVulkanFrameFenceDisabled("no-sync-fd-export", deviceName);
        return false;
    }

    const int drmFd = wlr_renderer_get_drm_fd(renderer);
    if (drmFd < 0) {
        logVulkanFrameFenceDisabled("no-drm-fd", deviceName);
        return false;
    }

    auto *state = new VulkanFrameFenceState;
    state->rhi = rhi;
    state->dev = nativeHandles->dev;
    state->instance = nativeHandles->inst;
    state->getSemaphoreFd = getSemaphoreFd;
    state->deviceName = deviceName;
    state->timeline = wlr_drm_syncobj_timeline_create(drmFd);
    if (!state->timeline) {
        logVulkanFrameFenceDisabled("no-drm-timeline", deviceName);
        delete state;
        return false;
    }

    // Reserve point 1 for wl_output_test_state() probing. Frame points start
    // above it so a probe point can never alias a real frame.
    state->probePoint = 1;
    state->framePoint = state->probePoint;
    if (!wlr_drm_syncobj_timeline_signal(state->timeline, state->probePoint)) {
        logVulkanFrameFenceDisabled("no-probe-timeline", deviceName);
        destroyVulkanFrameFenceState(state);
        return false;
    }

    const int framesInFlight = qMax(2, rhi->resourceLimit(QRhi::FramesInFlight));
    state->semaphores.resize(framesInFlight);
    state->enabled = true;
    s_vulkanFrameFences.insert(rhi, state);

    qCDebug(lcWlRenderHelper).noquote()
        << "Vulkan async fence: device probe passed, pending first-frame validation"
        << "device" << state->deviceName
        << "framesInFlight" << framesInFlight;
    return true;
}

bool WRenderHelper::beginVulkanFrameFence(QRhi *rhi)
{
    auto *state = findVulkanFrameFenceState(rhi);
    if (!state || !state->enabled)
        return false;

    const int slot = rhi->currentFrameSlot();
    if (slot < 0 || slot >= state->semaphores.size()) {
        state->enabled = false;
        return false;
    }

    state->currentSlot = slot;
    state->lastFrameValid = false;

    if (state->semaphores[slot] != VK_NULL_HANDLE) {
        auto *df = state->instance->deviceFunctions(state->dev);
        if (!df) {
            state->enabled = false;
            return false;
        }
        // beginOffscreenFrame() has waited this slot's fence, so the previous
        // signal operation using this semaphore has completed.
        df->vkDestroySemaphore(state->dev, state->semaphores[slot], nullptr);
        state->semaphores[slot] = VK_NULL_HANDLE;
    }

    VkExportSemaphoreCreateInfo exportInfo = {};
    exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
    exportInfo.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;

    VkSemaphoreCreateInfo semaphoreInfo = {};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    semaphoreInfo.pNext = &exportInfo;

    VkSemaphore semaphore = VK_NULL_HANDLE;
    auto *df = state->instance->deviceFunctions(state->dev);
    if (!df
        || df->vkCreateSemaphore(state->dev, &semaphoreInfo, nullptr, &semaphore)
            != VK_SUCCESS) {
        qCWarning(lcWlRenderHelper)
            << "Vulkan frame fence disabled: failed to create a semaphore";
        state->enabled = false;
        return false;
    }

    state->semaphores[slot] = semaphore;
    return true;
}

bool WRenderHelper::prepareVulkanFrameFenceSubmit(QRhi *rhi)
{
    auto *state = findVulkanFrameFenceState(rhi);
    if (!state || !state->enabled)
        return false;

    const int slot = state->currentSlot;
    if (slot < 0 || slot >= state->semaphores.size()
        || state->semaphores[slot] == VK_NULL_HANDLE) {
        return false;
    }

    VkSemaphore semaphore = state->semaphores[slot];
    QRhiVulkanQueueSubmitParams params = {};
    params.signalSemaphoreCount = 1;
    params.signalSemaphores = &semaphore;
    rhi->setQueueSubmitParams(&params);
    return true;
}

bool WRenderHelper::importVulkanFrameFence(QRhi *rhi)
{
    auto *state = findVulkanFrameFenceState(rhi);
    if (!state || !state->enabled)
        return false;

    const int slot = state->currentSlot;
    if (slot < 0 || slot >= state->semaphores.size()
        || state->semaphores[slot] == VK_NULL_HANDLE) {
        return false;
    }

    VkSemaphoreGetFdInfoKHR fdInfo = {};
    fdInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
    fdInfo.semaphore = state->semaphores[slot];
    fdInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;

    int syncFd = -1;
    if (state->getSemaphoreFd(state->dev, &fdInfo, &syncFd) != VK_SUCCESS
        || syncFd < 0) {
        qCWarning(lcWlRenderHelper)
            << "Vulkan frame fence disabled: failed to export the frame semaphore";
        state->enabled = false;
        return false;
    }

    const quint64 point = ++state->framePoint;
    const bool ok = wlr_drm_syncobj_timeline_import_sync_file(
        state->timeline, point, syncFd);
    close(syncFd);
    if (!ok) {
        qCWarning(lcWlRenderHelper)
            << "Vulkan frame fence disabled: failed to import the frame sync_file";
        state->enabled = false;
        return false;
    }

    state->lastPoint = point;
    state->lastFrameValid = true;
    return true;
}

bool WRenderHelper::vulkanFrameFenceReady(QRhi *rhi)
{
    auto *state = findVulkanFrameFenceState(rhi);
    return state && state->enabled;
}

void WRenderHelper::disableVulkanFrameFence(QRhi *rhi)
{
    if (auto *state = findVulkanFrameFenceState(rhi))
        state->enabled = false;
}

QByteArray WRenderHelper::vulkanFrameFenceDeviceName(QRhi *rhi)
{
    auto *state = findVulkanFrameFenceState(rhi);
    return state ? state->deviceName : QByteArray();
}

bool WRenderHelper::lastVulkanFrameFence(QRhi *rhi,
                                         wlr_drm_syncobj_timeline **timeline,
                                         quint64 *point)
{
    auto *state = findVulkanFrameFenceState(rhi);
    if (!state || !state->enabled || !state->lastFrameValid || !state->timeline)
        return false;

    if (timeline)
        *timeline = state->timeline;
    if (point)
        *point = state->lastPoint;
    return true;
}

bool WRenderHelper::vulkanFrameFenceProbe(QRhi *rhi,
                                          wlr_drm_syncobj_timeline **timeline,
                                          quint64 *point)
{
    auto *state = findVulkanFrameFenceState(rhi);
    if (!state || !state->enabled || !state->timeline)
        return false;

    if (timeline)
        *timeline = state->timeline;
    if (point)
        *point = state->probePoint;
    return true;
}

void WRenderHelper::resetVulkanFrameFence(QRhi *rhi)
{
    auto it = s_vulkanFrameFences.find(rhi);
    if (it == s_vulkanFrameFences.end())
        return;

    VulkanFrameFenceState *state = it.value();
    s_vulkanFrameFences.erase(it);
    destroyVulkanFrameFenceState(state);
}
#else
// An installation without the native API cannot provide a scanout fence.
bool WRenderHelper::ensureVulkanFrameFence(QRhi *, wlr_renderer *) { return false; }
bool WRenderHelper::beginVulkanFrameFence(QRhi *) { return false; }
bool WRenderHelper::prepareVulkanFrameFenceSubmit(QRhi *) { return false; }
bool WRenderHelper::importVulkanFrameFence(QRhi *) { return false; }
bool WRenderHelper::vulkanFrameFenceReady(QRhi *) { return false; }
bool WRenderHelper::lastVulkanFrameFence(QRhi *, wlr_drm_syncobj_timeline **, quint64 *) { return false; }
bool WRenderHelper::vulkanFrameFenceProbe(QRhi *, wlr_drm_syncobj_timeline **, quint64 *) { return false; }
QByteArray WRenderHelper::vulkanFrameFenceDeviceName(QRhi *) { return {}; }
void WRenderHelper::disableVulkanFrameFence(QRhi *) {}
void WRenderHelper::resetVulkanFrameFence(QRhi *) {}
#endif

struct Q_DECL_HIDDEN BufferData {
    BufferData() = default;

    ~BufferData() {
        if (vulkanBackdropRhi)
            vulkanBackdropRhi->removeCleanupCallback(this);
        resetWindowRenderTarget();
    }

    WPointer<wlr_buffer> buffer;
    std::unique_ptr<WListenerOwner> bufferListenerOwner;
    // for software renderer
    WImageRenderTarget paintDevice;
    // Native texture/renderbuffer description used to (re)build
    // windowRenderTarget. renderTarget is replaced by an RhiRenderTarget after
    // the first build, so it cannot be used as the source for a later rebuild.
    QQuickRenderTarget nativeRenderTarget;
    QQuickRenderTarget renderTarget;
    QQuickWindowRenderTarget windowRenderTarget;
    // Exact VkFormat of the imported render target image, as reported by
    // wlroots. QQuickRenderTarget only keeps the QRhi texture format, which
    // collapses A2R10G10B10 and A2B10G10R10 into one enum; the render target
    // texture therefore needs the exact format to build a valid image view.
    // VK_FORMAT_UNDEFINED (0) means "derive it from renderTarget".
    int renderTargetVkFormat = 0;
    // Set only for imports with VK_IMAGE_USAGE_SAMPLED_BIT.
    bool sampleable = false;
    // QRhiTexture flags used to create the import wrapper. Kept so a cached
    // BufferData can be recreated (depth/preserve change) without losing
    // UsedAsTransferSource.
    QRhiTexture::Flags renderTargetTextureFlags;
    // Whether windowRenderTarget/preserveWindowRenderTarget currently carry a
    // depth-stencil attachment. Tracked so acquireRenderTarget() can rebuild
    // them when the renderer's 2D depth usage changes.
    bool depthStencilUsed = false;
    QQuickRenderTarget preserveRenderTarget;
    QQuickWindowRenderTarget preserveWindowRenderTarget;
    QQuickRenderTarget vulkanBackdropRenderTarget;
    QQuickWindowRenderTarget vulkanBackdropWindowRenderTarget;
    QQuickRenderTarget vulkanBackdropPreserveRenderTarget;
    QQuickWindowRenderTarget vulkanBackdropPreserveWindowRenderTarget;
    // Whether the current backdrop target set was built with a depth-stencil
    // attachment (shared with the main target). Needed to rebuild the set if
    // the renderer's depth usage changes.
    bool vulkanBackdropHasDepth = false;
    // The preserve target doubles as the resume target: both use the shared
    // canvas attachment (and the shared depth attachment when the renderer
    // needs one), so one QRhiTextureRenderTarget per buffer is enough.
    QRhi *vulkanBackdropRhi = nullptr;
    bool vulkanBackdropUnavailableLogged = false;
    bool colorPreserved = false;
    // Bound to the lifetime of this import, not a recycled wlr_buffer address
    // or a QRhi frame slot. The owning WBufferRenderer has a single history.
    quint64 contentVersion = 0;

    static inline void cleanupWindowRenderTarget(QQuickWindowRenderTarget &target) {
        {
            auto it = s_rhiRenderBuffers->begin();
            while (it != s_rhiRenderBuffers->end()) {
                if (target.rt.renderTarget == it->renderTarget) {
                    it = s_rhiRenderBuffers->erase(it);
                    break;
                }
                ++it;
            }
        }

        if (target.rt.owns)
            delete target.rt.renderTarget;

        delete target.res.texture;
        delete target.res.renderBuffer;
        delete target.res.rpDesc;

        target.rt = {};
        target.res = {};
        { // target.implicitBuffers.reset(rhi);
            delete target.implicitBuffers.depthStencil;
            delete target.implicitBuffers.depthStencilTexture;
            delete target.implicitBuffers.multisampleTexture;
            target.implicitBuffers = {};
        }

        if (target.sw.owns)
            delete target.sw.paintDevice;

        target.sw = {};
    }

    inline void resetWindowRenderTarget() {
        // Destroy the backdrop targets before the window targets that own the
        // shared color/depth attachments. The preserve target also serves as
        // the resume target.
        cleanupWindowRenderTarget(vulkanBackdropPreserveWindowRenderTarget);
        cleanupWindowRenderTarget(vulkanBackdropWindowRenderTarget);
        cleanupWindowRenderTarget(preserveWindowRenderTarget);
        vulkanBackdropHasDepth = false;
        cleanupWindowRenderTarget(windowRenderTarget);
    }

    // Register (idempotent, keyed by this BufferData) a cleanup callback on
    // the QRhi so resetWindowRenderTarget() runs from ~QRhi's runCleanup(),
    // before the backend destroys its VmaAllocator. QRhi-backed objects
    // (render buffers, texture render targets, render-pass descriptors) must
    // not outlive the RHI: at shutdown the window tears the render control
    // down while WRenderHelper still caches them, and every allocation that
    // survives until vmaDestroyAllocator turns into a fatal "Some allocations
    // were not freed before destruction of this memory block!" assertion.
    // Only the Vulkan backend registers; the OpenGL flow is unchanged.
    void registerVulkanRhiTeardownCleanup(QRhi *rhi)
    {
        if (vulkanBackdropRhi == rhi)
            return;
        if (vulkanBackdropRhi)
            vulkanBackdropRhi->removeCleanupCallback(this);

        vulkanBackdropRhi = rhi;
        if (!vulkanBackdropRhi)
            return;

        vulkanBackdropRhi->addCleanupCallback(this, [this] (QRhi *cleanupRhi) {
            if (vulkanBackdropRhi != cleanupRhi)
                return;

            // The callback list is being cleared by QRhi. Avoid trying to
            // remove this callback while it is being invoked.
            vulkanBackdropRhi = nullptr;
            resetWindowRenderTarget();
        });
        // Also arm the per-QRhi safety sweep once; it force-releases any
        // graphics resource that outlives the render control on this QRhi
        // (see forceReleaseVulkanGraphicsResources). Keyed by the QRhi, so
        // repeated registrations deduplicate.
        WRenderHelper::addVulkanTeardownSweep(vulkanBackdropRhi, vulkanBackdropRhi);
    }
};

// A wl_shm pool resize remaps the pixels without destroying the wlr_buffer, so a
// cached software target must follow the buffer's current address.
static bool refreshSoftwarePaintDevice(BufferData *data, wlr_buffer *buffer)
{
    void *pixels;
    uint32_t format;
    size_t stride;
    if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &pixels, &format, &stride))
        return false;
    wlr_buffer_end_data_ptr_access(buffer);

    if (data->paintDevice.constBits() == pixels)
        return true;

    data->paintDevice = QImage(static_cast<uchar *>(pixels), buffer->width, buffer->height,
                               qsizetype(stride), WTools::toImageFormat(format));
    return !data->paintDevice.isNull();
}

class WRenderHelper::RenderTarget::Private {
public:
    std::weak_ptr<BufferData> data;
    QQuickRenderTarget selectedTarget;
};

WRenderHelper::RenderTarget::RenderTarget() : d(new Private) {}
WRenderHelper::RenderTarget::RenderTarget(const RenderTarget &other)
    : d(other.d ? new Private(*other.d) : nullptr) {}
WRenderHelper::RenderTarget &WRenderHelper::RenderTarget::operator=(const RenderTarget &other)
{
    if (this != &other) {
        delete d;
        d = other.d ? new Private(*other.d) : nullptr;
    }
    return *this;
}
WRenderHelper::RenderTarget::~RenderTarget() { delete d; }

bool WRenderHelper::RenderTarget::isNull() const
{
    return !d || d->data.expired();
}

QQuickRenderTarget WRenderHelper::RenderTarget::rt() const
{
    if (!d)
        return {};
    auto data = d->data.lock();
    if (!data)
        return {};
    return d->selectedTarget.isNull() ? data->renderTarget : d->selectedTarget;
}

wlr_buffer *WRenderHelper::RenderTarget::buffer() const
{
    if (!d)
        return nullptr;
    auto data = d->data.lock();
    return data ? data->buffer.get() : nullptr;
}

bool WRenderHelper::RenderTarget::colorPreserved() const
{
    if (!d)
        return false;
    auto data = d->data.lock();
    return data ? data->colorPreserved : false;
}

quint64 WRenderHelper::RenderTarget::takeContentVersion()
{
    auto data = d->data.lock();
    return data ? std::exchange(data->contentVersion, 0) : 0;
}

void WRenderHelper::RenderTarget::setContentVersion(quint64 version)
{
    if (auto data = d->data.lock())
        data->contentVersion = version;
}

static constexpr WGlobal::ColorLoadPolicy resolveColorLoadPolicy(
    WGlobal::ColorLoadPolicy requested, bool softwareRenderer) noexcept
{
    if (requested != WGlobal::ColorLoadPolicy::DontCare)
        return requested;
    // Software clear is expensive; default to preserve.
    return softwareRenderer ? WGlobal::ColorLoadPolicy::Preserve
                            : WGlobal::ColorLoadPolicy::Clear;
}

static QRhiTextureRenderTarget::Flags rhiRenderTargetFlags(WGlobal::ColorLoadPolicy mode)
{
    Q_ASSERT(mode != WGlobal::ColorLoadPolicy::DontCare);
    return mode == WGlobal::ColorLoadPolicy::Preserve
        ? QRhiTextureRenderTarget::PreserveColorContents
        : QRhiTextureRenderTarget::Flags{};
}

#ifdef ENABLE_VULKAN_RENDER
// Qt 6.12 adds a self-dependency to every offscreen Vulkan render pass
// (QRhiVulkan::createOffscreenRenderPass()). It is not the dependency Waylib
// needs for its implicit load/store ordering, but it must be kept: Qt records
// in-subpass memory barriers against it. Match it exactly so a future Qt
// change fails closed instead of silently creating an incompatible pass.
static bool isQtOffscreenSelfDependency(const VkSubpassDependency &candidate,
                                        uint32_t multiViewCount)
{
    const VkPipelineStageFlags stageMask =
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
        | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
        | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
        | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkAccessFlags accessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    VkDependencyFlags dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
    if (multiViewCount >= 2)
        dependencyFlags |= VK_DEPENDENCY_VIEW_LOCAL_BIT;

    return candidate.srcSubpass == 0
        && candidate.dstSubpass == 0
        && candidate.srcStageMask == stageMask
        && candidate.dstStageMask == stageMask
        && candidate.srcAccessMask == accessMask
        && candidate.dstAccessMask == accessMask
        && candidate.dependencyFlags == dependencyFlags;
}
#endif

std::unique_ptr<QRhiRenderPassDescriptor>
WRenderHelper::newCompatibleRenderPassDescriptor(
    QRhiTextureRenderTarget *renderTarget, const QByteArray &targetName)
{
    std::unique_ptr<QRhiRenderPassDescriptor> descriptor(
        renderTarget->newCompatibleRenderPassDescriptor());
    if (!descriptor || !renderTarget->rhi()
        || renderTarget->rhi()->backend() != QRhi::Vulkan) {
        return descriptor;
    }

#ifdef ENABLE_VULKAN_RENDER
    const auto flags = renderTarget->flags();
    const bool preserveColor = flags.testFlag(
        QRhiTextureRenderTarget::PreserveColorContents);
    const bool preserveDepthStencil = flags.testFlag(
        QRhiTextureRenderTarget::PreserveDepthStencilContents);

    // Qt 6.12 offscreen passes carry a self-dependency (see above).
    // Qt's resource tracking transitions a colour attachment with
    // COLOR_ATTACHMENT_WRITE only. A render pass that starts with
    // LOAD_OP_LOAD therefore reads an attachment whose preceding write (that
    // very transition, the previous pass' store, or the render-buffer
    // blitter's vkCmdCopyImage) was never made available to the load: the
    // validation layer reports SYNC-HAZARD-READ-AFTER-WRITE at
    // vkCmdBeginRenderPass. A subpass dependency is the only mechanism that
    // can order the implicit load, so every Waylib-managed target gets the
    // same canonical dependency for its attachment topology, independent of
    // its load/store flags.
    //
    // Qt does not include dependencies in its render-pass compatibility check
    // (QVkRenderPassDescriptor::isCompatible() ignores them) nor in its
    // pipeline cache key (GraphicsPipelineStateKey only hashes
    // serializedFormat()), while Vulkan requires otherwise compatible render
    // passes to have identical dependencies. The renderer really does share
    // those cached VkPipelines across render passes that differ only here: the
    // WSGBatchRenderer::ShaderManager - and its pipelineCache - is a single
    // child of the QSGRenderContext, explicitly "shared between renderers
    // (think for example Item layers that create a new Renderer each)"
    // (wsgbatchrenderer.cpp), and QSGRhiLayer/inline renderers of the same
    // window obtain their renderer from that very context. Waylib installs
    // WSGContext (the vendored Qt Quick batch renderer) before the first
    // QQuickRenderControl, so every renderer in this window uses that manager.
    //
    // The invariant that keeps VUID-vkCmdDraw-renderPass-02684 unreachable is
    // therefore two-part:
    //   1. every Waylib-managed target goes through this function, so all of
    //      them agree with each other; and
    //   2. serializedFormat() can never coincide with a Qt-created target's.
    //      Qt only renders to texture with QSGRhiLayer, which always allocates
    //      RGBA8/RGBA16F/RGBA32F (QSGRhiLayer::setFormat), while every target
    //      created here is the compositor canvas format (ARGB8888 -> BGRA8).
    //      Different VkFormat => different serializedFormat => no shared
    //      pipeline.
    // If the canvas format ever becomes RGBA8 (a 10-bit or ABGR8888 output
    // path), condition 2 breaks: the external dependency then has to be
    // replaced by an explicit availability barrier recorded before the pass,
    // and every Waylib target must keep exactly the same dependency set as
    // the Qt-created targets (on Qt 6.12 that is Qt's self-dependency alone).
    // The source scope may name any stage (srcSubpass is VK_SUBPASS_EXTERNAL),
    // so it also covers TRANSFER_WRITE: that is the blitter's vkCmdCopyImage
    // staging the backdrop, and the render pass then LOADs the copied colour
    // attachment. The destination scope is limited to stages the subpass'
    // graphics pipeline actually supports - naming TRANSFER there is invalid
    // (VUID-VkRenderPassCreateInfo-pDependencies-00838) because a
    // VK_PIPELINE_BIND_POINT_GRAPHICS subpass has no transfer stage.
    VkPipelineStageFlags destinationStages =
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkPipelineStageFlags sourceStages = destinationStages
        | VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkAccessFlags sourceAccess = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
        | VK_ACCESS_TRANSFER_WRITE_BIT;
    VkAccessFlags destinationAccess = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
        | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const auto &description = renderTarget->description();
    if (description.depthTexture() || description.depthStencilBuffer()) {
        destinationStages |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
            | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        sourceStages |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
            | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        sourceAccess |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        destinationAccess |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
            | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }

    auto *vulkanDescriptor = static_cast<QVkRenderPassDescriptor *>(
        descriptor.get());
    VkSubpassDependency dependency = {};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = sourceStages;
    dependency.dstStageMask = destinationStages;
    dependency.srcAccessMask = sourceAccess;
    dependency.dstAccessMask = destinationAccess;
    dependency.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

    const auto dependencyMatches = [&dependency] (
                                       const VkSubpassDependency &candidate) {
        return candidate.srcSubpass == dependency.srcSubpass
            && candidate.dstSubpass == dependency.dstSubpass
            && candidate.srcStageMask == dependency.srcStageMask
            && candidate.dstStageMask == dependency.dstStageMask
            && candidate.srcAccessMask == dependency.srcAccessMask
            && candidate.dstAccessMask == dependency.dstAccessMask
            && candidate.dependencyFlags == dependency.dependencyFlags;
    };
    if (vulkanDescriptor->subpassDeps.size() == 1
        && dependencyMatches(vulkanDescriptor->subpassDeps[0])) {
        return descriptor;
    }

    if (vulkanDescriptor->subpassDeps.size() == 1
        && isQtOffscreenSelfDependency(vulkanDescriptor->subpassDeps[0],
                                       vulkanDescriptor->multiViewCount)) {
        // Qt's self-dependency must stay, and the external dependency is still
        // required for the implicit LOAD and for the blitter's vkCmdCopyImage.
        // The QVarLengthArray capacity is two, so this cannot reallocate.
        vulkanDescriptor->subpassDeps.append(dependency);
        std::unique_ptr<QRhiRenderPassDescriptor> synchronizedDescriptor(
            vulkanDescriptor->newCompatibleRenderPassDescriptor());
        if (!synchronizedDescriptor) {
            qCWarning(lcWlRenderHelper)
                << "Failed to create synchronized Vulkan render pass"
                << "target" << targetName
                << "flags" << flags.toInt();
            return {};
        }

        if (WVulkanTrace::enabled()) {
            qCDebug(lcWlRenderHelper).noquote()
                << QStringLiteral("VKTRACE event=render-pass-dependency target=%1 colorLoad=%2 depthStencilLoad=%3 srcStages=0x%4 dstStages=0x%5 srcAccess=0x%6 dstAccess=0x%7 qtSelfDependency=1")
                       .arg(QString::fromUtf8(targetName))
                       .arg(preserveColor)
                       .arg(preserveDepthStencil)
                       .arg(quint32(sourceStages), 0, 16)
                       .arg(quint32(destinationStages), 0, 16)
                       .arg(quint32(sourceAccess), 0, 16)
                       .arg(quint32(destinationAccess), 0, 16);
        }
        return synchronizedDescriptor;
    }

    if (vulkanDescriptor->subpassDeps.size() == 2) {
        const bool firstIsSelf = isQtOffscreenSelfDependency(
            vulkanDescriptor->subpassDeps[0], vulkanDescriptor->multiViewCount);
        const bool secondIsSelf = isQtOffscreenSelfDependency(
            vulkanDescriptor->subpassDeps[1], vulkanDescriptor->multiViewCount);
        const bool firstIsExternal = dependencyMatches(
            vulkanDescriptor->subpassDeps[0]);
        const bool secondIsExternal = dependencyMatches(
            vulkanDescriptor->subpassDeps[1]);
        if ((firstIsSelf && secondIsExternal)
            || (firstIsExternal && secondIsSelf)) {
            return descriptor;
        }
    }

    if (!vulkanDescriptor->subpassDeps.isEmpty()) {
        qCWarning(lcWlRenderHelper)
            << "Cannot normalize Vulkan render-pass dependencies"
            << "target" << targetName
            << "existingDependencyCount"
            << vulkanDescriptor->subpassDeps.size();
        return {};
    }
    // The descriptor returned above already owns a native VkRenderPass. Clone
    // it after extending the private Vulkan description so the clone's native
    // render pass is created with the dependency. Destroying the temporary
    // descriptor queues its native render pass for QRhi's normal deferred
    // destruction.
    vulkanDescriptor->subpassDeps.append(dependency);
    std::unique_ptr<QRhiRenderPassDescriptor> synchronizedDescriptor(
        vulkanDescriptor->newCompatibleRenderPassDescriptor());
    if (!synchronizedDescriptor) {
        qCWarning(lcWlRenderHelper)
            << "Failed to create synchronized Vulkan render pass"
            << "target" << targetName
            << "flags" << flags.toInt();
        return {};
    }

    if (WVulkanTrace::enabled()) {
        qCDebug(lcWlRenderHelper).noquote()
            << QStringLiteral("VKTRACE event=render-pass-dependency target=%1 colorLoad=%2 depthStencilLoad=%3 srcStages=0x%4 dstStages=0x%5 srcAccess=0x%6 dstAccess=0x%7")
                   .arg(QString::fromUtf8(targetName))
                   .arg(preserveColor)
                   .arg(preserveDepthStencil)
                   .arg(quint32(sourceStages), 0, 16)
                   .arg(quint32(destinationStages), 0, 16)
                   .arg(quint32(sourceAccess), 0, 16)
                   .arg(quint32(destinationAccess), 0, 16);
    }
    return synchronizedDescriptor;
#else
    Q_UNUSED(targetName);
    return {};
#endif
}

static bool recreateVulkanRenderTarget(BufferData *data, QRhiTextureRenderTarget::Flags flags)
{
    auto renderTarget = static_cast<QRhiTextureRenderTarget *>(
        data->windowRenderTarget.rt.renderTarget);
    auto &rpDesc = data->windowRenderTarget.res.rpDesc;
    Q_ASSERT(renderTarget);
    renderTarget->destroy();
    renderTarget->setFlags(flags);

    auto newRpDesc = WRenderHelper::newCompatibleRenderPassDescriptor(
        renderTarget, renderTarget->name());
    if (!newRpDesc)
        return false;
    delete rpDesc;
    rpDesc = newRpDesc.release();
    renderTarget->setRenderPassDescriptor(rpDesc);
    return renderTarget->create();
}

#ifdef ENABLE_VULKAN_RENDER
static bool seedExactVulkanTexture(QRhi *rhi, QRhiTexture *texture,
                                   VkImage image, VkImageLayout layout,
                                   VkFormat format, quint32 mipLevelCount,
                                   VkSampleCountFlagBits samples, bool hasAlpha);
#endif

// Copy from qquickrendertarget.cpp
static bool createRhiRenderTarget(const QRhiColorAttachment &colorAttachment,
                                  const QSize &pixelSize,
                                  int sampleCount,
                                  QRhi *rhi,
                                  QQuickWindowRenderTarget &dst,
                                  QRhiTextureRenderTarget::Flags flags = {},
                                  bool withDepthStencil = true,
                                  QRhiRenderBuffer *sharedDepthStencil = nullptr)
{
    // Unclipped 2D targets on both GLES2 and Vulkan omit the depth-stencil
    // attachment entirely; clip nodes request it explicitly through
    // Renderer::needsDepthStencil(). This avoids allocating and clearing a
    // full-size depth attachment for the common painter-order case.
    //
    // The Vulkan preserve target reuses the main target's depth-stencil render
    // buffer when both are created. They are never active at the same time and
    // the preserve target does not preserve depth contents, so a second
    // full-size depth buffer is pure waste.
    std::unique_ptr<QRhiRenderBuffer> depthStencil;
    if (withDepthStencil && !sharedDepthStencil) {
        depthStencil.reset(
            rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, pixelSize, sampleCount));
        if (!depthStencil->create()) {
            qCWarning(lcWlRenderHelper, "Failed to build depth-stencil buffer for QQuickRenderTarget");
            return false;
        }
    }

    QRhiTextureRenderTargetDescription rtDesc(colorAttachment);
    if (sharedDepthStencil)
        rtDesc.setDepthStencilBuffer(sharedDepthStencil);
    else if (depthStencil)
        rtDesc.setDepthStencilBuffer(depthStencil.get());
    std::unique_ptr<QRhiTextureRenderTarget> rt(rhi->newTextureRenderTarget(rtDesc, flags));
    std::unique_ptr<QRhiRenderPassDescriptor> rp;
    if (rhi->backend() == QRhi::Vulkan) {
        rp = WRenderHelper::newCompatibleRenderPassDescriptor(
            rt.get(), QByteArrayLiteral("WaylibTextureRenderTarget"));
        if (!rp) {
            qCWarning(lcWlRenderHelper,
                      "Failed to build Vulkan render pass for QQuickRenderTarget");
            return false;
        }
    } else {
        // Preserve the non-Vulkan render-target path exactly as provided by
        // QRhi; in particular, do not change GLES2 render-pass behavior.
        rp.reset(rt->newCompatibleRenderPassDescriptor());
    }
    rt->setRenderPassDescriptor(rp.get());

    if (!rt->create()) {
        qCWarning(lcWlRenderHelper, "Failed to build texture render target for QQuickRenderTarget");
        return false;
    }

    rt->setName(QByteArrayLiteral("WaylibTextureRenderTarget"));
    dst.rt.renderTarget = rt.release();
    dst.res.rpDesc = rp.release();
    dst.implicitBuffers.depthStencil = depthStencil.release();
    dst.rt.owns = true; // ownership of the native resource itself is not transferred but the QRhi objects are on us now
    return true;
}

static bool createRhiRenderTarget(QRhi *rhi, const QQuickRenderTarget &source, BufferData &data,
                           QRhiTextureRenderTarget::Flags rtFlags = {},
                           QRhiTexture::Flags extraTextureFlags = {},
                           bool withDepthStencil = true)
{
    auto &dst = data.windowRenderTarget;
    auto rtd = QQuickRenderTargetPrivate::get(&source);

    switch (rtd->type) {
    case QQuickRenderTargetPrivate::Type::NativeTexture: {
        const auto format = rtd->u.nativeTexture.rhiFormat == QRhiTexture::UnknownFormat ? QRhiTexture::RGBA8
                                                                                         : QRhiTexture::Format(rtd->u.nativeTexture.rhiFormat);
        const auto textureFlags = QRhiTexture::RenderTarget | extraTextureFlags | QRhiTexture::Flags(
                               rtd->u.nativeTexture.rhiFormatFlags);
        std::unique_ptr<QRhiTexture> texture(rhi->newTexture(format, rtd->pixelSize, rtd->sampleCount, textureFlags));
        texture->setName(QByteArrayLiteral("WaylibTexture"));
        bool seeded = false;
#ifdef ENABLE_VULKAN_RENDER
        const int exactVkFormat = data.renderTargetVkFormat;
        // QQuickRenderTarget only carries the QRhi texture format, which cannot
        // distinguish the two packed 10-bit channel orders. When the exact
        // wlroots format is known, seed the texture with it so the render pass
        // attachment and the sampling view use the imported image's real
        // format instead of QVkTexture's hardcoded A2B10G10R10 for RGB10A2.
        if (exactVkFormat != 0 && rhi->backend() == QRhi::Vulkan
            && rtd->sampleCount == 1) {
            seeded = seedExactVulkanTexture(rhi, texture.get(),
                                            VkImage(rtd->u.nativeTexture.object),
                                            VkImageLayout(rtd->u.nativeTexture.layoutOrState),
                                            VkFormat(exactVkFormat), 1,
                                            VK_SAMPLE_COUNT_1_BIT, true);
        }
#endif
        if (!seeded) {
            if (!texture->createFrom({ rtd->u.nativeTexture.object, rtd->u.nativeTexture.layoutOrState }))
                return false;
        }
        QRhiColorAttachment att(texture.get());
        if (!createRhiRenderTarget(att, rtd->pixelSize, rtd->sampleCount, rhi, dst, rtFlags, withDepthStencil))
            return false;
        dst.res.texture = texture.release();
        return true;
    }
    case QQuickRenderTargetPrivate::Type::NativeRenderbuffer: {
        std::unique_ptr<QRhiRenderBuffer> renderbuffer(rhi->newRenderBuffer(QRhiRenderBuffer::Color, rtd->pixelSize, rtd->sampleCount));
        if (!renderbuffer->createFrom({ rtd->u.nativeRenderbufferObject })) {
            qCWarning(lcWlRenderHelper, "Failed to build wrapper renderbuffer for QQuickRenderTarget");
            return false;
        }
        QRhiColorAttachment att(renderbuffer.get());
        if (!createRhiRenderTarget(att, rtd->pixelSize, rtd->sampleCount, rhi, dst, rtFlags, withDepthStencil))
            return false;
        renderbuffer->setName(QByteArrayLiteral("WaylibRenderBuffer"));
        dst.res.renderBuffer = renderbuffer.release();
        return true;
    }

    default:
        break;
    }

    return false;
}
// Copy end

class Q_DECL_HIDDEN WRenderHelperPrivate : public WObjectPrivate
{
public:
    WRenderHelperPrivate(WRenderHelper *qq, wlr_renderer *renderer)
        : WObjectPrivate(qq)
        , renderer(renderer)
    {}
    ~WRenderHelperPrivate() {
        resetRenderBuffer(false);
        cleanupRetiredRenderBuffers(true);
    }

    struct RetiredBuffers {
        QList<std::shared_ptr<BufferData>> buffers;
    };

    bool shouldDeferRenderBufferCleanup() const;
    void resetRenderBuffer(bool defer);
    void cleanupRetiredRenderBuffers(bool force);
    void onBufferDestroy(BufferData *data);
    static bool ensureRhiRenderTarget(QQuickRenderControl *rc, BufferData *data,
                                      QRhiTextureRenderTarget::Flags flags,
                                      QRhiTexture::Flags extraTextureFlags = {},
                                      bool withDepthStencil = true);
    bool ensureVulkanBackdropRenderTargets(QQuickRenderControl *rc,
                                           BufferData *data,
                                           bool withDepthStencil);

    W_DECLARE_PUBLIC(WRenderHelper)
    wlr_renderer *renderer;
    QList<std::shared_ptr<BufferData>> buffers;
    QList<RetiredBuffers> retiredBuffers;
    std::weak_ptr<BufferData> lastBuffer;

    QSize size;
};

bool WRenderHelper::hasVulkanSupport()
{
#ifdef ENABLE_VULKAN_RENDER
    return true;
#else
    return false;
#endif
}

bool WRenderHelper::isVulkanRenderer(wlr_renderer *renderer)
{
#ifdef ENABLE_VULKAN_RENDER
    return renderer && wlr_renderer_is_vk(renderer);
#else
    Q_UNUSED(renderer);
    return false;
#endif
}

bool WRenderHelperPrivate::shouldDeferRenderBufferCleanup() const
{
    return WRenderHelper::isVulkanRenderer(renderer);
}

void WRenderHelperPrivate::resetRenderBuffer(bool defer)
{
    if (defer && !buffers.isEmpty()) {
        retiredBuffers.append({buffers});
    }
    buffers.clear();
    lastBuffer.reset();
}

void WRenderHelperPrivate::cleanupRetiredRenderBuffers(bool force)
{
    if (retiredBuffers.isEmpty())
        return;

    Q_UNUSED(force);
    // Qt 6.12 does not wait for the frame in endOffscreenFrame(), and QRhi
    // still defers native image-view release to the next
    // executeDeferredReleases(). Detach the QRhi wrappers
    // now (their destructors enqueue native releases with lastActiveFrameSlot)
    // but keep the wlroots buffer alive until the slot that last used it has
    // completed and QRhi's executeDeferredReleases() has destroyed the native
    // image views. The callback below only drops the last wlroots-side
    // reference; it must never run before the native release.
    QList<std::shared_ptr<BufferData>> pending;
    for (auto &batch : retiredBuffers)
        pending.append(batch.buffers);
    retiredBuffers.clear();

    for (auto &data : pending) {
        if (!data)
            continue;

        QRhi *rhi = data->vulkanBackdropRhi;
        data->resetWindowRenderTarget();
        // Do not keep QQuickRenderTarget objects that point at the destroyed
        // QRhi render targets alive across the retirement window.
        data->renderTarget = {};
        data->preserveRenderTarget = {};
        data->vulkanBackdropRenderTarget = {};
        data->vulkanBackdropPreserveRenderTarget = {};

        if (rhi) {
            WRenderHelper::retireVulkanResource(
                rhi, [data] () mutable { data.reset(); });
        } else {
            data.reset();
        }
    }
}

void WRenderHelperPrivate::onBufferDestroy(BufferData *data)
{
    // wlr_buffer_finish asserts the destroy/release listener lists are empty
    // right after emitting destroy; detach while handling it.
    if (data->bufferListenerOwner)
        data->bufferListenerOwner->removeListeners(data->bufferListenerOwner.get());
    for (int i = 0; i < buffers.count(); ++i) {
        auto entry = buffers[i];
        if (entry.get() == data) {
            auto locked = lastBuffer.lock();
            if (locked && locked == entry)
                lastBuffer.reset();
            buffers.removeAt(i);
            break;
        }
    }
}

bool WRenderHelperPrivate::ensureRhiRenderTarget(QQuickRenderControl *rc,
                                                 BufferData *data,
                                                 QRhiTextureRenderTarget::Flags flags,
                                                 QRhiTexture::Flags extraTextureFlags,
                                                 bool withDepthStencil)
{
    data->resetWindowRenderTarget();
    auto rhi = rc->rhi();
    // data->renderTarget is an RhiRenderTarget after the first successful
    // build; keep the original native description for rebuilds.
    auto tmp = data->nativeRenderTarget.isNull() ? data->renderTarget
                                                 : data->nativeRenderTarget;
    bool ok = createRhiRenderTarget(rhi, tmp, *data, flags, extraTextureFlags, withDepthStencil);
    if (!ok)
        return false;
    data->renderTarget = QQuickRenderTarget::fromRhiRenderTarget(data->windowRenderTarget.rt.renderTarget);
    data->renderTarget.setDevicePixelRatio(tmp.devicePixelRatio());
    data->renderTarget.setMirrorVertically(tmp.mirrorVertically());

    if (rhi->backend() == QRhi::Vulkan) {
        auto rtd = QQuickRenderTargetPrivate::get(&tmp);
        auto colorTexture = data->windowRenderTarget.res.texture;
        if (!colorTexture) {
            qCWarning(lcWlRenderHelper)
                << "Failed to build Vulkan preserve render target: missing shared QRhi texture";
            return false;
        }

        QRhiColorAttachment colorAttachment(colorTexture);
        // Reuse the main target's depth-stencil attachment instead of
        // allocating a second full-size buffer. They are never active at the
        // same time and the preserve target clears depth on load.
        QRhiRenderBuffer *sharedDepthStencil = withDepthStencil
            ? data->windowRenderTarget.implicitBuffers.depthStencil
            : nullptr;
        ok = createRhiRenderTarget(colorAttachment,
                                   rtd->pixelSize,
                                   rtd->sampleCount,
                                   rhi,
                                   data->preserveWindowRenderTarget,
                                   QRhiTextureRenderTarget::PreserveColorContents,
                                   withDepthStencil,
                                   sharedDepthStencil);
        if (!ok) {
            qCWarning(lcWlRenderHelper) << "Failed to build Vulkan preserve render target for QQuickRenderTarget";
            return false;
        }
        data->preserveRenderTarget = QQuickRenderTarget::fromRhiRenderTarget(data->preserveWindowRenderTarget.rt.renderTarget);
        data->preserveRenderTarget.setDevicePixelRatio(tmp.devicePixelRatio());
        data->preserveRenderTarget.setMirrorVertically(tmp.mirrorVertically());
    }

    // Every BufferData owning QRhi objects must release them from ~QRhi's
    // runCleanup(), before the VmaAllocator they are backed by dies (see
    // registerVulkanRhiTeardownCleanup).
    if (rhi->backend() == QRhi::Vulkan)
        data->registerVulkanRhiTeardownCleanup(rhi);
    data->depthStencilUsed = withDepthStencil;

    if (auto texture = data->windowRenderTarget.res.texture) {
        RhiRenderEntry entry { data->windowRenderTarget.rt.renderTarget, texture, data->buffer.get() };
        entry.sampleable = data->sampleable;
        s_rhiRenderBuffers->append(entry);
        if (data->preserveWindowRenderTarget.rt.renderTarget) {
            s_rhiRenderBuffers->append({ data->preserveWindowRenderTarget.rt.renderTarget,
                                         texture, data->buffer.get(),
                                         data->sampleable });
        }
    }
    return true;
}

#ifdef ENABLE_VULKAN_RENDER
bool WRenderHelperPrivate::ensureVulkanBackdropRenderTargets(QQuickRenderControl *rc,
                                                             BufferData *data,
                                                             bool withDepthStencil)
{
    if (data->vulkanBackdropWindowRenderTarget.rt.renderTarget
        && data->vulkanBackdropPreserveWindowRenderTarget.rt.renderTarget
        && data->vulkanBackdropHasDepth == withDepthStencil) {
        return true;
    }
    if (data->vulkanBackdropUnavailableLogged)
        return false;

    QRhi *rhi = rc ? rc->rhi() : nullptr;
    auto colorTexture = data->windowRenderTarget.res.texture;
    const auto *nativeHandles = rhi && rhi->backend() == QRhi::Vulkan
        ? static_cast<const QRhiVulkanNativeHandles *>(rhi->nativeHandles())
        : nullptr;
    // A single-source Vulkan blitter never advertises DepthAwareRendering, so
    // Qt disables the 2D depth buffer for the whole batch renderer and the
    // backdrop targets can be depth-free. Otherwise the main target may still
    // have a depth attachment (normal 2D rendering, or extra layer sources);
    // share that one buffer with the backdrop targets instead of allocating
    // two more. The blitter and layer composite passes never use depth, while
    // the other source may.
    const bool sameDevice = renderer && wlr_renderer_is_vk(renderer) && nativeHandles
        && nativeHandles->physDev == wlr_vk_renderer_get_physical_device(renderer)
        && nativeHandles->dev == wlr_vk_renderer_get_device(renderer)
        && nativeHandles->gfxQueueFamilyIdx == wlr_vk_renderer_get_queue_family(renderer)
        && nativeHandles->gfxQueue == waylib_vk_renderer_get_queue(renderer);
    // The copy path needs TRANSFER_SRC; the direct full-canvas path only needs
    // SAMPLED. Accept either so a format that can only be sampled directly is
    // not rejected before WRenderBufferNode::prepare() can choose direct.
    const bool canTransfer =
        colorTexture && colorTexture->flags().testFlag(QRhiTexture::UsedAsTransferSource);
    const bool canSample = data->sampleable;
    if (!rhi || rhi->backend() != QRhi::Vulkan || !colorTexture
        || colorTexture->sampleCount() != 1
        || (!canTransfer && !canSample)
        || !sameDevice) {
        if (!data->vulkanBackdropUnavailableLogged) {
            qCWarning(lcWlRenderHelper)
                << "Vulkan backdrop targets are unavailable"
                << "reason" << "incompatible renderer, device, or color attachment"
                << "rhi" << rhi
                << "colorTexture" << colorTexture
                << "sampleCount" << (colorTexture ? colorTexture->sampleCount() : 0)
                << "transferSource"
                << (colorTexture
                    && colorTexture->flags().testFlag(QRhiTexture::UsedAsTransferSource))
                << "sameDevice" << sameDevice;
            data->vulkanBackdropUnavailableLogged = true;
        }
        return false;
    }

    BufferData::cleanupWindowRenderTarget(data->vulkanBackdropPreserveWindowRenderTarget);
    BufferData::cleanupWindowRenderTarget(data->vulkanBackdropWindowRenderTarget);
    data->vulkanBackdropRenderTarget = {};
    data->vulkanBackdropPreserveRenderTarget = {};

    const QSize pixelSize = colorTexture->pixelSize();
    const int sampleCount = colorTexture->sampleCount();
    const QRhiColorAttachment colorAttachment(colorTexture);
    QRhiRenderBuffer *sharedDepthStencil = withDepthStencil
        ? data->windowRenderTarget.implicitBuffers.depthStencil
        : nullptr;

    bool ok = createRhiRenderTarget(colorAttachment, pixelSize, sampleCount, rhi,
                                    data->vulkanBackdropWindowRenderTarget,
                                    QRhiTextureRenderTarget::Flags{},
                                    withDepthStencil,
                                    sharedDepthStencil);
    if (ok) {
        // The preserve target doubles as the resume target: the blitter resumes
        // the outer pass on it after the effect layers sampled the canvas, and
        // both uses need exactly PreserveColorContents. If the main target did
        // not own a depth buffer, the clear target just created one; share it
        // with the preserve target instead of allocating a second.
        QRhiRenderBuffer *preserveDepthStencil = withDepthStencil
            ? (sharedDepthStencil
                   ? sharedDepthStencil
                   : data->vulkanBackdropWindowRenderTarget.implicitBuffers.depthStencil)
            : nullptr;
        ok = createRhiRenderTarget(colorAttachment, pixelSize, sampleCount, rhi,
                                   data->vulkanBackdropPreserveWindowRenderTarget,
                                   QRhiTextureRenderTarget::PreserveColorContents,
                                   withDepthStencil,
                                   preserveDepthStencil);
    }

    if (!ok) {
        BufferData::cleanupWindowRenderTarget(data->vulkanBackdropPreserveWindowRenderTarget);
        BufferData::cleanupWindowRenderTarget(data->vulkanBackdropWindowRenderTarget);
        if (!data->vulkanBackdropUnavailableLogged) {
            qCWarning(lcWlRenderHelper)
                << "Vulkan backdrop targets are unavailable"
                << "reason" << "target creation failed"
                << "pixelSize" << pixelSize
                << "sampleCount" << sampleCount;
            data->vulkanBackdropUnavailableLogged = true;
        }
        return false;
    }

    // Idempotent: usually already registered by ensureRhiRenderTarget().
    data->registerVulkanRhiTeardownCleanup(rhi);

    const auto makeQuickTarget = [&] (QQuickWindowRenderTarget &windowTarget) {
        QQuickRenderTarget target = QQuickRenderTarget::fromRhiRenderTarget(
            windowTarget.rt.renderTarget);
        target.setDevicePixelRatio(data->renderTarget.devicePixelRatio());
        target.setMirrorVertically(data->renderTarget.mirrorVertically());
        return target;
    };
    data->vulkanBackdropRenderTarget = makeQuickTarget(
        data->vulkanBackdropWindowRenderTarget);
    data->vulkanBackdropPreserveRenderTarget = makeQuickTarget(
        data->vulkanBackdropPreserveWindowRenderTarget);
    data->vulkanBackdropHasDepth = withDepthStencil;

    s_rhiRenderBuffers->append({
        data->vulkanBackdropWindowRenderTarget.rt.renderTarget,
        colorTexture, data->buffer, data->sampleable });
    s_rhiRenderBuffers->append({
        data->vulkanBackdropPreserveWindowRenderTarget.rt.renderTarget,
        colorTexture, data->buffer, data->sampleable });

    if (WVulkanTrace::enabled()) {
        qCDebug(lcWlRenderHelper).noquote()
            << QStringLiteral("VKTRACE event=blitter-targets-create buffer=%1 color=%2 clear=%3 preserveColor=%4 resume=%5 depth=%6 size=%7x%8")
                   .arg(quintptr(data->buffer.get()), 0, 16)
                   .arg(quintptr(colorTexture), 0, 16)
                   .arg(quintptr(data->vulkanBackdropWindowRenderTarget.rt.renderTarget), 0, 16)
                   .arg(quintptr(data->vulkanBackdropPreserveWindowRenderTarget.rt.renderTarget), 0, 16)
                   .arg(quintptr(data->vulkanBackdropPreserveWindowRenderTarget.rt.renderTarget), 0, 16)
                   .arg(withDepthStencil)
                   .arg(pixelSize.width())
                   .arg(pixelSize.height());
    }

    return true;
}
#else
bool WRenderHelperPrivate::ensureVulkanBackdropRenderTargets(QQuickRenderControl *, BufferData *, bool)
{
    return false;
}
#endif

WRenderHelper::WRenderHelper(wlr_renderer *renderer, QObject *parent)
    : QObject(parent)
    , WObject(*new WRenderHelperPrivate(this, renderer))
{

}

QSize WRenderHelper::size() const
{
    W_DC(WRenderHelper);
    return d->size;
}

void WRenderHelper::setSize(const QSize &size)
{
    W_D(WRenderHelper);
    if (d->size == size)
        return;
    d->size = size;
    d->resetRenderBuffer(d->shouldDeferRenderBufferCleanup());

    Q_EMIT sizeChanged();
}

void WRenderHelper::invalidateRenderBuffers()
{
    W_D(WRenderHelper);
    d->resetRenderBuffer(d->shouldDeferRenderBufferCleanup());
}

void WRenderHelper::cleanupRetiredRenderResources(bool force)
{
    W_D(WRenderHelper);
    d->cleanupRetiredRenderBuffers(force);
}

#ifdef ENABLE_VULKAN_RENDER
bool WRenderHelper::acquireRenderBuffer(QQuickRenderControl *rc, wlr_buffer *buffer, const char *purpose)
{
    W_D(WRenderHelper);
    if (!d->renderer || !wlr_renderer_is_vk(d->renderer))
        return true;

    wlr_vk_image_attribs attribs = {};
    if (!getVulkanRenderBufferAttribs(d->renderer, buffer, purpose, &attribs))
        return false;

    if (!rc || !rc->rhi() || rc->rhi()->backend() != QRhi::Vulkan) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer acquire failed: missing Vulkan QRhi"
                                    << "purpose" << purpose
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "layout" << vkImageLayoutName(attribs.layout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    if (rc->rhi()->isDeviceLost() || !rc->rhi()->isRecordingFrame()) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer acquire failed: QRhi frame is not usable"
                                    << "purpose" << purpose
                                    << "deviceLost" << rc->rhi()->isDeviceLost()
                                    << "recordingFrame" << rc->rhi()->isRecordingFrame()
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "layout" << vkImageLayoutName(attribs.layout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    auto commandBuffer = rc->commandBuffer();
    if (!commandBuffer) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer acquire failed: missing QRhi command buffer"
                                    << "purpose" << purpose
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "layout" << vkImageLayoutName(attribs.layout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    commandBuffer->beginExternal();
    auto handles = static_cast<const QRhiVulkanCommandBufferNativeHandles *>(commandBuffer->nativeHandles());
    if (!handles || handles->commandBuffer == VK_NULL_HANDLE) {
        commandBuffer->endExternal();
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer acquire failed: missing native Vulkan command buffer"
                                    << "purpose" << purpose
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "layout" << vkImageLayoutName(attribs.layout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    // Queue-family ownership barriers are illegal inside a pass instance; all
    // render buffer acquires must be recorded between QRhi passes.
    if (Q_UNLIKELY(qtVulkanPassIsRecording(commandBuffer))) {
        commandBuffer->endExternal();
        qCCritical(lcWlRenderHelper)
            << "Vulkan render buffer acquire requested inside an active QRhi pass"
            << "purpose" << purpose << "buffer" << buffer;
        return false;
    }

    const bool ok = waylib_vk_renderer_record_render_buffer_acquire(
        d->renderer, buffer, handles->commandBuffer);
    commandBuffer->endExternal();

    if (!ok) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer acquire failed"
                                    << "purpose" << purpose
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "layout" << vkImageLayoutName(attribs.layout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    qCDebug(lcWlRenderHelper) << "Vulkan render buffer acquire recorded"
                              << "purpose" << purpose
                              << "buffer" << buffer
                              << "image" << vkImageName(attribs.image)
                              << "layout" << vkImageLayoutName(attribs.layout)
                              << "format" << hex32(attribs.format)
                              << "size" << wlrBufferSize(buffer);
    return true;
}

bool WRenderHelper::releaseRenderBuffer(QQuickRenderControl *rc,
                                        wlr_buffer *buffer,
                                        QRhiTexture *renderTargetTexture,
                                        const char *purpose)
{
    W_D(WRenderHelper);
    if (!d->renderer || !wlr_renderer_is_vk(d->renderer))
        return true;

    wlr_vk_image_attribs attribs = {};
    if (!getVulkanRenderBufferAttribs(d->renderer, buffer, purpose, &attribs))
        return false;

    if (!renderTargetTexture) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer release failed: missing Qt render target texture"
                                    << "purpose" << purpose
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "layout" << vkImageLayoutName(attribs.layout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    if (!rc || !rc->rhi() || rc->rhi()->backend() != QRhi::Vulkan) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer release failed: missing Vulkan QRhi"
                                    << "purpose" << purpose
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "layout" << vkImageLayoutName(attribs.layout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    if (rc->rhi()->isDeviceLost() || !rc->rhi()->isRecordingFrame()) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer release failed: QRhi frame is not usable"
                                    << "purpose" << purpose
                                    << "deviceLost" << rc->rhi()->isDeviceLost()
                                    << "recordingFrame" << rc->rhi()->isRecordingFrame()
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "layout" << vkImageLayoutName(attribs.layout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    auto commandBuffer = rc->commandBuffer();
    if (!commandBuffer) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer release failed: missing QRhi command buffer"
                                    << "purpose" << purpose
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "layout" << vkImageLayoutName(attribs.layout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    const auto nativeTexture = renderTargetTexture->nativeTexture();
    const auto oldLayout = VkImageLayout(nativeTexture.layout);
    if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer release failed: Qt render target layout is undefined"
                                    << "purpose" << purpose
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "wlrootsLayout" << vkImageLayoutName(attribs.layout)
                                    << "oldLayout" << vkImageLayoutName(oldLayout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    commandBuffer->beginExternal();
    auto handles = static_cast<const QRhiVulkanCommandBufferNativeHandles *>(commandBuffer->nativeHandles());
    if (!handles || handles->commandBuffer == VK_NULL_HANDLE) {
        commandBuffer->endExternal();
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer release failed: missing native Vulkan command buffer"
                                    << "purpose" << purpose
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "wlrootsLayout" << vkImageLayoutName(attribs.layout)
                                    << "oldLayout" << vkImageLayoutName(oldLayout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    // Ownership-release barriers are illegal inside a pass instance.
    if (Q_UNLIKELY(qtVulkanPassIsRecording(commandBuffer))) {
        commandBuffer->endExternal();
        qCCritical(lcWlRenderHelper)
            << "Vulkan render buffer release requested inside an active QRhi pass"
            << "purpose" << purpose << "buffer" << buffer;
        return false;
    }

    const bool ok = waylib_vk_renderer_record_render_buffer_release(
        d->renderer, buffer, handles->commandBuffer, oldLayout);
    commandBuffer->endExternal();

    if (!ok) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer release failed"
                                    << "purpose" << purpose
                                    << "buffer" << buffer
                                    << "image" << vkImageName(attribs.image)
                                    << "wlrootsLayout" << vkImageLayoutName(attribs.layout)
                                    << "oldLayout" << vkImageLayoutName(oldLayout)
                                    << "format" << hex32(attribs.format)
                                    << "size" << wlrBufferSize(buffer);
        return false;
    }

    // wlroots has recorded a transition and ownership release to GENERAL.
    // Keep QRhi's external-image tracker in sync so that a reused output
    // buffer starts from the layout which will exist after this submission.
    renderTargetTexture->setNativeLayout(VK_IMAGE_LAYOUT_GENERAL);

    qCDebug(lcWlRenderHelper) << "Vulkan render buffer release recorded"
                              << "purpose" << purpose
                              << "buffer" << buffer
                              << "image" << vkImageName(attribs.image)
                              << "wlrootsLayout" << vkImageLayoutName(attribs.layout)
                              << "oldLayout" << vkImageLayoutName(oldLayout)
                              << "format" << hex32(attribs.format)
                              << "size" << wlrBufferSize(buffer);
    return true;
}
#else
bool WRenderHelper::acquireRenderBuffer(QQuickRenderControl *, wlr_buffer *, const char *) { return true; }
bool WRenderHelper::releaseRenderBuffer(QQuickRenderControl *, wlr_buffer *, QRhiTexture *, const char *) { return true; }
#endif

QSGRendererInterface::GraphicsApi WRenderHelper::getGraphicsApi(QQuickRenderControl *rc)
{
    auto d = QQuickRenderControlPrivate::get(rc);
    return d->sg->rendererInterface(d->rc)->graphicsApi();
}

static QSGRendererInterface::GraphicsApi s_graphicsApi =
    QSGRendererInterface::Unknown;

QSGRendererInterface::GraphicsApi WRenderHelper::getGraphicsApi()
{
    if (s_graphicsApi != QSGRendererInterface::Unknown)
        return s_graphicsApi;

    auto getApi = [] () {
        // Only for get GraphicsApi. Install first so this temporary
        // QQuickRenderControl does not create Qt's default sg.
        WSGContext::ensureInstalled();
        QQuickRenderControl rc;
        return getGraphicsApi(&rc);
    };

    s_graphicsApi = getApi();
    return s_graphicsApi;
}

void WRenderHelper::resetGraphicsApiCache()
{
    s_graphicsApi = QSGRendererInterface::Unknown;
}

class Q_DECL_HIDDEN GLTextureBuffer
{
public:
    GLTextureBuffer(wlr_egl *egl, QSGTexture *texture, int width, int height);

    wlr_buffer *handle() { return &buffer; }

private:
    static const struct wlr_buffer_impl impl;
    static bool get_dmabuf(struct wlr_buffer *buffer, struct wlr_dmabuf_attributes *attribs);
    static void destroy(struct wlr_buffer *buffer);

    static inline GLTextureBuffer *fromBuffer(wlr_buffer *buffer) {
        if (buffer->impl != &GLTextureBuffer::impl)
            return nullptr;
        return W_CONTAINER_OF(buffer, GLTextureBuffer, buffer);
    }

    wlr_buffer buffer;
    wlr_egl *m_egl;
    QSGTexture *m_texture;
};

const struct wlr_buffer_impl GLTextureBuffer::impl = {
    .destroy = GLTextureBuffer::destroy,
    .get_dmabuf = GLTextureBuffer::get_dmabuf,
    .get_shm = NULL,
    .begin_data_ptr_access = NULL,
    .end_data_ptr_access = NULL,
};

GLTextureBuffer::GLTextureBuffer(wlr_egl *egl, QSGTexture *texture, int width, int height)
    : m_egl(egl)
    , m_texture(texture)
{
    wlr_buffer_init(&buffer, &impl, width, height);
}

bool GLTextureBuffer::get_dmabuf(struct wlr_buffer *buffer, wlr_dmabuf_attributes *attribs)
{
    auto *self = GLTextureBuffer::fromBuffer(buffer);
    Q_ASSERT(self);
    auto rhiTexture = self->m_texture->rhiTexture();
    if (!rhiTexture)
        return false;

    auto display = wlr_egl_get_display(self->m_egl);
    auto context = wlr_egl_get_context(self->m_egl);

    EGLImage image = eglCreateImage(display, context,
                                    EGL_GL_TEXTURE_2D,
                                    reinterpret_cast<EGLClientBuffer>(rhiTexture->nativeTexture().object),
                                    nullptr);

    if (image == EGL_NO_IMAGE)
        return false;

    static auto eglExportDMABUFImageQueryMESA =
        reinterpret_cast<PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC>(eglGetProcAddress("eglExportDMABUFImageQueryMESA"));
    static auto eglExportDMABUFImageMESA =
        reinterpret_cast<PFNEGLEXPORTDMABUFIMAGEMESAPROC>(eglGetProcAddress("eglExportDMABUFImageMESA"));

    if (!eglExportDMABUFImageQueryMESA || !eglExportDMABUFImageMESA) {
        eglDestroyImage(display, image);
        return false;
    }

    bool ok = eglExportDMABUFImageQueryMESA(display,
                                            image,
                                            reinterpret_cast<int*>(&attribs->format),
                                            &attribs->n_planes,
                                            &attribs->modifier);
    if (!ok) {
        eglDestroyImage(display, image);
        return false;
    }

    ok = eglExportDMABUFImageMESA(display,
                                  image,
                                  attribs->fd,
                                  reinterpret_cast<int*>(attribs->stride),
                                  reinterpret_cast<int*>(attribs->offset));
    if (!ok) {
        eglDestroyImage(display, image);
        return false;
    }

    attribs->width = self->buffer.width;
    attribs->height = self->buffer.height;

    eglDestroyImage(display, image);
    return true;
}

void GLTextureBuffer::destroy(struct wlr_buffer *buffer)
{
    auto *self = GLTextureBuffer::fromBuffer(buffer);
    Q_ASSERT(self);
    wlr_buffer_finish(buffer);
    delete self;
}

#ifdef ENABLE_VULKAN_RENDER
class Q_DECL_HIDDEN VkTextureBuffer
{
public:
    VkTextureBuffer(VkInstance instance, VkDevice device, QSGTexture *texture, int width, int height);

    wlr_buffer *handle() { return &buffer; }

private:
    static const struct wlr_buffer_impl impl;
    static bool get_dmabuf(struct wlr_buffer *buffer, struct wlr_dmabuf_attributes *attribs);
    static void destroy(struct wlr_buffer *buffer);

    static inline VkTextureBuffer *fromBuffer(wlr_buffer *buffer) {
        if (buffer->impl != &VkTextureBuffer::impl)
            return nullptr;
        return W_CONTAINER_OF(buffer, VkTextureBuffer, buffer);
    }

    wlr_buffer buffer;
    [[maybe_unused]] VkInstance m_instance;
    [[maybe_unused]] VkDevice m_device;
    [[maybe_unused]] QSGTexture *m_texture;
};

const struct wlr_buffer_impl VkTextureBuffer::impl = {
    .destroy = VkTextureBuffer::destroy,
    .get_dmabuf = VkTextureBuffer::get_dmabuf,
    .get_shm = NULL,
    .begin_data_ptr_access = NULL,
    .end_data_ptr_access = NULL,
};

VkTextureBuffer::VkTextureBuffer(VkInstance instance, VkDevice device, QSGTexture *texture, int width, int height)
    : m_instance(instance)
    , m_device(device)
    , m_texture(texture)
{
    wlr_buffer_init(&buffer, &impl, width, height);
}

bool VkTextureBuffer::get_dmabuf([[maybe_unused]] struct wlr_buffer *buffer, [[maybe_unused]] wlr_dmabuf_attributes *attribs)
{
    // TODO
    return false;
}

void VkTextureBuffer::destroy(struct wlr_buffer *buffer)
{
    auto *self = VkTextureBuffer::fromBuffer(buffer);
    Q_ASSERT(self);
    wlr_buffer_finish(buffer);
    delete self;
}
#endif

class Q_DECL_HIDDEN QImageBuffer
{
public:
    QImageBuffer(const QImage &image);
    ~QImageBuffer();

    wlr_buffer *handle() { return &buffer; }

private:
    static const struct wlr_buffer_impl impl;
    static bool get_shm(struct wlr_buffer *buffer, struct wlr_shm_attributes *attribs);
    static bool begin_data_ptr_access(struct wlr_buffer *buffer, uint32_t flags,
                                      void **data, uint32_t *format, size_t *stride);
    static void end_data_ptr_access(struct wlr_buffer *buffer);
    static void destroy(struct wlr_buffer *buffer);

    static QImageBuffer *fromBuffer(wlr_buffer *buffer);

    // QImage is kept behind a raw pointer so this class stays standard-layout
    // (std::unique_ptr is not standard-layout in libstdc++), allowing
    // container_of recovery of the owner from the wlr_buffer.
    wlr_buffer buffer;
    QImage *m_image;
};

const struct wlr_buffer_impl QImageBuffer::impl = {
    .destroy = QImageBuffer::destroy,
    .get_dmabuf = NULL,
    .get_shm = QImageBuffer::get_shm,
    .begin_data_ptr_access = QImageBuffer::begin_data_ptr_access,
    .end_data_ptr_access = QImageBuffer::end_data_ptr_access,
};

QImageBuffer::QImageBuffer(const QImage &image)
    : buffer{}
    , m_image(new QImage(image))
{
    wlr_buffer_init(&buffer, &impl, m_image->width(), m_image->height());
}

QImageBuffer::~QImageBuffer()
{
    delete m_image;
}

QImageBuffer *QImageBuffer::fromBuffer(wlr_buffer *buffer)
{
    if (buffer->impl != &QImageBuffer::impl)
        return nullptr;
    return W_CONTAINER_OF(buffer, QImageBuffer, buffer);
}

bool QImageBuffer::get_shm(struct wlr_buffer *buffer, wlr_shm_attributes *attribs)
{
    auto *self = QImageBuffer::fromBuffer(buffer);
    Q_ASSERT(self);
    attribs->fd = 0;
    attribs->format = WTools::toDrmFormat(self->m_image->format());
    attribs->width = self->m_image->width();
    attribs->height = self->m_image->height();
    attribs->stride = self->m_image->bytesPerLine();
    return true;
}

bool QImageBuffer::begin_data_ptr_access(struct wlr_buffer *buffer, [[maybe_unused]] uint32_t flags, void **data, uint32_t *format, size_t *stride)
{
    auto *self = QImageBuffer::fromBuffer(buffer);
    Q_ASSERT(self);
    *data = self->m_image->bits();
    *format = WTools::toDrmFormat(self->m_image->format());
    *stride = self->m_image->bytesPerLine();

    return true;
}

void QImageBuffer::end_data_ptr_access(struct wlr_buffer * /*buffer*/)
{
}

void QImageBuffer::destroy(struct wlr_buffer *buffer)
{
    auto *self = QImageBuffer::fromBuffer(buffer);
    Q_ASSERT(self);
    wlr_buffer_finish(buffer);
    delete self;
}

wlr_buffer *WRenderHelper::toBuffer(wlr_renderer *renderer, QSGTexture *texture, QSGRendererInterface::GraphicsApi api)
{
    const QSize size = texture->textureSize();

    switch (api) {
    case QSGRendererInterface::OpenGL: {
        Q_ASSERT(wlr_renderer_is_gles2(renderer));
        auto egl = wlr_gles2_renderer_get_egl(renderer);

        return (new GLTextureBuffer(egl, texture, size.width(), size.height()))->handle();
    }
    case QSGRendererInterface::Vulkan: {
        if (!isVulkanRenderer(renderer))
            return nullptr;
#ifdef ENABLE_VULKAN_RENDER
        auto instance = wlr_vk_renderer_get_instance(renderer);
        auto device = wlr_vk_renderer_get_device(renderer);

        return (new VkTextureBuffer(instance, device, texture, size.width(), size.height()))->handle();
#endif
        break;
    }
    case QSGRendererInterface::Software: {
        QImage image;
        if (auto t = qobject_cast<QSGPlainTexture*>(texture)) {
            image = t->image();
        } else if (auto t = qobject_cast<QSGLayer*>(texture)) {
            image = t->toImage();
        } else if (QByteArrayView(texture->metaObject()->className())
                   == QByteArrayView("QSGSoftwarePixmapTexture")) {
            auto t = static_cast<QSGSoftwarePixmapTexture*>(texture);
            image = t->pixmap().toImage();
        } else {
            qFatal("Can't get QImage from QSGTexture, class name: %s", texture->metaObject()->className());
        }

        if (image.isNull())
            return nullptr;

        return (new QImageBuffer(image))->handle();
    }
    default:
        qFatal("Can't get wlr_buffer from QSGTexture, Not supported graphics API.");
        break;
    }

    return nullptr;
}

WRenderHelper::RenderTarget WRenderHelper::acquireRenderTarget(QQuickRenderControl *rc, wlr_buffer *buffer,
                                                               WGlobal::ColorLoadPolicy mode,
                                                               bool useVulkanBackdrop,
                                                               bool withDepthStencil)
{
    W_D(WRenderHelper);
    Q_ASSERT(buffer);

    if (d->size.isEmpty())
        return {};

    const bool isSoftware = wlr_renderer_is_pixman(d->renderer);
    const bool isVulkan = isVulkanRenderer(d->renderer);
    const auto resolvedMode = resolveColorLoadPolicy(mode, isSoftware);
    const bool needPreserve = resolvedMode == WGlobal::ColorLoadPolicy::Preserve;
    const auto flags = rhiRenderTargetFlags(resolvedMode);

    for (int i = 0; i < d->buffers.count(); ++i) {
        auto data = d->buffers[i];
        if (data->buffer == buffer) {
            if (isSoftware && !refreshSoftwarePaintDevice(data.get(), buffer))
                return {};
            if (!isSoftware && withDepthStencil != data->depthStencilUsed) {
                // withDepthStencil is the authoritative decision for this
                // renderer (needsDepthStencil() is based on depth usage,
                // clip nodes and inherited clips). Rebuild in both directions;
                // the transition only happens when a clip or blitter appears
                // or disappears, not every frame. nativeRenderTarget keeps the
                // original native image description so the rebuild does not
                // lose the wlroots image.
                qCWarning(lcWlRenderHelper)
                    << "Recreating render target for buffer" << buffer
                    << "to change depth-stencil from" << data->depthStencilUsed
                    << "to" << withDepthStencil;
                if (!d->ensureRhiRenderTarget(rc, data.get(), flags,
                                              data->renderTargetTextureFlags,
                                              withDepthStencil)) {
                    return {};
                }
            } else if (needPreserve != data->colorPreserved) {
                if (isVulkan) {
                    if (!recreateVulkanRenderTarget(data.get(), flags))
                        return {};
                } else {
                    auto renderTarget = data->windowRenderTarget.rt.renderTarget;
                    if (renderTarget)
                        static_cast<QRhiTextureRenderTarget *>(renderTarget)->setFlags(flags);
                }
            }
            data->colorPreserved = needPreserve;
            d->lastBuffer = data;
            RenderTarget result;
            result.d->data = data;
            if (isVulkan && !acquireRenderBuffer(rc, buffer, "cached-compositor-render-target"))
                return {};
            if (isVulkan && useVulkanBackdrop
                && d->ensureVulkanBackdropRenderTargets(rc, data.get(),
                                                        data->depthStencilUsed)) {
                result.d->selectedTarget = data->vulkanBackdropRenderTarget;
            }
            return result;
        }
    }

    std::unique_ptr<BufferData> bufferData(new BufferData);
    bufferData->buffer = buffer;
    bufferData->colorPreserved = needPreserve;

    QQuickRenderTarget rt;
    QRhiTexture::Flags renderTargetTextureFlags;

    if (isSoftware) {
        WUniquePointer<wlr_texture> texture(
            wlr_texture_from_buffer(d->renderer, buffer));
        if (!texture)
            return {};
        pixman_image_t *image = wlr_pixman_texture_get_image(texture.get());
        void *data = pixman_image_get_data(image);
        if (bufferData->paintDevice.constBits() != data)
            bufferData->paintDevice = WTools::fromPixmanImage(image, data);
        Q_ASSERT(!bufferData->paintDevice.isNull());
        rt = QQuickRenderTarget::fromPaintDevice(&bufferData->paintDevice);
    } else if (isVulkan) {
#ifdef ENABLE_VULKAN_RENDER
        wlr_vk_image_attribs attribs = {};
        if (getVulkanRenderBufferAttribs(d->renderer, buffer, "new-compositor-render-target", &attribs)) {
            rt = QQuickRenderTarget::fromVulkanImage(attribs.image,
                                                     attribs.layout,
                                                     attribs.format,
                                                     wlrBufferSize(buffer));
            // QQuickRenderTarget keeps only the QRhi texture format, which
            // merges the packed 10-bit channel orders; remember the exact
            // wlroots format so the render target texture can be created with
            // a valid image view and the right render-pass attachment format.
            bufferData->renderTargetVkFormat = int(attribs.format);
            bufferData->sampleable = attribs.usage & VK_IMAGE_USAGE_SAMPLED_BIT;
            if (attribs.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
                renderTargetTextureFlags |= QRhiTexture::UsedAsTransferSource;
            qCDebug(lcWlRenderHelper) << "Created Qt Vulkan render target from wlroots render buffer"
                                      << "purpose" << "new-compositor-render-target"
                                      << "buffer" << buffer
                                      << "image" << vkImageName(attribs.image)
                                      << "layout" << vkImageLayoutName(attribs.layout)
                                      << "format" << hex32(attribs.format)
                                      << "usage" << hex32(attribs.usage)
                                      << "size" << wlrBufferSize(buffer);
        }
#endif
    } else if (wlr_renderer_is_gles2(d->renderer)) {
        WUniquePointer<wlr_texture> texture(
            wlr_texture_from_buffer(d->renderer, buffer));
        if (!texture)
            return {};
        wlr_gles2_texture_attribs attribs;
        wlr_gles2_texture_get_attribs(texture.get(), &attribs);

        rt = QQuickRenderTarget::fromOpenGLTexture(attribs.tex, d->size);
        rt.setMirrorVertically(true);
    }

    bufferData->nativeRenderTarget = rt;
    bufferData->renderTarget = rt;
    bufferData->renderTargetTextureFlags = renderTargetTextureFlags;

    if (QSGRendererInterface::isApiRhiBased(getGraphicsApi(rc))) {
        if (!rt.isNull()) {
            // Force convert to Rhi render target
            if (!d->ensureRhiRenderTarget(rc, bufferData.get(), flags,
                                          renderTargetTextureFlags,
                                          withDepthStencil))
                bufferData->renderTarget = {};
        }

        if (bufferData->renderTarget.isNull())
            return {};

        if (isVulkan && !acquireRenderBuffer(rc, buffer, "new-compositor-render-target"))
            return {};
    }

    if (!bufferData->bufferListenerOwner)
        bufferData->bufferListenerOwner = std::make_unique<WListenerOwner>();
    auto *owner = bufferData->bufferListenerOwner.get();
    owner->listeners()->add(&buffer->events.destroy, this, [d, bufferData = bufferData.get(), owner] (void *) {
        owner->removeListeners(owner);
        d->onBufferDestroy(bufferData);
    });

    d->buffers.append(std::shared_ptr<BufferData>(bufferData.release()));
    d->lastBuffer = d->buffers.last();

    RenderTarget result;
    result.d->data = d->buffers.last();
    if (isVulkan && useVulkanBackdrop
        && d->ensureVulkanBackdropRenderTargets(rc, d->buffers.last().get(),
                                                d->buffers.last()->depthStencilUsed)) {
        result.d->selectedTarget = d->buffers.last()->vulkanBackdropRenderTarget;
    }
    return result;
}

QQuickRenderTarget WRenderHelper::preserveRenderTarget(wlr_buffer *buffer,
                                                       bool useVulkanBackdrop) const
{
    W_DC(WRenderHelper);
    for (auto data : std::as_const(d->buffers)) {
        if (data->buffer == buffer) {
            return useVulkanBackdrop
                ? data->vulkanBackdropPreserveRenderTarget
                : data->preserveRenderTarget;
        }
    }

    return {};
}

QQuickRenderTarget WRenderHelper::vulkanBackdropResumeRenderTarget(wlr_buffer *buffer) const
{
    return preserveRenderTarget(buffer, true);
}

WRenderHelper::RenderTarget WRenderHelper::lastRenderTarget() const
{
    W_DC(WRenderHelper);
    auto data = d->lastBuffer.lock();
    if (!data)
        return {};

    RenderTarget result;
    result.d->data = data;
    return result;
}

static wlr_renderer *createRendererWithType(const char *type, wlr_backend *backend)
{
    qputenv("WLR_RENDERER", type);
    auto render = wlr_renderer_autocreate(backend);
    qunsetenv("WLR_RENDERER");

    return render;
}

wlr_renderer *WRenderHelper::createRenderer(wlr_backend *backend)
{
    auto api = getGraphicsApi();
    return createRenderer(backend, api);
}

wlr_renderer *WRenderHelper::createRenderer(wlr_backend *backend, QSGRendererInterface::GraphicsApi api)
{
    wlr_renderer *renderer = nullptr;
    switch (api) {
    case QSGRendererInterface::OpenGL:
        renderer = createRendererWithType("gles2", backend);
        Q_ASSERT(!renderer || wlr_renderer_is_gles2(renderer));
        break;
    case QSGRendererInterface::Vulkan: {
        if (!hasVulkanSupport())
            return nullptr;
        renderer = createRendererWithType("vulkan", backend);
        Q_ASSERT(!renderer || isVulkanRenderer(renderer));
#ifdef WAYLIB_VK_RENDER_BUFFER_SAMPLED
        // Opt in before the first output swapchain exists: wlroots decides the
        // render buffer VkImage usage when the render buffer is first imported.
        if (renderer && vulkanDirectBackdropEnabled()) {
            waylib_vk_renderer_set_render_buffer_sampled(renderer, true);
        }
#endif
        break;
    }
    case QSGRendererInterface::Software:
        renderer = createRendererWithType("pixman", backend);
        Q_ASSERT(!renderer || wlr_renderer_is_pixman(renderer));
        break;
    default:
        qFatal("Not supported graphics api: %s", qPrintable(QQuickWindow::sceneGraphBackend()));
        break;
    }

    return renderer;
}

constexpr const char *GraphicsApiName(QSGRendererInterface::GraphicsApi api)
{
    switch (api) {
        using enum QSGRendererInterface::GraphicsApi;
    case Software:
        return "Software";
    case OpenGL:
        return "OpenGL";
    case Vulkan:
        return "Vulkan";
    default:
        return "Unknown/Unsupported";
    }
}

static WRenderHelper::RendererBackendInfo s_rendererBackendInfo;

const WRenderHelper::RendererBackendInfo &WRenderHelper::rendererBackendInfo()
{
    return s_rendererBackendInfo;
}

static bool isSoftwareGLES2Renderer(wlr_renderer *renderer)
{
    if (!renderer || !wlr_renderer_is_gles2(renderer))
        return false;

    auto *egl = wlr_gles2_renderer_get_egl(renderer);
    if (!egl)
        return false;

    EGLDisplay display = wlr_egl_get_display(egl);
    EGLContext context = wlr_egl_get_context(egl);
    if (display == EGL_NO_DISPLAY || context == EGL_NO_CONTEXT)
        return false;

    const EGLContext previousContext = eglGetCurrentContext();
    const EGLDisplay previousDisplay = eglGetCurrentDisplay();
    const EGLSurface previousDrawSurface = eglGetCurrentSurface(EGL_DRAW);
    const EGLSurface previousReadSurface = eglGetCurrentSurface(EGL_READ);

    if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
        return false;

    const auto rendererName = glGetString(GL_RENDERER);
    const auto vendorName = glGetString(GL_VENDOR);
    qCDebug(lcWlRenderHelper) << "GLES2 renderer:"
                              << (rendererName ? reinterpret_cast<const char *>(rendererName) : "<null>")
                              << "vendor:"
                              << (vendorName ? reinterpret_cast<const char *>(vendorName) : "<null>");

    const auto containsSoftwareName = [](const GLubyte *name) {
        if (!name)
            return false;
        const QByteArray value = QByteArray(reinterpret_cast<const char *>(name)).toLower();
        return value.contains("llvmpipe")
            || value.contains("softpipe")
            || value.contains("swrast")
            || value.contains("software");
    };

    const bool software = containsSoftwareName(rendererName) || containsSoftwareName(vendorName);

    if (previousContext != EGL_NO_CONTEXT) {
        eglMakeCurrent(previousDisplay, previousDrawSurface, previousReadSurface,
                       previousContext);
    } else {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }

    return software;
}

// wlroots only exposes the render formats through its renderer implementation.
const wlr_drm_format_set *WRenderHelper::renderFormats(wlr_renderer *renderer)
{
    if (!renderer || !renderer->impl || !renderer->impl->get_render_formats)
        return nullptr;
    return renderer->impl->get_render_formats(renderer);
}

#ifdef ENABLE_VULKAN_RENDER
static bool vulkanDeviceHasExtension(VkPhysicalDevice phdev, const char *name)
{
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(phdev, nullptr, &count, nullptr) != VK_SUCCESS)
        return false;

    QVarLengthArray<VkExtensionProperties> properties(count);
    if (count > 0
        && vkEnumerateDeviceExtensionProperties(phdev, nullptr, &count,
                                                properties.data()) != VK_SUCCESS) {
        return false;
    }

    for (const auto &property : std::as_const(properties)) {
        if (std::strcmp(property.extensionName, name) == 0)
            return true;
    }
    return false;
}

static bool probeVulkanDevice(wlr_renderer *renderer, WRenderHelper::RendererBackendInfo *info)
{
    Q_ASSERT(renderer && wlr_renderer_is_vk(renderer));

    auto phdev = wlr_vk_renderer_get_physical_device(renderer);
    VkPhysicalDeviceProperties props = {};
    vkGetPhysicalDeviceProperties(phdev, &props);

    info->deviceName = QString::fromUtf8(props.deviceName);
    info->apiVersion = props.apiVersion;
    info->driverVersion = props.driverVersion;

    const QString lowerDeviceName = info->deviceName.toLower();
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU
        || lowerDeviceName.contains(QStringLiteral("llvmpipe"))
        || lowerDeviceName.contains(QStringLiteral("lavapipe"))
        || lowerDeviceName.contains(QStringLiteral("swiftshader"))) {
        info->reason = QStringLiteral("Vulkan device %1 is a software device")
                           .arg(info->deviceName);
        return false;
    }

    // NVIDIA's proprietary driver and Nouveau/NVK share the PCI vendor ID.
    // Keep pre-1.3 NVIDIA devices off the automatic Vulkan path; explicit
    // backend selection remains available for troubleshooting.
    constexpr quint32 nvidiaVendorId = 0x10DE;
    if (props.vendorID == nvidiaVendorId && props.apiVersion < VK_API_VERSION_1_3) {
        info->reason =
            QStringLiteral("NVIDIA Vulkan device %1 reports API %2.%3.%4, requires 1.3 or newer")
                .arg(info->deviceName)
                .arg(VK_VERSION_MAJOR(props.apiVersion))
                .arg(VK_VERSION_MINOR(props.apiVersion))
                .arg(VK_VERSION_PATCH(props.apiVersion));
        return false;
    }

    if (props.apiVersion < VK_API_VERSION_1_1) {
        info->reason = QStringLiteral("Vulkan device %1 reports API %2.%3.%4, requires 1.1 or newer")
                           .arg(info->deviceName)
                           .arg(VK_VERSION_MAJOR(props.apiVersion))
                           .arg(VK_VERSION_MINOR(props.apiVersion))
                           .arg(VK_VERSION_PATCH(props.apiVersion));
        return false;
    }

    // dde-wlroots deliberately targets Vulkan 1.1 plus named extensions
    // (render/vulkan/vulkan.c), not core-only 1.2/1.3. Check the complete set
    // here so the auto-selection failure reason is the real requirement rather
    // than a later wlr_renderer creation failure. This is only the Vulkan
    // backend prerequisite; the optional scanout-fence optimization is probed
    // later by the Vulkan backend and must not reject the backend here.
    static const char *const requiredExtensions[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
        VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
        VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
        VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
    };
    for (const char *extension : requiredExtensions) {
        if (!vulkanDeviceHasExtension(phdev, extension)) {
            info->reason = QStringLiteral("Vulkan device %1 is missing %2")
                               .arg(info->deviceName, QString::fromLatin1(extension));
            return false;
        }
    }

    // Qt's imported-device path assumes vertexAttribDivisor is enabled
    // whenever it adopts a VkDevice (it cannot inspect the enabled feature
    // set). dde-wlroots only enables the feature when the physical device
    // reports it, so reject devices where the extension exists but the
    // feature is unsupported.
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT divisorFeatures = {};
    divisorFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT;
    VkPhysicalDeviceFeatures2 features = {};
    features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features.pNext = &divisorFeatures;
    vkGetPhysicalDeviceFeatures2(phdev, &features);
    if (!divisorFeatures.vertexAttributeInstanceRateDivisor) {
        info->reason = QStringLiteral("Vulkan device %1 does not enable vertexAttributeInstanceRateDivisor")
                           .arg(info->deviceName);
        return false;
    }

    info->reason.clear();
    return true;
}

#else
static bool probeVulkanDevice(wlr_renderer *, WRenderHelper::RendererBackendInfo *) { return false; }
#endif

void WRenderHelper::setupRendererBackend(wlr_backend *testBackend)
{
    resetGraphicsApiCache();
    s_rendererBackendInfo = {};

    const auto wlrRenderer = qgetenv("WLR_RENDERER");
    s_rendererBackendInfo.userSpecified = !wlrRenderer.isEmpty();
    s_rendererBackendInfo.requestedBackend = wlrRenderer.isEmpty()
        ? QByteArray()
        : QByteArrayLiteral("WLR_RENDERER=") + wlrRenderer;

    if (wlrRenderer == "auto" || wlrRenderer.isEmpty()) {
        if (qEnvironmentVariableIsSet("QSG_RHI_BACKEND")
            || (qEnvironmentVariableIsSet("QT_QUICK_BACKEND")
                && qgetenv("QT_QUICK_BACKEND") != "rhi")) {
            // When a Qt backend was requested explicitly, defer to it.
            s_rendererBackendInfo.userSpecified = true;
            if (qEnvironmentVariableIsSet("QSG_RHI_BACKEND")) {
                s_rendererBackendInfo.requestedBackend =
                    QByteArrayLiteral("QSG_RHI_BACKEND=") + qgetenv("QSG_RHI_BACKEND");
            } else {
                s_rendererBackendInfo.requestedBackend =
                    QByteArrayLiteral("QT_QUICK_BACKEND=") + qgetenv("QT_QUICK_BACKEND");
            }
            s_rendererBackendInfo.api = getGraphicsApi();
            if (s_rendererBackendInfo.api == QSGRendererInterface::Vulkan && !hasVulkanSupport())
                qCFatal(lcWlRenderHelper) << "The selected Qt Vulkan backend requires wlroots Vulkan support";
            s_rendererBackendInfo.reason = QStringLiteral("Qt graphics API environment");
            WVulkanTrace::activate(s_rendererBackendInfo.api == QSGRendererInterface::Vulkan);
            return;
        }

        QList<QSGRendererInterface::GraphicsApi> apiList;
        if (hasVulkanSupport())
            apiList << QSGRendererInterface::Vulkan;
        apiList << QSGRendererInterface::OpenGL
                << QSGRendererInterface::Software;

        wl_display *display = nullptr;
        if (!testBackend) {
            display = wl_display_create();
            Q_ASSERT(display);
            testBackend = wlr_backend_autocreate(wl_display_get_event_loop(display), nullptr);

            if (!testBackend)
                qFatal("Failed to create wlr_backend");

            wlr_backend_start(testBackend);
        }

        const auto api = WRenderHelper::probe(testBackend, apiList);
        s_rendererBackendInfo.api = api;
        if (api == QSGRendererInterface::Unknown) {
            if (display) {
                wlr_backend_destroy(testBackend);
                wl_display_destroy(display);
            }
            qCFatal(lcWlRenderHelper)
                << "No usable wlroots renderer"
                << "reason" << s_rendererBackendInfo.reason;
        }
        QQuickWindow::setGraphicsApi(api);
        const bool qmlApiMatches = api == QSGRendererInterface::Software
            ? QQuickWindow::sceneGraphBackend() == QLatin1String("software")
            : QQuickWindow::graphicsApi() == api;
        if (!qmlApiMatches) {
            qCWarning(lcWlRenderHelper) << "QML graphics API did not follow the selected backend"
                                        << "selected" << GraphicsApiName(api)
                                        << "actual" << GraphicsApiName(QQuickWindow::graphicsApi());
        }

        if (display) {
            wlr_backend_destroy(testBackend);
            wl_display_destroy(display);
        }
    } else if (wlrRenderer == "gles2") {
        s_rendererBackendInfo.api = QSGRendererInterface::OpenGL;
        s_rendererBackendInfo.reason = QStringLiteral("explicit WLR_RENDERER=gles2");
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    } else if (wlrRenderer == "vulkan") {
        if (!hasVulkanSupport())
            qCFatal(lcWlRenderHelper) << "WLR_RENDERER=vulkan requires Vulkan support in Qt and wlroots";
        s_rendererBackendInfo.api = QSGRendererInterface::Vulkan;
        s_rendererBackendInfo.reason = QStringLiteral("explicit WLR_RENDERER=vulkan");
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
        if (QQuickWindow::graphicsApi() != QSGRendererInterface::Vulkan) {
            qCFatal(lcWlRenderHelper)
                << "WLR_RENDERER=vulkan did not select the QML Vulkan RHI backend"
                << "actual" << GraphicsApiName(QQuickWindow::graphicsApi());
        }
    } else if (wlrRenderer == "pixman") {
        s_rendererBackendInfo.api = QSGRendererInterface::Software;
        s_rendererBackendInfo.reason = QStringLiteral("explicit WLR_RENDERER=pixman");
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    } else {
        qCFatal(lcWlRenderHelper) << "Unknown or unsupported WLR_RENDERER:" << wlrRenderer;
    }

    WVulkanTrace::activate(s_rendererBackendInfo.api == QSGRendererInterface::Vulkan);
}

static bool canImportSwapchainBuffer(wlr_allocator *allocator, wlr_renderer *renderer,
                                     const wlr_drm_format_set *formats)
{
    for (size_t i = 0; i < formats->len; ++i) {
        WUniquePointer<wlr_swapchain> swapchain(
            wlr_swapchain_create(allocator, 1000, 800, &formats->formats[i]));
        if (!swapchain)
            continue;
        WBufferUnlockPtr buffer(wlr_swapchain_acquire(swapchain.get()));
        if (!buffer)
            continue;
        WUniquePointer<wlr_texture> texture(wlr_texture_from_buffer(renderer, buffer.get()));
        if (texture)
            return true;
    }
    return false;
}

QSGRendererInterface::GraphicsApi WRenderHelper::probe(wlr_backend *testBackend, const QList<QSGRendererInterface::GraphicsApi> &apiList)
{
    auto acceptApi = QSGRendererInterface::Unknown;

    for (auto api : std::as_const(apiList)) {
        WUniquePointer<wlr_renderer> renderer(createRenderer(testBackend, api));
        if (!renderer) {
            s_rendererBackendInfo.reason = QStringLiteral("wlroots %1 renderer creation failed")
                                               .arg(GraphicsApiName(api));
            qCInfo(lcWlRenderHelper) << GraphicsApiName(api) << " api failed to create wlr_renderer";
            continue;
        }

        if (api == QSGRendererInterface::OpenGL && isSoftwareGLES2Renderer(renderer.get())) {
            s_rendererBackendInfo.reason =
                QStringLiteral("only a software OpenGL renderer (llvmpipe) is available");
            qCInfo(lcWlRenderHelper) << GraphicsApiName(api) << " api is a software renderer";
            continue;
        }

        const auto *formats = wlr_renderer_get_texture_formats(renderer.get(), WLR_BUFFER_CAP_DMABUF);
        const wlr_drm_format_set *outputFormats = nullptr;
        if (api == QSGRendererInterface::Vulkan) {
            if (!probeVulkanDevice(renderer.get(), &s_rendererBackendInfo)) {
                qCInfo(lcWlRenderHelper) << "Vulkan probe rejected:" << s_rendererBackendInfo.reason;
                continue;
            }
            outputFormats = renderFormats(renderer.get());
            if (!outputFormats || !outputFormats->len) {
                s_rendererBackendInfo.reason =
                    QStringLiteral("Vulkan device exposes no DMA-BUF render formats");
                qCInfo(lcWlRenderHelper) << s_rendererBackendInfo.reason;
                continue;
            }
        }
        // A software renderer needs no DMA-BUF import path.
        if (api != QSGRendererInterface::Software && (!formats || !formats->len)) {
            s_rendererBackendInfo.reason = QStringLiteral("%1 exposes no DMA-BUF texture formats")
                                               .arg(GraphicsApiName(api));
            qCInfo(lcWlRenderHelper) << s_rendererBackendInfo.reason;
            continue;
        }

        if (formats && formats->len) {
            WUniquePointer<wlr_allocator> alloc(wlr_allocator_autocreate(testBackend, renderer.get()));
            if (!alloc) {
                s_rendererBackendInfo.reason = QStringLiteral("%1 has no usable buffer allocator")
                                                   .arg(GraphicsApiName(api));
                qCInfo(lcWlRenderHelper) << s_rendererBackendInfo.reason;
                continue;
            }

            if (!canImportSwapchainBuffer(alloc.get(), renderer.get(), formats)) {
                s_rendererBackendInfo.reason = QStringLiteral("%1 cannot import any DMA-BUF output format")
                                                   .arg(GraphicsApiName(api));
                qCInfo(lcWlRenderHelper) << s_rendererBackendInfo.reason;
                continue;
            }

            if (outputFormats && !canImportSwapchainBuffer(alloc.get(), renderer.get(), outputFormats)) {
                s_rendererBackendInfo.reason =
                    QStringLiteral("Vulkan device cannot create any DMA-BUF render buffer");
                qCInfo(lcWlRenderHelper) << s_rendererBackendInfo.reason;
                continue;
            }
        }

        acceptApi = api;
        break;
    }

    return acceptApi;
}

static bool updateGLTexture(QRhi *rhi, wlr_texture *handle, QSGPlainTexture *texture) {
    wlr_gles2_texture_attribs attribs;
    wlr_gles2_texture_get_attribs(handle, &attribs);
    QSize size(handle->width, handle->height);

#define GL_TEXTURE_EXTERNAL_OES           0x8D65
    QQuickWindowPrivate::TextureFromNativeTextureFlags flags = attribs.target == GL_TEXTURE_EXTERNAL_OES
                                                                   ? QQuickWindowPrivate::NativeTextureIsExternalOES
                                                                   : QQuickWindowPrivate::TextureFromNativeTextureFlags {};
    texture->setTextureFromNativeTexture(rhi, attribs.tex, 0, 0, size, {}, flags);

    texture->setHasAlphaChannel(attribs.has_alpha);
    texture->setTextureSize(size);
    return true;
}

#ifdef ENABLE_VULKAN_RENDER
static inline quint64 vkimage_cast(void *image) {
    return reinterpret_cast<quintptr>(image);
}

[[maybe_unused]] static inline quint64 vkimage_cast(quint64 image) {
    return image;
}

// Qt derives every image view format from the QRhi texture format
// (QVkTexture::prepareCreate()), which cannot express two things this bridge
// needs: the exact channel order of a wlroots-provided image (Qt maps both
// packed 10-bit orders to QRhiTexture::RGB10A2 and then hardcodes
// VK_FORMAT_A2B10G10R10) and an alpha-less opaque view. Creating the texture
// through createFrom() also builds a default view that the caller immediately
// replaces, so every wrapped client texture paid for two vkCreateImageView
// calls. Fill the not-yet-created QVkTexture by hand instead and create the
// single view that is actually used.
static bool seedExactVulkanTexture(QRhi *rhi, QRhiTexture *texture,
                                   VkImage image, VkImageLayout layout,
                                   VkFormat format, quint32 mipLevelCount,
                                   VkSampleCountFlagBits samples, bool hasAlpha)
{
    Q_ASSERT(texture);
    auto *vkTexture = static_cast<QVkTexture *>(texture);
    Q_ASSERT(vkTexture->imageView == VK_NULL_HANDLE);

    const auto *nativeHandles = static_cast<const QRhiVulkanNativeHandles *>(
        rhi->nativeHandles());
    if (!nativeHandles || nativeHandles->dev == VK_NULL_HANDLE || !nativeHandles->inst)
        return false;

    auto *deviceFunctions = nativeHandles->inst->deviceFunctions(nativeHandles->dev);
    if (!deviceFunctions)
        return false;

    auto *rhiImplementation = static_cast<QRhiVulkan *>(
        W_PRIVATE_MEMBER(*rhi, QRhi_d_tag {}));
    if (!rhiImplementation)
        return false;

    // The caller (wlroots) owns the image; keep ownership false even on a
    // partial failure so Qt can never enqueue it for destruction.
    vkTexture->owns = false;

    VkImageViewCreateInfo viewInfo = {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    // Do not use QVkTexture::viewFormatForSampling here: the exact format is
    // what keeps an A2R10G10B10 image valid and what makes an opaque view
    // match the alpha-less wlroots texture.
    viewInfo.format = format;
    viewInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
    viewInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
    viewInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
    viewInfo.components.a = hasAlpha ? VK_COMPONENT_SWIZZLE_IDENTITY
                                     : VK_COMPONENT_SWIZZLE_ONE;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;

    VkImageView view = VK_NULL_HANDLE;
    const VkResult viewResult = deviceFunctions->vkCreateImageView(nativeHandles->dev,
                                                                   &viewInfo, nullptr, &view);
    if (viewResult != VK_SUCCESS)
        return false;

    vkTexture->image = image;
    vkTexture->usageState = { layout, 0, 0 };
    vkTexture->vkformat = format;
    vkTexture->viewFormat = format;
    vkTexture->viewFormatForSampling = format;
    vkTexture->mipLevelCount = mipLevelCount;
    vkTexture->samples = samples;
    vkTexture->generation += 1;
    vkTexture->lastActiveFrameSlot = -1;
    vkTexture->imageView = view;
    rhiImplementation->registerResource(vkTexture, false);
    return true;
}

// Formats that can only be sampled through a VkSamplerYcbcrConversion.
// seedExactVulkanTexture() builds a plain 2D colour view, which is invalid for
// these, so they must stay rejected even if a caller reaches the wrapper with
// one (the advertised format sets already exclude them).
static bool vkFormatRequiresYcbcrConversion(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_B8G8R8G8_422_UNORM:
    case VK_FORMAT_G8B8G8R8_422_UNORM:
    case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM:
    case VK_FORMAT_G8_B8R8_2PLANE_422_UNORM:
    case VK_FORMAT_G8_B8R8_2PLANE_444_UNORM:
    case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM:
    case VK_FORMAT_G8_B8_R8_3PLANE_422_UNORM:
    case VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM:
    case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16:
    case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16:
    case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16:
    case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16:
    case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16:
    case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_444_UNORM_3PACK16:
    case VK_FORMAT_G16_B16R16_2PLANE_420_UNORM:
    case VK_FORMAT_G16_B16R16_2PLANE_422_UNORM:
    case VK_FORMAT_G16_B16R16_2PLANE_444_UNORM:
    case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16:
    case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16:
    case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16:
    case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16:
    case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16:
    case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16:
    case VK_FORMAT_G16_B16_R16_3PLANE_420_UNORM:
    case VK_FORMAT_G16_B16_R16_3PLANE_422_UNORM:
    case VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM:
        return true;
    default:
        return false;
    }
}

static bool updateVKTexture(QRhi *rhi, wlr_texture *handle, QSGPlainTexture *texture,
                            bool forceShaderReadOnlyLayout)
{
    if (!wlr_texture_is_vk(handle))
        return false;

    wlr_vk_image_attribs attribs = {};
    wlr_vk_texture_get_image_attribs(handle, &attribs);
    const QSize size(handle->width, handle->height);
    const VkImageLayout qtSampleLayout = forceShaderReadOnlyLayout
                                         ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                         : attribs.layout;

    QRhiTexture::Flags mappedFlags {};
    auto mappedFormat = QSGRhiSupport::instance()->toRhiTextureFormat(attribs.format,
                                                                      &mappedFlags);
    // QRhiTexture::Format cannot express every format wlroots advertises
    // (packed 16-bit, 3-component, 16/32-bit integer, ...). The exact view
    // created below carries the real VkFormat, so the QRhiTexture only needs a
    // carrier format for bookkeeping. Rejecting these formats here would also
    // force the compositor to drop them from the linux-dmabuf advertisement,
    // and clients fail hard on that (Waydroid's HWC aborts() on the resulting
    // create_immed failure).
    const bool exactOnly = mappedFormat == QRhiTexture::UnknownFormat;
    if (exactOnly) {
        if (vkFormatRequiresYcbcrConversion(VkFormat(attribs.format))) {
            qCDebug(lcWlQtQuickTexture) << "Rejected YUV wlroots Vulkan texture format"
                                        << "wlrTexture" << handle
                                        << "image" << vkImageName(attribs.image)
                                        << "format" << hex32(attribs.format)
                                        << "reason" << "requires-ycbcr-conversion"
                                        << "size" << size;
            return false;
        }
        mappedFormat = QRhiTexture::RGBA8;
        mappedFlags = {};
        qCDebug(lcWlQtQuickTexture) << "Wrapping a wlroots Vulkan texture with an exact view:"
                                    << "the format has no QRhiTexture equivalent"
                                    << "wlrTexture" << handle
                                    << "image" << vkImageName(attribs.image)
                                    << "format" << hex32(attribs.format)
                                    << "size" << size;
    }

    std::unique_ptr<QRhiTexture> candidate(rhi->newTexture(mappedFormat,
                                                           size,
                                                           1,
                                                           mappedFlags));
    if (!candidate)
        return false;

    const bool hasAlpha = wlr_vk_texture_has_alpha(handle);
    if (!seedExactVulkanTexture(rhi, candidate.get(), attribs.image,
                                qtSampleLayout, attribs.format, 1,
                                VK_SAMPLE_COUNT_1_BIT, hasAlpha)) {
        qCDebug(lcWlQtQuickTexture) << "Failed to wrap wlroots Vulkan image in QRhiTexture"
                                    << "wlrTexture" << handle
                                    << "image" << vkImageName(attribs.image)
                                    << "format" << hex32(attribs.format)
                                    << "layout" << vkImageLayoutName(qtSampleLayout)
                                    << "hasAlpha" << hasAlpha
                                    << "size" << size;
        // Never leave a half-registered texture behind: the seed helper only
        // registers the QVkTexture once the exact view exists.
        candidate->destroy();
        return false;
    }

    const char *bridgeClass = hasAlpha ? "exact-alpha-view" : "exact-opaque-view";

    WVulkanTrace::qtWrap(true, handle, vkImageValue(attribs.image), attribs.format,
                         static_cast<int>(mappedFormat), bridgeClass,
                         vkImageLayoutName(qtSampleLayout));
    texture->setTexture(candidate.release());
    WVulkanTrace::qtWrap(false, handle, vkImageValue(attribs.image), attribs.format,
                         static_cast<int>(mappedFormat), bridgeClass,
                         vkImageLayoutName(qtSampleLayout));
    texture->setHasAlphaChannel(hasAlpha);
    texture->setTextureSize(size);
    qCDebug(lcWlQtQuickTexture) << "Updated Qt Vulkan texture from wlroots texture"
                                << "wlrTexture" << handle
                                << "image" << vkImageName(attribs.image)
                                << "wlrootsLayout" << vkImageLayoutName(attribs.layout)
                                << "qtSampleLayout" << vkImageLayoutName(qtSampleLayout)
                                << "layoutPolicy" << (forceShaderReadOnlyLayout ? "shader-read-only" : "wlroots-raw")
                                << "format" << hex32(attribs.format)
                                << "viewClass" << bridgeClass
                                << "size" << size;
    return true;
}
#else
static bool updateVKTexture(QRhi *, wlr_texture *, QSGPlainTexture *, bool) { return false; }
#endif

bool WRenderHelper::makeTexture(QRhi *rhi, wlr_texture *handle, QSGPlainTexture *texture,
                                bool forceVulkanShaderReadOnlyLayout)
{
    if (rhi && rhi->backend() == QRhi::OpenGLES2)
        return wlr_texture_is_gles2(handle) && updateGLTexture(rhi, handle, texture);
    if (rhi && rhi->backend() == QRhi::Vulkan)
        return updateVKTexture(rhi, handle, texture, forceVulkanShaderReadOnlyLayout);
    if (!rhi && getGraphicsApi() == QSGRendererInterface::Software && wlr_texture_is_pixman(handle)) {
        texture->setImage(WTools::fromPixmanImage(wlr_pixman_texture_get_image(handle)));
        return true;
    }
    return false;
}

#ifdef ENABLE_VULKAN_RENDER
bool WRenderHelper::beginTextureSyncBatch(QQuickRenderControl *rc,
                                          wlr_renderer *renderer,
                                          bool verifyQueue)
{
    if (!renderer || !wlr_renderer_is_vk(renderer))
        return true;

    if (verifyQueue) {
        if (!rc || !rc->rhi() || rc->rhi()->backend() != QRhi::Vulkan) {
            qCWarning(lcWlRenderHelper) << "Cannot begin Vulkan texture sync batch: missing Vulkan QRhi";
            return false;
        }

        const auto *nativeHandles = static_cast<const QRhiVulkanNativeHandles *>(rc->rhi()->nativeHandles());
        if (!nativeHandles
            || nativeHandles->dev != wlr_vk_renderer_get_device(renderer)
            || nativeHandles->gfxQueueFamilyIdx != wlr_vk_renderer_get_queue_family(renderer)
            || nativeHandles->gfxQueue != waylib_vk_renderer_get_queue(renderer)) {
            qCWarning(lcWlRenderHelper) << "Cannot begin Vulkan texture sync batch: Qt and wlroots do not share the same queue"
                                        << "qtDevice" << (nativeHandles ? nativeHandles->dev : VK_NULL_HANDLE)
                                        << "wlrootsDevice" << wlr_vk_renderer_get_device(renderer)
                                        << "qtQueueFamily" << (nativeHandles ? nativeHandles->gfxQueueFamilyIdx : 0)
                                        << "wlrootsQueueFamily" << wlr_vk_renderer_get_queue_family(renderer);
            return false;
        }
    }

    if (!waylib_vk_renderer_begin_texture_sync_batch(renderer)) {
        qCWarning(lcWlRenderHelper) << "Failed to begin Vulkan texture sync batch; using immediate CPU waits for this frame";
        return false;
    }
    return true;
}

bool WRenderHelper::flushTextureSyncBatch(wlr_renderer *renderer)
{
    if (!renderer || !wlr_renderer_is_vk(renderer))
        return true;

    if (!waylib_vk_renderer_flush_texture_sync_batch(renderer)) {
        qCWarning(lcWlRenderHelper) << "Failed to flush Vulkan texture sync batch";
        return false;
    }
    return true;
}

void WRenderHelper::abortTextureSyncBatch(wlr_renderer *renderer)
{
    if (renderer && wlr_renderer_is_vk(renderer))
        waylib_vk_renderer_abort_texture_sync_batch(renderer);
}

bool WRenderHelper::beginTextureBarrierBatch(wlr_renderer *renderer, bool release)
{
    if (!renderer || !wlr_renderer_is_vk(renderer))
        return true;

    if (!waylib_vk_renderer_begin_texture_barrier_batch(renderer, release)) {
        qCWarning(lcWlRenderHelper) << "Failed to begin Vulkan texture barrier batch"
                                    << "release" << release;
        return false;
    }
    return true;
}

bool WRenderHelper::flushTextureBarrierBatch(QQuickRenderControl *rc,
                                             wlr_renderer *renderer,
                                             const char *purpose)
{
    if (!renderer || !wlr_renderer_is_vk(renderer))
        return true;

    // Nothing was queued for this phase (no sampled texture needed an
    // ownership change, and no same-frame alias dependency is pending). Close
    // the batch without a command buffer: an external scope here would only
    // make QRhi flush and reset its deferred command list for an empty
    // record, which costs a full command-list reset per pass.
    if (!waylib_vk_renderer_texture_barrier_batch_pending(renderer)) {
        (void)waylib_vk_renderer_flush_texture_barrier_batch(renderer,
                                                            VK_NULL_HANDLE);
        return true;
    }

    // Trace attribution only: the flush belongs to the compositor frame that
    // owns this render control. Null when tracing is off, which makes every
    // ScopedWork below a no-op.
    WOutputRenderWindow *traceWindow = nullptr;
    if (WVulkanTrace::enabled() && rc)
        traceWindow = qobject_cast<WOutputRenderWindow *>(rc->window());

    if (!rc || !rc->rhi() || rc->rhi()->backend() != QRhi::Vulkan) {
        qCWarning(lcWlRenderHelper) << "Cannot flush Vulkan texture barrier batch: missing Vulkan QRhi"
                                    << "purpose" << purpose;
        waylib_vk_renderer_abort_texture_barrier_batch(renderer);
        return false;
    }

    if (rc->rhi()->isDeviceLost() || !rc->rhi()->isRecordingFrame()) {
        qCWarning(lcWlRenderHelper) << "Cannot flush Vulkan texture barrier batch: QRhi frame is not usable"
                                    << "purpose" << purpose
                                    << "deviceLost" << rc->rhi()->isDeviceLost()
                                    << "recordingFrame" << rc->rhi()->isRecordingFrame();
        waylib_vk_renderer_abort_texture_barrier_batch(renderer);
        return false;
    }

    auto commandBuffer = rc->commandBuffer();
    if (!commandBuffer) {
        qCWarning(lcWlRenderHelper) << "Cannot flush Vulkan texture barrier batch: missing QRhi command buffer"
                                    << "purpose" << purpose;
        waylib_vk_renderer_abort_texture_barrier_batch(renderer);
        return false;
    }

    {
        // beginExternal() at NoPass makes QRhi record its whole deferred
        // command list before returning, so this bucket holds Qt's command
        // recording for the frame, not just the external-scope switch.
        WVulkanTrace::ScopedWork beginWork(traceWindow, WVulkanTrace::Work::FlushBegin);
        commandBuffer->beginExternal();
    }
    auto handles = static_cast<const QRhiVulkanCommandBufferNativeHandles *>(commandBuffer->nativeHandles());
    if (!handles || handles->commandBuffer == VK_NULL_HANDLE) {
        commandBuffer->endExternal();
        qCWarning(lcWlRenderHelper) << "Cannot flush Vulkan texture barrier batch: missing native Vulkan command buffer"
                                    << "purpose" << purpose;
        waylib_vk_renderer_abort_texture_barrier_batch(renderer);
        return false;
    }

    // Ownership/layout barrier batches must be recorded between QRhi passes.
    if (Q_UNLIKELY(qtVulkanPassIsRecording(commandBuffer))) {
        commandBuffer->endExternal();
        qCCritical(lcWlRenderHelper)
            << "Vulkan texture barrier batch flush requested inside an active QRhi pass"
            << "purpose" << purpose;
        waylib_vk_renderer_abort_texture_barrier_batch(renderer);
        return false;
    }

    bool ok;
    {
        WVulkanTrace::ScopedWork barrierWork(traceWindow, WVulkanTrace::Work::FlushBarrier);
        WVulkanTrace::textureBarrierBatchCount(
            traceWindow, waylib_vk_renderer_texture_barrier_batch_count(renderer));
        ok = waylib_vk_renderer_flush_texture_barrier_batch(renderer,
                                                           handles->commandBuffer);
    }
    {
        WVulkanTrace::ScopedWork endWork(traceWindow, WVulkanTrace::Work::FlushEnd);
        commandBuffer->endExternal();
    }

    if (!ok) {
        qCWarning(lcWlRenderHelper) << "Failed to flush Vulkan texture barrier batch"
                                    << "purpose" << purpose;
        waylib_vk_renderer_abort_texture_barrier_batch(renderer);
    }
    return ok;
}

void WRenderHelper::abortTextureBarrierBatch(wlr_renderer *renderer)
{
    if (renderer && wlr_renderer_is_vk(renderer))
        waylib_vk_renderer_abort_texture_barrier_batch(renderer);
}

void WRenderHelper::setStageAsyncEnabled(wlr_renderer *renderer, bool enabled)
{
    if (renderer && wlr_renderer_is_vk(renderer))
        waylib_vk_renderer_set_stage_async_enabled(renderer, enabled);
}

bool WRenderHelper::restrictVulkanTextureFormats(wlr_renderer *renderer)
{
    if (!renderer || !wlr_renderer_is_vk(renderer))
        return true;

    // updateVKTexture() wraps every single-plane format with an exact
    // VkImageView, so the advertised sets do not need to be trimmed down to
    // the formats QRhiTexture can express. They must not be: dropping a
    // format is not neutral for clients. A client that allocates one gets the
    // linux-dmabuf "failed" event instead of a buffer, and Waydroid's HWC
    // answers that with abort() (its create_failed handler is a TODO).
    //
    // Only YUV formats stay excluded: sampling them needs a
    // VkSamplerYcbcrConversion, which the Qt/QRhi bridge cannot express (the
    // seeded view would be a plain 2D color view of a multi-plane image).
    static const uint32_t ycbcrFormats[] = {
        DRM_FORMAT_UYVY,
        DRM_FORMAT_YUYV,
        DRM_FORMAT_NV12,
        DRM_FORMAT_NV16,
        DRM_FORMAT_YUV420,
        DRM_FORMAT_YUV422,
        DRM_FORMAT_YUV444,
#ifdef DRM_FORMAT_P010
        DRM_FORMAT_P010,
#endif
#ifdef DRM_FORMAT_P210
        DRM_FORMAT_P210,
#endif
#ifdef DRM_FORMAT_P012
        DRM_FORMAT_P012,
#endif
#ifdef DRM_FORMAT_P016
        DRM_FORMAT_P016,
#endif
#ifdef DRM_FORMAT_Q410
        DRM_FORMAT_Q410,
#endif
    };

    if (!waylib_vk_renderer_exclude_texture_formats(
            renderer, ycbcrFormats,
            sizeof(ycbcrFormats) / sizeof(ycbcrFormats[0]))) {
        qCWarning(lcWlRenderHelper)
            << "Failed to exclude YUV formats from the Vulkan texture format sets;"
            << " clients may pick formats the Qt wrapper cannot sample";
        return false;
    }
    return true;
}

void WRenderHelper::resetVulkanFrameAliasLists(wlr_renderer *renderer)
{
    if (!renderer || !wlr_renderer_is_vk(renderer))
        return;
    waylib_vk_renderer_reset_frame_alias_lists(renderer);
}

bool WRenderHelper::prepareTextureForSampling(QQuickRenderControl *rc,
                                              wlr_renderer *renderer,
                                              wlr_texture *texture,
                                              wlr_buffer *sampledBuffer,
                                              const char *purpose)
{
    if (!renderer || !texture)
        return true;

    if (!wlr_renderer_is_vk(renderer))
        return true;

    if (!wlr_texture_is_vk(texture)) {
        qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling prepare failed: non-Vulkan wlroots texture"
                                      << "purpose" << purpose
                                      << "wlrTexture" << texture;
        return false;
    }

    wlr_vk_image_attribs rawAttribs = {};
    wlr_vk_texture_get_image_attribs(texture, &rawAttribs);

    if (!rc || !rc->rhi() || rc->rhi()->backend() != QRhi::Vulkan) {
        qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling prepare failed: missing Vulkan QRhi"
                                      << "purpose" << purpose
                                      << "wlrTexture" << texture
                                      << "image" << vkImageName(rawAttribs.image)
                                      << "wlrootsLayout" << vkImageLayoutName(rawAttribs.layout)
                                      << "format" << hex32(rawAttribs.format)
                                      << "size" << wlrTextureSize(texture);
        return false;
    }

    if (rc->rhi()->isDeviceLost() || !rc->rhi()->isRecordingFrame()) {
        qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling prepare failed: QRhi frame is not usable"
                                      << "purpose" << purpose
                                      << "deviceLost" << rc->rhi()->isDeviceLost()
                                      << "recordingFrame" << rc->rhi()->isRecordingFrame()
                                      << "wlrTexture" << texture
                                      << "image" << vkImageName(rawAttribs.image)
                                      << "wlrootsLayout" << vkImageLayoutName(rawAttribs.layout)
                                      << "format" << hex32(rawAttribs.format)
                                      << "size" << wlrTextureSize(texture);
        return false;
    }

    auto commandBuffer = rc->commandBuffer();
    if (!commandBuffer) {
        qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling prepare failed: missing QRhi command buffer"
                                      << "purpose" << purpose
                                      << "wlrTexture" << texture
                                      << "image" << vkImageName(rawAttribs.image)
                                      << "wlrootsLayout" << vkImageLayoutName(rawAttribs.layout)
                                      << "format" << hex32(rawAttribs.format)
                                      << "size" << wlrTextureSize(texture);
        return false;
    }

    // When the accumulate-into-one-barrier batch is active for this phase the
    // wlroots call only queues the barrier and records nothing, so skip the
    // external scope: at NoPass it would record the primary command buffer,
    // and inside a pass it would end and re-begin the secondary command buffer
    // and reset every cached pipeline state for no gain.
    const bool deferred = waylib_vk_renderer_texture_barrier_will_defer(renderer, false);
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (!deferred) {
        commandBuffer->beginExternal();
        auto handles = static_cast<const QRhiVulkanCommandBufferNativeHandles *>(commandBuffer->nativeHandles());
        if (!handles || handles->commandBuffer == VK_NULL_HANDLE) {
            commandBuffer->endExternal();
            qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling prepare failed: missing native Vulkan command buffer"
                                          << "purpose" << purpose
                                          << "wlrTexture" << texture
                                          << "image" << vkImageName(rawAttribs.image)
                                          << "wlrootsLayout" << vkImageLayoutName(rawAttribs.layout)
                                          << "format" << hex32(rawAttribs.format)
                                          << "size" << wlrTextureSize(texture);
            return false;
        }

        // Acquire ownership barriers inside a pass instance are illegal;
        // texture acquisition must happen between QRhi passes.
        if (Q_UNLIKELY(qtVulkanPassIsRecording(commandBuffer))) {
            commandBuffer->endExternal();
            qCCritical(lcWlQtQuickTexture)
                << "Vulkan texture sampling prepare requested inside an active QRhi pass"
                << "purpose" << purpose << "wlrTexture" << texture;
            return false;
        }
        cb = handles->commandBuffer;
    }

    const bool ok = waylib_vk_renderer_prepare_texture_for_sampling(
        renderer, texture, sampledBuffer, cb, nullptr);
    if (!deferred)
        commandBuffer->endExternal();

    if (!ok) {
        qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling prepare failed"
                                      << "purpose" << purpose
                                      << "wlrTexture" << texture
                                      << "image" << vkImageName(rawAttribs.image)
                                      << "wlrootsLayout" << vkImageLayoutName(rawAttribs.layout)
                                      << "format" << hex32(rawAttribs.format)
                                      << "size" << wlrTextureSize(texture);
        return false;
    }

    return true;
}

bool WRenderHelper::finishTextureSampling(QQuickRenderControl *rc,
                                          wlr_renderer *renderer,
                                          wlr_texture *texture,
                                          const char *purpose)
{
    if (!renderer || !texture)
        return true;

    if (!wlr_renderer_is_vk(renderer))
        return true;

    if (!wlr_texture_is_vk(texture)) {
        qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling finish failed: non-Vulkan wlroots texture"
                                      << "purpose" << purpose
                                      << "wlrTexture" << texture;
        return false;
    }

    wlr_vk_image_attribs attribs = {};
    wlr_vk_texture_get_image_attribs(texture, &attribs);

    if (!rc || !rc->rhi() || rc->rhi()->backend() != QRhi::Vulkan) {
        qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling finish failed: missing Vulkan QRhi"
                                      << "purpose" << purpose
                                      << "wlrTexture" << texture
                                      << "image" << vkImageName(attribs.image)
                                      << "layout" << vkImageLayoutName(attribs.layout)
                                      << "format" << hex32(attribs.format)
                                      << "size" << wlrTextureSize(texture);
        return false;
    }

    if (rc->rhi()->isDeviceLost() || !rc->rhi()->isRecordingFrame()) {
        qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling finish failed: QRhi frame is not usable"
                                      << "purpose" << purpose
                                      << "deviceLost" << rc->rhi()->isDeviceLost()
                                      << "recordingFrame" << rc->rhi()->isRecordingFrame()
                                      << "wlrTexture" << texture
                                      << "image" << vkImageName(attribs.image)
                                      << "layout" << vkImageLayoutName(attribs.layout)
                                      << "format" << hex32(attribs.format)
                                      << "size" << wlrTextureSize(texture);
        return false;
    }

    auto commandBuffer = rc->commandBuffer();
    if (!commandBuffer) {
        qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling finish failed: missing QRhi command buffer"
                                      << "purpose" << purpose
                                      << "wlrTexture" << texture
                                      << "image" << vkImageName(attribs.image)
                                      << "layout" << vkImageLayoutName(attribs.layout)
                                      << "format" << hex32(attribs.format)
                                      << "size" << wlrTextureSize(texture);
        return false;
    }

    // See prepareTextureForSampling(): a deferred release barrier records
    // nothing, so the external scope (and its Qt pipeline-state reset) is pure
    // overhead.
    const bool deferred = waylib_vk_renderer_texture_barrier_will_defer(renderer, true);
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (!deferred) {
        commandBuffer->beginExternal();
        auto handles = static_cast<const QRhiVulkanCommandBufferNativeHandles *>(commandBuffer->nativeHandles());
        if (!handles || handles->commandBuffer == VK_NULL_HANDLE) {
            commandBuffer->endExternal();
            qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling finish failed: missing native Vulkan command buffer"
                                          << "purpose" << purpose
                                          << "wlrTexture" << texture
                                          << "image" << vkImageName(attribs.image)
                                          << "layout" << vkImageLayoutName(attribs.layout)
                                          << "format" << hex32(attribs.format)
                                          << "size" << wlrTextureSize(texture);
            return false;
        }

        // Release-ownership barriers are illegal inside a pass instance.
        if (Q_UNLIKELY(qtVulkanPassIsRecording(commandBuffer))) {
            commandBuffer->endExternal();
            qCCritical(lcWlQtQuickTexture)
                << "Vulkan texture sampling finish requested inside an active QRhi pass"
                << "purpose" << purpose << "wlrTexture" << texture;
            return false;
        }
        cb = handles->commandBuffer;
    }

    const bool ok = waylib_vk_renderer_finish_texture_sampling(renderer, texture, cb);
    if (!deferred)
        commandBuffer->endExternal();

    if (!ok) {
        qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling finish failed"
                                      << "purpose" << purpose
                                      << "wlrTexture" << texture
                                      << "image" << vkImageName(attribs.image)
                                      << "layout" << vkImageLayoutName(attribs.layout)
                                      << "format" << hex32(attribs.format)
                                      << "size" << wlrTextureSize(texture);
        return false;
    }

    return true;
}

void WRenderHelper::markBufferContentDirty(wlr_renderer *renderer, wlr_buffer *buffer)
{
    if (!renderer || !buffer || !wlr_renderer_is_vk(renderer))
        return;

    // The client re-attached this buffer: its next sampling acquire must wait
    // for a fresh producer fence. The wlroots side clears the per-texture
    // "content already synchronized" shortcut for every imported texture of
    // this buffer; non-client buffers are unaffected (they are never marked,
    // so they keep waiting on every acquire).
    waylib_vk_renderer_mark_buffer_content_dirty(renderer, buffer);
}
#else
// As for a non-Vulkan renderer above, there are no external queue transfers.
bool WRenderHelper::beginTextureSyncBatch(QQuickRenderControl *, wlr_renderer *, bool) { return true; }
bool WRenderHelper::flushTextureSyncBatch(wlr_renderer *) { return true; }
void WRenderHelper::abortTextureSyncBatch(wlr_renderer *) {}
bool WRenderHelper::beginTextureBarrierBatch(wlr_renderer *, bool) { return true; }
bool WRenderHelper::flushTextureBarrierBatch(QQuickRenderControl *, wlr_renderer *, const char *) { return true; }
void WRenderHelper::abortTextureBarrierBatch(wlr_renderer *) {}
void WRenderHelper::setStageAsyncEnabled(wlr_renderer *, bool) {}
bool WRenderHelper::restrictVulkanTextureFormats(wlr_renderer *) { return true; }
void WRenderHelper::resetVulkanFrameAliasLists(wlr_renderer *) {}
bool WRenderHelper::prepareTextureForSampling(QQuickRenderControl *, wlr_renderer *, wlr_texture *,
                                              wlr_buffer *, const char *) { return true; }
bool WRenderHelper::finishTextureSampling(QQuickRenderControl *, wlr_renderer *, wlr_texture *,
                                          const char *) { return true; }
void WRenderHelper::markBufferContentDirty(wlr_renderer *, wlr_buffer *) {}
#endif

WRenderHelper::TextureEntry
WRenderHelper::newTexture(wlr_allocator *allocator, wlr_renderer *renderer,
                          uint32_t drmFormat, uint64_t drmModifier,
                          QRhi *rhi, const QSize &size,
                          int rhiFormat, int rhiFlags)
{
    uint64_t modifiers[] = {drmModifier};
    wlr_drm_format format {
        .format = drmFormat,
        .len = 1,
        .capacity = 1,
        .modifiers = modifiers
    };

    wlr_buffer *buffer = wlr_allocator_create_buffer(allocator, size.width(), size.height(), &format);
    if (!buffer) {
        qCCritical(lcWlRenderHelper) << "Failed to create wlr_buffer from allocator";
        return {};
    }

    WUniquePointer<wlr_texture> texture(wlr_texture_from_buffer(renderer, buffer));
    if (!texture) {
        qCCritical(lcWlRenderHelper) << "Failed to create wlr_texture from buffer";
        wlr_buffer_drop(buffer);
        return {};
    }

    const auto qformat = static_cast<QRhiTexture::Format>(rhiFormat);
    const auto qflags = QRhiTexture::Flags(rhiFlags);
    std::unique_ptr<QRhiTexture> rhiTexture(rhi->newTexture(qformat, size, 1, qflags));

    if (wlr_texture_is_gles2(texture.get())) {
        if (rhi->backend() != QRhi::OpenGLES2) {
            qFatal("The current QRhi backend doesn't support creating texture from GLES2 texture");
        }

        wlr_gles2_texture_attribs attribs;
        wlr_gles2_texture_get_attribs(texture.get(), &attribs);

        if (!rhiTexture->createFrom({attribs.tex, 0})) {
            qCCritical(lcWlRenderHelper, "Failed to create QRhiTexture from GLES2 texture");
            wlr_buffer_drop(buffer);
            return {};
        }
    }
#ifdef ENABLE_VULKAN_RENDER
    else if (wlr_texture_is_vk(texture.get())) {
        if (rhi->backend() != QRhi::Vulkan) {
            qFatal("The current QRhi backend doesn't support creating texture from Vulkan image");
        }

        wlr_vk_image_attribs attribs = {};
        if (!waylib_vk_renderer_get_render_buffer_attribs(renderer, buffer, &attribs)) {
            qCWarning(lcWlRenderHelper) << "Failed to create QRhiTexture from wlroots Vulkan render buffer attributes"
                                        << "purpose" << "internal-rhi-texture"
                                        << "wlrBuffer" << buffer
                                        << "size" << size;
            wlr_buffer_drop(buffer);
            return {};
        }

        if (!rhiTexture->createFrom({vkimage_cast(attribs.image),
                                     attribs.layout})) {
            qCCritical(lcWlRenderHelper, "Failed to create QRhiTexture from Vulkan image");
            wlr_buffer_drop(buffer);
            return {};
        }
    }
#endif
    else if (wlr_texture_is_pixman(texture.get())) {
        qFatal("Creating QRhiTexture from Pixman image is not supported");
    } else {
        qFatal("Unknown texture type");
    }

    rhiTexture->setName("WaylibTexture");

    return {buffer, texture.release(), rhiTexture.release()};
}

WRenderHelper::TextureEntry
WRenderHelper::newTextureLike(wlr_allocator *allocator,
                              wlr_renderer *renderer,
                              QRhiTexture *texture, QRhi *rhi,
                              int rhiFlags)
{
    auto buffer = lookupBuffer(texture);
    if (!buffer)
        return {};

    wlr_dmabuf_attributes attribs;
    if (!wlr_buffer_get_dmabuf(buffer, &attribs))
        return {};

    return newTexture(allocator, renderer, attribs.format, attribs.modifier,
                      rhi, texture->pixelSize(), texture->format(), rhiFlags);
}

wlr_buffer *WRenderHelper::lookupBuffer(const QRhiRenderTarget *rt)
{
    for (const auto &entry : std::as_const(*s_rhiRenderBuffers)) {
        if (entry.renderTarget == rt)
            return entry.buffer;
    }

    return nullptr;
}

wlr_buffer *WRenderHelper::lookupBuffer(const QRhiTexture *texture)
{
    for (const auto &entry : std::as_const(*s_rhiRenderBuffers)) {
        if (entry.texture == texture)
            return entry.buffer;
    }

    return nullptr;
}

bool WRenderHelper::canSampleRenderBuffer(const QRhiTexture *texture)
{
    for (const auto &entry : std::as_const(*s_rhiRenderBuffers)) {
        if (entry.texture == texture)
            return entry.sampleable;
    }

    return false;
}

bool WRenderHelper::vulkanDirectBackdropEnabled()
{
    static const bool enabled =
        qEnvironmentVariable("WAYLIB_VULKAN_DIRECT_BACKDROP") != QLatin1StringView("0");
    return enabled;
}

WAYLIB_SERVER_END_NAMESPACE

#include "moc_wrenderhelper.cpp"
