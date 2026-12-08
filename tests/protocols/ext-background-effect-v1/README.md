# `ext-background-effect-v1` 测试规范

## 范围

- XML / interface：`ext_background_effect_manager_v1` / `ext_background_effect_surface_v1`（version 1，staging）
- 测试源码：`tests/protocols/ext-background-effect-v1/`
- 服务端实现：`waylib/src/server/wlroots_extra/wlr_ext_background_effect_v1.c`（vendored，来自 wlroots MR 5304）
  + `src/core/waylandserver.cpp` 直接调用 `wlr_ext_background_effect_manager_v1_create()`
- Fixture：headless output fixture + xdg-toplevel-client（128×128 solid buffer 映射）
- 覆盖等级：E

## 必须观察到的结果

| 场景 | 客户端动作 | 必须观察到的结果 | 证据层级 |
| --- | --- | --- | --- |
| 绑定全局 | 绑定 `ext_background_effect_manager_v1`（v1） | 收到 `capabilities` 事件且仅含 `blur`（值 1） | P |
| 关联表面 | `get_background_effect(surface)` | 返回非 NULL 的 `ext_background_effect_surface_v1` | P |
| 设置区域 | `set_blur_region(10,10 40x40)` + `commit` | 回读真实 `SurfaceWrapper::blur()` 为 true，且 `WSurfaceItem` 暴露的裁剪后矩形恰为 `(10,10,40,40)` | E |
| 双缓冲保持 | 不再 `set_blur_region`，直接再 `commit` | `blur()` 仍为 true，矩形几何也保持不变（pending 状态不会在 commit 间被清空） | E |
| 多矩形 | 同一 `wl_region` 添加两个不相交矩形 + `commit` | 回读两个独立矩形，不被折叠成包围盒 | E |
| 按面裁剪 | region 为 `(100,100,100,100)`，surface 为 128×128 | 回读裁剪为 `(100,100,28,28)`，`covers_surface` 为 false | E |
| 全在面外 | region 为 `(200,200,10,10)` | 裁剪后为空，`blur()` 为 false | E |
| 全窗口豁免 | region 为 `(0,0,128,128)` | `blur()` 为 true 且 `covers_surface` 为 true，QML 可跳过 mask | E |
| DConfig 关闭/恢复 | 关闭 `effectBackground` 并提交新 region，随后重新开启 | 关闭期间 `SurfaceWrapper::blur()` 为 false，重开后恢复为 true | E |
| NULL 移除 | `set_blur_region(NULL)` + `commit` | 回读 `blur()` 为 false | E |
| 重新启用 | `set_blur_region(0,0 128x128)` + `commit` | 回读 `blur()` 为 true | E |
| 销毁对象 | `ext_background_effect_surface_v1.destroy` + `commit` | 回读 `blur()` 为 false | E |
| 重复关联错误 | 对同一 `wl_surface` 再次 `get_background_effect` | 连接收到 `background_effect_exists` 协议错误 | P |

## 生产结果

测试绑定真实的 `ext_background_effect_manager_v1` 全局并校验 bind 时下发的能力位；
映射真实 xdg_toplevel 后附加背景效果对象，依次驱动 set/commit/NULL/重启用/destroy 的
双缓冲状态流转。每次 commit 后通过 server bridge 回读生产 `SurfaceWrapper::blur()` 和
`WSurfaceItem::backgroundBlurRegionRects()` / `backgroundBlurCoversSurface()`（区域在
`WSurfaceItem` 内按协议要求裁剪到 surface 尺寸，并在 `WSurface::commit` 后经
`SurfaceWrapper` 同步），证明请求确实到达真实合成器 surface 管线，几何在多矩形、
越界裁剪、完全越界和连续 commit 间都保持正确（回归防护：vendored 实现曾因多余的
`pixman_region32_clear` 在第二次 commit 后丢失模糊区域）。每次区域变化后还会强制合成
一帧（`WOutputRenderWindow::render()`），覆盖局部 mask、全窗口无 mask、移除后卸载 Blur
以及快速连续更新的场景图路径。最后对同一 surface 重复 `get_background_effect`，断言协议
错误码为 `background_effect_exists`（致命错误，置于用例末尾）。

## 已知边界 / 下一项结果

未验证逐矩形遮罩后的模糊像素结果（V 级）；blur 能力位关闭时的客户端降级行为未覆盖；
subsurface 的 region 目前不会被渲染（只有拥有 `SurfaceWrapper` 的 toplevel/popup 走该路径）。
