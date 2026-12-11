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
              width, height, stride, format, dest rect, opaque, seq)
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
