# `wayland-viewporter` 测试规范

## 范围

- XML / interface：`wp_viewporter` / `wp_viewport`（version 1，无事件）
- 测试源码：`tests/protocols/wayland-viewporter/`
- Fixture：headless output fixture + xdg-toplevel-client（64×64 solid buffer 映射）
- 覆盖等级：V

## 必须观察到的结果

| 场景 | 客户端动作 | 必须观察到的结果 | 证据层级 |
| --- | --- | --- | --- |
| 绑定全局 | 绑定 `wp_viewporter`（v1） | 资源创建成功 | P |
| 创建 viewport | `get_viewport(surface)` | 返回非 NULL 的 `wp_viewport` | P |
| 设置目标矩形 | `set_destination(320, 240)` + `commit` | 无协议错误 | P |
| 真实 viewport 状态 | 回读真实 `wlr_surface::current.viewport` | `has_dst` == true；`dst_width` == 320；`dst_height` == 240 | E |
| 仅变更分数裁剪 | 在 16×8 红蓝缓冲上保持目标尺寸，`set_source` 横坐标依次为 0.25、8.25、0.25 | 在真实输出上读回红、蓝、红；后两次未 attach 或 damage，首个帧回调即生效 | V |
| 分区更新 | 从 XRGB 换成同尺寸 ARGB，先更新左上，再更新右下 | 两次首个帧回调分别读到绿/红、绿/黄，旧区域不能丢失 | V |
| 导入失败 | Debug 下开启 `TREELAND_ENABLE_GPU_PROTOCOL_TESTS`，分别用 Vulkan、GLES2 注入 `client-import:1` | 必须实际触发一次指定导入失败，无需再次提交即恢复；首个帧回调仍读到绿/红 | V |
| 冻结和恢复 | fixture 设置真实 `NonLive` 标志，客户端再换同格式 SHM 和源框；强制完整重绘，再恢复两次 | 冻结期间保持绿/黄；恢复后两次均为新源框的洋红色，第二次没有新 attach | V |

## 生产结果

测试创建并映射一个 64×64 的真实 xdg_toplevel，为其创建 `wp_viewport` 对象，
调用 `set_destination(320, 240)` 将缓冲缩放至 320×240 并提交。随后通过 server bridge
回读捕获的生产 `SurfaceWrapper` 的 `wlr_surface::current.viewport`，断言 `has_dst` 为
true 且目标尺寸为 320×240。`wp_viewport.set_destination` 是双缓冲状态，在
`wl_surface.commit` 后由 wlroots 应用到 `wlr_surface_state::viewport`，因此此断言验证
viewport 请求确实到达了真实合成器 surface 管线。

`ctest --test-dir <构建目录> -V -R '^test_wayland_viewporter'` 运行常规 Pixman 用例和已配置的
两个 GPU 变体。GPU 变体清除 `WAYLIB_DAMAGE`，检查实际 Qt 图形后端并要求故障注入消息。
冻结时不会向客户端发送帧回调，因此 fixture 要求输出提交序列前进后再读回新绘制的缓冲。

## 已知边界 / 下一项结果

像素用例检查色块内部，未验证边界过滤及越界裁剪的协议错误。
