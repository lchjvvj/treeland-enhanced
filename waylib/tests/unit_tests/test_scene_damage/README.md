# 场景图损伤与局部重绘验证

`WAYLIB_DAMAGE` 在进程启动时选择模式，未设置时默认 `on`。设为 `off` 可回退到完整绘制；
`commit` 计算提交差量但完整绘制；
`on` 允许按目标选择 `NoDraw`、`PartialReplace` 或 `FullClear`；`verify` 在可重放的目标上
额外做全图比较。Pixman 仍走 Qt Software 的脏区路径。

## 复现

以下命令在 Treeland 源码根目录执行，假设 `../build-damage` 是已配置的 Debug 构建，
启用 `WITH_SUBMODULE_WAYLIB`、`BUILD_TESTING`、`TREELAND_ENABLE_GPU_PROTOCOL_TESTS`
和 `BUILD_TREELAND_DEBUG`。只有算法测试不要求 GPU；找不到指定渲染器时 GPU 测试返回
77，必须把 CTest 的 `Skipped` 单列。

```sh
cmake --build ../build-damage -j14
MESA_DEBUG=context ctest --test-dir ../build-damage -V \
  -R '^test_(scene_damage($|_gles2)|wayland_viewporter_gles2_import|output_startup_gles2_)'
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_VALIDATE_SYNC=1 \
  ctest --test-dir ../build-damage -V -R '^test_(scene_damage_(vulkan|backdrop)|wayland_viewporter_vulkan_import|output_startup_vulkan_)'
env -u WAYLIB_DAMAGE ctest --test-dir ../build-damage -j1 --output-on-failure
```

检查 Vulkan 日志中的 `VUID-` 和 `SYNC-HAZARD`；验证层只应用于原生 Vulkan 进程。
GPU 测试显式指定 `WLR_RENDERER`。常规背景效果测试和客户端导入失败测试会清除
`WAYLIB_DAMAGE`，验证默认策略；其他用例指定模式。不要用全局 `QT_LOGGING_RULES` 关闭 `waylib.render.bufferrenderer`
的 debug 消息，测试会检查实际执行的验证、局部绘制、剔除与跳过次数。

