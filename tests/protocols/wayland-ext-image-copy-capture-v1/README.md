# `wayland-ext-image-copy-capture-v1` 测试规范

## 范围

- XML / interface：
  - 主：`ext_image_copy_capture_manager_v1` / `ext_image_copy_capture_session_v1`（version 1）
  - 附加：`ext_output_image_capture_source_manager_v1` / `ext_image_capture_source_v1`、
    `ext_foreign_toplevel_list_v1` / `ext_foreign_toplevel_image_capture_source_manager_v1`（version 1）
- 测试源码：`tests/protocols/wayland-ext-image-copy-capture-v1/`
- Fixture：headless output fixture（1920×1080）
- 覆盖等级：P / V

## 必须观察到的结果

| 场景 | 客户端动作 | 必须观察到的结果 | 证据层级 |
| --- | --- | --- | --- |
| 绑定全局 | 绑定 capture-source 管理器 + copy-capture 管理器 | 资源创建成功 | P |
| 创建输出源 | `create_source(wl_output)` | 返回非 NULL 的 capture source | P |
| 窗口双会话 | 映射红色窗口，创建两个 session 后立即销毁 source | 两个 session 各自收到尺寸、ARGB8888、`done`、全量 damage 及 `ready`；中心区域逐像素为红色 | V |
| 错误目标与恢复 | 第一个 session 先提交窄一列的 SHM 目标，随后换成正确目标，不再提交窗口内容 | 收到一次 `failed(buffer_constraints)`，无 `ready`、目标哨兵不变；重新请求及另一 session 的首帧都正确 | V |
| 暂停与恢复 | fixture 调用生产 manager 的 `set_paused`，两个 session 错开请求并更换 SHM 目标 | 暂停时无非空 damage，整张目标保留哨兵值；恢复后两者各自首帧全量且红色像素正确 | V |

## 生产结果

测试观察 Treeland 通过 wlroots 提供的输出图像捕获服务：客户端从真实 headless `wl_output`
创建并销毁 capture source，证明 output-to-source 工厂路径可用，而不仅是两个 global 被公告。

## 已知边界 / 下一项结果

窗口捕获使用 Pixman 和 SHM。这里直接驱动暂停开关，不模拟用户切换。
输出捕获只测工厂路径（headless swapchain 见 issue #1407），不覆盖输出会话或 DMA-BUF。
