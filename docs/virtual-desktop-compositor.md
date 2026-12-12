# Wine 虚拟桌面跨进程合成（方案 C）— 规范、框架与开发计划

状态：设计草案（2026-12，custom-11.0 实验分支）
目标：在 macOS 上实现“所有 Windows 程序显示在同一个 Wine 桌面窗口内”的虚拟桌面，支持跨进程窗口嵌入、裁剪、z-order，并解决全屏输入法候选窗不可见问题。

## 1. 目标与非目标

目标：
- `explorer /desktop=Name,WxH` 创建一个真实 Cocoa 桌面窗口；
- 其他 Wine 进程的顶层窗口不创建独立 NSWindow，而是渲染到离屏图层，由桌面进程合成；
- 支持窗口移动/缩放/显示/隐藏/销毁、z-order、桌面内裁剪；
- 输入焦点与鼠标事件正确路由到子窗口；
- 输入法候选窗在桌面窗口上正常显示。

非目标（首版）：
- 跨进程拖放、任务栏/托盘完整实现；
- 多桌面/多显示器分别的虚拟桌面；
- D3D 全屏独占（虚拟桌面内强制窗口化即可）。

## 2. 总体架构

```
子进程 (app.exe)
  HWND + window_surface (CPU/CGImage 或 IOSurface)
      │  render into CALayer
      ▼
  CAContext (contextId) ──────注册/更新──────► wineserver
                                                   │ 通知
                                                   ▼
桌面进程 (explorer /desktop)
  NSWindow "Wine desktop"
    └ CALayer tree
         ├ CALayerHost(contextId_1)   ← 子进程 1
         ├ CALayerHost(contextId_2)
         └ 背景 layer
  输入事件：桌面 NSWindow → win32u/server 命中测试 → 子 HWND
```

## 3. 组件与接口

### 3.1 wineserver 协议（模块 M1）

新增请求（`server/protocol.def`，生成 `include/wine/server_protocol.h`）：

```
@REQ(set_desktop_layer)
    user_handle_t  desktop;      /* 桌面窗口 hwnd */
    user_handle_t  child;        /* 子窗口 hwnd（0 表示移除） */
    unsigned int   context_id;   /* CAContextID */
    rectangle_t    rect;         /* 相对桌面客户区，Win32 坐标 */
    unsigned int   z_order;
    unsigned int   flags;        /* visible / remove */
@END
```

通知：服务器向桌面窗口所属线程投递自定义消息（复用 `post_message` 或新增 driver 事件），参数携带 child/context_id/rect/z/visible；桌面进程在窗口过程 `WM_WINE_DESKTOP_LAYER_UPDATE` 中处理。

约束：
- `context_id` 为 32 位，0 表示无效；
- 同一 child 重复注册 = 更新；
- child 销毁时由 server 自动发送 remove；
- 桌面销毁时 server 清理所有注册。

### 3.2 子进程生产端（模块 M2，winemac）

新文件 `dlls/winemac.drv/vd_layer_producer.c/.h`：

```c
uint32_t macdrv_create_layer_context(void);              /* 创建 CAContext + 返回 contextId */
void     macdrv_update_layer_contents(uint32_t cid, CGImageRef image, CGRect bounds);
void     macdrv_destroy_layer_context(uint32_t cid);
```

集成点（由 M0 集成者修改 `cocoa_window.m`/`window.c`）：
- 虚拟桌面模式下，窗口不创建 NSWindow，而创建 CAContext layer；
- 窗口 surface present 时把内容写到 layer（首版 CPU CGImage：`layer.contents = CGImage`；后续换 IOSurface）；
- 窗口创建/移动/缩放/隐藏时调用 server 的 `set_desktop_layer`。

### 3.3 桌面宿主端（模块 M3，winemac）

新文件 `dlls/winemac.drv/vd_layer_host.c/.h`（已有基础：`macdrv_add_remote_layer()`）：

```c
void macdrv_host_layer_add(uint32_t context_id, CGRect rect, unsigned int z);
void macdrv_host_layer_update(uint32_t context_id, CGRect rect, unsigned int z, int visible);
void macdrv_host_layer_remove(uint32_t context_id);
void macdrv_host_layer_update_all(void);   /* z-order 重排 */
```

要求：
- 用 `CALayerHost` + `setContextId:`；
- 桌面窗口的 contentView layer 作为父 layer，`masksToBounds = YES` 实现裁剪；
- 按 z_order 排序 sublayers；
- 显示/隐藏与桌面窗口可见性联动。

### 3.4 桌面进程协调（模块 M4，explorer）

`programs/explorer/desktop.c`：
- 处理 `WM_WINE_DESKTOP_LAYER_UPDATE`；
- 调用 winemac 的 host API（通过 `macdrv_*` unixlib 入口或已有 driver 接口）；
- 维护子窗口列表、z-order。

### 3.5 输入/焦点（模块 M5，后续）
- 桌面 NSWindow 接收鼠标/键盘；
- win32u/server 命中测试决定目标 hwnd（跨进程）；
- 焦点切换（`SetForegroundWindow`/`WM_SETFOCUS`）与 cursor 更新；
- 子进程无 NSWindow 时的激活策略。

### 3.6 IME（模块 M6，后续）
- 桌面进程作为 `NSTextInputClient`；
- 组合文本/候选窗位置按焦点子窗口的 `ime_composition_rect` 转换到桌面坐标；
- 通过 server 把 IME 事件转发给焦点子窗口所在进程。

## 4. 文件所有权（并行开发防冲突）

| 模块 | 所有者 | 独占文件 |
|---|---|---|
| M1 协议 | Agent A | `server/protocol.def`、`server/queue.c`、`server/window.c`、`include/wine/server_protocol.h`（生成） |
| M2 生产端 | Agent B | `dlls/winemac.drv/vd_layer_producer.c/.h` |
| M3 宿主端 | Agent C | `dlls/winemac.drv/vd_layer_host.c/.h` |
| M4 桌面协调 | Agent D | `programs/explorer/desktop.c`（仅新增函数/消息处理） |
| M0 集成 | 主 agent | `cocoa_window.m`、`window.c`、`Makefile.in`、`macdrv_cocoa.h` 的集成钩子；合并其他模块补丁 |
| M5 输入 | Agent E（Phase 3） | `dlls/win32u/input.c`、`server/queue.c`（协调）、winemac `event.c/window.c` |
| M6 IME | Agent F（Phase 4） | `cocoa_window.m`（IME 部分）、`win32u/imm.c` |

规则：
- 每人只改自己独占文件；跨文件改动通过 M0；
- 接口头 `.h` 由 M0 冻结后再并行；
- 每个 agent 在独立 git worktree 开发，产出 patch/commit，M0 汇总。

## 5. 开发计划

### Phase 1（并行）— 骨架打通
- A：协议定义 + 请求处理 + 通知投递（server 端）；
- B：生产端 CAContext 创建 + CGImage 内容更新（先不管 server）；
- C：宿主端 CALayerHost 管理（用原生 spike 的 contextId 做单元测试）；
- D：explorer 消息处理骨架；
- M0：接口冻结、集成钩子、构建与端到端 demo（一个子窗口显示在桌面里）。

验收：`wine notepad` 在 `/desktop` 中显示为一个可移动/可裁剪的层。

### Phase 2 — 稳定性
- 窗口生命周期（创建/销毁/隐藏/最小化）、z-order、DPI/Retina；
- 内容更新节流、无窗口进程的激活策略；
- 验收：多窗口、多进程、移动桌面时内容跟随、无泄漏。

### Phase 3 — 输入与焦点
- 鼠标/键盘/焦点/光标/捕获；
- 验收：记事本可点击、输入、切换焦点、菜单可用。

### Phase 4 — IME 与边角
- 输入法组合/候选窗、拖放、剪贴板；
- 验收：中文输入在虚拟桌面内正常。

## 6. 风险与缓解

| 风险 | 影响 | 缓解 |
|---|---|---|
| CAContext 私有 API 在 macOS 27 行为变化 | 高 | P0 spike 已验证可用；封装隔离，备选 IOSurface |
| CPU CGImage 合成性能 | 中 | Phase 2 引入 IOSurface/CAContext Metal layer |
| 跨进程输入/焦点 | 高 | 先复用 Wine server 命中测试；分阶段验证 |
| 多 agent 冲突 | 中 | 文件所有权 + 独立 worktree + M0 合并 |
| 协议版本/兼容 | 低 | 仅新分支，版本号递增 |

## 7. Subagent 任务模板（可直接派发）