| 入口 | 必须观察到的结果 |
| --- | --- |
| `test_scene_damage` | 六档 DPR、分数边界、负坐标、非零源和目标、随机仿射覆盖、背景采样相位、轮换与历史溢出、提交失败和成本选择 |
| `…_gles2`、`…_vulkan` | 451×303 实际目标，100/125/150/175/200/300% 各 35 帧。独立读回四色角、黑边、棋盘与右下单像素条；检查透明叠加、遮挡、旋转裁剪、Z 序、文字、动态层和外部节点调用次数。外部节点禁用深度排序时仍须正确裁剪菱形内外的像素 |
| 同一 GPU 用例 / 覆盖范围 | 额外运行 `Shape` 曲线填充/描边纹理层、曲线字形轮廓与派生的标准颜色材质节点，要求全部命中局部重绘且不产生 `Unbounded scene geometry`；验证 QML `Rectangle` 与无 alpha 标准纹理节点作为不透明遮挡物能跳过下层并跳过对应清底，而带 alpha 的纹理不得触发剔除；修饰/扩展及斜接描边、各向异性缩放按顶点着色器公式扩展保守包围盒后仍命中局部重绘；核对曲线填充/描边、动态层和派生材质在 `verify` 下逐像素一致；GLES2 与 Vulkan 在无裁剪/出现裁剪/移除裁剪之间切换 depth-stencil 目标后逐像素一致 |
| 单像素修复 | 修改 `QSGSimpleRectNode` 的顶点使其仅填充半个包围盒，并添加宽 0.125 像素的矩形。分别在三角形外和细线处请求 1×1 的物理损伤，必须命中局部绘制并保留底色；普通实心矩形仍要命中遮挡剔除 |
| 同一 GPU 用例 | 257 层嵌套的旋转裁剪，读回首尾交集、两侧排除区及未参与裁剪的角标。3× DPR 下 17×13 的输出损伤仍为 221 像素。提交前替换比例或目标矩形时拒绝旧图。60/144/165 Hz 多级镜像含黑边、失效、循环、屏幕移除和从屏晋升；下游也必须命中局部绘制 |
| 晚到的输出损伤 | 在 `BeforeCommitStage` 和 `AfterCommitStage` 注入同一处 17×13 物理损伤。已录制的帧正常提交，无外部输入时下一帧必须自动修复 221 像素 |
| `test_output_startup_{gles2,vulkan}_{default,off}` | 后端直接修改模式后，检查已显式设置尺寸的 viewport；切换复制源时，晋升和留在组内的镜像均不能收到临时停用事件。检查主屏委托、拔插、重新启用、退出复制与单屏启动 |
| `test_wayland_viewporter_{vulkan,gles2}_import` | 同尺寸 SHM 切换格式，拒绝第一次增量导入。首个帧回调读回绿/红，另一处更新后读回绿/黄；冻结后同时改变像素与裁剪，强制重画仍为绿/黄，恢复两次都应为洋红 |
| `…_clear`、`…_draw` | 管线不可用时改走完整清底；已写入底色后中断则禁止提交，客户端不再更新也能恢复。读回变化区和静止底色 |
| `…_begin`、`…_acquire`、`…_prepare`、`…_upload`、`…_release`、`…_verify`、`…_commit`、`…_submit` | A→B→C 加独立 D。单输出失败阻断其下游，D 正常推进；共享帧在同步前或提交时失败，四个序列都不推进。自动重试后逐屏检查新颜色 |
| `…_modeset` | 分别在提交时拒绝模式、提交前撤销整帧、待提交时拔除输出。检查失败只回报一次、回调读到原尺寸或空输出、后续重绘不带已拒绝的模式。连续撤销五帧并持续请求动画帧，检查 Qt 定时器仍运行，恢复后读取实际像素 |
| `…_backdrop`、`…_backdrop_0/1` 超宽面板 | 2560×50 的局部效果跨越输出边缘，125% 到 200% 缩放。检查提交序号和可见部分的去色结果；GLES2 临时图像由 GL 自行分配，不继承扫描输出的 DRM modifier |
| `…_gles2_import_layer`、`…_gles2_import_base`、`…_gles2_import_mirror` | 分别让软件图层、合成底图、最终镜像的 Qt 纹理导入失败。前两种情况 A 不提交，第三种 A 可以提交完整的 shadow。B 和 C 均阻断，D 始终正常。自动恢复后 A、B、C 均须读到青色底图和洋红色图层 |
| 输出生命周期 | 单屏请求在 `beforeRendering` 拔掉目标；四屏在 A 或 B 的提交任务里拔掉 A 或 B，检查下游停交、旧缓存清空、D 继续提交。提交前移除图层时撤销旧合成，再读回新底色 |
| `…_verify` 输入生命周期 | 在 `afterRendering` 更换整个输入，再直接销毁临时输入。旧帧不得提交或发布缓存；自动重试后分别读到新输入和窗口根节点的颜色。Vulkan 同步验证同时检查上传后的顶点与索引缓冲生命周期 |
| `…_release` 图层切换 | 从 `wlr_output.events.commit` 锁定实际提交的 buffer，覆盖无捕获锁和持锁两种情况。检查图层移动、旧位置、左右裁剪和黑边；125% 下用三个不同宽度的非零源框映射到同一目标，整行比较 GLES2 shadow 与 Vulkan 主画布各自的预期像素 |
| 同一用例 / 双图层 | 半透明青色层与洋红层交叠，前者 Z 按 3→1→3 切换，检查混合色和遮挡色；在提交前销毁仍启用的上层，旧合成不得提交，下一帧恢复下层颜色 |
| 同一用例 / 晚到的平面拒绝 | 移动图层，令后端持续接受预检但拒绝带活动图层的提交；再模拟仅接受主缓冲、最终拒绝 overlay。前者序列不推进，后者推进一次但 `renderEnd` 不报告完整画面。各只允许拒绝一次；无需客户端更新，下一帧须显式停用旧平面并在软件合成中恢复新旧位置。再回到平面并移出屏幕，检查硬件图层列表 |
| 同一用例 / 等待后端帧 | 上一帧仍处于 `frame_pending` 时撤销最后一个 overlay。保持底图不变，不调用强制渲染，下一次后端帧须提交空平面列表并恢复被遮挡的像素 |
| 同一用例 / 软件层镜像 | A 持捕获锁，检查 `lastBuffer()` 与实际提交相同，并从 A→B→C 读回移动、出屏前后的颜色。让 B、C 先消费旧快照，再单独更新 A，后两屏须在各自到期时自动跟上。半透明洋红叠在青色上应恰好为 RGB(128,127,255) |
| 同一用例 / 平面镜像 | A 以 125% 输出图层，B 以 175% 通过实际 `TextureProxy` 缩放并在软件合成中叠加，C 读回七处物理像素。覆盖图层移动、完全出屏和重新进入。两屏都有光标回调时，仅 A 可使用本地指针；Vulkan 直接移动不重画 A、不重新安装光标，B、C 的新旧位置均须正确。拒绝安装新光标时三屏都不得推进，自动恢复后 B 须去掉独立图层，三屏均显示新光标 |
| 同一用例 / 光标平面 | 在 headless 上提供光标回调并拒绝普通 overlay。分别读回主缓冲和 64×64 光标缓冲。检查 125%→150%→175%→200%→125% 时的热点、最后一个有色像素和透明边界；Vulkan 移到左上角只提交状态。单独切换软件光标锁，两端均应在下一帧更新主缓冲。拒绝新光标时旧帧不得提交，自动恢复后软件光标可见且能继续移动，再改图像和热点可回到平面 |
| 同一用例 / 提交时变更 | 在 `BeforeCommitStage` 为纯状态帧加软件光标锁，再在新主缓冲提交前解锁；另在纯状态帧移除光标层。三次旧序列都不得推进，无需新输入就应重建主缓冲并恢复正确的平面归属 |
| 同一用例 / 光标生命周期 | 移除与平面尺寸相同的光标、销毁尚未绑定输出的 viewport、解绑并重新绑定活动输出、隐藏再显示光标。检查后端清除请求、图层归属和重新安装。此测试使用实际 GPU 缓冲和 headless 提交，不能验证 DRM/KMS 的扫描输出 |
| 会话失效 | 在 A 的提交前关闭渲染、提交后触发全局失效，以及在未追踪、无需提交的绘制结束时失效。仅已接受的序列能推进；所有旧缓存均清空。检查恢复后的镜像末端像素，提交后失效时不能依赖客户端再次更新 |
| `…_gles2_backdrop`、`…_backdrop_0`、`…_backdrop_1` | GLES2 使用独立离屏 QRhi；Vulkan 分别关闭、允许 direct。对相同参数分别执行每帧失效的全量序列和正常序列，比较重叠 `MultiEffect`、分数移动、变化的模糊半径和前景叠加；要求实际命中有背景读取的局部绘制 |
| 同一背景用例 | 独立检查效果内部、继承、嵌套、无关前景的旋转裁剪，以及 257 个连续模板遮罩。断言半透明前景与底色的混合结果，并确认新增不透明前景不会改变其外侧的模糊颜色 |
| 背景边缘与变换 | 让红、绿条上的去色效果跨出目标右沿，分别旋转输出 180°、旋转效果 45°/90°/180°/270°，并更换非零源、目标矩形。读取两条不同亮度的灰色像素，避免将翻转后的右下角误作复制起点 |
| `…_backdrop_recovery_*`、`…_gles2_backdrop_recovery_*` | Vulkan 在背景准备、主 pass 结束后注入 `backdrop-prepare`、`backdrop`；GLES2 在离屏准备、背景生成后注入 `gles-backdrop-prepare`、`gles-backdrop`。两端另注入 `inline-stencil` 和模板清零管线创建失败 `stencil-clear`。失败时提交序列不变，重试后检查同一步的整图或裁剪内外像素 |
| `…_inline-stencil_untracked` | 指定 `ColorLoadPolicy::Clear` 绕过局部绘制，断言期间局部绘制计数不变，内层模板失败仍能中止外层提交并自动恢复 |

