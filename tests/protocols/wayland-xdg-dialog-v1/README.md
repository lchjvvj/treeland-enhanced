# `wayland-xdg-dialog-v1` 测试规范

## 范围

- XML / interface：`xdg_wm_dialog_v1` / `xdg_dialog_v1`（version 1，无事件）
- 测试源码：`tests/protocols/wayland-xdg-dialog-v1/`
- Fixture：headless output fixture + xdg-toplevel-client（`create_pending` → `complete_map`）
- 覆盖等级：E

## 必须观察到的结果

| 场景 | 客户端动作 | 必须观察到的结果 | 证据层级 |
| --- | --- | --- | --- |
| 绑定全局 | 绑定 `xdg_wm_dialog_v1`（v1） | 资源创建成功 | P |
| 关联对话框 | `get_xdg_dialog(toplevel)` | 返回非 NULL 的 dialog | P |
| 真实模态状态翻转 | 映射 toplevel 后回读 `SurfaceWrapper`，再 `set_modal` + roundtrip 后回读 | 回读的真实 `SurfaceWrapper::modal()` 由 `false` 翻转为 `true` | E |
| 显示桌面期间创建子窗口 | 为两个窗口分别创建模态框和普通子窗口，提交首帧前激活模态框的父窗口 | 父窗口可见且获得激活和键盘焦点，另一个窗口最小化，两个未映射子窗口都未最小化 | E |
| 模态框映射与焦点恢复 | 提交首帧，切换显示桌面再切回 | 模态框获得并恢复激活和键盘焦点，已最小化的窗口保持最小化 | E |
| 激活提交前失效 | 旧窗口失活时最小化目标模态框，随后从父窗口强制激活 | 旧窗口保留激活与焦点；手动最小化和恢复仍联动父窗口 | E |
| 激活信号重入 | `activatedSurfaceChanged` 中同步切换到另一个窗口或最小化目标 | 新选择不被覆盖；目标失效时回到仍持有键盘焦点的旧窗口；Seat、键盘焦点和工作区历史一致 | E |

## 生产结果

测试创建并映射一个真实 xdg_toplevel，捕获其生产 `SurfaceWrapper`，先回读确认 `modal()` 为
`false`；随后通过 `xdg_dialog_v1.set_modal` 请求并在 roundtrip 后再次回读，断言真实
`SurfaceWrapper::modal()` 翻转为 `true`。Treeland 经 `WXdgDialogManagerV1::surfaceModalChanged`
信号将该请求接入 `SurfaceWrapper::setModal()`，因此该断言验证请求确实到达真实合成器对象，
而非仅资源存活无协议错误。

## 已知边界 / 下一项结果

未验证模态对话框对其它窗口的实际焦点/输入抑制效果，以及 `set_unmodal` 的反向翻转（V 级像素读回亦未覆盖）。