- **A（协议）**：实现 `set_desktop_layer` 请求、注册表、销毁清理与桌面通知；不碰 winemac；产出 server 侧单元可编译 + 协议生成成功。
- **B（生产端）**：实现 `vd_layer_producer.c`：`macdrv_create_layer_context/update/destroy`；用离屏 CALayer 渲染 CGImage；提供本地自测（创建 context 并输出 id）。
- **C（宿主端）**：实现 `vd_layer_host.c`：add/update/remove/update_all；用 P0 spike 的 contextId 做本地验证（副屏窗口显示红色层）。
- **D（桌面协调）**：`desktop.c` 增加消息处理函数与子窗口列表；编译通过，行为在 Phase 1 集成时验证。
- **M0（集成）**：冻结 `vd_layer.h` 接口、加 Makefile、集成钩子、端到端 demo；合并各 agent patch。

---

## 方案 B 阶段 1：Metal 共享表面合成（已实现，2026-12）

阶段 1 在保留原有 CAContext/CALayerHost 路径的同时，增加了自建 Metal 合成器。
`VD_COMPOSITOR=legacy` 选择旧路径；默认选择 Metal 路径。

### 数据流

```
窗口进程 (winemac.drv)
  GDI:  window_surface pixels ──► 3 × global IOSurface ring (BGRA8)
  D3D/DXMT: CAMetalLayer drawable ──► Metal blit ──► global IOSurface
       │
       └─ set_desktop_layer_surface(desktop, child, IOSurfaceID,
              width, height, stride, format, dest rect, opaque, client_seq)
              ◄── reply: surface_seq（wineserver 分配的宿主可见序号）
                         │
                    wineserver
                         │ WM_WINE_DESKTOP_LAYER_CHANGED
                         ▼
桌面进程 (explorer /desktop)
  IOSurfaceLookup(ID) ──► MTLTexture
  背景纹理 + 子窗口 quad（rect/z/visible/alpha/scissor/Retina）
  ──► 桌面窗口 contentView 上的 CAMetalLayer
```

### 关键点

- 生产端：`vd_layer_producer.c` 为每个 GDI 图层维护 3 个全局 IOSurface，
  每帧写入下一个表面并通过 `set_desktop_layer_surface` 发布 frame sequence。
  D3DMetal/DXMT 的 drawable IOSurface 不是全局表面，`d3dmetal_objc.m`
  用 Metal blit 复制到一个全局 IOSurface（`WineMetalLayer` 上缓存，尺寸变化时重建）。
- 宿主端：`vd_metal_host.m` 用 `IOSurfaceLookup()` 取纹理，按 `rect/z/visible`
  画背景和子窗口 quad；alpha 由 opaque/blend 两条 pipeline 处理，scissor
  裁剪，Retina 由 `backingScaleFactor` 和 guest 分辨率推导统一缩放/居中。
- 旧路径：`VD_COMPOSITOR=legacy` 时 `vd_metal_host_available()` 返回 false，
  `vd_layer_host.c` 仍使用 CALayerHost；同时生产端回到 CA drawable 上传。
- 最小化：生产端注销图层；宿主保留最后一次 full-window 表面作为 base，
  恢复时仍能画出窗口边框，再叠加新的 client drawable。
- D3D/DXMT 的 client drawable 只会覆盖窗口客户区，宿主先画 base 表面
  （GDI 边框/标题栏），再按 dest rect 画 client 表面。

### 已知限制（阶段 2 处理）

- 每个 HWND 目前只登记一个 client 表面；同一窗口多 swapchain / 子 HWND
  的 D3D 内容需要扩展为每个 client surface 一个 layer 描述。
- D3D 路径需要一次 GPU blit 到全局 IOSurface；没有 MTLSharedEvent 时宿主
  可能与生产端写表面竞争。阶段 2 用 shared event 或 triple-buffer 消除。
- 缩放使用线性采样，未做 mipmap / 锐化；阶段 2 接 `MTLFXSpatialScaler`。
- 宿主保留已注销 context 的 base 表面缓存用于最小化恢复；长期运行时可在
  context 销毁通知里回收。

### 阶段 2 接口建议

- `vd_metal_host.m`：在 `vd_metal_host_render()` 里，先把背景 + 子窗口合成到
  一张 `MTLTexture`（离屏 render target），再根据“是否放大”决定：
  - 不放大：直接 blit 到 drawable；
  - 放大：`MTLFXSpatialScaler` 输入为离屏纹理，输出为 drawable，
    尺寸变化时重建 scaler。
- 菜单“显示 → MetalFX 超分”：在 `cocoa_window.m` 的虚拟桌面菜单里增加勾选项，
  通过 `macdrv_host_layer_set_upscale(bool)` 传到 `vd_metal_host.m`；
  `VD_UPSCALE=metalfx|off` 作为启动默认值。失败时
  `MTLFXSpatialScalerDescriptor.supportsDevice:` 返回 false，自动回退并置灰。
- 建议新增 `struct vd_compositor_stats { double gpu_ms; unsigned frames; }`
  由宿主每秒打印一次，供阶段 2 验收 GPU 帧时间。

---

## 阶段 1 优化（2026-12-11，分支 `vd-mfx-stage1`）

阶段 1 的 Metal 合成器能正确显示 GDI / D3D9 / D3D11 内容，但生产端没有背压：
GDI 每 flush 一次就把整窗 memcpy 进全局 IOSurface，主机却只能按显示刷新率消费。
本节记录按收益/风险排序的优化、修改前后的量化数据以及剩余工作的评估。

测量环境：Apple Silicon + Rosetta、ProMotion 120 Hz、Retina 2x；
`tests/virtual-desktop/bench.sh`（800x600 的 GDI 重绘负载）、同一 prefix 副本
（`/Users/chkkv/vd-opt-prefix`）、安装树 `/tmp/vd-opt-install`。
生产端/宿主端的每秒计数由 `VD_LAYER_DEBUG=1` 打印。

### 1. 生产端背压：按显示刷新率限速（最高收益）

**问题**：`vd_layer_producer.c` 的 `vd_upload_surface()` 在每次 window surface
flush 时复制整个窗口到环形 IOSurface。不限速的 800x600 GDI 循环每秒约 3100 次
flush，即 **5.7 GB/s** 的上传，而宿主只呈现 120 帧/秒；96% 的复制被丢弃，
应用进程占用 82% 的 CPU。

**实现**（`dlls/winemac.drv/surface.c`）：

- `struct vd_frame_pacer` 挂在 `struct macdrv_window_surface` 上，记录上一次
  发布的时刻；flush 若来得太早，就阻塞到下一个刷新槽（vsync 式背压）再上传。
  阻塞上限为一个刷新间隔，因此**不会丢帧**：应用绘制的最后一帧一定会显示。
- 刷新率取 `CGDisplayModeGetRefreshRate(CGMainDisplayID())`（本机 120 Hz），
  `VD_PUBLISH_HZ` 可覆盖，`VD_PUBLISH_HZ=0` 关闭限速。
- 只对 shared-surface Metal 路径生效；`VD_COMPOSITOR=legacy` 的 CALayerHost
  路径和 CPU 风格路径保持原行为。
- 睡眠使用两段式 `mach_wait_until()`：单次 `usleep()`/`mach_wait_until()` 在
  本机系统上会晚约 2 ms（120 Hz 时只能到 ~90 Hz），先睡到 `deadline - 2 ms`
  再等到 deadline，可稳定到 116~117 Hz。

**为什么不是“跳过发布 + 定时器”**（工程记录，避免后续重复踩坑）：

- Win32 `NtUserSetTimer(hwnd, id, ms, proc, 0)` 的 `TIMERPROC` 在 64 位下不可用：
  服务器把 winproc handle 放进 WM_TIMER 的 lParam，客户端收到的是符号扩展后的
  `0xffffffffffff00xx`；`DispatchMessageA()` → `CallWindowProcA()` 无法把它识别
  成 winproc，回调不会执行（实测 WM_TIMER 能收到，但回调没有运行）。
- `dispatch_after()` / `CFRunLoopTimer` 的回调运行在 Cocoa 主线程，而该线程不能
  调用 `NtUserGetDesktopWindow()` / wineserver（会挂起），因此不能在那里发布。
- 跳过发布还必须有 trailing edge，否则应用停止绘制时最后一帧会丢；上面的定时器
  两条路都走不通。阻塞式背压不需要额外线程/定时器，32/64 位行为一致，且没有
  跨线程读 DIB 的竞态。

**修改前后**（10 s、unthrottled、800x600）：