`verify` 利用同一帧已准备的批次，独立清底并重放到另一张同格式图。比较实际颜色、
上次参考、上次提交参考及复用前的旧图；逐像素检查场景、提交、修复和最终写入四个区域。
XRGB 忽略 X 通道。读回仅用于支持的 RGBA8/BGRA8 目标。外部节点不重放；有副作用
的背景读取用上表的确定性双次回放检查。比较同帧批次无法发现两条路径共享的陈旧节点，
因此另跑 `test_wayland_viewporter` 的不可变红蓝缓冲分数裁剪和首帧颜色检查。
捕获与输出事务另见 `test_wayland_ext_image_copy_capture_v1`、
`test_wlr_export_dmabuf_unstable_v1_gpu` 和 `test_treeland_output_group_manager_v1`。

## 嵌套观察

在独立 Wayland 宿主中启动内层实例。使用单独的 `TREELAND_DEBUG_DIR`，以下调试命令
只连接本实例的开发 socket。启动客户端时使用内层 `WAYLAND_DISPLAY`。对 GLES2
另启一个 `WLR_RENDERER=gles2` 的实例。

```sh
export TREELAND_DEBUG_DIR="$(mktemp -d)"
WLR_BACKENDS=wayland WLR_WL_OUTPUTS=2 WLR_RENDERER=vulkan WAYLIB_DAMAGE=verify \
  QT_LOGGING_RULES='waylib.render.bufferrenderer.debug=true;waylib.protocols.presentation.debug=true' \
  ../build-damage/src/treeland &
debug() {
  ../build-damage/tools/treeland-debug/treeland-debug --no-escalate \
    --url "local:$TREELAND_DEBUG_DIR/org.deepin.dde.treeland.debug-dev" "$@"
}
debug --json windows
debug screenshot output WL-1 "$TREELAND_DEBUG_DIR/left.png"
debug screenshot output WL-2 "$TREELAND_DEBUG_DIR/right.png"
```

