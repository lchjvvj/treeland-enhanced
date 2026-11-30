# WSGBatchRenderer

Vendored fork of Qt Quick's `QSGBatchRenderer`.

## Source

- Tag: `v6.11.1` (vendored base; Waylib itself now requires Qt 6.12)
- Commit: `a02bed441965ee1f18f856352c7d5ee5ba35d795`
- Upstream files:
  - `src/quick/scenegraph/coreapi/qsgbatchrenderer.cpp`
  - `src/quick/scenegraph/coreapi/qsgbatchrenderer_p.h`
  - `src/quick/scenegraph/coreapi/qsgrhivisualizer.cpp`
  - `src/quick/scenegraph/coreapi/qsgrhivisualizer_p.h`

## Local changes vs upstream

- Namespace `QSGBatchRenderer` renamed to `WSGBatchRenderer` to avoid clashing with `Q_QUICK_EXPORT` symbols in Qt6Quick.
- File and include-guard names renamed to `wsg*`.
- `qt_sg_envInt` inlined (not exported from Qt).
- `Q_QUICK_EXPORT` dropped from `Renderer` (same DSO as waylibserver).
- `QSGNode::m_subtreeRenderableCount` read via waylib's private accessor (Qt friends `QSGBatchRenderer::Renderer` only).
- Public helpers on `Renderer`: `create()`, `usesDepthBuffer()`, `needsDepthStencil()`
  and `passStatus()`. An external render
  node may disable depth sorting without removing the need for stencil clips.
- `QSGSamplerDescription` compare/hash/`fromTexture` copied locally (Qt does not export them).
- Waylib's Qt Quick and Vulkan integration requires Qt 6.12 and rejects
  older Qt versions at compile time. The historical compatibility gates in
  this vendored file remain as reference for its 6.11.1 base:
  - 6.8.0: one-arg `fullDynamicBufferUpdateForCurrentFrame`
  - 6.9.2+: `invertFrontFace()` for layer culling
  - 6.12+: node mutability groups stay neutral (`QSGNodePrivate` is not
    exported), matching the 6.11 invalidation rules
- `WSGContext` covers `QQuickRenderControlPrivate::sg` before the first
  `QQuickRenderControl` is constructed (`WOutputRenderWindow` and
  `WRenderHelper::getGraphicsApi()`). Its render context overrides
  `createRenderer()` so the window renderer is created as `WSGBatchRenderer`
  in `syncSceneGraph()`, instead of swapping Qt's renderer after `sync()`.
  If `QSGContext::createDefaultContext()` is not a `QSGDefaultContext`
  (software or another adaptation), that context is kept as `sg`.
- Extra sources / `WRenderBufferNode` create renderers via `rc->createRenderer()`.
- `PassStatus` propagates failed rendering operations to the owning output.
- GLES imports a mirrored FBO. Its color-preserve flag is scoped to one
  canvas pass. `GlesRenderer` pools private GL render targets and uses a
  separate offscreen QRhi for backdrop copies and effect draws. It loads
  only the canvas color when compositing the effect.
- Vulkan uses private QRhi images, a separate LOAD target and a pass split
  for a backdrop. The attachment decision includes clips in the inline
  subtree. Each blitter has separate inline renderers for its two roles.
- Backdrops require painter order: even opaque foreground that passes a depth
  test can bleed into the blur kernel if drawn early. Both paths inherit
  the outer clip chain and propagate errors without inheriting damage
  scissors. After a stencil writer or before reusing 8-bit references, the
  next stencil producer resets the mask without touching color or depth.
  Within a single deep clip chain, a stencil-only draw maps the current
  intersection (0xfe) to 1 and everything else to 0. Render-order padding
  counts actual descendants so nested clips do not amplify it exponentially.
- Both paths use the same top-left pixel mapping. For a clipped, fractional
  or rotated backdrop, an isolated target is cleared and the input quad
  is projected back onto the item's local plane. A half-turn may be stored
  as a negative scale, so matrix flags alone cannot identify raw copies.
- A layer is projected and clipped once, before assigning a plane. Software
  composition uses the same integer destination endpoints on the full buffer,
  including the GLES shadow pass. Adding or dropping the overlay source keeps
  the primary renderer alive. When replacing an input during recording, detach
  its old scene immediately but retain the renderer through `afterFrameEnd`:
  QRhi still consumes its buffer wrappers when recording Vulkan barriers.
- A backend may pass the plane test and still reject the commit. Check the
  final acceptance of each active overlay. Even if the primary was accepted
  and the backend advanced `commit_seq`, an incomplete frame cannot advance
  output state or notify consumers. On failure, the affected output
  rebuilds a complete base, disables the old planes and composites in software
  until a complete image is accepted. Hidden and clipped-out layers are removed
  from the list mirrored by other outputs.
- Finalize each producer before recording its dependents. Vulkan copies the
  final canvas into a private texture before releasing the scanout image.
  GLES keeps the input to its shadow pass separate from the final buffer
  returned by `lastBuffer()` and sampled by mirrors. Project hardware layers separately
  through the proxy's fit and rotation, using the logical size of the source
  output. Each producer wakes its direct consumers even if they already took
  a frame event, including when only the source cursor plane moved.
- Before sampling a software layer, check both the texture and the buffer
  it represents. A missing input aborts the composition. Losing only the
  final mirror import permits the producer to commit its complete frame but
  blocks dependents and schedules a new snapshot. Forget failed GLES imports
  so the same swapchain buffer can be imported again. Pixman uses a QImage.
- The hardware cursor belongs to a layer even when GLES can install its buffer
  directly. A padded GLES cursor samples the synchronized layer proxy. Vulkan
  renders the full item at output DPR, including at negative origins. A pure
  move updates the mirror geometry and commits the position without assigning
  planes again. Changing the software cursor lock requires a fresh primary.
  A failed deferred installation revokes the cursorless primary and schedules
  a fresh base for software composition. Invalidating dependent snapshots
  must not rearm the failed installation. Retire active Vulkan attachments
  at scene graph invalidation even when a cursor renderer awaits deletion.

## Upgrade

When bumping the base Qt, three-way merge these four files against the recorded commit, then re-apply the rename, accessors, and `QT_VERSION_CHECK` gates. Check the shadow-node hooks, pipeline compatibility, batch recording and callback ordering with both GPU backends.