| 指标 | 修改前 | 修改后 |
| --- | --- | --- |
| 生产端上传 | 3120 帧/s，5718 MB/s（5.99 GB/s） | **116.8 帧/s，213.8 MB/s** |
| 主机合成 | 120.0 帧/s，3.00 quad/帧 | 118.7 帧/s，2.00 quad/帧 |
| 应用 CPU | 8.17 s / 10 s（82%） | **1.27 s / 10 s（13%）** |
| 桌面进程 CPU | 1.75 s / 10 s | 1.55 s / 10 s |
| 上传字节 | ~59.9 GB / 10 s | ~2.1 GB / 10 s（**-96.3%**） |

应用达到的帧率被背压限制在 ~117 fps（显示刷新率），这是预期行为。60 fps 目标
的负载不受影响（每帧都是“到期”帧，不等待）：实测 60.07 fps、应用 CPU 0.92 s/10 s。`VD_LAYER_DEBUG=1` 的输出示例：

```
vd_layer_producer: pace: interval 8.333 ms (120 Hz)
vd_layer_producer: pace: 116.8 uploads/s, 116.8 waits/s, 852.6 ms waited/s, 213.9 MB/s, dirty 94.3% (800x600)
```

### 2. 去掉重复 base quad（低风险）

宿主为每个图层保留最后一次 full-window 表面作为 base。普通 GDI 窗口的 base 与
当前表面是同一个 IOSurface，合成时背景 + base + 当前表面画了 3 个 quad，其中后
两个完全重合。`vd_metal_host_render()` 现在在 `base_surface_id == surface_id`
且没有独立 client drawable 时跳过 base quad；带 D3D/DXMT client drawable 的窗口
仍然先画 base（窗口边框/标题栏），不受影响。

- quad 数：**3.00 → 2.00 per frame**（`render stats` 实测）。
- 画面：静态 GDI 测试窗口在修改前后的截图 **MD5 完全相同**（`vd-solid-baseline-32.png`
  与 `vd-solid-item2-32.png`）。
- 收益：宿主每帧少一次 full-window 采样/blend；上传与 CPU 不变（这一项只减 GPU 工作）。

### 3. 脏矩形局部上传（已实现）

`surface.c` 的 flush 回调本来就有 `dirty`（win32u 自上次 flush 以来累计的
bounds）。生产端把它作为**同槽局部上传**的依据：只有本帧与上一帧写同一个
IOSurface 槽时才 `memcpy` 脏区，否则整帧写入。

#### 3.1 生产端：同槽脏区 / 切换整帧（2026-12 修复）

早期实现把每帧 dirty 并入其余槽位，按 3 槽 buffer age 累积后局部上传。
DXMT/D3D 的 drawable present 是完整 swap-chain 图像、并非增量 GDI 脏区；当
该路径没有报告 dirty 时，轮转后的槽位会保留数秒前的像素，宿主显示该槽时
出现“闪回旧帧”。`VD_DIRTY_UPLOAD=0` 可消除，确认根因是脏区上传 + 槽轮转。

`vd_layer_producer.c` 的每个 context 现在保存：

- `slots[S].last_full_frame`：槽位 S 最后一次被**整帧**写入的发布计数；
- `slots[S].written_frame`、`slots[S].full`：诊断/首次状态；
- `last_write_slot`：上一帧写入的槽；
- `switch_full_uploads` / `same_slot_partials`：槽切换整帧、连续同槽局部次数。

每次 flush（发布计数 +1）：

1. 若本帧是 `full_frame`（窗口有 client drawable，D3D/DXMT/OpenGL/Vulkan）、
   新建/ resize、没有 dirty 信息、`VD_DIRTY_UPLOAD=0`、脏区为空，或到达
   `VD_DIRTY_FULL_INTERVAL` 兜底，则**整帧**写入**下一个槽**；
2. 否则目标槽 = `last_write_slot`（连续同槽），只写入本帧脏区（该槽上一帧
   是完整的，因此脏区之外就是当前内容）；
3. 写入后记录槽位的 `written_frame`/`last_full_frame`，把其余槽位标记为
   非当前；宿主只会在发布 seq 与当前发布一致时提交该槽，否则保留上一帧
   front（`vd_metal_host.m` 的 `front_seq`/`back_seq`/`published_seq` 校验）。

统计日志（`VD_LAYER_DEBUG=1`，每 120 次发布）：
`context N slots: F full (S switch), P partial (M same slot)`；`S` 是槽切换
整帧次数，`M` 是连续同槽局部次数。文本窗口的稳定小脏区走同槽局部路径，
保留 -90% 级别的上传收益；DXMT/D3D 窗口每帧整帧。

协议上 `set_desktop_layer_surface` 仍在 64 字节上限内，不能加 16 字节脏区，
所以新增独立请求（协议版本 1817 → 1818）：

```
@REQ(set_desktop_layer_damage)
    user_handle_t  desktop;
    user_handle_t  child;
    unsigned int   surface_id;    /* 脏区所属 IOSurface */
    unsigned int   surface_slot;  /* 环槽号，诊断用 */
    unsigned int   surface_seq;   /* 脏区所属的 producer 帧序号 */
    int            damage_x, damage_y;
    unsigned int   damage_width, damage_height;
@END
```

服务端只在 `surface_id/surface_seq` 与当前登记的 surface 一致时接受脏区，否则
丢弃（宿主随后按整帧处理）。`set_desktop_layer_surface` 每次发布都会清空旧脏区，
因此“surface 已更新、damage 请求尚未到达”的中间状态天然退化为整帧。
`get_desktop_layers` 的 `struct desktop_layer` 增加
`surface_slot/surface_damage_*`（vararg reply，不受 64 字节限制）。

开关：

| 变量 | 默认 | 含义 |
| --- | --- | --- |
| `VD_DIRTY_UPLOAD` | 开 | `0` 恢复整帧上传（与阶段 1 完全一致） |
| `VD_DIRTY_FULL_INTERVAL` | `120` | 每 N 次发布强制整帧；`0` 关闭定期兜底（120 Hz 下约 1 秒） |

`VD_LAYER_DEBUG=1` 的统计行现在区分局部/整帧，并按**实际拷贝字节**计 MB/s：

```
vd_layer_producer: pace: 59.9 uploads/s (59.9 partial, 0.0 full), ... 0.3 MB/s, dirty 1.1% (400x300)
vd_layer_producer: upload stats: 59.9 frames/s (59.9 partial, 0.0 full), 0.3 MB/s, 5.0 kB/frame
```

#### 3.2 宿主端：零拷贝纹理 + 脏区校验

宿主的层纹理本来就是 `newTextureWithDescriptor:iosurface:` 直接别名生产端的
IOSurface（零拷贝），**没有每帧 CPU/GPU 纹理上传**；生产端写进 IOSurface 的脏区
行对 GPU 立即可见。因此宿主的脏区处理是“校验 + 记账”，而不是再拷贝一次：

- `damage_seq == surface_seq`、矩形非空且不等于整表面 → 局部更新，未变区域保留；
- surface id 变化（环槽切换）→ 生产端保证该槽是完整帧，按整纹理更新；
- 缺失/过期脏区、纹理刚创建（缓存未命中）→ 按整纹理更新；
- 仍然正确优先：任何不确定情况都退回整帧语义。

宿主 `render stats` 增加 `damage N partial/s M full/s X kB/s`，与生产端的字节数
对得上（局部帧两边相等）。

另外，一帧局部上传会发两个 wineserver 请求（surface + damage），服务端因此投递
两条 `WM_WINE_DESKTOP_LAYER_CHANGED`。宿主对“状态未变化”的重复通知去重
（`content_dirty`），60 fps 负载下宿主仍只合成 60 帧/s，没有因为多一条通知翻倍；
`VD_COMPOSITOR=legacy` 路径不受影响。

#### 3.3 测量（Apple M5 Pro + Rosetta，Retina 2x）

测试工具：`tests/virtual-desktop/tools/vdtext.c`（400x300 窗口，静态背景 +
每帧只重画 152xN 的文本条）与 `tools/vdbench.c`（全窗重绘）。安装树
`/tmp/vd-dirty-install`，prefix 副本 `/tmp/vd-dirty-prefix`。