用输出管理协议配置两块 1280×720 输出，把窗口移到接缝两侧，分别检查截图中真实的
客户端像素。覆盖 100%+150%、125%+200%、150%+175%、175%+200%、负布局原点、
只改缩放、关停和恢复最高 DPR 输出。停用时截图应失败，恢复后两侧都应有新内容。
用 `debug workspace <id> <workspace>` 和 `debug activate <id>` 交替激活不同工作区
的窗口，检查颜色、焦点和回调。检查软件光标时应对最终输出做协议捕获，不能只检查
shadow 合成前的 primary。嵌套 `presentation-time` 还取决于外层宿主是否报告 presented。

另以 `WLR_WL_OUTPUTS=3` 分别跑 GLES2 和 Vulkan 的默认值与 `WAYLIB_DAMAGE=off`。
将 A/B/C 布置为 `(-1024,0)`、`(0,0)`、`(0,-540)`，缩放 125%/175%/200%。
用 `treeland_output_manager_v2` 逐个切换主屏，比对 `primary_output` 与未指定输出的截图。
让 A 上有一个持续局部更新的窗口，用 `treeland_output_group_v1` 将 B 设为 A 的镜像，
再把 B 设为源。**此时不移动窗口**：确认原窗口归属 B 且 A/B 都能显示它的新旧像素，
C 仍是独立扩展屏。再将 C 加入组、停用并恢复 B、解散复制组、分别仅开 A/B/C、
恢复扩展。每一步都要比较原连接与新连接的 head 状态，并检查所有启用输出上的实际画面。

Debug 下 `WAYLIB_DAMAGE_FAIL=阶段:次数` 在第 N 次到达该阶段时只注入一次。除表中各项外，
还有 `stencil`、`snapshot`、`modeset` 和 `capture`。先检查 `Injecting damage failure`，
再检查后续成功提交和像素；注入 `release`、`submit` 模拟候选被废弃，真实资源仍须正常
释放、结束 GPU 帧。`WAYLIB_DAMAGE_OVERLAY_DIR` 指向已存在的目录时，按输出生成独立
SVG：绿色为场景变化，橙色为额外修复，蓝色为写入，粉色为背景读取。叠色不进入画布。

