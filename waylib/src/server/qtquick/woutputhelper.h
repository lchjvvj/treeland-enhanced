// Copyright (C) 2023-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <wlr_fwd.h>
#include <wglobal.h>
#include <woutput.h>
#include <wrenderhelper.h>
#include <wlr_all.h>

#include <QObject>
#include <QQuickRenderTarget>
#include <QSGRendererInterface>

QT_BEGIN_NAMESPACE
class QOpenGLContext;
class QWindow;
class QQuickRenderControl;
QT_END_NAMESPACE

struct pixman_region32;
typedef QVarLengthArray<wlr_output_layer_state> wlr_output_layer_state_array;

WAYLIB_SERVER_BEGIN_NAMESPACE

class WOutputHelperPrivate;
class WOutputViewport;
class WAYLIB_SERVER_EXPORT WOutputHelper : public QObject, public WObject
{
    Q_OBJECT
    W_DECLARE_PRIVATE(WOutputHelper)
    Q_PROPERTY(bool contentIsDirty READ contentIsDirty NOTIFY contentIsDirtyChanged)
    Q_PROPERTY(bool needsFrame READ needsFrame FINAL)

public:
    explicit WOutputHelper(WOutput *output, QObject *parent = nullptr);

    WOutput *output() const;
    QWindow *outputWindow() const;

    WRenderHelper::RenderTarget acquireRenderTarget(QQuickRenderControl *rc,
                                                    wlr_swapchain **swapchain = nullptr);
    WRenderHelper::RenderTarget lastRenderTarget();

    void setBuffer(wlr_buffer *buffer);
    wlr_buffer *buffer() const;

    // Resolution the next frame must be rendered at. It follows a mode that
    // is staged but not committed yet, so a mode change and its matching
    // buffer can be submitted in the same commit.
    QSize pendingSize() const;

    void setDamage(const pixman_region32 *damage);
    const pixman_region32 *damage() const;
    void setLayers(const wlr_output_layer_state_array &layers);
    bool hasHardwareLayers() const;
    bool hasExtraState() const;
    // Fence the next committed primary/cursor planes against the compositor
    // frame. Only valid when this commit also attaches a primary buffer.
    void setWaitTimeline(wlr_drm_syncobj_timeline *timeline, quint64 point);
    void clearWaitTimeline();
    bool commit();
    bool testCommit();
    bool testCommit(wlr_buffer *buffer, wlr_output_layer_state_array &layers,
                    wlr_drm_syncobj_timeline *probeTimeline = nullptr,
                    quint64 probePoint = 0);

    enum CommitStage {
        BeforeCommitStage,
        AfterCommitStage
    };

    struct ExtraState : std::shared_ptr<wlr_output_state> {
        ExtraState()
            : std::shared_ptr<wlr_output_state>(
                []() {
                    auto* state = new wlr_output_state;
                    wlr_output_state_init(state);
                    return state;
                }(),
                [](wlr_output_state* s) {
                    if (s) {
                        wlr_output_state_finish(s);
                        delete s;
                    }
                }
            ) {}
        ExtraState(const std::shared_ptr<wlr_output_state>& ptr)
            : std::shared_ptr<wlr_output_state>(ptr) {}
        ExtraState(std::nullptr_t) : std::shared_ptr<wlr_output_state>(nullptr) {}
    };

    using CommitJobWithState = std::function<void(bool success, ExtraState committedState)>;
    void scheduleCommitJob(CommitJobWithState job, CommitStage stage);
    void rejectPendingCommit();
    bool setExtraState(ExtraState state);
    ExtraState extraState() const;
    // Make the next real commit a full modeset.  Used when the kernel CRTC
    // may have been left on a different mode by a VT switch or fbcon.
    void forceModeset();
    // True when the kernel CRTC mode differs from the output's cached mode.
    // Non-DRM outputs and outputs whose CRTC cannot be queried return false.
    bool kernelModeOutOfSync() const;

    bool contentIsDirty() const;
    bool needsFrame() const;
    bool framePending() const;
    bool willBeEnabled() const;

    void invalidate();
    void resetState();
    void update();
    void scheduleFrame();

protected:
    bool retryingLayersInSoftware() const;
    void snapshotFrameConfig(WOutputViewport *viewport);
    bool prepareCommit();
    bool commitPrepared(wlr_buffer *expected, bool *accepted);
    WOutputHelper(WOutput *output, bool contentIsDirty, QObject *parent = nullptr);

Q_SIGNALS:
    void contentIsDirtyChanged();
};

WAYLIB_SERVER_END_NAMESPACE