| 负载 | 修改前 | 修改后（默认） | 说明 |
| --- | --- | --- | --- |
| vdtext 152x8，60 fps，dirty 1.1% | **27.4 MB/s**（整帧） | **0.3 MB/s**（局部秒）；含 120 帧兜底的平均约 **0.44 MB/s** | -98.9%（局部秒） |
| vdtext 152x28，60 fps，dirty 3.7% | **27.5 MB/s** | **1.0 MB/s**（局部秒）；平均约 1.2 MB/s | -96.4% |
| vdtext 152x28，120 fps，20 s / 2340 帧 | — | **2.0 MB/s，100% 局部，0 整帧** | 静态背景截图完整 |
| vdbench 800x600，60 fps，dirty 94.3% | **110.0 MB/s** | **103.7 MB/s** | -5.7%（只省下未脏的 5.7% 面积） |
| `VD_DIRTY_UPLOAD=0` | 27.4 MB/s | 27.4 MB/s | 与阶段 1 一致 |

全帧兜底对 800x600 的 vdbench 只占 `1/120` 的帧，可忽略；对 400x300 的文本负载，
每个兜底帧 480 kB，是“局部秒 0.3 MB/s”之外的主要成本。需要更激进时可以
`VD_DIRTY_FULL_INTERVAL=0`（实测 20 s 全部局部、画面正确），但默认保留兜底以
限制个别 GDI 路径漏报 dirty 时的陈旧像素时间。

#### 3.4 正确性验证

- 20 s / 2340 帧、120 fps、`VD_DIRTY_FULL_INTERVAL=0`、**0 次整帧上传** 后截图
  `vdtext-long.png`：静态背景（米色 + 横线 + 边框）与文本条都完整，没有槽位陈旧
  内容；这是 buffer age 累积正确性的直接证据。
- notepad 输入（`keyinput type ... --pid <explorer>`）：两行文本 + 回车后的第三行、
  状态栏行列数都正确，见 `notepad-input.png`。
- D3D9 32/64（`vdclear9` 清屏 magenta）：两者 `pngstats` 都是
  `match=417088 x0=174 y0=276 x1=957 y1=807`，画面一致。
- `run.sh`：I1、I2、regress_cube32、d3d11_clear、d3d11_clear_dxmt、I8、L1、L2、L4
  全部 PASS；L3 的 “running desktop window resized to 913x587” 在**基线安装**上
  也同样失败（环境/时序既有问题，与本次修改无关）。

#### 3.5 剩余风险

- **dirty 漏报**：`dirty` 来自 win32u 的 bounds 汇总，若个别 GDI/D3D 路径没有
  记录，脏区外的槽位会保留旧像素，直到 `VD_DIRTY_FULL_INTERVAL` 兜底帧。默认
  上限约 1 秒（120 Hz）。
- **包围盒而非精确区域**：多个分散脏区会合并为一个包围盒，可能多拷贝未变行。
  vdbench 的脏区是 94.3%，局部上传就拷贝 94.3%，收益只剩 5.7%；这符合预期。
- **环深**：宿主如果落后超过 3 帧，可能采样到正在被写的槽位（撕裂），与整帧
  上传时相同；脏区累积保证内容语义仍然正确，但不保证原子性。
- **D3D/DXMT 单共享表面**：presented handler 每帧原位重写同一个
  `_publishSurface`，宿主在 `present` 时若生产端已经写完下一帧，会读到比
  已提交 `seq` 更新的内容（实测 742 次可配对提交中 81 次等于下一 `seq` 的
  hash，0 次等于更旧 `seq`；另有约 1% 的 hash 不对应任何相邻发布，疑似
  GPU 采样与 blit 竞争造成撕裂）。这不会回退到旧帧，但意味着宿主显示的
  内容不严格等于它提交的 `seq`；要彻底消除需要按 drawable 环使用多个发布
  IOSurface（或共享事件同步），属于后续工作。
- **D3D/DXMT drawable**：每个图层有一个共享发布 IOSurface，presented handler
  把刚 present 的 drawable 整帧 blit 进去后原位复用；走整帧语义，不经过
  `set_desktop_layer_damage`。
- 每帧局部上传多一次 wineserver 请求与一次服务端通知；宿主已去重渲染，IPC
  开销在 60~120 fps 下可忽略（实测宿主仍 60/120 帧/s）。
- 如果以后把宿主改成**自持纹理**（不再别名 IOSurface），局部 blit 必须额外
  跟踪“宿主上次采样的是该槽的第几次写入”；本文的 damage 只覆盖“该槽上次写入
  之后”的变化，宿主若错过了一整轮槽位写入，必须退回整纹理更新。

#### 3.6 宿主纹理别名的归属与淘汰（跨窗口残影修复）

**现象**：打开多个窗口（notepad/explorer/winecfg），移动或缩放其中几个之后，
某个窗口的内容会变成**另一个窗口（甚至已经关闭的窗口）的画面**；继续拖动时
残影跟着窗口走。

**先验证假设**：最初的怀疑是“3 个 IOSurface 槽全局复用，局部上传只写脏区，
脏区外是别的窗口的旧内容”。代码和实验都否定了这一点：

- 生产者按 **CAContext（每个顶层窗口一个）** 持有 `surface[3]`/`slots[3]`
  （`vd_layer_producer.c`），`macdrv_create_layer_context()` 为每个窗口创建独立
  context；日志可以逐窗口看到各自的 surface id：
  `context 3514891187 shared surface 41 ...`、`context 2494746450 shared surface 61 ...`、
  `context 515048241 shared surface 84 ...`。槽位不会跨窗口复用。
- 用 `VD_DIRTY_UPLOAD=0`（整帧上传）重复同样的多窗口/开关窗口负载，残影**仍然
  复现**（见下），说明它和局部上传无关。

**根因**：宿主 `vd_metal_host.m` 的 IOSurface 纹理缓存（全局、按 `surface_id`
键控）在**缓存已满且请求的 surface id 未命中**时，直接返回了 LRU 最旧表项里的
纹理：

```c
if (!entry) entry = oldest;
if (entry->texture) return entry->texture;   /* wrong: belongs to another surface */
```

于是新窗口/新环形槽的纹理从未被创建，GPU 采样的是另一个（可能已关闭）窗口的
IOSurface。缓存有 32 项，每个重绘窗口占 3 个环槽，因此 11 个左右的窗口之后
（或多次 resize/开关窗口之后）必然触发——这正是“拖动一段距离后变成别的窗口”
的触发条件：拖动/缩放会不断产生新的 surface id，把缓存推满。

**修复**（`vd_metal_host.m`）：

- 淘汰时先 `release` 旧纹理并清空 `surface_id/owner/尺寸/seq`，再为请求的
  surface 重新 `IOSurfaceLookup()` + `newTextureWithDescriptor:iosurface:`；
  任何情况下都不会把一个纹理当作另一个 surface 返回。
- 表项新增 `owner_context`。IOSurface id 是全局的，窗口退出后会被系统回收并
  分配给别的进程/图层；命中时只有“同一个 layer + 相同尺寸”才复用纹理，
  否则视为别名失效并重建（对应“surface_id 被不同 layer 复用 / generation
  不连续”的防护）。
- 缓存从 32 项提高到 128 项（表项只是 IOSurface 的 Metal 视图，不拷贝像素），
  避免十几个窗口的正常桌面每帧淘汰重建。

**验证**（`tests/virtual-desktop/tools/vdsolid.c`：纯色+小区域重绘，

可执行文件不入库；`stale.sh` 是回归脚本）：

| 场景 | 修复前 | 修复后 |
| --- | --- | --- |
| 20 次“开窗→截图→关窗”，60 fps 局部重绘 | 第 10 个窗口起出现前几个窗口的纯色（如 120,30,60 变成 20,170,170） | 20/20 正确 |
| 同上，`VD_DIRTY_UPLOAD=0` | 第 11 个窗口起出现前面的纯色（40,180,60 等） | 20/20 正确 |
| 45 个短命重绘窗口填满缓存后开 notepad/winecfg/explorer | 三个应用窗口全部变成最后一个已关闭填充窗口的画面（`vdsolid 824614`） | 三个应用正常显示 |
| 4 窗口 + 被拖窗口连续 21 步移动 | — | 每一步都在新位置显示自己的颜色，旧位置无残影 |
| 400x300、152x8 文本、60 fps 脏区 1.1% | 27.4 MB/s（整帧） | 0.3 MB/s（局部，-98.9%），宿主 partial/s 与生产端一致 |

回归：`stale.sh`（新增）、`I1`、`I2`、`I8`、`d3d11_clear`、`d3d11_clear_dxmt`、
D3D9 32/64、notepad 输入均通过；`VD_DIRTY_UPLOAD=0` 的上传速率与阶段 1 相同
（27.4~27.5 MB/s），局部上传收益保持不变。

**剩余风险**：

- 缓存 128 项用尽时每帧会重建纹理（仍正确，只是多一次 `IOSurfaceLookup` +
  纹理对象创建）；正常桌面（每窗口 ≤3 个环槽 + client drawable）远低于该上限。