## 构建特性与故障检查

- 静态检查本地新增的 X11 代码是否位于 `#ifndef DISABLE_XWAYLAND` 或已有的专用编译单元内。
  局部重绘通过通用 surface 接收客户端变化。保持 Fedora 默认构建，分别选择两个 GPU 后端。
- `WAYLIB_NO_HARDWARE_LAYERS=1` 下另跑两个 `…_release`，验证软件图层路径。
  此开关限制通用 overlay，光标平面由单独的回调和 `software_cursor_locks` 控制。
- 每端对两个 DMA-BUF 窗口捕获会话注入 `capture:3`，18 次请求中只有目标请求失败，
  其余 17 次返回正确的 `ready` 和像素。另在共享帧注入 `submit:65`，100 对请求中
  同一对的两个请求一起失败，其余 198 次正常完成。

## 分辨率切换与拒绝回滚（2026-12-18）

Qt 6.12.1 Debug、dde-wlroots `c910c22`，按上面的命令构建。全套 143 项中 141 通过，
下列两个 DRM 用例跳过。原生 Vulkan 同步验证 20 项、算法与 GLES2 23 项、强制软件图层
2 项全部通过，未出现 `VUID-`、`SYNC-HAZARD`、`GL_INVALID` 或像素差异。

- 在独立 Vulkan 宿主内分别运行 GLES2 和 Vulkan。让 `2560×50` 模糊面板跨越
  1080p / 1440p 切换，逐档检查 125%、150%、175%、200% 的输出截图。100% 下每端
  连续 18 次申请都成功。另用 `off`、`commit`、`verify` 检查四档切换。
- 780M 与 RX 7600M XT 分别跑双屏混合缩放、关闭副屏、新客户端连接、重新启用。
  在 780M 上通过宿主 `treeland-debug close` 移除副屏后，存活输出切至 1440p / 175%，
  `treeland-debug screenshot output WL-1` 确认尺寸和面板内容。宿主画布需足够大，
  避免宿主最大化窗口时另发 `xdg_toplevel.configure` 改变嵌套输出尺寸。
- 对两个已启用的输出和重新启用副屏的请求分别注入提交拒绝。每端三组各收到一次
  `failed`，原客户端和新连接回读的布局、缩放与启用状态均与请求前一致；后续新配置
  成功。过期 serial 只收到 `cancelled`。真实客户端断言见 `test_wlr_output_management_unstable_v1`。

## 本地回归结果（2026-12-17）

恢复 XWayland 后，`env -u WAYLIB_DAMAGE ctest` 全套共 141 项，139 通过、2 跳过、0 失败。
`test_drm` 的默认 Pixman 环境没有 `wl_drm`；`test_wlr_gamma_control_unstable_v1_drm`
无法通过 `/run/dde-seatd.sock` 打开 DRM seat。四屏分组、输出启动、会话隔离、
viewporter、窗口捕获和 GPU DMA-BUF 导出均通过。

含两个客户端导入用例，单独开启 Vulkan 同步验证的 19 项、算法与 GLES2 的 22 项均通过，
未出现 `VUID-`、`SYNC-HAZARD`、`GL_INVALID` 或逐像素差异。最后一轮嵌套矩阵 32 项全部通过
（Vulkan、GLES2 各 15 项，Pixman 2 项）。其中 780M 宿主、RX 7600M XT 内层的
混合 DPR 跨屏测试分别完成 315、329 帧整图核验，命中 106、104 次局部绘制。

从 `/proc/<pid>/environ` 确认合成器未设置 `WAYLIB_DAMAGE`。在 125% 和 175% 两屏间
轮换 XRGB/ARGB，注入 `client-import:3` 后，两端均完成 72 次帧回调；前 8 步逐屏比较
两种颜色的交替截图。嵌套宿主返回 discarded，另在 Vulkan headless 上分别对小块更新和
仅请求反馈的静态画面检查 `wp_presentation`，各 60 次 presented、0 次 discarded。