- 生产者环槽仍是“每 context 3 槽 + 每槽 damage 累积”，同一 context 内的
  buffer-age 不变量没有改变；不需要额外的槽所有者协议。若将来把生产者的
  槽位改成跨 context 共享，才需要在协议里加入 layer/generation 校验。
- 宿主对“窗口最小化后同一 context 恢复”仍保留 `base_surface` 缓存；如果
  CAContextID 被窗口服务器回收给一个全新窗口，理论上会短暂显示旧 base，直到
  新窗口发布第一帧。实测 20 次开关窗口未出现，风险很低。

#### 3.7 每层 front/back 纹理与缩放黑闪（front/back + delayed release）

**问题**：连续缩放窗口时，图层会短暂变成全黑。日志里可以直接看到宿主的纹理创建
行 `surface 508 seq 14 -> texture 368x276 ... pixel 00000000`：宿主采样到的是
生产端刚创建、尚未写入（或被 ID 回收后指向）的 IOSurface。旧代码在找不到新纹理
时直接 `continue`（该帧不画），于是露出黑色背景。

上一版临时兜底在找不到纹理时返回缓存里同 owner 的任意旧纹理，但那是**未持有
引用**的缓存指针；缓存淘汰后该纹理可能已经被释放，主线程在
`vd_render_scheduled → vd_render_metal` 里 use-after-free，触发 segv_handler
循环，因此已回退。正确的做法是像 DWM/WindowServer 一样：**合成器自己始终持有
一个有效的 front frame**。

**设计**（`dlls/winemac.drv/vd_metal_host.m`）：

- 每个 layer（按 CAContext id）保存 `front`/`back` 两个 MRC 引用和 front 被
  采用时的目标几何；新 surface 的纹理就绪后 `retain` 成 back，再与 front 交换。
- 旧 front 不在交换时立即释放，而是挂到**当前 command buffer 的
  completed handler** 上，GPU 完成本帧后再 `release`；Metal 的
  `retainedReferences`（默认 YES）同时保证命令缓冲自身持有采样到的纹理。
- 没有新纹理（`IOSurfaceLookup` 失败、纹理创建失败、surface 还没发布）时继续
  画 front：full-window surface 按当前图层矩形拉伸，client drawable 按
  `当前矩形 / 采用 front 时的矩形` 缩放，窗口的边框仍由 base quad 提供。
  统计行新增 `front kept/s` 与 `empty layer(s)/s`。
- 宿主同时持有 base（窗口边框）图像；规则与 front 相同，不再每一帧重新
  `IOSurfaceLookup` 一个可能已被回收的 surface id。
- 纹理缓存淘汰只释放**缓存自己的引用**；仍被 layer front/base 引用的纹理由
  MRC 引用计数保活（对应“缓存驱逐不得释放 front”）。`forget_layer` 在窗口
  隐藏/销毁时释放该层的引用。
- 生命周期结束（detach）时先 `waitUntilCompleted` 最后一个 command buffer，
  再释放所有层纹理和缓存。

**IOSurface ID 回收**：连续缩放会不断重建 3 槽环，生产端释放旧环后，新环可能
立刻复用同一个 IOSurface id。宿主只按 `surface_id + owner_context` 命中缓存是
不够的（bb43c43 为了拖动不再比较尺寸）。本次增加两道保护：

1. layer 的 front 记录 `surface_id + seq`：同一 id 的新 seq 说明生产端在原槽位
   就地重写，直接复用已持有的纹理别名；id 变化时才查询/创建，已持有的 id 绝不
   重复查询。
2. 新查询时校验 `IOSurfaceGetWidth/Height` 是否等于发布端报告的
   `surface.width/height`；不相等说明该 id 已被回收成新环的未写入 surface，
   返回 nil 让图层继续画 front（日志：
   `surface 144 recycled: 424x318 != published 416x312, keeping front`）。

**验证**（`tests/virtual-desktop/resize.sh`，vdsolid 每 60 ms 同时改变宽高、
±120 px、60 fps 重绘）：

| 检查 | 修复前 | 修复后 |
| --- | --- | --- |
| 连续缩放 18 张截图中的窗口本色 | 0 张黑屏（偶然出现，如 1/24） | 18/18 全部有窗口本色 |
| 宿主 `empty layer(s)/s` | 偶发 | 0 |
| 缩放期间从创建纹理读到 `pixel 00000000` | 33 次/次运行 | 0（换成 ~250 次 recycled 拒绝） |
| 宿主崩溃 / use-after-free | 旧兜底版本可复现 | 无 |
| 拖动（4 窗口、21 步移动） | — | 每步本色、旧位置 0 残影、`front kept/s`>0 |
| 关闭/重开 20 次（`stale.sh`） | — | PASS，红/绿填充像素 0/0 |
| 文本脏区上传 400x300 / 152x8 | — | 0.3 MB/s（-98.9%），宿主 partial/s 一致 |
| legacy 合成器连续缩放 | — | 24/24 正常（不经过本路径） |

**剩余风险**：

- 128 个 layer 槽位用尽时新 layer 不缓存 front（临时借用缓存纹理），正常桌面
  远低于上限。
- layer 隐藏/最小化时 `forget_layer` 释放 front；恢复时若生产端还没发布新
  surface，会先显示 base（窗口边框）直到第一帧到达。d3d11 的最小化/恢复用例
  通过。
- 极端情况下宿主落后很多个缩放代次，且旧 id 恰好被回收成**同尺寸**的新环：
  尺寸校验无法区分，仍可能有一帧旧/黑内容。生产端连续缩放时尺寸每代变化
  8x6 px，实践中未复现；要彻底消除需要协议携带 surface generation。

#### 3.8 displayed/pending 原子提交（消除缩放果冻拉伸）

3.7 的 front/back 解决了黑闪，但缩放期间仍然把旧纹理**拉伸**到最新的图层矩形：
`vd_layer_front_frame` 直接用 `layers[i].rect` 画 front，于是窗口内容像果冻一样随
鼠标拉伸，直到新 surface 到达。现在把“显示的几何”和“最新的几何”分开：

- 每个 layer 保存 `displayed_rect` + `front`（两者配套）以及 `pending_rect`
  （本帧最新收到的图层矩形）。`pending_rect` 只更新几何，不直接改画面。
- **位置变化立即生效**：只要 `pending_rect` 的尺寸与 displayed 相同，就立即把
  displayed 的原点移到新位置，拖动跟手。
- **尺寸变化不立即生效**：displayed 的尺寸保持不变（原点仍跟随），继续用旧尺寸
  的 front 绘制；不按新矩形拉伸。
- **原子提交**：收到新的 full-window surface 纹理且其尺寸等于 `pending_rect`
  的尺寸时，才一次性执行 `displayed_rect = pending_rect; front = 新纹理`。
  尺寸不匹配的纹理留在 `back` 等待（应用按 WM_SIZE 分批重绘时不会强行切换）。
- **client drawable**（D3D/DXMT）：drawable 是客户区内容，几何由它自己的 dest
  决定，因此新的 client 纹理到达即提交（client 区域独立于窗口边框）；边框/base
  随图层矩形刷新。
- 旧 front 仍通过 command buffer completed handler 延迟释放；脏区上传、背压、
  base quad 去重、legacy 回退均不变。

**日志证据**（`VD_LAYER_DEBUG=1` 的 `layer` 行，displayed 是实际绘制尺寸）：

```
layer 798139555 displayed 100,100 440x330 client 0 pending 100,100 448x336
layer 798139555 displayed 100,100 344x258 client 0 pending 100,100 336x252
```

即 pending 已经是新尺寸时，画面仍是旧尺寸的完整帧，而不是 448x336 的拉伸内容。
`resize.sh` 还校验宿主至少报告过一次 `front kept/s` > 0（本次连续缩放约 16/s），
并保存 `displayed-pending.txt` 作为证据。

**验证**（`resize.sh`，18 张截图）：18/18 有窗口本色、无边中拉伸的中间尺寸、
0 个空图层/黑帧、无崩溃；`stale.sh`、拖动（21 步）、文本局部上传（0.3 MB/s，
-98.9%）、`run.sh` I1/I2/I8/d3d11_clear/d3d11_clear_dxmt（44/44）、D3D9 32/64、
legacy 连续缩放均通过。

**剩余风险**：

- client drawable 按自身 dest 立即提交，D3D 窗口边框在极端 resize 时可能短暂
  落后一帧（边框由 base 提供，screenshot 稳定后正确）；GDI 整窗内容不会拉伸。