## 本地测量记录（2026-12-17）

Qt 6.12.1 Debug、dde-wlroots 0.20.2、AMD Radeon 780M。嵌套测试的宿主是独立的
Vulkan headless Treeland；性能测量直接运行在 headless 上，关闭壁纸、验证读回和验证层。
单屏 1920×1080、125%，每组 149 帧，前 48 帧预热，取后 100 个回调间隔。
按 `off → commit → on → on → commit → off` 交替运行，两轮各自计算分位数再取均值。
Vulkan 用 `QSG_RHI_PROFILE=1` 和 `WAYLIB_VULKAN_TRACE=1` 的已完成 GPU 时间戳，
GLES2（Mesa Zink）用按 `drm-client-id` 去重的 `drm-engine-gfx` 相邻差值。
后者包含该进程的其他图形工作，不能横向比较两个后端。下表单位为 µs，三列数值均为
P50/P95/P99。全屏负载为连续换色的 SHM 图像，不含视频解码。

| 后端 / 负载 | off | commit | on |
| --- | ---: | ---: | ---: |
| Vulkan 小块更新 | 68/106/133 | 68/102/120 | 35/57/68 |
| Vulkan 局部滚动 | 68/128/148 | 71/107/134 | 54/80/100 |
| Vulkan 整窗 | 69/100/110 | 70/128/140 | 68/77/109 |
| Vulkan 模糊 | 398/448/484 | 398/409/418 | 400/491/560 |
| Vulkan 全屏 | 189/337/453 | 192/330/432 | 192/230/324 |
| GLES2 小块更新 | 209/292/318 | 206/314/354 | 181/260/304 |
| GLES2 局部滚动 | 227/280/372 | 217/265/304 | 210/266/301 |
| GLES2 整窗 | 230/288/313 | 232/277/299 | 221/280/323 |
| GLES2 模糊 | 658/801/913 | 648/803/1042 | 663/796/845 |
| GLES2 全屏 | 420/513/572 | 418/496/647 | 433/508/601 |

- 小块与滚动每后端各 202 次局部绘制，中位写入面积从 2,073,600 降到 594、186,956
  像素；场景 draw 中位数仍为 1，另有局部清底。整窗、全屏和单窗模糊各 202 次因成本
  选择完整清底。两个后端此时的模糊读取区均为 423,456 像素；跨屏局部绘制另见下文。
  这些是区域面积，不是实测显存带宽。仅请求回调时 GLES2 gfx 为 0；Vulkan 开追踪会
  请求真实 draw，带追踪的仅回调用例不代表静置功耗。
- 另按 `off → 未设置 → 未设置 → off` 复测小块、滚动和整窗，三种负载在默认模式下每端
  分别有 202 次局部、202 次局部、202 次全量。小块两轮 Vulkan GPU P50 为 68、68 →
  35、35 µs，GLES2 gfx P50 为 234、252 → 215、211 µs。2400 个回调间隔均未超过 25 ms。
- 小块 `on` 规划时间 Vulkan 52/90/106，GLES2 66/98/108。Vulkan `off → on` 的
  `frameUsec` 为 1996/2584/2841 → 2110/2592/3250，`endFrameUsec` 为
  66/108/152 → 68/102/118，CPU 等待 GPU 为 214/748/904 → 160/572/1222。
  RSS 均值 Vulkan 259.5 → 259.4 MiB，GLES2 276.8 → 277.0 MiB。
- 关闭逐帧日志及 QRhi profile 后另跑 `off → on → on → off`，按 `/proc/<pid>/schedstat`
  取主线程 CPU。小块 Vulkan 1306/1742/1861 → 1295/1809/2008，GLES2
  1040/1370/1516 → 1146/1546/1660；GLES2 小块 gfx 226/301/352 → 176/257/289，
  模糊 gfx 591/725/771 → 597/708/766。模糊主线程 CPU 为 Vulkan 1670/2137/2240 →
  1812/2278/2397，GLES2 1877/2371/2499 → 1765/2283/2588。有日志和无日志两组分别
  有 7200、4800 个客户端间隔（模糊一项采用更新后的 1200、800 个间隔），均无超过
  25 ms 的间隔；这不能换算成物理屏错过 vblank 的比例。

运动负载单独跑一轮 `off → commit → on`。拖动和工作区切换的 gfx 是两次操作之间的
进程累计量，包含多次提交的可能；命令间隔包含 RPC 和主动等待，不能当作单帧耗时。
混刷 Vulkan 取已完成 GPU 时间戳，GLES2 取慢屏两个回调之间的进程 gfx（包含两屏）。

| 负载 / 计数器（µs，P50/P95/P99） | off | commit | on |
| --- | ---: | ---: | ---: |
| Vulkan 拖动 / gfx | 218/280/292 | 208/252/504 | 207/289/405 |
| GLES2 拖动 / gfx | 133/165/193 | 124/230/468 | 120/162/205 |
| Vulkan 工作区切换 / gfx | 4248/4545/4545 | 4282/4992/4992 | 3583/3871/3871 |
| GLES2 工作区切换 / gfx | 3920/4351/4351 | 3593/3882/3882 | 3047/3311/3311 |
| Vulkan 60+165 Hz / GPU | 73/92/133 | 74/130/145 | 29/32/39 |
| GLES2 60+165 Hz / gfx | 694/1059/1164 | 670/998/1173 | 532/787/908 |

- 无壁纸时移动唯一的 640×420 窗口，取后 101 次操作，两后端均因损伤覆盖所有几何而
  选择完整清底。工作区切换取后 10 次，Vulkan 局部绘制 160/190，GLES2 为 157/197；
  切换样本少，P95/P99 都是最大值。
- 两块 1280×720 headless 输出分别为 125% 60 Hz 和 175% 165 Hz，两个独立客户端预热
  48 帧后取 100/200 个间隔。`on` 时 Vulkan 提交 101+212 次、局部 302 次、跳过绘制
  11 次；GLES2 提交 101+216 次、局部 302 次、跳过 14 次。两路客户端间隔中位数
  分别为 17.72/7.79 ms 和 17.27/7.30 ms。

嵌套实测还覆盖真实壁纸、两屏跨界、停用恢复、八种变换、同一 SHM 缓冲重挂、分数裁剪、
X11 Shape 变化、工作区激活、独立输出/窗口双会话捕获及软件光标往返。共享提交失败时，
同一对捕获请求都应失败，后续请求恢复。Pixman 检查 SHM，GPU 检查 DMA-BUF。
另用两块 1600×900 的 125% 和 175% 输出，在两层相交的区域模糊下移动红色窗口，
将副屏从 0° 转到 180° 再转回。各轮取三个位置、两屏共 18 张图；同后端 `off` 和默认模式
整图逐像素一致，Vulkan 和 GLES2 分别命中 12、14 次带背景读取的局部绘制。再分别注入
`backdrop:3`、`gles-backdrop:3` 中断背景绘制，检查同一输出丢弃失败版本、全量重建
并确认新提交。最后一轮两端各 18 张整图仍与基线一致，分别命中 12、11 次带背景读取的局部绘制。
原生 Vulkan 与 radeonsi 分别覆盖 1080p、1440p、4K 往返，以及 780M 宿主、RX 7600M XT
内层的混合 DPR 跨 GPU 输出。Zink 上 4K 预检报 `EGL_BAD_ALLOC`，`off` 也可复现；
验证了拒绝后 1440p 原图保留和切回 720p。强制 GLES2 跑 `test_drm` 时，Zink 的
legacy `wl_drm` PRIME attach/commit 失败，原生 radeonsi 通过。

当前测试用户无法取得 DRM seat。真实硬件 LUT、plane、direct scanout、硬件光标移动、
异步 fence、VT 切换、物理混刷、Intel GPU 和功耗未验收。Debug 下仍有 CPU 与长尾开销，
可用 `WAYLIB_DAMAGE=off` 对照。