- displayed 尺寸切换是离散的（旧尺寸→新尺寸）。若应用长时间不再重绘，窗口会停在
  最后一个匹配尺寸，直到下一次发布。
- 新 surface 的尺寸必须与 pending 完全一致；应用若总是晚一步（每帧都在改尺寸），
  会等到尺寸稳定后才切换，而不是显示拉伸的中间帧（这是本设计的目标）。

#### 3.9 resize 快速路径（背压旁路 + 最大尺寸环 + 裁剪/原子内容提交）

3.8 的原子提交消除了拉伸，但缩放仍要等生产端的新尺寸 surface 经过 120 Hz
背压和环形重建，窗口内容可能停在旧尺寸。目标是把缩放延迟压到 1~2 帧，接近
macOS 独立窗口的即时重绘。三项改动：

**1. 缩放期间绕过背压（`surface.c`）**

`vd_frame_pacer` 在检测到 flush 尺寸变化时进入快速路径：接下来
`VD_RESIZE_FAST_FRAMES`（8）次上传跳过 `vd_pace_wait`，立即发布；连续缩放会
不断重置计数，整个交互期间不限速。统计行新增 `fast/s`。

**2. 最大尺寸环 + subrect（`vd_layer_producer.c`）**

3 个 IOSurface 按“只增不减”的分配尺寸创建（128 px 步进向上取整）。窗口变小时
不再释放/重建环，只更新 `content_width/height` 和拷贝 subrect；只有窗口增长
超过当前分配才重新分配。内容尺寸变化时把 3 个槽位标记为 full，保证新尺寸的
三帧都完整后再恢复 buffer-age。发布端 `info.width/height/stride` 是分配尺寸，
`dest_width/height` 是内容尺寸；宿主只采样左上角的内容子矩形。

**3. 宿主即时几何 + 裁剪 + 内容原子替换（`vd_metal_host.m`）**

- `displayed_rect` 每一帧立即等于 pending（窗口边框/图层矩形马上变）；
- 新内容尺寸就绪前，用旧纹理**按内容子矩形 1:1 裁剪绘制**，不拉伸、不黑；
  base 边框同样裁剪；增长时新区域暂时露出桌面背景，下一帧即被新内容覆盖；
- 由于最大环通常复用同一 IOSurface，提交条件改为“发布的内容尺寸（dest）等于
  pending 尺寸”，同一纹理可以在 `front` 上原地更新内容（新 seq），新分配时才
  交换 front/back；旧 front 仍延迟释放。
- 记录每次尺寸变化 → 匹配内容提交的渲染帧延迟，调试日志逐条输出
  `layer N resize AxB -> CxD committed after K frame(s)`，统计行给出
  `resize commit(s)/s`、平均/最大帧延迟。

**测量**（`resize.sh`，30 s 连续 resize）：

| 指标 | 3.8（原子提交，无快速路径） | 3.9（快速路径） |
| --- | --- | --- |
| 生产者 resize 上传 | 被 120 Hz 背压限制，约 24 waits/s、90 ms/s | **79 fast/s，0 waits** |
| IOSurface 环分配 | 每次尺寸变化重建 | **2 次分配，约 500 次 content resize 复用环** |
| 尺寸变化 → 内容提交 | 取决于背压/环重建 | **平均 1.00 帧，最大 1 帧（256~381 次提交）** |
| displayed/pending | displayed 保持旧尺寸直到提交 | **0 个不一致样本（立即跟随）** |
| empty layer | — | 0 |
| 截图 | 18/18 本色 | 18/18 本色，无黑闪、无崩溃 |

**剩余风险**：

- 最大环的 128 px 向上取整会占用一些额外 IOSurface 内存（例如 520x396 的窗口
  分配 640x512，3 槽约 3.9 MB）；超大窗口按 128 px 步进仍可能带来几十 MB 的
  分配余量。
- 内容提交前的一帧会显示裁剪后的旧内容，增长时新区域是桌面背景（不是黑）；
  提交延迟平均 1 帧，用户基本不可见。
- client drawable（D3D/DXMT）按自身 dest 立即提交；其内容同样按
  `min(drawable, dest)` 1:1 裁剪绘制，不拉伸。窗口边框/base 在极端 resize 时
  可能晚一帧。
- 快速路径跳过的是背压，不是 vsync；宿主仍按显示刷新率合成，生产端在 resize
  期间可能多发布几帧（被宿主合并）。

#### 3.10 Cocoa 侧同步内容 scale（resize/zoom 与 Win32 消息解耦）

此前，Cocoa 窗口 resize/zoom 后，画面 scale 要等
`WINDOW_FRAME_CHANGED -> virtual_desktop_set_frame() -> 宿主更新` 才生效；窗口
动画结束时内容仍按旧 scale 绘制，四周留下未覆盖的黑边，直到 Win32 消息回环。

现在把“内容尺寸”从 Win32 帧同步中拆出来：

- `WineWindow -setFrame:display:` / `-setFrame:display:animate:` 与
  `windowDidResize:`（仅 virtual desktop 窗口）在**同一次 Cocoa 主线程回调**中
  用 `contentRectForFrameRect:` 取得新的内容尺寸，调用
  `macdrv_host_layer_content_resized(window, size)`；不再从 Win32 帧事件取
  scale。
- 宿主在同一个提交里更新容器：Metal 路径把尺寸写入
  `vd_metal_host_set_content_size()`，在 `CATransaction` 禁用隐式动画后立即设置
  `CAMetalLayer` 的 frame/drawableSize/contentsScale；legacy 路径把尺寸存入
  `desktop_content_size`，`vd_content_geometry()` 用它（而不是可能尚未更新的
  `contentView.bounds`）计算 uniform scale、居中位置和 content layer transform。
- render 仍然用 `min(content/baseline)` 计算 scale，但 baseline 是固定 guest
  分辨率，content 是 Cocoa 同步尺寸，因此 scale 在窗口边框变化的同一帧就生效。
- Win32 的 `virtual_desktop_set_frame()` / `macdrv_host_layer_update_all()` 保留，
  继续维护几何、输入映射和兼容性；它不再决定画面 scale。
- 主线程直接更新 CALayer/Metal 属性，不经过 wineserver，也不阻塞；Win32 侧的
  frame 事件随后只做一次几何/兼容同步。

**验证**（`vdscale` 桌面，900x600 guest；System Events 绿色按钮/双击标题栏、
`input drag` 连续拖角）：

| 场景 | 修复前 | 修复后 |
| --- | --- | --- |
| 绿色按钮/双击标题栏 zoom 后第一张截图 | 内容 2209x1571（旧 scale） | **内容 2894x2058（满 scale）** |
| 连续拖角 d5（窗口约 1230x874） | 内容/窗口宽比 **0.724** | **0.831**（最终 0.833） |
| 拖角结束前（d2~d5） | 0.80 -> 0.72，拖完才恢复到 0.833 | 0.820 -> 0.831，始终跟随 |
| legacy 连续拖角 | 同样滞后 | **0.820 -> 0.832，始终跟随** |
| 内容宽高比 | 1.406 | 1.406（无拉伸） |
| 未覆盖区域 | 右侧/下方深色带（旧内容外的 content view 背景） | 消失，内容铺满；余下白色区域是 guest 桌面自身的白底/任务栏，初始尺寸即存在 |

**剩余风险**：

- 动画 zoom 的 `self.frame` 是目标帧，内容 scale 会在动画开始时跳到最终值；
  动画过程中窗口的可视 frame 由 AppKit 插值，内容可能短暂大于/小于可视内容区
  （无黑边，但极端动画下可能被裁剪一帧）。live resize 的每个 frame 回调都会
  重新同步。
- 内容尺寸取整/分数点：Cocoa 尺寸是 points，Metal drawable 按 backingScale 取
  整；极端分数尺寸下可能有 1 px 的 letterbox/裁剪。
- `desktop_content_size` 以 Cocoa 回调为准；若窗口仅因屏幕参数变化而改变内容
  视图且没有 frame 回调，仍回退到 Win32 几何。
- guest 桌面自身的白色底/任务栏不是合成器黑边；截图对比时要区分。

#### 3.11 “显示”菜单：MetalFX 空间超分与桌面 HUD

macOS 菜单栏新增“显示”菜单（位于 “窗口” 之后），包含两个可勾选项：

- **MetalFX 空间超分**：桌面合成器把场景渲染到一个低分辨率合成纹理，经
  `MTLFXSpatialScaler` 空间超分后输出到窗口 drawable；
- **Metal HUD（仅桌面窗口）**：只在虚拟桌面窗口内绘制合成统计，不使用
  `MTL_HUD_ENABLED`（后者会注入 app 进程、破坏其呈现）。

**菜单与持久化**

- 菜单项 target 是 `WineApplicationController`；`validateMenuItem:` 在每次打开
  菜单时按宿主能力置灰/更新勾选。legacy 合成器、非桌面进程或 MetalFX 不可用
  时两项均置灰。
- 选择写入 `NSUserDefaults` suite `org.winehq.wine.virtualdesktop`
  （`MetalFXSpatial` / `MetalHUD`）。选择 NSUserDefaults 而不是 Wine 注册表：
  菜单在 Cocoa 主线程，写 defaults 不需要 wineserver 回环/阻塞；代价是用户级
  而不是 per-prefix。
- 优先级：已保存的 NSUserDefaults 选择 > 环境变量 > 关闭。环境变量：
  `VD_UPSCALE=metalfx|off`、`VD_HUD=1|0`；另有 `VD_UPSCALE_SCALE=0.25..0.95`
  （默认 0.5）控制合成纹理相对 drawable 的尺寸。
- 开关即时生效：宿主 setter 只改状态并请求一次重绘；HUD 开启时另起 30 Hz 的
  主队列 dispatch timer 维持刷新（关闭即取消），因此静态桌面也能显示实时 FPS。

**MetalFX spike（先验证再集成）**

独立 spike（`Apple M5 Pro`，1280x720 参考图，640x360 输入）：

| 项目 | 结果 |
| --- | --- |
| `supportsDevice:` | 1 |
| 输入纹理要求 | `ShaderRead`（1） |
| 输出纹理要求 | `ShaderRead \| RenderTarget`（5） |
| CAMetalLayer drawable 纹理 | usage=4（仅 RenderTarget），storageMode=Managed |
| 直接输出到 drawable | **NO-GO**：usage 不满足且非 Private |
| 中间 private 纹理 + blit 到 drawable | **GO**：命令缓冲 Completed |
| 质量 | PSNR **32.94 dB**（MetalFX 输出 vs 原始 1280x720 参考） |

因此实现固定使用：场景 → 0.5x 合成纹理（private，ShaderRead|RenderTarget）→
MetalFX → private 输出（usage 5）→ blit 到 drawable。blit 之后才画 HUD，HUD 不
参与超分。尺寸变化时重建 scaler/纹理；创建失败则置失败位、取消勾选并回退到
直接渲染。MetalFX 帧之间等待上一条命令缓冲完成再复用源/输出纹理（保持 1 帧
in flight），避免撕裂。

**HUD**

CoreText 把 5 行统计画进 BGRA 位图（半透明深色圆角背景），上传为纹理，作为
drawable 的最后一个 quad 绘制（blending 管线）。内容：合成器/MetalFX 状态、
超分源→目标与 scale、FPS/帧时间/quads、drawable 尺寸/layer 数、partial/full/
resize/empty 速率。HUD 由桌面进程的合成器绘制，不创建额外 NSWindow，子进程的
AppKit 窗口不会出现 HUD。

**验证**

- 菜单勾选/取消即时生效；重启后勾选状态保持（on/off 两种都验证）；
  `defaults delete org.winehq.wine.virtualdesktop` 后 `VD_UPSCALE=metalfx
  VD_HUD=1` 生效，说明环境变量回退正确。
- MetalFX 开启时画面正确（桌面/子窗口/文字），resize 时 scaler 重建
  （900x600→1800x1200、1298x865→2596x1730），无黑块/花屏。
- HUD 只在 `vdscale - Wine Desktop` 窗口内出现；legacy 下两个菜单项
  `enabled=false`。
- 回归：run.sh 44/44、resize.sh 6/6、拖动 0 failures、stale PASS、文本
  0.3 MB/s、D3D9 match=417088、legacy resize 24/24。

**剩余风险**

- 0.5x 源对桌面文字/细线会变软（MetalFX 空间超分的固有限制）；可调
  `VD_UPSCALE_SCALE`，但无法既超分又保持原生锐度。桌面 UI 场景下建议默认关闭。
- MetalFX 帧之间等待上一条命令缓冲完成，极端 GPU 负载下会限制到 1 帧 in
  flight；直接路径不受影响。
- HUD 开启时由 30 Hz timer 驱动合成，空闲桌面也会持续唤醒 GPU/主线程。
- 持久化是用户级 NSUserDefaults，不随 Wine prefix 隔离；测试时需清理该 suite。
- MetalFX 以 weak framework 链接，macOS 13 以下不可用（菜单置灰）；HUD 依赖
  Metal 合成器，legacy 下同样不可用。
- 菜单出现在每个 Wine 进程的菜单栏；非桌面进程没有宿主，两项置灰。

### 4. 多 swapchain / 每 surface 一个 layer：现状评估与接口建议

现状：

- 一个 HWND 只登记一个图层（一个 CAContext id），图层里只有一组
  `desktop_layer_surface_*` 字段（`macdrv_win_data`）以及宿主的一个
  `surface` + 一个 `base_surface`（`vd_host_layer`）。
- `macdrv_client_surface` 列表按 toplevel 保存，但
  `update_data_drawable_surface()`/`fill_drawable_surface_info()` 把
  “最新 drawable”写到同一组字段；同一窗口的第二个 swapchain（DXGI flip
  model、多个 D3D device、子 HWND 的 D3D 内容）会覆盖前一个，只有最后一次
  发布可见。
- 宿主纹理缓存按 IOSurfaceID 键控（128 项 LRU，带 layer 归属校验），本身已支持多个表面；
  缺少的只是“一个图层携带多个表面 + 每表面 dest rect”。

建议（不改 CAContext 结构，最小改动）：

- 协议：`struct desktop_layer` 增加 `surface_count`，并新增 vararg 请求
  `set_desktop_layer_surfaces`，数组元素为
  `{ uint32_t surface_key; uint32_t surface_id; ... dest; dirty; seq; }`。
  `surface_key` 由生产端分配（例如 client surface 指针序号），用于更新/删除
  单个表面；GDI base 仍作为 `surface_key = 0`。
- 生产端：`macdrv_win_data` 的单个字段改为“每个 client surface 一条记录”，
  `macdrv_client_surface_publish_drawable()` 按 `surface_key` 发布；
  `update_data_drawable_surface()` 不再覆盖全局状态。
- 宿主：`struct vd_metal_layer` 增加 `surfaces[]/surface_count`；先画 base，
  再按数组顺序（后加的在上面）画各 client 表面；纹理缓存不需要改动。
- 备选方案“每个 client surface 一个 CAContext/layer”：实现更直接，但每个
  窗口会有多个 CALayerHost，z-order/输入/最小化生命周期都要逐个维护，
  资源开销也更大；建议先用数组方案。

### 帧序号所有权与焦点恢复（2026-12 修复）

#### 画面：拷贝必须发生在 present 之后

- D3DMetal/DXMT 的 drawable 由 `WineMetalLayer -nextDrawable` 取得。该调用发生在
  应用渲染**本帧之前**，此时 drawable 中是它在 CAMetalLayer 环里**上一次**
  present 的图像。若在这里拷贝，`publish` 出去的像素比新 `seq` 旧 1~3 帧
  （环深），宿主按新序号显示旧内容，就是启动/转场时的闪回。
- 正确时机是 drawable 的 `addPresentedHandler:`：回调运行时应用已经渲染并
  present 了本帧，`publishPresentedTexture:` 才把该纹理 blit 到
  `_publishSurface`，`waitUntilCompleted` 之后才置
  `drawable_surface_pending`。因此“待发布”标志既对应一张完整图像，也对应
  **这张图像自己的帧**。
- 发布点只有一个：`macdrv_client_surface_publish_drawable()`（64 位进程中由
  drawable publish 工作线程调用，wow64 中由窗口线程在 `present` 回调里调用）。
  它用 `__atomic_exchange_n(pending)` 领取帧，所以同一帧不会得到两个序号；
  `macdrv_client_surface_present()` 不再是第二个发布者。
- 宿主看不到的“生产端帧号”（`client_seq`，GDI flush 与 drawable 各自递增）
  只用于 `set_desktop_layer_damage` 与当前登记表面的匹配。
- **宿主可见的 `surface_seq` 由 wineserver 分配**：`set_desktop_layer_surface`
  每接受一次新的表面描述就 `++layer_surface_seq`（回绕跳过 0），并通过 reply
  返回。这样即使生产端重建图层、重建计数器、或两个进程/线程交错发布，
  宿主看到的序号仍然严格单调、永不为 0。`desktop_layer_forget()` 故意不清零
  它，避免图层重新登记后宿主把新帧当成旧帧拒绝。
- 重复登记（几何与 `client_seq` 完全相同）不会推进宿主序号，因此宿主不会
  收到“没有新像素的新帧”。

#### 宿主：旧序号一律拒绝

`vd_metal_host.m` 的每个图层保存 `published_seq`（最后一次接受的序号）：

- `seq == 0` 且 `surface_id != 0`：非法（没有发布过帧），拒绝并打印
  `VDTRACE surface reject ... seq=0`；
- 同一 `surface_id` 的新 `seq`：视为 in-place 更新，推进 `front_seq` 并重新采样
  该 IOSurface；这是“交换链池复用同一 IOSurface 时按 seq 强制刷新”的路径；
- `seq == published_seq`：同一帧被重新投递（例如 z-order/几何变化），不算新帧；
- `seq` 比 `published_seq` 旧：拒绝并保留 front，打印
  `VDTRACE surface reject ... older than ...`（服务端序号下这是协议错误）。
- 每次提交打印 `VDTRACE surface present #N ... surface=ID seq=N front_seq=N kind
  hash=... px_tl=... px_c=...`，与生产端
  `VDTRACE surface publish #N ... client_seq=N seq=N copy=K hash=...` 一一对应；
  每 120 条打印一次 summary。生产端同时在 presented handler 里打印
  `VDTRACE drawable presented #K ... hash=...` 与
  `VDTRACE drawable copy #K ... src_hash=... dst_hash=... SAME|DIFF`。
  `SAME` 表示拷贝进去的就是本帧 presented 内容；拿宿主的 `hash` 与同一
  `seq` 的 publish `hash` 比较即可证明宿主显示的是“已 present 的帧”而不是
  环里的旧帧。

`VD_TRACE_SURFACE=1` 打开上述 trace；`render stats` 每秒增加
`present x/s (swap/in-place), seq rejected/s (zero/late/repeat)`。

另外，`macdrv_ProcessEvents()` 每秒最多一次从 wineserver 重新读取图层表
（`macdrv_maybe_resync_desktop_layers()`）。即使某条
`WM_WINE_DESKTOP_LAYER_CHANGED` 丢失，宿主也不会长期停留在旧序号/旧表面。

#### 键盘：焦点恢复必须由“拥有窗口的线程”执行

wineserver 的 `set_focus_window` 只接受调用线程自己的输入队列
（`check_queue_input_window`），所以桌面进程（拥有 Cocoa 窗口和菜单栏）
`SetFocus` 其他进程的子窗口时会被拒绝。`eventQueues` 也是**每进程**的表，
菜单动作只能通知本进程的队列。因此：

- 菜单动作仍然 post `RESTORE_FOCUS`（本进程 Win32 线程处理，Cocoa 主线程不做
  wineserver 调用）；
- `macdrv_restore_virtual_desktop_focus()` 先把 `__wine_virtual_desktop_focus`
  记住的子窗口所在应用设为 foreground（`NtUserSetForegroundWindowInternal`
  允许跨进程），然后向该子窗口 post 内部驱动消息
  `WM_WINE_RESTORE_FOCUS`（`0x80001000 + 0x101`）。win32u 的
  `handle_internal_message()` 在**子窗口所属线程**上把它分派给
  `macdrv_WindowMessage()`，由 `macdrv_restore_virtual_desktop_focus_for()`
  在本线程执行 `SetFocus`（合法）并再次确认 foreground；
- 按键路由（`get_virtual_desktop_key_target()`）依次使用：前台线程输入的
  focus/active/capture → `NtUserGetForegroundWindow()` → 本进程记住的焦点 →
  桌面窗口属性。任一 fallback 成功时都会顺带请求一次上面的跨进程恢复；
- 如果连 fallback 都没有（例如属性丢失且本进程缓存为空），
  `macdrv_send_keyboard_input()` 直接把 `WM_KEYDOWN/WM_KEYUP` post 到记住的
  子窗口，避免按键被桌面窗口的 DefWindowProc 变成 beep 而丢失。

`VD_TRACE_FOCUS=1` 打印 `focus target/note/post/restore/restore-owner`
（`restore-owner` 出现在真正拥有子窗口的进程，`after focus=... (failed)`
表示本地 SetFocus 仍未成功）。

#### 菜单动作后的 Cocoa key window（2026-12-12）

真实鼠标点击菜单栏会让 AppKit 进入 menu tracking；tracking 期间
`[NSApp keyWindow]` 变成 nil，菜单动作里同步调用的 `-makeKeyWindow` 被
AppKit 忽略。VD 宿主窗口又是 desktop window（`no_foreground = 1`），
`canBecomeKeyWindow` 返回 NO，即使 tracking 结束后普通 `-makeKeyWindow`
也无效。结果 `keyDown:` 不再被调用，按键被 AppKit beep 掉；Win32 侧
focus 其实还在，所以鼠标一直正常。

修复：

- `WineWindow -makeKeyWindowForVirtualDesktop` 临时设置
  `causing_becomeKeyWindow = self` 后 `-makeKeyAndOrderFront:`，绕过
  `canBecomeKeyWindow` 的 `no_foreground` 限制（与 `-makeFocused:` 同一机制）。
- `postVirtualDesktopFocusRestore` 在菜单 tracking 结束后用
  `dispatch_async(main)` 和 100ms 重试再恢复一次，并监听
  `NSMenuDidEndTrackingNotification`。
- `macdrv_sample_virtual_desktop_focus()` 记录精确的 focus 子窗口（原来记录
  foreground root，每秒 resync 会覆盖 edit 焦点）；恢复时优先保留仍属于该
  root 的子焦点，避免 `SetFocus(root)` 失败。

`VD_TRACE_FOCUS=1` 会打印 `focus state ... key=...`、
`focus menu candidate ... noForeground=...`、`focus force-key`、
`focus window-became-key`、`focus key-event` 和 `focus send`，可直接区分
“key window 被清空”和“Win32 focus 被抢”。

### 复现

```sh
# 构建/安装（不写 ~/.wine、不写 ~/.local/opt/wine）
./tools/make_requests          # 协议改动后重新生成 include/wine/server_protocol.h
make -C build/build-wine -j16
make -C build/build-wine install
scripts/install.sh --source=build/wine --force /tmp/vd-opt-install

# 基准（unthrottled；VD_PUBLISH_HZ=0 关闭限速做对照）
WINEPREFIX=/Users/chkkv/vd-opt-prefix WINE=/tmp/vd-opt-install/wine \
WINESERVER=/tmp/vd-opt-install/bin/wineserver \
BENCH_SECONDS=10 BENCH_FPS=0 ./tests/virtual-desktop/bench.sh

# 小区域文本重绘：比较整帧与局部上传（同一条命令，先跑默认，再跑 VD_DIRTY_UPLOAD=0）
i686-w64-mingw32-gcc -O2 -o tests/virtual-desktop/build/vdtext.exe \
    tests/virtual-desktop/tools/vdtext.c -lgdi32 -luser32
WINEPREFIX=/tmp/vd-dirty-prefix WINE=/tmp/vd-opt-install/wine \
WINESERVER=/tmp/vd-opt-install/bin/wineserver VD_LAYER_DEBUG=1 \
    /tmp/vd-opt-install/wine tests/virtual-desktop/build/vdtext.exe 20 120 400 300 8

# D3D9 32/64 截图（清屏 magenta）
i686-w64-mingw32-gcc   -O2 -o tests/virtual-desktop/build/vdclear9-32.exe \
    tests/virtual-desktop/tools/vdclear9.c -ld3d9 -lgdi32 -luser32
x86_64-w64-mingw32-gcc -O2 -o tests/virtual-desktop/build/vdclear9-64.exe \
    tests/virtual-desktop/tools/vdclear9.c -ld3d9 -lgdi32 -luser32

# 功能回归（I1/I2/regress_cube32/d3d11_clear/d3d11_clear_dxmt；legacy 用 VD_COMPOSITOR=legacy）
WINEPREFIX=/Users/chkkv/vd-opt-prefix WINE=/tmp/vd-opt-install/wine \
WINESERVER=/tmp/vd-opt-install/bin/wineserver \
ARTIFACTS=/tmp/vd-opt-final ./tests/virtual-desktop/run.sh
```

`VD_DIRTY_UPLOAD=0` 或 `VD_DIRTY_FULL_INTERVAL=N` 加在启动被测程序的命令前即可；
它们只对 shared-surface Metal 路径生效。
