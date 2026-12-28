# LumaCinema 全面问题诊断报告（神级品质打磨专项）

- **诊断日期**：2026-12-28（CST）
- **代码基线**：Git `HEAD = 2bae56fe8e2429dfe77a75c47c87039ccc221465`（版本标识 v0.7.0，`hub.ping` 实测返回 `"version": "0.7.0"`）
- **审计方式**：只读代码审查 + 隔离环境动态测量（真实 Unix Socket RPC、MITM 代理抓包与故障注入、慢速 HTTP Range 服务器、生产 C++ `MediaLibraryModel` 基准、受控 `LD_PRELOAD` 进程内输入/属性/时间线探针、SQLite 落库核对、像素级截图复核、`smaps_rollup` / `/proc/<pid>/task` 资源测量）。
- **审计红线遵守**：本次审计**未修改任何业务源码、未删除/还原/覆盖工作区改动、未在仓库 `build/` 内执行构建**。所有临时二进制快照、测试脚本、隔离数据库、socket、代理与截图均置于 `/tmp/luma-audit/` 下。本报告是仓库内唯一由本次审计新增的文件。
- **第二轮扩展（Linux 全生态专章）**：同日追加完成 Linux 全生态兼容性审计（覆盖跨发行版软件包版本与 ELF 基线、不同内核版本与 Landlock/io_uring/dma-buf 等内核接口、各桌面环境、X11/XWayland/Wayland、OpenGL/Vulkan/CUDA 渲染与互操作路径、NVIDIA/Intel/AMD 各代际 GPU 硬件解码与光流/Vulkan Video 特性引用），新增独立编号的 **21 项 Linux 专项问题**（`LNX-01`–`LNX-21`：P1×8、P2×10、P3×3），详见 §1.3 摘要与第 11–14 节；第一轮 32 项问题、证据与编号全部保持不变。**基线锁定说明**：第二轮审计期间，并行会话于当日 19:41 将其 Home 改版提交为新 `HEAD`（`b1c9fc0ddafa76560f88af5ee92e46bab72d0c77`）；本报告全部代码行号引用（含第 11–14 节）统一锁定固定受测基线 commit `2bae56fe8e2429dfe77a75c47c87039ccc221465`（查看命令 `git show 2bae56fe:<path>`），不受后续 `HEAD` 前移影响。

---

## 0. 基线边界、并发工作区隔离与环境声明

### 0.1 并发工作区改动（重要：非本次审计产物）

审计期间有**另一个并行会话**正在开发未提交的 Home 外壳改版。截至报告撰写，工作区 `git status --short` 包含以下**预先存在或由并行会话产生**的变更（本次审计均未触碰）：

- 已修改（`M`）：`player/CMakeLists.txt`、`player/qml/Main.qml`、`player/qml/theme/Theme.qml`、`player/qml/views/SettingsView.qml`、`player/src/verify/VerificationServer.cpp`
- 未跟踪（`??`）：`player/qml/views/LibraryHomeView.qml`、`player/qml/views/home/`、`sys`（预存 PostScript 文档）以及审计中期短暂出现、后被并行会话自行清理的 `searched-images/`。

其中 `player/qml/Main.qml` 从 HEAD 的 1,150 行被并行会话改为 1,214 行（如将 `libLoader` 改名为 `legacyLibLoader` 并加入 `Theme.homeShell` 门控），且并行会话在 17:14–17:15 重链了仓库 `build/player/luma-cinema`（期间曾出现链接中途权限未完成导致 `rc=126` 的瞬时二进制）。

**为保证诊断结果严格归属于可复现基线**：
1. 所有 GUI 动态实验均运行 **HEAD 原始构建二进制快照**（14:36 构建、大小 204,395,040 B，复制至 `/tmp/luma-audit/snapshot_bin/luma-cinema`）配合 **通过 `git show HEAD:` 提取的冻结 QML 模块树**（放置于 `/tmp/luma-audit/snapshot_bin/LumaCinema/` 模块目录加载），并在每次测试启动时断言 `typeof libLoader !== "undefined"` 成立（`sanity.isHeadLibLoader = true`）以证明加载的确是 HEAD QML 而非并行改版。
2. Hub 动态实验运行 `hub/target/release/luma-hub`（13:21 构建 release 二进制，审计全程未被改动）。
3. `VerificationServer.cpp` 工作区 diff 仅在测试命令分发中新增 `inject_mouse_click` 测试 action（行 65–107 的 socket `listen`/析构逻辑与 HEAD 完全一致）。**全报告所有代码引用行号一律以 `HEAD` 为准**（与冻结受测基线一致）：包括被并行会话改动的 `Main.qml`、`Theme.qml`、`SettingsView.qml`、`player/CMakeLists.txt`、`VerificationServer.cpp`，以及未被改动文件（其 HEAD 行号与当前文件一致）。

### 0.2 测试运行环境及其对指标的影响

- **硬件/内核**：32 逻辑核、15.67 GiB 物理内存；内核 `7.4.0-6-cachyos`；`/proc/sys/kernel/io_uring_disabled = 0`，但当前执行沙箱通过 seccomp 拦截 `io_uring_setup`（直接 syscall 实测返回 `errno=1 EPERM`）。
- **GPU/Vulkan**：机器无可用物理 GPU（无 `/dev/dri`、无 `/dev/nvidia*`，`nvidia-smi` 无法连接驱动）；`/usr/share/vulkan/icd.d/` 虽存在 `intel_icd.json` / `intel_hasvk_icd.json` / `nvidia_icd.json`，但无任何可创建的 Vulkan 物理设备。
- **GUI 图形栈**：为避免 Vulkan 启动即崩（见 `P0-02`），GUI 动态测试统一显式设置 `QT_QPA_PLATFORM=wayland`、`QSG_RHI_BACKEND=opengl`、`LUMA_RHI_BACKEND=opengl`、`LIBGL_ALWAYS_SOFTWARE=1`（使用 **llvmpipe 软件光栅**，窗口 DPR = 1.25，`win.width=1280` 对应截图像素宽 1600）。
- **音频隔离**：所有动态播放测试均在进程内执行 `Player.setMuted(true)` 并将音量设为 0（或仅在无扬声器泄漏的受控窗口内短暂设 50 测音量键后立即恢复静音策略），不向用户真实音箱外放测试音。
- **CPU 数据解读规则**：下文所有 CPU 百分比均采用统一标度 **`100% = 1 个 CPU 核满速`**（即 `ps` / `/proc/<pid>/stat` utime+stime 的标准百分比，乘以逻辑核数 32 才等于占全部算力的百分比；例如 `884.76%` = **8.85 个 CPU 核等效**，`40.71%` = **0.41 核等效**）。llvmpipe 软件光栅在 32 核机器上会拉起约 31 个 `llvmpipe-*` 工作线程，显著放大像素级重绘的整进程 CPU（如 r2 P5 中出现 677%–909% 即 **6.77–9.10 核等效**的整进程 CPU，其中包含片库 Hero 玻璃拟态/海报墙背景在软件光栅下的重绘叠加），因此本报告**不以软件光栅放大的整进程 CPU 作为应用本身功耗的唯一判据**，而是优先引用：
  - 线程分组 CPU（`QSGRenderThread`、主 GUI 线程、`WaylandEventThr` 对比 `demux`、解码线程、PipeWire `data-loop.0` RT 线程）；
  - 同环境同任务的对照组（如隐藏视图动画停止前后、暂停前后）；
  - 与渲染完全无关的服务端指标（SQLite 查询延迟、Hub CPU 核数、RPC 在途许可、网络/Unix Socket 字节数、DB 落库字段）。

### 0.3 证据等级标签（全文统一）

| 标签 | 含义 |
|---|---|
| **[已动态复现]** | 在隔离环境中真实运行并观测到现象，有日志、MITM 抓包、DB 查询、对象指针、CPU/内存采样或截图证据支撑 |
| **[代码确认]** | 通过精确到行号的源码控制流/数据流推导闭环确认缺陷存在，但未单独在特定边界条件下触发实测 |
| **[设计判断]** | 基于交互设计、架构权衡或产品语义给出的专业性判断（存在一定主观取向，供决策参考） |
| **[环境受限未实测]** | 因当前环境缺物理 GPU/Vulkan、真实外接显示器 HDR 链路或特定外设而无法实测的项，明确标出而不伪造结论 |

### 0.4 严重级别定义

| 级别 | 判定标准 |
|---|---|
| **P0（致命/阻断）** | 在常见或默认场景下直接导致应用无法启动崩溃、核心片库数据顺序大面积失真不可用，或静默破坏用户持久化断点数据 |
| **P1（高严重度）** | 核心交互链路高频触发，导致明确功能错误（搜不到存在的影片、误暂停/误播放、假在线陈旧数据、假成功提示、后台持续高功耗空转、GB/h 级 I/O 放大或挤垮全局心跳） |
| **P2（中严重度）** | 特定操作/配置/边界下出现的功能半实现、状态丢失、明显的性能/内存/线程放大、误导性状态文案或测试质量防线缺失 |
| **P3（低严重度/细节打磨）** | 文案与数值单位混乱、交互一致性细节、代码微优化热点、开发文档与测试依赖治理 |

---

## 1. 执行摘要

LumaCinema 的底层架构底子明显高于一般个人项目：SQLite WAL 单写 + 4 读连接池、FTS5 `unicode61` + `trigram` 双索引与服务端 keyset 游标（服务端游标本身经实测 12 种排序×方向零重复）、安全加固测试（SSRF / DNS Rebinding / WebDAV 凭据防泄漏 / Landlock 沙箱 / SQL 通配符转义）扎实；播放器的 `m_progressTimer`（5s）与 `m_bitrateTimer` 做到了按播放态/统计浮层开关启停，`patchLibraryProgressInPlace` 支持局部进度原地刷新，暂停态进程 CPU 仅 1.25%–1.5% 单核，冷启动首窗可见约 1.15s。

但按“近乎苛刻”的标准审视，项目距离“神级品质”还存在 **5 条系统性断层**，它们相互耦合、彼此放大：

1. **片库分页在客户端模型层自我摧毁（服务端正确，客户端错乱）**
   服务端 keyset 游标在 12 种排序×升降序组合、各连拉 8 页 2,400 行下 `dup_ids_across_pages = 0` 且全部满页 300。然而客户端 `MediaLibraryModel.appendRawItems` 对累计全量数据再次 `buildGrouped` + `sortDisplayItems`：`recent + sortAsc=true` 时直接 `std::reverse` 整个累计数组（与服务端已按 `asc` 升序返回的游标页对冲），导致连续 7 次续页 **7/7 全部触发 `modelReset`、相邻顺序与服务端错位率 100%、平均位移 1,200 行**；`year_desc` 续页净增 2,100 行却产生 7,478 行插入 + 6,278 行移除（相对服务端乱序 48.15%）；即便默认 `recent_desc`，在默认开启的 `groupSeries=true` 下续页也会产生 7,002 插入 + 5,599 移除与平均 400.7 行位移。同时每次追加都在 GUI 主线程重排全部已加载 N 条，`year` 排序 N=40,000 时单次追加耗时 **293.6 ms**。

2. **搜索子系统“召回残缺 + 请求放大 + 读池/信号量挤兑”三连击**
   - **召回残缺**：英文片名中段子串在服务端返回 0（`"ar"` 服务端 0 条 vs SQLite `LIKE` 实有 1,002 条；`"ste"`、`"nter"` 对 1,000 个 `"Interstellar"` 同样返回 0），原因是 `unicode61` 只做 `"token"*` 词首前缀匹配，且 LIKE 回退条件刻意排除了纯 ASCII 字母数字查询；前端本地回退只看固定前 2,000 条目录（`allLibraryItems`），海报墙搜索更是完全依赖服务端 `library.list`。
   - **请求放大**：顶栏 `searchDebounce`（160ms）与下拉 `dialogueDebounce`（150ms）各自独立计时且下拉 `query` 绕过前一级防抖直接绑定 `searchText`，在 0.19s/字键入 `"Interstellar"` 时产生 **35 次 RPC**（12 次下拉 `library.list limit=12`（未传 `summary:true`）+ 12 次海报墙 `library.list limit=300` + 11 次 `dialogue.search`）与 **7.61–7.71 MiB** 响应字节（两轮独立复现）。
   - **服务端挤兑**：`dialogue.search` 对 `<3` 字符（含用户输入英文单词时的 `"In"`、`"La"` 等 2 字符前缀，以及 `"爱情"` 等 2 字中文）直接走 `subtitle_cues.text LIKE '%q%'` 全表扫描，≥3 字 FTS 0 命中也回退 LIKE。100 万字幕下这类查询 p50 约 **100–105 ms**（trigram FTS 命中仅 **0.658 ms**，慢约 **158 倍**）。叠加 RPC 层**先抢全局 `rpc_sem(32)` 再抢每连接 `conn_sem(8)` 且 reader 循环内同步等待**（单连接第 9 请求白持全局许可并停读），以及仅 **2 个 Tokio worker 线程**同步执行大 JSON `serde_json::to_string`，实测 `hub.ping` 从 **0.49 ms** 恶化至 **3,734.72 ms**（超客户端 3s 超时）乃至 **5,731.14 ms**；持续搜索压测烧 **3.85 CPU 核**并将 `library.list` p95 从 7.13 ms 拉高到 120.09 ms（12 并发 0 命中时达 154.92 ms）。

3. **连接状态机存在“假在线”死锁，且路由/断点/删除状态缺乏一致性保障**
   - 重连时 `onSocketConnected` 先乐观 `setConnectedState(true)` 并停掉 `m_reconnectTimer`，随后 `flushPendingWrites()` 与被显式调用的 `ping()` **同毫秒连发 2 个 `hub.ping`**；`ping()` 超时/失败没有 `else` 分支，`m_connected` 保持 `true`、无后台心跳、无重连调度。实测在 Hub 恢复后 **13s 内仅 t≈0.97s 发出 2 个 ping，之后再无任何请求**，`refreshAll()` 从不执行，客户端 `Hub.settings` 里的 canary 永远停留在旧值，而 `Hub.connected == true`（会误导 `SettingsView` 显示绿色“● MCP 运行中”，`syncRouteData` 也因 `Hub.connected` 为真继续向陈旧连接发请求），同时 `Hub.statusMessage` 仍是 `"独立模式（luma-hub 未连接）"`。
   - 断点持久化规则在 `position >= duration * 0.95` **或** `(duration - position) <= 2.0` 时直接置 `is_watched = 1` 且 `resume_sec = 0`：实测 12s 短片看到 10.1s（进度仅 **84.2%**）即被判已看并清零断点；长片 95% 之后的片尾彩蛋场景一旦暂停即丢失断点且从“未看完”消失。
   - 历史删除/撤销链路（全部经真实鼠标点击 + MITM 故障注入复现）：删除 RPC 返回 `{ok:false}` 失败时，UI 依然立即弹出 `"已移除「...」的观看记录"` 的成功 Toast（记录明明还在列表里，有截图铁证）；此时点“撤销”会触发“幽灵写入”，把一条从未被删除的 10 天前记录的 `last_played_at` 改成当前时间并顶到第 1 位。即便删除成功后的正常撤销，也因 `saveProgress` 把 `last_played_at` 写为 `now` 而把 12 天前的记录从“更早”桶塞进“今天”第 1 名，且每次撤销重复拉 **2 次 `history.list`（2.11 MiB）**。
   - 历史页只拉前 500 条并在本地过滤：DB 实有 3,003 条历史且存在标题精确等于 `DeepNeedleXYZ` 的记录，在“筛选记录”框输入该词后界面显示 **`"共 0 条记录"`** 和 **`"当前筛选下无匹配记录 / 播放任意本地或远程影片后..."`**。

4. **功耗与资源存在“看不见仍在跑”与“写入放大”**
   - `PlayerView` 切到非 `player` 路由只设 `opacity: 0`（`visible` 恒为 `true`，仅 `enabled: false` 禁输入），`MusicStage` 的 `spinning` 与 `wantSpectrum` 使用局部 `visible` 判断，导致隐藏的黑胶旋转动画持续运行并一直开启 PipeWire 监听流 `lumacinema-spectrum-monitor`（含 2 条音频链路）与 33ms（约 30Hz）`m_meterTimer`。在干净静态片库页播放纯音频实测进程 CPU 达 **40.71% 单核**，其中 `QSGRenderThread`（19.98%）+ GUI 主线程（8.49%）+ `WaylandEventThr`（8.49%）吃掉约 37%，而真实音频解码/PipeWire RT 链路合计 **不足 2%**；一旦暂停 CPU 立即跌至 **1.25%**。手动关闭 `spectrumActive` 也不能停止黑胶旋转（仅开启 `Theme.reducedMotion` 才停）。
   - Direct HDR 模式 `m_pollTimer`（1s）在暂停时也发 `positionSynced` → `MpvPlayerController` 的 `positionSynced` 处理函数**没有 `!m_paused` 门控**便发射 `progressSnapshot` → 触发 `Hub.saveProgress` → 成功后强制 `refreshHistory()` 拉全量 500 条历史。实测 Direct HDR 暂停状态下 **10s 内发起 10 次 `history.save` + 10 次 `history.list`，响应流量 10.58 MiB（约 3.72 GiB/h）** 的 JSON 序列化与 SQLite 写入；常规非 Direct HDR 播放也每 5s 附带拉一次约 1.1 MiB 的 `history.list`（约 0.76 GiB/h 纯读放大）。

5. **播放交互一致性与质量防线失守**
   - `Ctrl+K` 在观影页不是浮出搜索层，而是直接把路由改成 `library` 并触发离页自动暂停，观影者被瞬间踢回海报墙，影片缩进右下角迷你播放器里处于“暂停中”（两轮独立复现 + 截图）。
   - 底部 `IconButton` 定义了 `Keys.onSpacePressed`（无 `event` 参数吞掉事件），与 `Main.qml` 全局 `Shortcut { sequence: "Space" }` **双重触发**：实测聚焦“字幕与双语样式”按钮、视频处于已稳定的暂停态时按一次 Space，**字幕抽屉打开的同时视频被取消暂停开始播放**；聚焦“后退 10 秒”按 Space 则既执行 -10s seek 又取消暂停。抽屉打开时 `anyModalOpen` 为 `false`、`playerShortcutsReady` 为 `true`，在抽屉内聚焦按钮按 `Down` 会把主播放器音量从 50 调到 45。
   - 质量门禁存在环境盲区和覆盖断层：`cargo test` 54 个测试中 `statx_batch_matches_std_metadata_when_available` 在当前沙箱失败（编译期 `has_liburing` 与运行期 seccomp EPERM 混淆，而 CI 因不装 `liburing-dev` 根本没编译过 io_uring 代码）；`verify_e2e.py` 不在 CI 中运行，且因默认 Vulkan 崩溃在 `[4/9]` 阶段 `ECONNREFUSED` 失败；`test_color_math.py` 本地直接运行因未声明 `numpy` 依赖报 `ModuleNotFoundError`。

### 1.1 问题统计与严重度总览（共 32 项）

| 严重度 | 数量 | 编号 |
|---|---|---|
| **P0** | **3** | `P0-01` ~ `P0-03` |
| **P1** | **12** | `P1-01` ~ `P1-12` |
| **P2** | **10** | `P2-01` ~ `P2-10` |
| **P3** | **7** | `P3-01` ~ `P3-07` |
| **合计** | **32** | — |

| 编号 | 严重度 | 问题标题 | 证据等级 | 影响范围 |
|---|---|---|---|---|
| `P0-01` | P0 | 客户端片库模型分页二次反转/重排/分集合并引发确定性错序、全量 modelReset 与主线程长列表卡顿 | [已动态复现] | 所有滚动加载片库的用户；`asc=true` 与非默认排序几乎必现 |
| `P0-02` | P0 | 默认强制 Vulkan 在无 Vulkan 物理设备环境启动约 1.35s SIGABRT（覆盖 `QSG_RHI_BACKEND=software`），E2E 测试随之崩溃且不暴露真实原因 | [已动态复现] | 无独显/无 Vulkan 驱动机器、远程桌面/容器/沙箱环境；E2E 测试基线 |
| `P0-03` | P0 | `save_progress` 在 95% 或“距片尾 ≤2s”直接判已看并清零断点（短片 84.2% 也中招） | [已动态复现] | 所有观看短片/预告/MV 或观看片尾字幕/彩蛋的用户 |
| `P1-01` | P1 | 英文片名中段子串搜索服务端召回为 0，前端本地回退仅限前 2,000 条且海报墙无回退 | [已动态复现] | 英文/拉丁字母片名模糊检索（全库核心功能） |
| `P1-02` | P1 | 搜索双防抖双通道并发触发，键入 12 字母单词产生 35 次 RPC 与 7.61–7.71 MiB 流量 | [已动态复现] | 所有顶栏键入搜索行为；大库与慢源下延迟明显 |
| `P1-03` | P1 | 台词搜索 2 字/0 命中 LIKE 全表扫描挤垮读池与心跳；RPC 全局信号量顺序缺陷与 2 线程 Tokio 同步序列化放大故障 | [已动态复现]（压测/信号量）+ [代码确认]（链路叠加） | 有字幕索引的库；高负载/慢源下全部连接的心跳与列表请求 |
| `P1-04` | P1 | `HubClient` 重连“假在线”死锁、双 `hub.ping`、`m_statusMessage` 与 `m_connected` 矛盾且陈旧数据无限期滞留 | [已动态复现] | Hub 重启、网络抖动、Unix Socket 重连后所有页面数据新鲜度 |
| `P1-05` | P1 | 播放中按 `Ctrl+K` 立即切换路由到片库并自动暂停视频 | [已动态复现] | 观影中搜索/找片的用户 |
| `P1-06` | P1 | 隐藏 `PlayerView`（`opacity:0`、`visible:true`）内黑胶动画与 PipeWire 30Hz 频谱监测流在片库页后台持续空转 | [已动态复现] | 后台听歌同时浏览片库/设置等所有非播放页场景；笔记本续航与风扇噪音 |
| `P1-07` | P1 | 进度保存回读放大（每次 `history.save` 拉 500 条全字段历史）+ Direct HDR 无暂停门控 1Hz 保存（暂停亦触发，约 3.72 GiB/h） | [已动态复现] | Direct HDR 用户（尤其严重）；普通长视频/音乐播放用户的 CPU/IO/磁盘寿命 |
| `P1-08` | P1 | 空格键在聚焦按钮上双重派发（同时执行按钮动作与全局暂停切换）；抽屉打开时全局播放快捷键未屏蔽 | [已动态复现] | 键盘/遥控器操作用户；无障碍键盘导航用户 |
| `P1-09` | P1 | 历史删除失败假成功 Toast、幽灵撤销篡改未删除记录时间戳、正常撤销破坏时间顺序并双倍拉取历史 | [已动态复现] | 清理/整理观看历史的用户；异常/弱网/磁盘错误场景数据一致性 |
| `P1-10` | P1 | 历史页仅本地过滤前 500 条却宣称“共 N 条”与“无匹配”，无服务端检索/分页与真实总数 | [已动态复现] | 历史记录超过 500 条的重度用户检索历史 |
| `P1-11` | P1 | 列表载荷 75%–76% 是海报墙/历史用不到的 `overview`；启动 20s 拉取约 9.88 MiB；`limit=0` 产生 22.07 MiB 响应超客户端 16 MiB 上限自断 socket | [已动态复现]（载荷实测）+ [代码确认]（abort 触发） | 大库启动速度、内存峰值、慢链路响应；外部/MCP 大 limit 调用可触发断连 |
| `P1-12` | P1 | 断点保存 RPC 失败/超时无 `else`、无重试；暂停时最后一次 `flushProgress` 若失败将永久丢失本次暂停断点 | [代码确认]（路径闭环）+ [设计判断]（后果推演） | 弱网、Hub 卡顿/重启瞬间暂停或退出播放的用户 |
| `P2-01` | P2 | 缩略图队列排空时重拉首页，已加载 1,200 条塌缩回 300 条；`thumb_status` 单次失败即永久停表 | [已动态复现]（塌缩）+ [代码确认]（停表） | 扫描新片/批量入库后正在浏览或滚动片库的用户 |
| `P2-02` | P2 | 排序切换连续赋 `sortBy`/`sortAsc` 触发双 `library.list`（首请求方向错误），客户端解析完 JSON 后才丢弃过期响应 | [已动态复现]（双请求）+ [代码确认]（解析时机） | 每次切换排序字段或切换光谱视图 |
| `P2-03` | P2 | “暗房光谱 (Oklab)”只对服务端最近页子集做本地色相排序，滚动追加即打散色序 | [代码确认] | 使用光谱/灯台视图的用户；超过 300 部的库色序非全局 |
| `P2-04` | P2 | 非片库页面 Loader 硬切销毁导致筛选/滚动状态丢失，路由往返重复拉取非可见页历史（2.11 MiB） | [已动态复现]（销毁与往返流量）+ [代码确认]（状态重置） | 在历史/收藏/设置/片库间来回切换的用户 |
| `P2-05` | P2 | `Player.stop()` 后内存与线程水位不回落（较基线多约 +135 MB PSS、+15 常驻线程） | [已动态复现] | 频繁开关影片的长时使用会话（软件光栅环境实测，GPU 机数值待复测） |
| `P2-06` | P2 | Hub Unix Socket 连接无全局上限、无空闲超时；2,000 空闲连接吃 FD 与内存且关闭后 RSS 不归还 OS | [已动态复现] | 异常本地进程/批量脚本/MCP 客户端泄漏连接时的 Hub 可用性 |
| `P2-07` | P2 | 慢源 Seek 进度条约 200ms 先行跳变而取流需 1.45s，同字节区间重复请求 2 次；180ms `scrubHoldTimer` 存在晚到回弹隐患 | [已动态复现]（跳变脱节与重复请求；未复现数值回跳）+ [代码确认]（180ms 条件风险） | 远程 NAS/WebDAV/HTTP 流媒体拖动进度条的用户 |
| `P2-08` | P2 | 软解时 `hwdec-current = "no"` 未归一化，直接渲染为 `"1920×1080 · no"`、`"硬件解码 (no)"` | [已动态复现] | 所有未启用硬解或当前片源软解的播放界面 |
| `P2-09` | P2 | `io_uring` 单测用编译期 `available()` 断言运行期回退导致 `cargo test` 失败；CI 不装 `liburing-dev` 零覆盖该路径 | [已动态复现] | 安装 `liburing-dev` 的开发者本机/容器构建测试；CI 漏测 io_uring |
| `P2-10` | P2 | 自动化测试金字塔断层：CI 不跑 E2E/压测、QML 测试仅 1 个文件；E2E 管道缓冲/socket 探活/信号清理脆弱（SIGTERM 后 verify socket 残留） | [已动态复现]（失败日志、socket 残留、CI 配置）+ [代码确认]（PIPE 满阻塞条件） | 持续集成、回归缺陷拦截能力、无人值守发布质量 |
| `P3-01` | P3 | Escape 一次/两次或点击外部关闭搜索下拉后查询与海报墙过滤残留，无独立激活过滤提示；最近搜索词点击不收起下拉 | [已动态复现]（Escape/外点）+ [代码确认]（最近搜索词） | 搜索后想快速恢复全库浏览的用户 |
| `P3-02` | P3 | 片库标题栏计数混用“显示行数”与“原始加载数”且 210px 定宽把真实总数截成省略号 | [已动态复现]（截图）+ [代码确认]（单位不一） | 所有查看片库数量信息的用户 |
| `P3-03` | P3 | 历史卡片并列展示“看到… · XX:XX 播完 原始SQL时间”三个时间，静态历史展示“从现在起算”的播完时刻易误解 | [已动态复现]（截图）+ [代码确认]（公式） | 历史页阅读时间信息的用户 |
| `P3-04` | P3 | 控制栏 `prev`/`next` 图标在单视频时执行 ±30s seek 且硬编码 30s 不随 `seekStepSec`；队首点“上一项”回退为 -30s seek | [代码确认] | 单视频跳转与队列首部操作的图标语义理解 |
| `P3-05` | P3 | 顶部胶囊在非 Vulkan/OpenGL 软光栅会话仍显示“Vulkan 直出”灰点文案，点击启动外部直出进程却无 tooltip 说明 | [已动态复现]（截图与后端不符）+ [设计判断]（误读程度） | 播放页右上角信息读取与直出功能可发现性 |
| `P3-06` | P3 | `HubClient` GUI 线程读缓冲逐行 `left`+`remove(0,...)`+`trimmed` 产生 O(n²) memmove 与多重拷贝；Hero 绑定每次拷贝最多 600 行 map | [代码确认] | 多条大 JSON 响应同帧到达时的 GUI 线程微卡顿 |
| `P3-07` | P3 | `test_color_math.py` 硬依赖 `numpy` 但 README 与依赖清单均未声明，本地按文档运行直接报 `ModuleNotFoundError` | [已动态复现] | 新贡献者/本地开发者按 README 跑测试 |

### 1.2 基线质量门禁实测结果

基线门禁执行于 16:23（并行会话改动之前，`cmake --build build` 输出 `ninja: no work to do`，未改动构建产物）。结果存于 `/tmp/luma-audit/baseline.log`：

| 门禁命令 | 结果 | 关键细节 |
|---|---|---|
| `cargo fmt --manifest-path hub/Cargo.toml --all -- --check` | **通过** (rc=0) | 格式规范 |
| `cargo clippy --manifest-path hub/Cargo.toml --all-targets -- -D warnings` | **通过** (rc=0) | 零警告 |
| `cargo test --manifest-path hub/Cargo.toml` | **失败** (rc=101) | **53 通过 / 1 失败**：`scanner::uring::tests::statx_batch_matches_std_metadata_when_available`（`uring.rs:144` `assert!(!available())`） |
| `cmake --build build`（基线时点） | 通过 (rc=0) | `ninja: no work to do`（基线时无增量编译） |
| `ctest --test-dir build --output-on-failure` | 通过 (rc=0) | 仅 **2** 个测试项：`luma_unit_tests`（4.04s）、`luma_qml_tests`（0.15s，对应唯一文件 `player/tests/qml/tst_luma_components.qml` 4,108 B） |
| `python3 tests/test_color_math.py` | **失败** (rc=1) | `ModuleNotFoundError: No module named 'numpy'`（第 5 行 `import numpy as np`） |
| `python3 -m py_compile shaders/*.vpy tests/*.py` | 通过 (rc=0) | 语法检查通过 |
| `python3 tests/verify_e2e.py`（未额外指定 OpenGL 后端） | **失败** (rc=1) | 前两步通过（Hub 空闲 OS 线程 3 个，相比 v0.2.1 的 42 个显著优化），`[4/9]` 启动 player 后 `verify_e2e.py:405` `unix_rpc` 抛 `ConnectionRefusedError: [Errno 111]`（日志 `/tmp/luma-audit/verify_e2e.log`） |

---

### 1.3 第二轮扩展摘要：Linux 全生态兼容性与特性引用专项审计（`LNX-01` ~ `LNX-21`）

> 本节及第 11–14 节是在第一轮 32 项通用审计（2026-12-28 18:06 交付）完成后，按用户追加要求针对 **Linux 全生态**（所有发行版与软件包版本、不同内核版本与内核接口、各桌面环境、X11 / XWayland / Wayland、OpenGL / Vulkan / CUDA、NVIDIA / Intel / AMD 全系列 GPU 代际与特性引用）追加的专项审计。§1.1、§1.2 与第 2–10 节原样保留、编号不变；`LNX-01`–`LNX-21` 独立编号，与首轮重叠的现象（如 `P0-02` 默认强制 Vulkan 崩溃、`P2-08` `hwdec-current="no"` 文本、`P3-05` 非 Vulkan 会话仍写 `Vulkan 直出`、并工作区并行改动）只交叉引用，不重复计数。

- **专项新增问题共 21 项**：`P1` **8** 项（`LNX-01`–`LNX-08`）、`P2` **10** 项（`LNX-09`–`LNX-18`）、`P3` **3** 项（`LNX-19`–`LNX-21`）、新增 `P0` **0** 项（对 Direct HDR 而言在几乎所有非滚动发行版上是功能级 100% 阻断，但应用本体不崩溃、有 OSD 报错且不损用户持久化数据，故严格按 §0.4 标准归入 `P1`，不抬级为 `P0`）。
- **最致命的五条 Linux 跨生态断层**（详见第 11 节逐项证据）：
  1. **“开发者本机（滚动发行版）全通，主流稳定版/LTS 核心功能全断”的 mpv 版本盲区**：本机为 CachyOS（mpv **0.42.0**），而 Direct HDR 把 `--tone-mapping-knee-offset`（**0.42 才引入**）、`--target-colorspace-hint-mode`（**0.41 才引入**）、`--secondary-sub-pos`（**0.38 才引入**）作为无条件命令行参数传给外部 `mpv`（`DirectHdrLauncher.cpp:230,235,296`）。mpv 遇到未知命令行选项立即 `rc=1` `Fatal error` 退出（本机实测）。结果是 Ubuntu 26.04 LTS / Fedora 44、45（mpv **0.41.0**）、Debian 13 / Ubuntu 25.10 / Fedora 42、43（**0.40.0**）、Ubuntu 24.04 LTS（**0.37.0**）、Debian 12（**0.35.1**）等**几乎全部非 Arch 系发行版的 Direct HDR 100% 启动即退出**，且失败后不回退内嵌播放（`LNX-03`）。UI 顶部“HDR 直出 / Vulkan 直出”按钮对所有非纯音频视频恒可见（`PlayerView.qml:420,445–461`），`.desktop` 也常驻 `DirectHdr` 右键动作。
  2. **音频链两处“静默无声 / 采样率暴涨”暗雷**：`audio-swresample-o` 拼成 `"resampler=soxr:precision=28"`（冒号分隔，正确应为逗号分隔的 key/value 列表），设置属性时返回 `0` 成功，一旦触发重采样（44.1kHz CD/无损遇到 PipeWire 默认 48kHz 时钟即触发）`SwrContext` 初始化失败，mpv 把音轨摘掉变成 `aid=no`、`audio_params=null`，**画面 `time_pos` 正常前进、无报错、彻底无声**（C 程序直链系统 `libmpv` 事件队列实测，`LNX-04`）；开启“响度归一化”`loudnorm` 后未串 `aresample` 还原采样率，输出链被推高到 **192kHz double** 直接交给 AO（`LNX-15`）。
  3. **构建与运行版本门槛双重锁死**：预编译快照 ELF 导入了 `qt_version_tag@Qt_6.12` 与 `log10f@GLIBC_2.43`（`nm` 实测各仅 1 个高版本符号即足以阻断启动），导致所有 Qt < 6.12 或 glibc < 2.43 的发行版（含 Ubuntu 26.04 LTS Qt **6.10.2**、Debian 13 Qt **6.8.2**）动态加载器直接拒绝加载；源码构建 CMake 要求 `Qt6 >= 6.8`（Ubuntu 24.04 LTS 官方 Qt 仅 **6.4.2**，源码也配不过）并强制 `vapoursynth/VapourSynth4.h REQUIRED` 编译 NVIDIA 插件，而 Debian/Ubuntu 官方仓库（全量 `Packages.xz` 扫描确认）**没有 `vapoursynth` 包**，官方 `mpv` 也**未编译 `vapoursynth` 滤镜支持**（`LNX-01`、`LNX-02`）。
  4. **本地网络与安全凭据链失守**：Hub 的 `reqwest` 默认客户端继承 `HTTP_PROXY`/`HTTPS_PROXY` 且不自动绕过 RFC1918 内网地址，无匹配 `NO_PROXY` 时局域网 NAS/WebDAV 请求的 Basic Auth 被自建代理完整截获（实测解出 `nasuser:LanSecretPass999`，`LNX-06`）；`secret-tool` 在 Debian/Ubuntu 属于独立包 `libsecret-tools`（`libsecret-1-0` 不含它），一旦缺失或 keyring 失败，`db/mod.rs:2898–2899` 直接把远端密码**明文写入 SQLite** 并返回 `ok:true`（`LNX-07`）；Hub 的 Landlock 沙箱只管文件系统不管网络（实测沙箱内 TCP 外联成功传出数据），且 `pre_exec` 内任何一步 syscall 失败都静默放行未沙箱化子进程、启动日志仍打印 `enabled`（`LNX-16`）。
  5. **桌面环境 / 显示协议 / 图形回退碎片化**：
     - 休眠抑制 D-Bus 写死 KDE 4.11.8 之前的历史路径 `/ScreenSaver`（freedesktop 规范强制 `/org/freedesktop/ScreenSaver`），XFCE 原生又在 `org.xfce.ScreenSaver` `/org/xfce/ScreenSaver`，异步失败无日志无 `xdg-screensaver` 回退；叠加 CMake 四个 Wayland XML `AND` 连坐（Debian 13 GA `wayland-protocols 1.44`、Ubuntu 24.04 GA `1.34`、Debian 12 `1.31` 缺 `ext-background-effect-v1.xml`，导致 `idle-inhibit` 和 `content-type` 一并被编译剔除），在 GNOME Wayland 等环境下可造成**观影中途黑屏锁屏**（`LNX-08`、`LNX-09`）。
     - 标准 Qt 环境变量 `QSG_RHI_BACKEND=software` 不被识别，仍强制 Vulkan 然后 SIGABRT（实测 `rc=-6`）；而 `QT_QUICK_BACKEND=software` 配合 OpenGL 回退时 `QQuickRhiItem` 在软件场景图下无 QRhi，播放器陷入**“假播放”死锁**（`hasMedia=true, paused=false`，但 `pos=0, dur=0, hasVideoFrame=false, lastError=""`，`LNX-05`）。
     - 桌面菜单自带“新建独立窗口”（`--new-instance`）启动第二实例后，MPRIS 硬编码总线名使第二实例根本不注册 `/org/mpris/MediaPlayer2`，杀掉首实例后总线名永久消失、媒体键对存活窗口永久失联（`LNX-17`）。

- **Linux 专项问题总览表**（完整证据、影响矩阵、修复建议见第 11 节）：

| 编号 | 严重度 | 问题标题 | 证据等级 | 主要受影响生态 |
|---|---|---|---|---|
| `LNX-01` | P1 | ELF 要求 `Qt_6.12`/`GLIBC_2.43`、CMake 强制 `Qt>=6.8`，主流 LTS 二进制加载与源码构建双阻断 | [代码确认]（ELF 与官方包索引核实） | Ubuntu 22.04/24.04（源码亦不可配）、Debian 12/13、Ubuntu 26.04（预编译 ELF 不可载）等 |
| `LNX-02` | P1 | CMake 强制 `VapourSynth4.h REQUIRED` 编 NVIDIA 插件，Debian/Ubuntu 官方源无此包且官方 mpv 无 vapoursynth 滤镜 | [代码确认]（官方 `Packages.xz` 全量核实 + 实测） | Debian 12/13、Ubuntu 22.04/24.04/26.04 纯官方源构建与补帧 |
| `LNX-03` | P1 | Direct HDR 无条件传入高版本 mpv 选项（0.38/0.41/0.42 断点），mpv ≤0.41 启动即 `rc=1` 退出且不回退内嵌 | [代码确认]（逐 tag 源码/手册 + 本机退出码实测） | 所有使用非 0.42 mpv 的发行版 Direct HDR（Ubuntu/Fedora/Debian 全系列稳定版） |
| `LNX-04` | P1 | SoXR `audio-swresample-o` 用冒号拼接 key/value，重采样时 `SwrContext` 失败、整条音轨静默摘除无声 | [已动态复现]（C libmpv 事件循环实测） | 所有开启 SoXR 且发生采样率/声道/格式重采样的播放（含 PipeWire 48k 配 44.1k 源） |
| `LNX-05` | P1 | `QSG_RHI_BACKEND=software` 被覆盖仍走 Vulkan 崩溃；`QT_QUICK_BACKEND=software` 下“假播放”永久冻结（`pos=0`、无报错） | [已动态复现]（M3/M9/M10 矩阵实测）+ Qt 官方文档 | 软件场景图强制环境、远程桌面/无硬件 GL 回退、用户按 Qt 标准变量排障时 |
| `LNX-06` | P1 | `reqwest` 默认继承环境代理且不自动绕过内网，局域网 WebDAV Basic Auth 被代理截获；502 仍返回 `ok:true` | [已动态复现]（自建代理抓包与 Base64 解码） | 配置了系统/环境代理且无对应 `NO_PROXY` 的 NAS/WebDAV 用户 |
| `LNX-07` | P1 | `secret-tool` 属于独立 `libsecret-tools` 包；keyring 失败静默把密码明文写入 SQLite 并返回 `ok:true` | [已动态复现]（SQLite 落库核对）+ 官方包索引核实 | 未装 `libsecret-tools`、无 Secret Service 守护进程或 keyring 解锁失败的会话 |
| `LNX-08` | P1 | 休眠抑制写死旧路径 `/ScreenSaver`（规范为 `/org/freedesktop/ScreenSaver`），失败零日志无回退；Wayland `AND` 门控连坐放大 | [代码确认]（规范/KDE introspect/Xfce 官方文档）+ [已动态复现]（introspect 对照） | X11 XFCE/Cinnamon/MATE/WM；桥接被编译剔除时的 GNOME Wayland（如 Debian 13 GA 构建） |
| `LNX-09` | P2 | 原生模糊协议实现完整但生产 0 调用、设置页谎报“合成器背景模糊 就绪”；CMake 四 XML `AND` 连坐与硬编码路径 | [代码确认]（`git grep`）+ [已动态复现]（M2 手动调用报文验证） | KWin 6.7+（显示“就绪”但无模糊）；Debian 12/13 GA、Ubuntu 24.04 GA 等编译门控 |
| `LNX-10` | P2 | 补帧探测双向失真：不看 mpv 有无 `vapoursynth` 滤镜与插件 ABI 导致假阳性；只找 `libmvtools.so` 漏掉官方 `mvtools.so` 导致假阴性 | [已动态复现]（本机 CachyOS 包与 VapourSynth 实测）+ [代码确认] | Ubuntu/Debian（假阳性）与 CachyOS/Arch 特定打包（假阴性） |
| `LNX-11` | P2 | NVOF `.so` 安装/搜索路径三方断链：multiarch `lib/x86_64-linux-gnu/lumacinema` 全不查、`~/.local` 前缀 C++ 命中而 `.vpy` 查不到 | [代码确认] + [已动态复现]（模拟前缀候选逻辑实测） | 非 `/usr/local` 前缀安装、Debian/Ubuntu `.deb` multiarch 安装 |
| `LNX-12` | P2 | `mpv.pc>=2.0` 是 client API 版本而非发行版版本（0.35.1 放行）；跨 mpv 0.35–0.42 `hwdec` 白名单与 `vulkan` 优先级剧变；补帧 `-copy` 被硬解开关覆盖 | [代码确认]（逐 tag `vd_lavc.c`/`client.h` 源码核实）+ [已动态复现]（属性读写） | Debian 12 及混装自编译 mpv 环境；切硬解开关与补帧叠加场景 |
| `LNX-13` | P2 | 色彩管理只读 KWin 私有 `~/.config/kwinoutputconfig.json` 与 sysfs EDID，非 KWin 桌面/跨会话残留误判 `compositorManagesColor` 并改变输出原色与色域转换，colord ICC 不识别 | [代码确认]（源码控制流闭环） | GNOME/wlroots/X11、KDE+GNOME 双桌面用户（共享 `$HOME`） |
| `LNX-14` | P2 | GPU 硬解生态适配缺口：Intel 官方源 free VA-API 驱动缺 AV1 media kernels 无提示；OpenGL 回退强制软解但 UI 开关仍开；UI 对 Intel/AMD 硬编码 `NVDEC` 文案 | [代码确认]（官方驱动说明/源码）+ [已动态复现]（开关/后端不一致）+ 部分 [环境受限未实测] | Intel N100/Alder Lake+ 默认驱动安装、OpenGL 回退用户、双显卡笔记本 |
| `LNX-15` | P2 | `loudnorm` 后未串 `aresample` 还原采样率，输出变为 192kHz double（设备采样率跳变或二次降采样）；`af` 链单滤镜失败即丢整条音轨 | [已动态复现]（C libmpv 滤镜链日志实测） | 开启响度归一化/夜间模式/SOFA 空间音效的用户 |
| `LNX-16` | P2 | Landlock 沙箱不限制网络与抽象 socket（实测 TCP 外联成功）；`pre_exec` 内 syscall 失败全部静默放行未沙箱化子进程且仍报 `enabled`；无 seccomp BPF | [已动态复现]（子进程 syscall 级实测）+ [代码确认] | 低内核 seccomp 拦截 444–446 的环境、处理不可信 NAS 媒体/字幕解析场景 |
| `LNX-17` | P2 | MPRIS 硬编码总线名在桌面菜单 `NewWindow`（`--new-instance`）下第二实例无 `/org/mpris/MediaPlayer2` 对象，首实例退出后媒体控制永久失联 | [已动态复现]（独立 D-Bus 会话实测） | 使用桌面右键“新建独立窗口”或 `--new-instance` 的用户 |
| `LNX-18` | P2 | `MpvVideoItem` 在每次场景图同步都会调用的 `initialize()` 中无条件 `qInfo` 并跨线程 `emitter->post`，日志按视频帧率刷屏（24fps 实测 10s 240 行） | [已动态复现]（Qt 消息钩子计数）+ Qt 源码核实 | 所有内嵌视频播放会话；日志落盘/journald 环境磁盘与事件队列放大 |
| `LNX-19` | P3 | `setGraphicsConfiguration` 在 `loadFromModule`（QML `visible:true` 已触发 `show()`）之后才调用，违背 Qt 官方 `show()` 前契约；`onRegistryGlobalRemove` 为空实现 | [代码确认]（Qt 文档契约）+ [环境受限未实测]（真机失败未复现） | 时序敏感的窗口系统/嵌入式 X11 映射场景；合成器动态移除 global 时 |
| `LNX-20` | P3 | README 无跨发行版系统依赖与最低 mpv/Qt 版本清单；`.desktop` 把通用 `application/x-cd-image` 关联到无法播放普通数据 ISO 的入口 | [代码确认] + [已动态复现]（真实 ISO9660 文件测试） | 新贡献者按 README 构建；在文件管理器双击普通光盘 ISO 的用户 |
| `LNX-21` | P3 | 字幕“背景框透明度”只设置 `sub-back-color` 而未设 `sub-border-style=background-box`，在默认 `outline-and-shadow` 模式下只改变阴影颜色、不绘制背景框 | [已动态复现]（`--vo=image` 渲染 PNG 像素级目检与参数对照） | 调整字幕“背景框透明度”档位（35% / 65%）期望获得字幕底框的用户 |

---

## 2. P0 致命/阻断级问题（3 项）

### `P0-01` 客户端片库模型分页二次反转/重排/分集合并引发确定性错序、全量 `modelReset` 与主线程长列表卡顿

- **严重级别**：P0
- **证据等级**：[已动态复现]（直接链接生产 `MediaLibraryModel.cpp` 编译的 C++ 基准 + 服务端 keyset 游标 8 页实测对照 + 运行时缩略图排空实测）
- **影响范围**：所有向下滚动加载片库的用户；凡 `sortAsc=true`（如“最近添加 ↑”“标题升序”）以及除 `rating_asc`/`title_asc`/`title_desc` 部分数据集外的多数字段排序均会中招；默认开启剧集合并使影响进一步扩大。

**问题表现（实测数据）**

1. **服务端游标本身完全正确，问题 100% 出在客户端模型二次加工**
   - 对服务端 `library.list`（`cursor` keyset 分页）测试 `recent / title / year / size / duration / rating` × `asc / desc` 共 12 种组合，每种连拉 8 页（共 2,400 个原始条目）：**12 种组合每一页均为满 300 条，跨页重复 ID 数 `dup_ids_across_pages = 0`**。Rust 单测 `keyset_cursor_tail_reports_has_more_false_on_exact_page` 与 `cursor_pagination_covers_all_rows_for_every_sort_and_fetches_details` 同样通过。
2. **`recent + sortAsc=true`：7/7 次续页全部全量 `modelReset`，顺序与服务端错位率 100%**
   - 生产 C++ `MediaLibraryModel` 基准（连续追加 7 页、每页 300、累计 2,400 行）：
     - `groupSeries=false` 的 `recent_asc`：`resets=7`（`pagesReset=[1,2,3,4,5,6,7]`），`insertedRowsTotal=0, removedRowsTotal=0`（完全没有增量更新，全是整表重置），`outOfOrderAdjPct=100%`，`meanIndexDisplacementRows=1200`（平均位移一半列表长度）。
     - `groupSeries=true`（默认）的 `recent_asc`：同样 **7/7 次 `modelReset`**，乱序比例 **98.56%**，平均位移 **999.5 行**。
   - 业务语义后果：服务端 `asc=true` 按升序返回第 1 页 `P1`（最旧的 300 条）和第 2 页 `P2`（次旧的 300 条）。客户端首页 `reverse` 后展示的是**全库最旧 300 条里按降序排列的那批**（而非“最新添加”升序语义端点的正确方向）；第 2 页 append 后整个数组变成 `[P2 反序, P1 反序]`，首行立即从旧序列变成 `P2` 的末尾元素，`common == 0` → 每次“加载更多”都整表重置并把 `GridView` 滚动位置弹回顶部。
3. **其余非默认排序：服务端顺序被客户端 `stable_sort` 破坏，引发成片中段 `removeRows` + `insertRows`**
   - `groupSeries=false` 实测（净增仅 2,100 原始行）：
     - `year_desc`：累计 `insertRows = 7,478`、`removeRows = 6,278`（合计 13,756 行变动，为净增量的 **6.55 倍**），`modelReset` 3 次（第 1、2、4 续页），相对服务端 keyset 顺序相邻对乱序率 **48.15%**，平均位移 **788.0 行**。
     - `year_asc`：`insert 6,587 / remove 4,487` 行，相邻乱序 **25.47%**，平均位移 442.7 行。
     - `size_desc`：`insert 5,665 / remove 3,565` 行，相邻乱序 6.46%；`rating_desc`：`insert 6,568 / remove 4,468` 行，相邻乱序 6.21%。
   - `groupSeries=true`（默认合并剧集）进一步放大行抖动：即便默认 `recent_desc`（`groupSeries=false` 时本可做到纯 append `insert 2,100 / remove 0`），合并剧集后变成 **`insert 7,002 / remove 5,599`、平均位移 400.7 行**；`year_desc` 乱序率升至 **52.71%**（超过一半的相邻项与服务端 keyset 顺序相反），`insert 6,479 / remove 5,587`。
   - 大量 `removeRows` 会让 QML `GridView`/`ListView` 销毁对应区间的 delegate 并重建（焦点丢失、缩略图重新解码闪烁、滚动惯性被打断）。注：r3 实测 `Hub.refreshHistory()` 数据未变时 History 委托实例存活率 100%，说明 `removeRows` 抖动特指片库 `MediaLibraryModel` 的错误区间删除，不可混为一谈。
4. **GUI 主线程同步全量重排随已加载量 N 近似平方增长，大库“加载更多”直接卡顿**
   - 向已有 N 条数据的模型再追加 300 条的 GUI 线程同步耗时（C++ 实测中位数级采样，剔除夹具越界空切片数据点）：

   | 排序方式 | N=300 | N=3,000 | N=10,000 | N=20,000 | N=30,000 | N=40,000 | 全量 `setRawItems` N=50,000 |
   |---|---|---|---|---|---|---|---|
   | `recent` | 0.73 ms | 5.77 ms | 22.08 ms | 32.31 ms | 47.45 ms | **72.15 ms** | 74.47 ms |
   | `year` | 1.33 ms | 8.52 ms | 37.88 ms | 82.34 ms | 155.65 ms | **293.64 ms** | **403.57 ms** |
   | `title` | 1.22 ms | 7.74 ms | 48.84 ms | 80.68 ms | 143.13 ms | **168.95 ms** | 213.67 ms |

   - 16.7 ms 帧预算下，`year` 排序在已加载 10,000 条后每次追加都会掉帧；N≥30,000 时单次“加载更多”主线程阻塞超过 **9 帧（155ms）**，N=40,000 时阻塞接近 **0.3s（18 帧）**。

**可能根因（精确到文件行号）**

- `player/src/core/MediaLibraryModel.cpp:82–86`：`appendRawItems` 每次先把新页并入 `m_rawItems`，再对**全部累计原始项**调用 `buildGrouped(m_rawItems, m_groupSeries)` 并调用 `sortDisplayItems(nextDisplay, ...)` —— 每追加一页都要对全量累计项重新分组和排序，累计复杂度近 O((N²/P)·log N)。
- `player/src/core/MediaLibraryModel.cpp:88–108`：`identityFor` 在有 `episodes` 时拼接**全部集 path 字符串**（`paths.join('\n')`）作为前缀比较键，每次 `common` 比对都要为两侧元素分配大字符串（长剧集尤其昂贵）。
- `player/src/core/MediaLibraryModel.cpp:111–129`：`common == 0` 直接 `beginResetModel()`；`common < oldCount` 先 `beginRemoveRows(common, oldCount-1)` 再 `beginInsertRows(common, newCount-1)`。这本来是为“局部变更”设计的 diff，但在全量重排导致头部偏移时反而放大了破坏面。
- `player/src/core/MediaLibraryModel.cpp:317–324`：`sortBy == "recent"` 分支在 `sortAsc` 为 `true` 时对整个累计列表执行 `std::reverse(items.begin(), items.end())`，否则直接 `return` 不排序。由于服务端在 `HubClientLibrary.cpp:50` 已收到 `asc: sortAsc()` 并按该方向返回游标页，客户端对已正确排序的游标流再反转整个累计窗口属于方向对冲。
- `player/src/core/MediaLibraryModel.cpp:326–359`：非 `recent` 排序由客户端 `std::stable_sort` 比较，平局统一回退 `title` 不区分大小写**升序**（`:356–358`，无视 `sortAsc` 方向），排序键完全不包含服务端 SQL 主键 `m.is_extra ASC` 和末级 `m.id {asc_sql}`；`title` 用 `Qt::CaseInsensitive`（`:332`）而服务端用 `COLLATE NOCASE`（`hub/src/db/cursor.rs:252`），非 ASCII 大小写折叠行为也不同。
- `hub/src/db/cursor.rs:244–266`：服务端 SQL 排序固定第一级 `m.is_extra ASC`（`Recent` 为 `m.updated_at {asc_sql}, m.size_bytes {asc_sql}, m.id {id_dir}`，`Year/Rating/Size/Duration` 均有 `COALESCE` 与 `m.id {asc_sql}` tiebreaker）。
- `player/src/ipc/HubClientLibrary.cpp:45–51, 72–76`：客户端把 `sort`/`asc`/`cursor` 交给服务端分页，返回后在 `append` 分支调用 `m_libraryModel->appendRawItems(page)` 进入上述二次加工。
- `player/src/core/MediaLibraryModel.hpp:68–70`：`m_groupSeries = true` 默认开启剧集合并；分集散落在不同服务端 keyset 页时，后续页到达会把新集并入前页已出现的剧集代表项，改变分组位置与身份键。

**涉及模块**

`player`：`MediaLibraryModel`（模型构建/排序/diff）、`HubClientLibrary`（游标分页拉取）、`LibraryView`（`Hub.libraryModel` 绑定、无限滚动 `:518–520`）。对照模块：`hub` `db/cursor.rs`（本身正确，不建议为迁就客户端错误而改动服务端正确游标语义，除非把分组下推服务端）。

**改进目标**

1. **单一排序权威在服务端**：客户端对 `library.list` 返回的页**不再做全量排序与反转**；默认 `sortBy/asc` 直接由服务端 keyset 顺序决定。
2. **真增量 append 与稳定分组**：`groupSeries=false` 时追加页只执行一次 `beginInsertRows(oldCount, oldCount+n-1)`；`groupSeries=true` 若保留客户端合并，必须保证已展示序列前缀身份不被后续页改写（或提供稳定分组键的有界局部更新），否则将“剧集合并”下推到 Hub SQL/分页层按系列 keyset 分页。
3. **消除主线程 O(N log N) 重排**：追加路径复杂度降为 O(新增行数)（分组索引可维护哈希表增量合并，绝不在循环内拼接全部分集路径字符串，`identityFor` 改为预计算缓存的稳定 ID）。

**可量化验收指标**

1. 对 `recent/title/year/rating/size/duration` × `asc/desc` 全部 12 种组合，在 50,000 条模拟库上通过 `loadMoreLibrary` 连续加载 10 页（3,000 行）：
   - 首页之后的 `modelReset` 次数 = **0**；`removeRows` 累计 = **0**；`insertRows` 累计 = **3,000**（`groupSeries=false` 严格成立）；
   - 相邻项顺序与服务端同参数 keyset 原始 SQL 结果集顺序一致率 = **100%**，跨页重复 ID = **0**。
2. `sortAsc=true` 首页 300 条与服务端第 1 页游标内容**逐行完全一致**（不再返回“最旧的 300 条反转版”）。
3. 生产 `MediaLibraryModel` C++ 基准：N=10,000 时追加 300 行主线程耗时 **p95 ≤ 3 ms**；N=40,000 时 **p95 ≤ 8 ms**；50,000 条 `setRawItems` **≤ 50 ms**；追加过程中无一次 GUI tick 间隔 > 16.7 ms（以 GUI `QTimer` 10ms 采样验证）。
4. `groupSeries=true` 开启下滚动至第 10 页时，首屏前 20 个卡片代表身份与第 2 页加载完成时相比**保持不变**（不再被后续集合并挤走）。

---

### `P0-02` 默认强制 Vulkan 在无 Vulkan 物理设备环境启动约 1.35s SIGABRT，E2E 测试随之 `ECONNREFUSED` 且不暴露真实原因

- **严重级别**：P0
- **证据等级**：[已动态复现]（默认环境 SIGABRT、`verify_e2e.py` 完整失败日志与 traceback、SIGTERM 后 socket 文件残留实测）
- **影响范围**：任何没有可用 Vulkan 物理设备的 Linux 桌面、远程桌面、容器、沙箱、部分轻薄本混合显卡驱动异常机器；所有直接运行 `python3 tests/verify_e2e.py` 的开发者与潜在 CI。

**问题表现（实测数据）**

1. 默认不设置 `QSG_RHI_BACKEND` / `LUMA_RHI_BACKEND` 启动快照二进制：进程在约 **1.35s** 内因 `No physical devices` → `Failed to create QRhi` 触发 `SIGABRT`（Aborted）退出。
2. 即便用户显式设置 Qt 标准环境变量 `QSG_RHI_BACKEND=software` 请求软件后端，应用仍然去初始化 Vulkan 并崩溃（被 `setGraphicsApi(Vulkan)` 强制覆盖）。
3. 直接运行 `python3 tests/verify_e2e.py`（日志 `/tmp/luma-audit/verify_e2e.log`）：
   - `[1/9]` fixtures、`[2/9]` Hub 线程数（3 线程）、`[3/9]` MCP 安全测试均通过；
   - `[4/9]` 启动 `luma-cinema` 后：`wait_for_file(verify_sock, 10.0)` 返回成功（socket 文件存在），`time.sleep(1.5)` 后调用 `unix_rpc(verify_sock, "dump_process_stats")` 在 `tests/verify_e2e.py:122` `s.connect(sock_path)` 抛出 **`ConnectionRefusedError: [Errno 111] Connection refused`**。
   - traceback 只包含 Python 的 socket 调用栈，**完全不包含播放器进程崩溃时的 stderr**（真实原因“无 Vulkan 物理设备”被完全隐藏，开发者排障极其痛苦）。
4. 即使正常用 `proc.terminate()`（SIGTERM）停止播放器，进程直接终止而不执行 `QObject` 析构：本次审计结束后 `/tmp/luma-audit/r4/rt/lumacinema-verify.sock` 与 `/tmp/luma-audit/r4b/rt/lumacinema-verify.sock` 两个 socket 文件仍残留在磁盘上。对比之下 `luma-hub` 安装了 SIGTERM handler 并在退出前主动删除 Hub socket（`verify_e2e.py` 第 `[9/9]` 步专门测试了 Hub 的这一行为并通过）。

**可能根因（精确到文件行号）**

- `player/src/main.cpp:116–121`：`useVulkan` 判定只豁免 `"opengl"` 和 `"gl"`（对 `LUMA_RHI_BACKEND` 和 `QSG_RHI_BACKEND` 均如此），**未豁免 `"software"`**。
- `player/src/main.cpp:133–134`：`QQuickWindow::setGraphicsApi(useVulkan ? QSGRendererInterface::Vulkan : QSGRendererInterface::OpenGL)` 在应用启动时显式强制图形 API，覆盖 Qt 自身对 `QSG_RHI_BACKEND` 的解析；全程没有“先探测 Vulkan 是否有物理设备、失败再回退 OpenGL/software”的兜底分支。
- `player/src/main.cpp:248`（`VerificationServer` 构造）：验证 socket 在 QML 场景图/RHI 初始化之前就完成 `listen`（`player/src/verify/VerificationServer.cpp:91` 先 `QLocalServer::removeServer` 清理旧文件，`:94` `m_server.listen` 创建 socket 文件）：
  - 文件一创建，`verify_e2e.py:401` 的 `wait_for_file(verify_sock, 10.0)` 立即通过（该函数只检查文件存在性）；
  - 随后 `time.sleep(1.5)` 期间 Vulkan 初始化失败 SIGABRT；Unix socket 文件**不会因进程异常退出被内核自动删除**，残留文件仍指向已消亡的监听队列，后续 `connect()` 立即 `ECONNREFUSED`。
- `tests/verify_e2e.py:399`：`stdout=subprocess.PIPE, stderr=subprocess.PIPE`；`:401–405` 仅在 `wait_for_file` 超时的分支里 `communicate()` 读取 stderr 拼进断言信息，而 socket 存在后连接失败的 `unix_rpc` 异常没有任何 try/except 包装去输出 `player_proc` 的 stderr 与 `poll()` 返回码。
- `tests/verify_e2e.py:349–350`：仅当环境存在 `WAYLAND_DISPLAY` 且未设 `QT_QPA_PLATFORM` 时硬设 `env["QT_QPA_PLATFORM"] = "wayland"`，不设 `QSG_RHI_BACKEND`，把 RHI 选择完全交给会强制 Vulkan 的默认值。
- `player/src/main.cpp`（全文 grep 无 `SIGTERM` / `sigaction` / `QSocketNotifier` 信号处理）：SIGTERM 走默认动作直接终止，跳过 `VerificationServer::~VerificationServer()`（`player/src/verify/VerificationServer.cpp:97–102` 的 `m_server.close()` 与 `QFile::remove` 只在优雅 Qt 事件循环退出时执行）。

**涉及模块**

`player`：`main.cpp`（RHI 后端选择、信号与退出生命周期）、`VerificationServer`（监听生命周期）；`tests`：`verify_e2e.py`；`ci`：`.github/workflows/ci.yml`（未将该测试纳入）。

**改进目标**

1. **自动且尊重用户选择的图形后端降级链**：用户显式指定 `software` 时严格尊重；未显式指定时先探测 Vulkan 物理设备可用性（或捕获 QRhi 初始化失败），无物理设备时自动回退 Desktop OpenGL，再失败回退 software，并以 OSD/日志明确告知当前后端，绝不直接 `abort`。
2. **优雅退出与 socket 生命周期闭环**：像 Hub 一样通过 `sigaction` + self-pipe/`QSocketNotifier` 处理 `SIGTERM`/`SIGINT` 调用 `QCoreApplication::quit()`，确保析构清理 verify socket；`VerificationServer` 的 socket 就绪应在窗口/RHI 初始化成功后再开放或提供 `ping` 探活。
3. **测试可移植与可诊断**：`verify_e2e.py` 支持在无 GPU 环境通过参数或自动检测启用 `QSG_RHI_BACKEND=opengl`（llvmpipe）/software，探活用真实连接或检查 `player_proc.poll() is None`；任何异常退出路径都在报告里附上 player stderr 尾部与退出码。

**可量化验收指标**

1. 在无任何 Vulkan ICD/物理设备（或 `VK_ICD_FILENAMES=/dev/null` 屏蔽 ICD）环境下，**裸运行** `./luma-cinema` 100% 进入主窗口且 `currentRoute` 正常可交互（连续测 5 次零崩溃）；`QSG_RHI_BACKEND=software ./luma-cinema` 启动时后端报告为 software，不初始化 Vulkan。
2. `python3 tests/verify_e2e.py`（允许在无 GPU 机器自动采用 OpenGL llvmpipe）在干净环境下 **9/9 阶段全部通过，退出码 0**。
3. 人为在测试中向 `player_proc` 发送 `SIGKILL`：测试脚本在 **≤ 3s** 内报出明确断言错误，输出中包含进程退出码（如 `-9` 或 `-6`）和最近 **50 行** stderr，不出现裸 `ConnectionRefusedError` 无上下文栈。
4. 向 `luma-cinema` 发送 `SIGTERM`：进程在 **3s** 内退出（rc=0 或约定优雅退出码），退出后 **1s 内** `lumacinema-verify.sock` 文件不存在（与 Hub 对齐）。

---

### `P0-03` `save_progress` 在 95% 或“距片尾 ≤2s”直接判已看并清零断点（短片 84.2% 即触发）

- **严重级别**：P0（静默破坏用户持久化断点与已看状态）
- **证据等级**：[已动态复现]（直接 RPC `history.save` 边界扫描 + 真实播放器播放到 95% 后落库检查 + SQLite 落库字段核对）
- **影响范围**：观看短片、预告片、MV、短视频、动画 PV 的用户；观看电影/剧集片尾字幕或片尾彩蛋（post-credits scene）的用户。一旦触发，用户被标记为“已看完”并从“未看完/继续观看”中剔除，下次续播从 0 开始。

**问题表现（实测数据）**

1. 直接调用生产 Hub RPC `history.save`（`completed=false` 明确传“未主动完结”）对 `duration = 1000s` 影片做边界测试（`/tmp/luma-audit/db_audit_results.json` 与 Round 2 `rpc_save_progress_bounds` 一致）：
   - `position = 940.0s`（94%）：落库 `[is_watched=0, resume_sec=940.0]`；
   - `position = 949.0s`（94.9%）：落库 `[is_watched=0, resume_sec=949.0]`；
   - **`position = 950.0s`（恰好 95.0%）：落库 `[is_watched=1, resume_sec=0.0]`**；
   - `position = 960.0s`（96%）：落库 `[is_watched=1, resume_sec=0.0]`（即 `db_audit` 的 `after_96pct_incomplete_flag_false: [1, 0.0, ...]`）。
2. **短片灾难性误伤**：12s 短片在 `position = 10.1s` 保存（观看进度仅 **84.17%**），因 `(12 - 10.1) = 1.9 <= 2.0` 满足尾差条件，实测落库 **`is_watched = 1, resume_sec = 0.0`**。同理 11s 短片在 9.05s（82.3%）即丢断点。实际上代码首段 `duration > 10.0` 意味着**只要片长大于 10s 且片长不超过约 42s（在 95% 前就先碰到 2s 尾差），断点都会在极早比例被清掉**（例如 15s 预告片看到 13s，进度 86.7% 即判已看；30s MV 看到 28s，93.3% 即判已看）。
3. **真实播放器链路复现**：在隔离 GUI 中实际播放 32.02s 视频至结尾附近触发保存，检查数据库行得 `[is_watched=1, resume_sec=0.0]`（`pos_at_save` 记录被夹到片尾，与服务端规则一致）。

**可能根因（精确到文件行号）**

- `hub/src/db/mod.rs:1941–1950`：
  ```rust
  let finished = completed
      || (duration > 10.0 && (position >= duration * 0.95 || (duration - position) <= 2.0));
  let stored_pos = if finished
      || (duration > 10.0 && (position >= duration * 0.98 || (duration - position) <= 2.0))
  { 0.0 } else { position.max(0.0) };
  ```
  - `finished` 条件把 `completed=false` 的周期性自动保存也强制当成“已看”处理。
  - `0.95` 固定比例对长片过于激进：一部 150 分钟电影的最后 7.5 分钟（含大量片尾彩蛋时段）全部被一刀切为“已看完”。
  - `(duration - position) <= 2.0` 绝对秒数对短片是灾难（短片占比可低至 80% 即触发）。
  - `:1944–1945` 第二个分支里的 `duration * 0.98 || (duration - position) <= 2.0` 是**永不可达的死条件**（前序 `finished` 已覆盖 `0.95` 和 `<=2.0`），说明这段阈值逻辑缺乏单测梳理。
- `hub/src/db/mod.rs:1956–1960`：SQL 直接 `SET resume_sec = ?2, ... is_watched = CASE WHEN ?6 = 1 THEN 1 ELSE is_watched END` 一次性把已清 0 的 `resume_sec` 与 `is_watched=1` 持久化。
- 客户端放大：`player/qml/views/HistoryView.qml:18–25`（`isItemFinished` 中 `it.isWatched` 直接为 true）与 `:326–330`（`onClicked` 续播位置为 `histCard.finished ? 0 : resumeSec`）使被误标的项目彻底无法从原断点继续；`HubClient.cpp:319–346` 本地 `patchLibraryProgressInPlace` 的阈值与服务端一致，因此本地缓存会立即同步变成“已看完”。

**涉及模块**

`hub`：`db/mod.rs` `save_progress`（断点与已看状态核心写入口）、相关 DB 单测；`player`：`HubClient`（`saveProgress` / `patchLibraryProgressInPlace`）、`HistoryView` / `LibraryView` 续播判断。

**改进目标**

- 严格区分 **`completed`（用户主动点“看完/跳至片尾完成”或播放器 EOF 信号显式标记完成）** 与 **周期性 `progressSnapshot` 断点续播保存**：
  - 周期性自动保存**永远不应仅因到达 95% 就把 `is_watched` 强制置 1**；只有 mpv 真实 EOF（`playbackFinished` 信号）或用户显式“标为已看”才置 `is_watched=1`。
  - `resume_sec` 清零仅当**真实 EOF**或明确的相对阈值（如比例 ≥97% **且** 尾差 ≤ 内容合理的动态窗口，建议短片比例与尾差同时满足且仅清 `resume_sec`、不篡改 `is_watched` 或提高阈值）满足时执行；对 `duration < 60s` 的短片采用更严格的比例阈值（如 ≥98%），绝不能因 `<=2s` 在 80% 清断点。
  - 手动“标为已看”与“标为未看”已有独立 RPC（`toggle_watched` / `set_watched_batch`），不要让进度自动保存越俎代庖。

**可量化验收指标**

1. 新增 Rust 单测参数矩阵（`completed=false`）：对 `duration ∈ {11, 15, 30, 120, 1500, 7200}s`，在进度比例 `{50%, 80%, 85%, 90%, 94%, 95%, 96%}` 位置保存，`is_watched` **必须保持 0** 且 `resume_sec == position`（除非比例达到新规定的明确高阈值且经产品确认，验收时禁止低于 95% 清零）。
2. `completed=false` 时在 `duration - position <= 2.0` 但进度比例 < 98% 的短片（如 12s 播到 10.1s）：`is_watched == 0` 且 `resume_sec` 原值保留。
3. 真实 EOF 信号（`playbackFinished`，`completed=true`）触发后：`resume_sec == 0.0` 且 `is_watched == 1`。
4. 播放一部带 5 分钟片尾字幕（总长 2h，播至 115 分钟 = 95.83%）暂停退出，重启播放器并从历史点击“继续”：从 **115 分钟（±2s）** 处恢复，且该片仍在“未看完”列表中。

---

## 3. P1 高严重度问题（12 项）

### `P1-01` 英文片名中段子串搜索服务端召回为 0，前端本地回退仅限前 2,000 条且海报墙无回退

- **严重级别**：P1
- **证据等级**：[已动态复现]（受控 6,000 条与 50,000 条库 RPC 对照 + SQLite FTS/LIKE 精确对照）
- **影响范围**：所有用拉丁字母输入片名片段进行搜索的用户（英文片库尤其致命，混合片名同样受影响）。

**问题表现（实测数据）**

1. 在受控 6,000 条影片库中（包含 1,000 条 `Interstellar XXXX` 等标题）直接调用 `library.list`（Round 4 `server_rpc_checks`）：

   | 查询词 `query` | 服务端 `library.list` 返回 `total` | 全库 SQLite `title LIKE '%q%'` 真实匹配数 | 服务端所用 `media_fts MATCH '"q"*'` 命中数 |
   |---|---|---|---|
   | `"ar"` | **0** | **1,002** | 0 |
   | `"ste"` | **0** | **1,000** | 0 |
   | `"nter"` | **0** | **1,000** | 0 |

   `"Interstellar"` 中包含子串 `"ar"`、`"ste"`、`"nter"`，但它们位于单词 `interstellar` 的中段而非开头，服务端 FTS 词首前缀匹配全部漏掉，返回 `total: 0`。
2. 在 50,000 条库上复测 `"ar"`：服务端 `library.list` 返回 `total = 0`，而全库 `title LIKE '%ar%'` 有 **10,000** 条匹配。
3. 前端表现分裂：
   - 下拉框 `SearchDropdown` 在 `Hub.searchResults` 为空时回退到本地 `Hub.allLibraryItems` 扫描，但 `allLibraryItems` 长度被钉死在 **2,000**（实测 `allLibLen=2000` vs `libraryTotal=6003` / `50,003` / `50,000`），排在 2,000 之后的影片本地回退也搜不到。
   - 海报墙过滤走的是 `Main.qml:870` 更新 `win.activeSearchQuery` → `Hub.refreshLibrary(q, ...)` 请求服务端 `library.list`（返回 0 条），**海报墙没有任何本地回退**。因此用户在输入 `"nter"` 时，下拉可能靠 2,000 条小目录翻出几条，而海报墙直接空白；一旦结果第 2,001 条之外则两边皆无。

**可能根因（精确到文件行号）**

- `hub/src/db/mod.rs:728–730`：主检索表 `media_fts` 分词器是 **`tokenize='unicode61'`**（无 `prefix=` 之外的子串能力，词元边界为单词）；而 `trigram` 子串索引 `media_fts_trigram`（`:765–766`）虽然存在，却只对非 ASCII 查询启用。
- `hub/src/db/mod.rs:1582–1585`：把查询按非字母数字切词后拼成 `"{w}"*` **词首前缀**表达式（`"nter"*` 只匹配 `nter...` 开头的词元，不匹配 `interstellar`）。
- `hub/src/db/mod.rs:1595–1600`：`use_trigram` 条件写死 `!q.is_ascii()` —— 纯 ASCII 查询永远不查 `media_fts_trigram` 子串索引。
- `hub/src/db/mod.rs:1738–1745`：FTS 0 命中后的 `LIKE` 回退条件为 `!q.is_ascii() || q.chars().any(|c| !c.is_alphanumeric() && !c.is_whitespace())` —— **纯 ASCII 字母数字组成的词（如 `"ar"`、`"nter"`）被显式排除在回退之外**！注释写着“mid-word or punctuated query”，代码却漏掉了英文词中段的纯字母情形。
- `player/src/ipc/HubClient.cpp:1596–1602`：`searchLibraryFts` 调用 `library.list`，`ok == false` 时也把 `m_searchResults` 置为空数组，UI 无法区分“真无结果”与“查询失败”。
- `player/src/ipc/HubClientLibrary.cpp:13–14`：`refreshCatalog()` 固定只拉 `limit: 2000, summary: true`；`player/qml/components/SearchDropdown.qml:48–64`：`matchedMedia` 本地回退只循环 `catalog = Hub.allLibraryItems`（上限 2,000）。
- `player/qml/Main.qml:866–875`：`onSearchSubmitted` 直接把 `q` 设入 `win.activeSearchQuery` 并 `Hub.refreshLibrary(q, ...)`，海报墙完全信任服务端 0 结果。

**涉及模块**

`hub`：`db/mod.rs`（`build_media_query` 检索策略与回退条件）；`player`：`HubClient`（`searchLibraryFts`、`refreshCatalog`）、`SearchDropdown`、`ProgressiveTopBar`、`Main.qml`。

**改进目标**

- 利用项目**已经建好的 `media_fts_trigram` 索引**服务拉丁子串检索（trigram 对 ≥3 字符任意子串都有效，包括 `"nter"`、`"ste"`），并针对 1–2 字符短查询提供带受控 LIKE 回退或前缀+片段组合策略，去掉 `!q.is_ascii()` 对回退的错误一刀切。
- 统一“下拉联想”与“海报墙过滤”的查询语义与数据源；本地回退不能默默截断到 2,000 条造成“搜得到/搜不到看运气”。

**可量化验收指标**

1. 在上述 6,000 条测试库上调用 `library.list`：`"ar"` 返回 `total >= 1002`（覆盖全部 `LIKE` 匹配且分页不重复），`"ste"`、`"nter"` 各返回对应全部 1,000 条 `"Interstellar"`（分页游标遍历后总数一致）。
2. 50,000 条库上 ≥3 字符拉丁子串查询 p95 **≤ 15 ms**（走 trigram 索引而非全表扫描；用 SQLite `EXPLAIN QUERY PLAN` 断言走 FTS 虚拟表索引而非 `SCAN m` 全表）。
3. 1–2 字符查询在 50,000 条库上服务端 p95 **≤ 40 ms**（可用有界/异步策略），下拉与海报墙在相同 `query` 下首屏命中的前 12 部影片**完全一致**，不存在“下拉有结果而海报墙显示 0”的分裂。

---

### `P1-02` 搜索双防抖双通道并发触发，键入一个 12 字母单词产生 35 次 RPC 与约 7.61–7.71 MiB 流量

- **严重级别**：P1
- **证据等级**：[已动态复现]（Round 1 50,000 库与 Round 4B 6,000 库两轮独立真实键事件键入复现 + MITM 全量请求参数记录）
- **影响范围**：每次用户在顶部搜索框打字；在慢 NAS、大库、多客户端共享 Hub 时直接挤占连接与 DB 资源。

**问题表现（实测数据）**

以真人打字节奏（每字符间隔 **0.19 s**）向聚焦的顶部搜索框逐字发送真实 `QKeyEvent` 文本事件输入 `"Interstellar"`（12 个字符）：

| 指标 | Round 1（50,000 条库） | Round 4B（6,000 条库） |
|---|---|---|
| 观测窗口内总 RPC 请求数 | **35** | **35** |
| 其中 `library.list` 次数 | **24** | **24** |
| 其中 `dialogue.search` 次数 | **11** | **11** |
| 响应字节合计 | **7.609 MiB** | **7.7062 MiB**（8,079,888 B `library.list` + 616 B `dialogue.search`） |

Round 4B 记录的 24 个 `library.list` 请求参数**逐一精确命中**（无遗漏无多余）：
- 12 个：`{"limit": 12, "query": "<前缀>"}` —— 对应 `"I"`, `"In"`, `"Int"`, …, `"Interstellar"` 共 12 个前缀，**全部未传 `summary` 字段**（服务端默认 `summary=false`，返回完整 29 字段全量 `MediaItem` 含完整 `overview`、演员表、导演等）；
- 12 个：`{"asc": false, "filter": "all", "limit": 300, "query": "<前缀>", "sort": "recent", "summary": true}` —— 同样 12 个前缀**每个字都把海报墙首页按 300 条重查一遍**并重置模型；
- 11 个 `dialogue.search`：从第 2 个字符 `"In"` 开始（`q.length >= 2`）每个前缀发一次，窗口为 4.58s（含 2s 等待在途沉降）内发出 **35 次 RPC**，即每按一键平均产生近 **3 次 RPC**。
- 附带发现：`library.list` 单字 `"I"` 的下拉 `limit:12` 也会执行一次服务端查询；输入过程中前 11 个请求大概率在结果返回前就已过期，但由于客户端在回调里才校验 `seq`（见 `P2-02`），**所有过期响应仍被完整接收、反序列化 JSON 并转成 `QVariantMap`**。

**可能根因（精确到文件行号）**

- `player/qml/components/ProgressiveTopBar.qml:77–80`：`searchDebounce`（`interval: 160`）触发时发射 `bar.searchSubmitted(searchInput.text)`。
- `player/qml/components/ProgressiveTopBar.qml:345–349`：输入框 `onTextChanged` 同时做两件事：`bar.searchText = text`（立即同步给下拉）和 `searchDebounce.restart()`。
- `player/qml/components/ProgressiveTopBar.qml:402–405`：`SearchDropdown { query: bar.searchText }` —— 下拉组件的 `query` **直接绑定未经防抖的 `bar.searchText`**。
- `player/qml/components/SearchDropdown.qml:22–36`：独立的 `dialogueDebounce`（`interval: 150`）触发时调用 `Hub.searchLibraryFts(q, 12)` 和（`q.length >= 2` 时）`Hub.searchDialogue(q, 10)`。因为 150 ms < 160 ms 且两个计时器互相独立，慢于 150ms 的每次击键都会**同时触发两条防抖链**。
- `player/qml/components/SearchDropdown.qml:38–41`：`onQueryChanged` 每次都 `dialogueDebounce.restart()`；`:149` 在可见性/其他路径变化时还会再次 restart（`:149` 附近 `onOpenChanged` 逻辑也调用了 `dialogueDebounce.restart()`）。
- `player/qml/Main.qml:866–876`：`onSearchSubmitted` 在 `library` 路由上调用 `Hub.refreshLibrary(q, ...)`，或直接在其他路由上把 `win.currentRoute` 改成 `"library"`（触发 `syncRouteData` 拉一堆无关数据）。
- `player/src/ipc/HubClient.cpp:1596–1599`：`searchLibraryFts` 组装参数时只放了 `query` 和 `limit`（1–100），**漏传 `summary: true`**；服务端 `hub/src/api/mod.rs:349–352` `summary` 默认 `unwrap_or(false)`，返回完整 `MediaItem`（24 字段 summary 都没有，直接 29 字段 + 完整演员/职员/overview）。
- `player/src/ipc/HubClient.cpp:1254–1275`：`searchDialogue` 在 `q.size() >= 2` 时就发 `dialogue.search`（5s 超时），不做字符类型区分（2 个英文字母也发）。

**涉及模块**

`player`：`ProgressiveTopBar`、`SearchDropdown`、`Main.qml`、`HubClient`（`searchLibraryFts` / `searchDialogue` / `refreshLibrary`）；下游放大至 `hub` `api/mod.rs` 与 `db/mod.rs`（含 `dialogue.search` 的 LIKE 路径）。

**改进目标**

- **统一单一防抖入口**：顶部搜索输入只保留一个防抖源（建议 220–300 ms），下拉联想与海报墙过滤显式区分职责：
  - 下拉联想仅请求轻量摘要（`limit: 12, summary: true`），绝不为 12 条建议拉 29 字段全量对象；下拉联想与海报墙不重复拉取同一关键词的列表（或下拉直接复用当前海报墙首屏模型做本地切片）。
  - 下拉框不要在 `q.length == 2` 的纯拉丁输入时就急迫触发重资源 `dialogue.search`（至少拉丁字符阈值 ≥3 或 ≥4 字符，或下拉仅在用户主动切到“台词检索”/点击该分组时才查台词）。
- 输入期间旧请求可取消/丢弃前解析（利用每连接请求流序号或在响应头/前缀解析后快速丢弃 stale id），并取消窗口卸载时的冗余重启。

**可量化验收指标**

1. 以 0.19 s/字符键入 `"Interstellar"`（12 字符），从首键到停止输入后 1s 的总窗口内：
   - 下拉 `library.list` 请求次数 **≤ 3 次**（单次防抖且仅在停顿足够时触发），且**每一个 `library.list` 请求都携带 `summary: true`**；
   - 海报墙 `library.list` 请求次数：**若仅做下拉预览不自动重刷整面海报墙，则输入期间为 0**（Enter 或明确确认后才刷海报墙）；若产品要求海报墙实时联动，总 `library.list` 请求 ≤ **4 次**；
   - 整个键入过程总 RPC 数 **≤ 8 次**（对比当前 35 次，下降 ≥ 75%），总响应字节 **≤ 1.5 MiB**（下降 ≥ 80%，对比当前 ~7.7 MiB）。
2. 任意 2 个连续键入间隔 > 150 ms 时不应因 150 ms 与 160 ms 双计时器叠加而双倍触发；同一关键词在 500 ms 内绝不发出 2 次相同的 `library.list` 参数组合。

---

### `P1-03` 台词搜索 2 字与 FTS 0 命中回退全表 `LIKE` 挤垮读池与心跳；RPC 信号量顺序缺陷与 2 线程 Tokio 同步序列化放大故障

- **严重级别**：P1（多用户/索引大时上升为 P0 级服务不可用风险）
- **证据等级**：[已动态复现]（100 万字幕库基准、4 客户端持续压测、独立受控 HTTP 慢请求信号量实验）+ [代码确认]（与 UI 键入链路及 Tokio 运行时的叠加机制）
- **影响范围**：建有字幕台词索引（Dialogue Jump）的片库；所有共享同一 Hub 的并发客户端（桌面端、MCP AI 工具、Web/脚本客户端）。普通用户在搜索框每输入 2 个字母（如 `"In"`）就在后台触发一次字幕全表扫描，不仅拖累别人也拖慢自己。

**问题表现（实测数据）**

1. **单次查询延迟（100 万条 `subtitle_cues` 真实 SQLite 库，`/tmp/luma-audit/dialogue_bench_results.json`）**：

   | 用例 | 查询词 | 路径 | 命中数 | p50 延迟 | p95 延迟 |
   |---|---|---|---|---|---|
   | `3char_fts_hit` | `"needlephrase88"` | trigram FTS MATCH | 10 | **0.658 ms** | 1.87 ms |
   | `2char_cjk_no_fts` | `"爱情"` | 绕过 FTS → LIKE | 10 | **103.43 ms** | 120.78 ms |
   | `2char_cjk_zero_hit` | `"月光"` | 绕过 FTS → LIKE | 0 | **104.69 ms** | 113.91 ms |
   | `3char_cjk_fts_zero_then_like` | `"月亮船"` | FTS 0 命中 → 穿透回退 LIKE | 0 | **100.81 ms** | 104.49 ms |
   | `4char_cjk_zero` | `"海边放映"` | FTS 0 命中 → 穿透回退 LIKE | 0 | **99.22 ms** | 104.17 ms |

   非 FTS 路径比 trigram FTS 慢约 **157 倍**，而且即便 4 个汉字（`"海边放映"`）没有标点问题，只要 FTS 没查到就立刻再全表 `LIKE` 扫一遍（白白多花一份约 100ms 的 IO/CPU）。

2. **持续并发负载对全局 Hub 的连带杀伤（4 客户端持续 3s 压测，`dialogue_sustained_results.json`）**：
   - Hub 进程 CPU 占用达 **3.847 个 CPU 核等效值**（纯 100 万行 `LIKE` 字符串匹配烧 CPU）。
   - 旁路正常请求被严重拖慢：`library.list` p95 从 **7.13 ms → 120.09 ms**（max **234.11 ms**，超 50ms 占比 10.3%）；`history.list` p95 从 **8.74 ms → 123.08 ms**（max **230.57 ms**）。12 个并发 0 命中 `dialogue.search` 下 `library.list` p95 更达 **154.92 ms**（`dialogue_bench_results.json`）。

3. **RPC 信号量许可“跨锁持有阻塞”实验（`rpc_sem_v2_results.json`）**：

   | 场景 | A 连接管线请求数 | 慢任务在途数 | 新连接 `hub.ping` 延迟 | 后果 |
   |---|---|---|---|---|
   | 对照组（A 发 8 请求） | 8 | 31 运行 | **0.49 ms** | 健康 |
   | 测试组（A 发 9 请求，第 9 个卡在许可等待） | **9** | 31 运行 | **3,734.72 ms** | 超客户端 `ping()` 的 **3,000 ms** 超时 |
   | 慢源拉长组（服务端慢延迟 6s） | 9 | 31 运行（6s 慢） | **5,731.14 ms** | 超客户端 5s 超时阈值 |

   单连接仅比每连接限额（8）多 1 个请求，就能把一个健康的 `hub.ping` 从 **0.49 ms 拖到 3.73s**，这是后续 `P1-04`“假在线”被真实触发的直接诱因。

**可能根因（精确到文件行号）**

- **SQL 检索策略缺陷**（`hub/src/db/mod.rs`）：
  - `:2619–2638`：`let fts_query_opt = if self.has_trigram_fts && q.chars().count() >= 3 { ... } else { None }` —— `<3` 字符直接放弃 FTS。实际上 **SQLite FTS5 `trigram` 分词器本身也支持 2 字符匹配**（会走索引或有限扫描，远快于 `LIKE '%...%'` 的朴素扫描；且可使用 FTS5 的短语/高亮能力优化），即便不走 FTS 也不应对 100 万行裸扫。
  - `:2662–2666`：`let out: Vec<DialogueHit> = rows.collect()?; if !out.is_empty() { return Ok(out); }` —— FTS 查询返回 0 行时**无条件穿透到下面的 `LIKE`**，连英文 3–4 字母缩写/生造词也不放过。
  - `:2668–2681`：`WHERE c.text LIKE ?1 ESCAPE '\' LIMIT ?2` 在 `subtitle_cues c` 上做无索引全表 `SCAN`。当 0 命中或匹配出现在末尾时扫完百万行才停；`LEFT JOIN media_items m` 也对大量扫描行执行外连接查找。查询有 `self.lock_reader()`（`:2617`）但 `lock_reader` 的 4 个只读连接各自带互斥锁，32 个 `spawn_blocking` 任务会排在这 4 把锁上并同时吃满 32 个全局 RPC 许可。
- **RPC 并发许可顺序错误**（`hub/src/api/mod.rs`）：
  - `:103` `rpc_sem = Arc::new(Semaphore::new(32))`（全局）；`:132` `conn_sem = Arc::new(Semaphore::new(8))`（每连接）。
  - `:160–165`：在 **reader 读取循环体内**先 `rpc_sem.acquire_owned().await` 再 `conn_sem.acquire_owned().await`：
    1. **许可顺序倒置且循环内阻塞**：第 1–8 个请求已把 `conn_sem` 拿满并 spawn 出去，第 9 行请求读到后先拿到了全局 `rpc_sem`（32 中的 1 个），然后**卡在 `conn_sem` 等待上，而第 9 个请求只有等前 8 个请求里某个完成后才轮到它**——这期间全局 32 许可被白白占住 1 个；更严重的是 reader 循环卡在第 163 行 await 上**不再从该 socket 读取后续请求**。
    2. 4 个并发客户端各自挂满 8 个慢查询（`4×8 = 32`）即可耗尽全局 32 许可，此后第 5 个连接的 `hub.ping` 在 `:160` 被阻塞，直到任一慢 SQL 完成（若慢 SQL 超过 3s 客户端就直接判 ping 超时）。健康检查 `hub.ping` 与重 `LIKE`/`library.list` 完全共用同一个无优先级的 32 许可池，没有任何健康检查保留配额。
- **Tokio 运行时仅有 2 个工作线程且同步做大 JSON 序列化**：
  - `hub/src/main.rs:142`：`#[tokio::main(flavor = "multi_thread", worker_threads = 2)]`。全部 socket accept、定时器、网络读写、`ping` 响应和所有异步任务调度都跑在这 **2 个 OS 线程**上。
  - `hub/src/api/mod.rs:173–182`：虽然 DB 查询部分放在 `tokio::task::spawn_blocking` 里，但 `dispatch_rpc` 返回的是巨型 `serde_json::Value`，**`:175` `serde_json::to_string(&resp)` 在 `tokio::spawn` 的 async 任务体内同步执行（非 `spawn_blocking`）**。序列化一份 1.1 MB `history.list` 或 4.4 MB `favorites.list`、乃至 23 MB（`limit=0`）的大对象会**独占一个 Tokio worker 线程数毫秒到几十毫秒**，两个线程同时做大 JSON 序列化时整个 Hub 的 socket 读、写、心跳超时定时器全部停顿。

**涉及模块**

`hub`：`db/mod.rs`（`search_dialogue` 及 reader 池调度）、`api/mod.rs`（信号量结构、writer 序列化、`dispatch_rpc`）、`main.rs`（Tokio runtime 配置）；上游触发方：`player` `SearchDropdown.qml` / `HubClient::searchDialogue`。

**改进目标**

1. **消灭无保护全表 `LIKE` 与无条件穿透回退**：
   - 对 trigram FTS 测试并启用其对 2 字符查询的检索能力，或对 2 字中文查询采用专门的双字索引/前缀索引；
   - LIKE 回退必须满足严格白名单条件（如非 ASCII 且 FTS 分词器本身不适合的中段场景），**绝不因 FTS 正常返回 0 条就再跑一次全表 LIKE**（FTS 0 结果就是真实的“无匹配”，回退 LIKE 应只在分词无法表达该词形时启用）；
   - 对确需执行的慢查询使用独立有界信号量（如 `slow_query_sem(2)`，限制最多同时跑 2 个 LIKE/全表扫任务），与正常列表查询的许可池隔离，并给 `LIKE` 查询加 SQLite `progress_handler` 时限/指令预算中断。
2. **重构 RPC 并发控制，消除“持 A 等 B”与 reader 停读**：
   - 绝不在 reader 循环内**先拿全局许可再拿连接许可并同步 await**；reader 只做有界读入与按连接队列分发（每连接独立有界 mpsc 队列 + 一个公平的全局 worker 调度器或按连接轮转额度），信号量在**工作协程内部**先拿 `conn_sem`（每连接并发上限）再尝试带优先级获取全局 `rpc_sem`（或用单个公平 Semaphore 配合 per-connection 配额检查，不存在第二把必须等待的锁）。
   - 为 `hub.ping` / `cache.stats` 等轻量健康检查设置**独立的保留许可或不受 `rpc_sem` 约束的快速通道**（`hub.ping` 只是内存状态读取，完全不需要消耗 32 个重型查询许可之一）。
3. **保护 Tokio worker 线程**：`worker_threads` 调至与 CPU 相适应的合理值（如 `min(4, available_parallelism)` 以上，或默认物理线程数），并把所有体积超过阈值（如 64 KiB）的 `serde_json::to_string` 放进 `tokio::task::spawn_blocking` 执行（或流式写入）。

**可量化验收指标**

1. 100 万字幕库基准：2 字中文查询、0 命中 3/4 字查询的 `dialogue.search` **p95 ≤ 20 ms**（当前 100–120 ms，至少提升 5 倍；若受 FTS 词长限制必须走 LIKE，则触发频率与并发被严格限制在后台不影响 p95）。
2. 4 客户端持续 60s 混合压测（50% 2 字中文 `dialogue.search` + 50% `library.list` / `history.list`）期间：
   - `library.list` p95 ≤ **15 ms**（对比当前压测 120.09 ms，降低 ≥ 85%），`history.list` p95 ≤ **20 ms**；
   - `hub.ping` p99 **≤ 5 ms**、max **≤ 15 ms**（当前 max 225.52 ms）；
   - Hub 进程 CPU 峰值不超过 **2.0 个核等效值**（当前 3.85 核）。
3. 单连接 9 个慢请求在途、另起新连接连发 100 次 `hub.ping`：p95 **≤ 5 ms**、max **≤ 20 ms**（当前 **3,734.72 ms**，下降 99% 以上）；慢源 6s 场景下 `hub.ping` p99 **≤ 20 ms**（当前 **5,731.14 ms**）。
4. 单个客户端发送 `library.list limit=0`（约 23 MB 响应）时，另一连接的 `hub.ping` p99 **≤ 20 ms**，不发生心跳超时。

---

### `P1-04` `HubClient` 重连“假在线”死锁、重连双 `hub.ping`、状态字段互相矛盾且陈旧数据无限期滞留

- **严重级别**：P1
- **证据等级**：[已动态复现]（MITM 代理制造断连 + 服务端数据变更恢复后 13s 连续采样与请求抓包 + 手动 `ping()` 恢复对照）
- **影响范围**：`luma-hub` 进程重启、机器休眠唤醒、Hub 过载导致 `hub.ping` 超时（如 `P1-03` 实测 3.73s 超 3s 超时）后的每一次重连。用户界面看似连着 Hub，实际库内容、设置、历史、收藏全部停留在断连前旧版本，且永远不会自动同步。

**问题表现（实测数据）**

Round 2 Phase 2（`live_gui_r2_results.json` → `phase2_reconnect_desync`）：
1. 初始连接正常，客户端读到 `auditCanary = "before"`。
2. MITM 代理切断当前 Hub 连接，同时测试脚本直接往真实 Hub 写入新设置 `auditCanary = "after"`（直接向真实 Hub 查询确认 `{"ok": true, "settings": {"auditCanary": "after"}}`）。
3. 客户端自动重连后，连续观测约 **13 秒**：
   - `Hub.connected` 为 `true` 的时间占窗口 **90.9%**（短暂 `false` 后从约 1s 起一直到结束全部采样均为 `conn: true`，尾段 8.4s–12s 全部 12 个采样 `conn: True`）；
   - 但客户端 `Hub.settings.auditCanary` **始终是 `"before"`**，一次都没变成 `"after"`；
   - 抓包显示这 13s 内总共只发出了 **2 个 `hub.ping` 请求**（同一连接 `cid:2`、请求 `id:18` 与 `id:19`、时间戳**完全相同** `dt_ms = 974.5 ms`），**之后再无任何 `hub.ping`**（`t > 7s` 后请求数为 **0**，非 ping 请求总数为 **0**）——即 `refreshAll()` **从未执行**，也没有后台心跳去补救；
   - 同时客户端暴露的状态字符串 `Hub.statusMessage` 停在 **`"独立模式（luma-hub 未连接）"`**，与 `Hub.connected == true` 在属性层面自相矛盾。
4. 手动调用一次 `ping()`：立即成功并触发 `refreshAll()`，客户端 `canary` 马上变为 **`"after"`**，`connected` 保持 `"true"`——证明客户端只是**卡死在没有任何唤醒机制的状态**，而不是 Hub 或网络仍有问题。
5. 在 Round 1 启动 MITM 抓包中也观测到同一 `cid` 在相隔 **0.07 ms** 内连续发出 `id:114` 与 `id:115` 两个 `hub.ping`，双 ping 现象稳定存在。

**可能根因（精确到文件行号）**

全部位于 `player/src/ipc/HubClient.cpp`（配合 `HubClient.hpp`）：

- **乐观置在线且停掉重连保障**（`:158–167` `onSocketConnected`）：
  - `:162` `if (m_reconnectTimer) m_reconnectTimer->stop()`：底层 Unix socket 一 connect 成功，立刻把重连定时器停掉。
  - `:163` `setConnectedState(true)`：在**尚未验证 Hub 应用层 RPC 可用**之前就乐观把 `m_connected` 置为 `true`。
  - 后果：`scheduleReconnect()`（`:113–117`）第一行 `if (!m_reconnectTimer || m_connected || m_reconnectTimer->isActive()) return;` —— 因为 `m_connected` 已经是 `true`，后续任何重连调度请求都会被它直接拒绝。
- **同毫秒双 `hub.ping`**：
  - 断连期间发起的 `ping()` 等请求通过 `callRpcAsync`（`:279` `m_writeQueue.append(reqId)`）进入写队列并触发 `ensureSocket()` 发起连接。
  - socket 连上后 `:164 flushPendingWrites()` 把队列里排队的 `hub.ping` 立即写出（如 `id=18`）；紧接着 `:165–167` `if (reconnected) ping()` 又显式发起**第二个** `hub.ping`（`id=19`）。两个 ping 在同一个毫秒内发往同一 Hub（`m_reconnectTimer` 的 lambda `:58–61` 只在 `!m_connected` 时触发，连上后已被 `:162` 停止，因此双 ping 的主因是队列里积压的 ping 与 `:166` 显式 ping 叠加）。
- **`ping()` 只处理成功、无失败恢复且无后台心跳**（`:348–360`）：
  - `callRpcAsync("hub.ping", {}, 3000, ...)`（超时仅 **3s**）回调中只有 `if (ok) { ...; refreshAll(); }`（`:350–358`），**完全没有 `else` 分支**。
  - 两个并发 ping 在 Hub 繁忙/`rpc_sem` 饥饿下双双超时（单次 >3s）后：定时器停了、`m_connected` 是 `true`、`scheduleReconnect` 拒绝执行、`refreshAll()` 没跑、`m_statusMessage` 没人更新。
- **状态字段与定时器职责脱节**：
  - `setConnectedState`（`:119–129`）只在 `if (!m_connected)` 分支设置 `m_statusMessage = "独立模式（luma-hub 未连接）"`（`:124–127`），在 `connected=true` 时**不清除旧文案**；只有 `ping()` 成功（`:351`）才把文案改成 `"luma-hub %1 · %2 部影片"`。于是两个 ping 失败后 `m_connected == true` 而 `m_statusMessage` 残留“未连接”。
  - 全文没有任何定期后台心跳定时器（连接建立后没有任何周期 `hub.ping`）。
- **UI 与路由受假 `connected` 误导**：
  - `SettingsView.qml:1204–1205` 用 `Hub.connected` 决定显示绿色徽标与文案 `Hub.connected ? "● MCP 运行中" : "● Hub 离线"`：假在线时设置页会亮绿灯显示运行中。
  - `Main.qml:39` `syncRouteData` 开头 `if (!Hub.connected) return`：假在线时该保护形同虚设，切路由仍会向已经卡死的陈旧状态发起刷新请求，而这些请求超时后同样静默丢弃（`if (ok)` 无 `else`）。

**涉及模块**

`player`：`HubClient`（连接状态机、心跳与重连）、`SettingsView.qml`（连接状态徽标）、`Main.qml`（`syncRouteData` 门控）。触发环境：`hub` `api/mod.rs` 全局许可饥饿导致 ping 超时。

**改进目标**

- 建立**明确的三态连接状态机**：`Disconnected`（未连接）→ `TransportConnecting`（底层 socket 已连，正在验证应用层 `hub.ping`）→ `Ready`（应用层 `hub.ping` 成功且 `refreshAll` 已调度）。对 QML 暴露的“可用在线”`connected`（或新增 `ready` 并让 UI 绑定 `ready`）只在进入 `Ready` 后才为 `true`。
- **消除重复 ping**：重连后只发 1 个探测 `hub.ping`（清掉写队列里旧的重复 `hub.ping` 或合并相同幂等只读请求）。
- **失败闭环与兜底心跳**：任何一次探测 `ping` 失败/超时，都不得停留在“socket 连着但数据没刷”的僵尸态：若超时说明 Hub 无响应或连接假死，应 `m_sock->abort()` 触发断开重连并 `scheduleReconnect()`；同时引入低频后台看门狗心跳（如每 15–30s 一次 `hub.ping`），保证即使偶发超时也有自愈机会（看门狗超时超过阈值则判定连接失效重连）。
- `m_statusMessage` 在每次状态切换时同步更新，与 `connected` 保持一致。

**可量化验收指标**

1. 自动化回归测试（MITM 切断 socket 同时修改 Hub 端一个设置值，并在客户端重连后的首个 `ping` 中注入超时或 `ok=false`）：
   - 客户端必须在 **≤ 10s**（目标 ≤ 5s）内自动恢复并拉到新设置值（canary 从 `"before"` 自动变为 `"after"`，全程无需用户手动点刷新或手动 `ping()`）；
   - 恢复后 `Hub.connected == true` 且 `Hub.statusMessage` 以 `"luma-hub "` 开头（不得再残留“未连接”字样）。
2. 每次 socket 连接/重连建立后的前 2s 内，`hub.ping` 请求数恰好为 **1**（抓包断言同窗口最多 1 个探测 ping）。
3. Hub 挂起 20s（不响应 `ping`）但保持 socket 打开时：客户端在 **≤ 8s**（探测超时 + 关闭判定）内将在线状态切换为离线/重连中，`SettingsView` 不再显示绿色“运行中”；Hub 恢复后 10s 内自动回到 `Ready` 并刷新全量数据。
4. 稳态连接下空闲 5 分钟，看门狗心跳带来的额外流量平均 **≤ 1 个 `hub.ping` / 30s**（不引入秒级唤醒耗电）。

---

### `P1-05` 播放中按 `Ctrl+K` 立即切换路由到片库并自动暂停视频

- **严重级别**：P1
- **证据等级**：[已动态复现]（Round 1 与 Round 4B 两轮独立真实 `Ctrl+K` 键事件复现 + 状态采样 + 屏幕截图）
- **影响范围**：所有在观影过程中想搜索下一部影片、找某句台词或搜片名的用户。

**问题表现（实测数据）**

- Round 4B 实测：播放 1080p 视频处于正常播放态（`route: "player"`, `paused: false`, `pos = 1.55s`），向窗口发送 `Ctrl+K` 一次后（间隔 1s 采样）：
  - `win.currentRoute` 变为 **`"library"`**；
  - `Player.paused` 变为 **`true`**（播放被强制暂停）；
  - 顶部搜索下拉打开（`topBarShell.searchDropOpen = true`），搜索输入框获得焦点（`isEditingText: true`）。
- 截图 `/tmp/luma-audit/r4b/shots/r4b_ctrlk_on_player_1798451314537.png` 直观展示了结果：原本的全屏影院播放界面瞬间消失，画面变成海报墙（顶部标签“放映厅”高亮），影片画面被缩小塞到右下角迷你播放器里，显示 **`暂停中 · 00:01 / 01:00`**。用户只是按了一个搜索快捷键，连搜索词都还没打，电影就被打断退出了。

**可能根因（精确到文件行号）**

- `player/qml/Main.qml:458–465`（HEAD 行号）：
  ```qml
  Shortcut {
      sequence: "Ctrl+K"
      enabled: !win.anyModalOpen
      onActivated: {
          if (win.currentRoute === "player") win.currentRoute = "library"   // :462 主动把播放路由切走！
          topBarShell.focusSearchInput()
      }
  }
  ```
- `player/qml/Main.qml:61–65`：`onCurrentRouteChanged` 里有“离开 `player` 自动暂停非音频媒体”的逻辑：
  `if (currentRoute !== "player" && Player.hasMedia && !Player.paused && !Player.directHdrActive && !Player.isAudioOnly) { Player.setPaused(true) }`。
  这条离页暂停规则本身是为了防止后台有声播放视频打扰用户（合理设计，且明确放行了音频与 Direct HDR），但与 `Ctrl+K` 强制改路由叠加后，直接把“开始搜索”升级成了“停止观影并退出播放页”。
- 深层原因：搜索浮层（`ProgressiveTopBar` 及其 `SearchDropdown`，`z: 30` / 下拉内部 `z: 65`）在 `player` 路由下并非不可见——`ProgressiveTopBar` 在播放路由有自动隐藏/独立悬浮顶栏逻辑，开发者当时为图省事直接在 `Ctrl+K` 里切到 `library` 路由复用片库顶栏搜索，而没有让搜索组件跨路由以浮层形式覆盖在 `playerView` 上方。

**涉及模块**

`player`：`Main.qml`（全局快捷键路由逻辑、路由切换自动暂停）、`ProgressiveTopBar`、`SearchDropdown`、`PlayerView`（播放器内搜索唤起体验）。

**改进目标**

- 搜索是**覆盖层行为**，不应是**导航行为**。在 `player` 路由按 `Ctrl+K` 时：
  - 保持 `win.currentRoute === "player"` 与 `Player.paused` 原状态（**绝不自动暂停播放**，或提供用户可选的“搜索时自动暂停”开关默认关闭）；
  - 以高层级浮层（高于 `PlayerView` 的 `z: 20` 控制层、并同步处理 `anyModalOpen` 或专用 `searchOverlayOpen` 快捷键门控）在当前播放画面顶部弹出搜索输入框与下拉结果。
- 只有当用户真正选中了一个非当前播放的影片并确认播放、或明确点击“查看全部结果进入片库”时，才切换路由；台词跳转（Dialogue Jump）若目标就是当前影片，应直接 `Player.seekAbsolute(hit.start_sec)` 原地跳转，不打断播放流。

**可量化验收指标**

1. 在 `player` 路由播放视频（`paused=false`）时按 `Ctrl+K`：按完后 `win.currentRoute === "player"`、`Player.paused === false`（视频位置继续推进），搜索输入框在 **100 ms** 内获得键盘焦点，搜索下拉完整显示在画面之上且不被视频覆盖、也不被控制栏遮挡。
2. 在搜索框输入关键词后按 `Escape`：一次关闭搜索浮层并将焦点交还 `PlayerView`，`win.currentRoute` 仍为 `"player"`，全程 `Player.paused` 未被意外改变。
3. 对当前正在播放影片的某句台词执行“台词瞬移”结果跳转：播放器在 **500 ms** 内 seek 到目标台词时间（±1s），路由保持 `"player"`。

---

### `P1-06` 隐藏 `PlayerView`（`opacity:0`、`visible:true`）内黑胶动画与 PipeWire 30Hz 频谱监测流在片库页后台持续空转

- **严重级别**：P1（功耗、续航、风扇噪音与后台资源浪费）
- **证据等级**：[已动态复现]（对象有效可见性/属性采样、PipeWire 节点与连接抓取、线程级 CPU 4s 采样与暂停对照、`reducedMotion` 对照）
- **影响范围**：用 LumaCinema 作为背景音乐播放器、同时切到片库/票夹/设置等页面浏览的所有用户。笔记本电池续航下降、CPU 封装功耗与风扇噪音在纯后台听歌时异常升高。

**问题表现（实测数据）**

1. **不可见视图仍在全速运转动画与音频分析**：
   - 在 `library` 路由播放纯音频音乐（MP3/FLAC）时（Round 4 Section C `M3` 与 Round 2 Phase 5 双重验证）：
     - `Player.route` 不在 `player`（`route: "library"`），但 `MusicStage` 本地 `localVisible = true`、沿父链累乘的**有效不透明度 `effOpacity = 0`**（完全被藏起来或透明不可见），`spinning = true`、`wantSpectrum = true`。
     - PipeWire 图中存在专用电平/频谱采集节点 **`lumacinema-spectrum-monitor`**（`media.name: "LumaCinema Audio Meter"`、`node.passive: true`），并且有 **2 条链路**从 `LumaCinema` 输出节点连入该监测节点，后台持续进行音频采样与 FFT/电平推送。
2. **CPU 消耗几乎全部来自“看不见的 UI”而非音频播放**（Round 4 `M3` 干净静态片库下 4s 采样，`/tmp/luma-audit/r4/r4_results.json`）：

   | 线程组 | CPU 占用（以 1 个 CPU 核 = 100% 计） | 职责 |
   |---|---|---|
   | `QSGRenderThread` | **19.98%** | 场景图渲染（不可见的旋转黑胶/频谱子树仍在驱动帧循环） |
   | `luma-cinema`（GUI 主线程） | **8.49%** | 场景图节点更新、绑定求值与 meter 信号分发 |
   | `WaylandEventThr` | **8.49%** | 约 60fps 的 `wl_surface` 帧提交/buffer 交换事件 |
   | `data-loop.0`（PipeWire 实时音频流） | **1.00%** | 真实音频输出链路 |
   | `core`（mpv 核心） | **0.50%** | 播放核心 |
   | `demux`（解封装） | **0.25%** | 真实音乐解封装 |
   | **全进程合计** | **40.71%** | 其中真实音频相关部分合计 **不足 2%**，**超过 90% 的 CPU 花在了隐藏 UI 动画与窗口帧提交上** |

   - 对照组（`M4`，同一音频按暂停、停留在同一 `library` 路由）：进程总 CPU 立刻从 **40.71% 骤降到 1.25%**（`QSGRenderThread` 19.98% → **0.0%**，主线程 8.49% → **0.25%**，`WaylandEventThr` 8.49% → **0.0%**）。证明这约 39% 的 CPU 不是音乐播放必须的成本，纯粹是隐藏视图动画空转。
3. **关闭频谱开关也止不住黑胶旋转，且频谱状态可被 QML 反向覆盖**（Round 2 Phase 5 对照，此轮片库还叠加了 Hero 玻璃背景/海报元素重绘与 llvmpipe 32 线程软件光栅）：
   - `phaseA_default`（默认状态，`spectrumActive=true`）：`spinning=true, wantSpectrum=true`，整进程 CPU **884.76%（单核标度，即 8.85 个核等效）**。
   - `phaseB_spec_off_only`（手动仅把 `PipeWire.spectrumActive` 设为 `false`）：`specActive` 保持 `false`，但 `MusicStage` **`spinning` 依然为 `true`、`wantSpectrum` 依然为 `true`**，整进程 CPU 没有下降反而为 **909.57%（9.10 核等效）**。
   - `phaseC_also_reduced_motion`（进一步设置 `Theme.reducedMotion = true`）：`spinning` 变为 `false`，整进程 CPU 立刻从 909.57% 降至 **169.92%（1.70 核等效）**（下降 **81.3%**；单看 `QSGRenderThread` 线程自身从 **0.589 核（58.92%）** 降至 **0.089 核（8.9%）**）。这直接证明黑胶旋转等常驻动画是持续驱动场景图脏标记与软件光栅重绘的最大元凶之一（与 `M3` 干净静态片库下的非光栅线程测量互为补充，不互相矛盾）。
   - 用户手动关闭频谱后，`wantSpectrum` 并未同步变为 `false`，`onWantSpectrumChanged` / `Component.onCompleted` 逻辑仍会在下次可见性重建时把 `PipeWire.setSpectrumActive(true)` 调回去。

**可能根因（精确到文件行号）**

- `player/qml/Main.qml:578–589`（HEAD 行号）`PlayerView` 实例：
  ```qml
  PlayerView {
      id: playerView
      z: win.currentRoute === "player" ? 20 : 0
      opacity: win.currentRoute === "player" ? 1.0 : 0.0   // :582 只改透明度！
      scale: win.currentRoute === "player" ? 1.0 : (Theme.reducedMotion ? 1.0 : 0.985)
      enabled: win.currentRoute === "player"               // :589 只禁用鼠标/键盘输入，不禁动画！
      // 全段没有 visible: win.currentRoute === "player"
  }
  ```
  - 在 Qt Quick 中，`opacity: 0` **不会停止子项动画计时器、不会从场景图剔除子树绘制流程，也不阻止窗口因为动画脏标记而不断请求下一帧**；`enabled: false` 只关闭输入事件分发。保活 `PlayerView` 避免重挂载 `MpvVideoItem` 本身是正确取舍（避免切回播放黑屏），但必须让保活状态下的**装饰性动画和 meter 流停止**。
- `player/qml/player/MusicStage.qml:10–12`：
  - `readonly property bool windowActive: stage.Window.active` —— 切到片库页时主窗口依然是活动窗口，`windowActive` 为 `true`。
  - `readonly property bool spinning: visible && windowActive && Player.hasMedia && !Player.paused && !Player.eofReached && !Theme.reducedMotion`（`:11`）—— 这里的 `visible` 是 `MusicStage` **自身的局部属性**（为 `true`），而不是考虑父链透明度/路由后的有效可见性，也没判断 `win.currentRoute` 或 `playerView` 是否处于前台。
  - `readonly property bool wantSpectrum: visible && windowActive && Player.hasMedia && !Player.paused && !Player.eofReached`（`:12`）—— 同样不判断用户是否已主动关闭频谱（没纳入用户偏好开关），也不判断 `MusicStage` 当前是否可见于屏幕。
- `player/qml/player/MusicStage.qml:14–21`：`onWantSpectrumChanged` 和 `Component.onCompleted` 直接调 `PipeWire.setSpectrumActive(wantSpectrum / true)`，覆盖外部手动关闭状态。
- `player/qml/player/MusicStage.qml:160–166`：`discSpinAnim`（旋转动画）`running: stage.visible && stage.windowActive && !Theme.reducedMotion`，`paused: discSpinAnim.running && !stage.spinning` —— 只要 `spinning` 为 true 就每帧推进旋转角度并标记场景树脏。
- `player/src/audio/PipeWireController.cpp:485–487, 651–675`：`m_meterTimer` 33ms 间隔（约 30 Hz）虽然正确地在 `spectrumActive == false` 时停止（C++ 层 gating 写得没问题），但由于 QML 层在隐藏页一直保持 `wantSpectrum = true`，导致 C++ 的 33ms meter 定时器、FFT 计算与 PipeWire monitor 流在不可见时一直运行。

**涉及模块**

`player`：`Main.qml`（`PlayerView` 可见性策略）、`MusicStage.qml`（`spinning`/`wantSpectrum` 条件与 `discSpinAnim`）、`PlayerView.qml`（是否暴露 `isForeground` 属性传给子组件）、`PipeWireController`（频谱用户偏好持久化与路由门控）。

**改进目标**

- 给 `PlayerView` 引入显式的 `foreground: win.currentRoute === "player"`（或 `stageActive`）属性并沿组件树下传给 `MusicStage`、`StatsOverlay` 和所有持续型动画/meter 消费者；或者当 `PlayerView` 的透明度过渡动画结束且 `currentRoute !== "player"` 时将 `visible` 设为 `false`（保留 Loader/实例存活、不销毁 `MpvVideoItem` 渲染上下文，仅让场景图跳过不可见子树的绘制和可见性绑定）。
  - 注意：若保留 `opacity` 过渡动画，切离 `player` 时应立即停掉 `MusicStage` 的持续旋转与频谱（用 `foreground` 属性即时门控动画，不必等 280ms 过渡结束），视觉过渡只作用于静态画面淡出，最干净。
- `MusicStage` 的 `wantSpectrum` 增加“用户频谱开关偏好”与 `foreground` 条件：只有用户在设置中开启了频谱（或默认开启但用户未手动关）**且当前播放页处于前台**时才为 `true`；手动关闭后 `wantSpectrum` 与持久化偏好同步，绝不被组件重建覆盖。

**可量化验收指标**

1. 播放纯音频音乐并切到 `library` 路由（窗口保持 active 非最小化、视频未暂停）静置 5s 后：
   - `MusicStage` 的 `spinning == false`，`discSpinAnim.running == false`（或 `paused == true`），`wantSpectrum == false`；
   - `PipeWire.spectrumActive == false`，33ms `m_meterTimer` 处于停止状态，`pw-dump` / `pw-cli` 中不存在正在运行的 `lumacinema-spectrum-monitor` 活动流链路（切回 `player` 后应在 300ms 内自动恢复）；
   - 4s 窗口内进程总 CPU（单核等效）**≤ 5%**（当前 40.71%，对齐暂停基线 ~1.25% + 少量解码开销），`QSGRenderThread` CPU **≤ 1%**，`WaylandEventThr` **≤ 0.5%**。
2. 切回 `player` 路由：音乐仍在无缝播放（不重新 `loadMedia`、播放进度无跳变），`spinning` 与频谱在 **300 ms** 内恢复为 `true`。
3. 用户在设置中手动关闭频谱后播放音乐并来回切换路由 5 次：`spectrumActive` 始终保持用户选择的 `false`（切回播放页也不会被 `onWantSpectrumChanged` 强行打开）。
4. `opacity: 0` 隐藏 `PlayerView` 期间，除必要后台播放逻辑外无任何 QML `Animation` 处于 `running=true`（可通过场景对象树扫描所有 `Animation` 子类断言 `running=false`）。

---

### `P1-07` 进度保存回读放大（每次 `history.save` 拉 500 条全字段历史）+ Direct HDR 无暂停门控 1Hz 保存（暂停亦触发，约 3.72 GiB/h）

- **严重级别**：P1
- **证据等级**：[已动态复现]（Direct HDR `positionSynced` 链路在暂停态 10s MITM 全量计数与字节测量；普通音频播放 16s 窗口测量；`positionSynced` 信号源与 `HubClient` 回调代码核对）
- **影响范围**：Direct HDR 观影用户（极其严重：暂停挂机也在以约 1 MiB/s 的速度读写库并拉全量历史）；所有长时间播放普通视频/音乐的用户（每 5s 一次 1 MiB 级全量历史拉取，空耗 SQLite 读锁、JSON 序列化 CPU 与 GUI 解析开销）。

**问题表现（实测数据）**

1. **Direct HDR 暂停态 1Hz 狂刷保存与历史拉取**（Round 2 `phase3_progress_and_amplification.direct_hdr_1hz_progress_snapshot_10s_paused`）：
   - 条件：`Player.paused = true`（已确认处于暂停态）、Direct HDR 遥测同步链路活跃。
   - 10 秒窗口内 MITM 抓包实测：
     - `history.save` RPC 请求 **10 次**（严格 1 Hz）；
     - `history.list` RPC 请求 **10 次**（每次 `history.save` 成功回调都附带触发一次全量历史拉取）；
     - 响应字节合计 **10.5798 MiB**（其中 `history.list` 响应就占 **10.579 MiB**）。
   - 折算长期挂机功耗/IO 成本：暂停 1 小时仅这一项后台行为就会产生 **约 3.72 GiB（约 4.0 GB）的响应数据传输与反序列化**，外加 3,600 次 SQLite `UPDATE` 写事务（含 WAL 日志刷盘）和 3,600 次全量历史 SQL 查询（各拉 500 行 × 29 字段）。若在播放中（非暂停）Direct HDR 也是 1 Hz 频率，同样把原本设计为 5s 一次的保存频率放大了 **5 倍**。

2. **普通音频正常播放也存在 5 秒一次的无谓全量历史拉取**（Round 2 `phase5.audio_5s_progress_timer_16s_window`）：
   - 正常播放音频（走常规 5s `m_progressTimer` 路径）的观测窗口内：`history.save` **3 次**、`history.list` **3 次**，响应字节合计 **3.1692 MiB**（`history.list` 响应合计 **3,322,904 B**，平均 **1,107,635 B ≈ 1.06 MiB/次**）。
   - 折算：**约 12.7 MiB/min（约 0.74 GiB/h）** 的持续下行响应解析流量，仅仅为了更新一个进度值。

**可能根因（精确到文件行号）**

存在**两条独立路径**叠加到同一个进度保存放大器上：

- **路径 A（Direct HDR 1Hz 无暂停门控旁路）**：
  1. `player/src/backend/DirectHdrLauncher.cpp:72–74`：外层控制器维护 `m_pollTimer`（`interval = 1000` ms），每秒调用 `pollStateAsync` 查询外部 mpv IPC 状态。
  2. `player/src/backend/DirectHdrLauncher.cpp:658–661`：每次轮询只要读到了位置（`if (gotPos)`）就执行 `emit positionSynced(posVal, false)` —— **不判断外部 mpv 当前是否处于暂停状态**（暂停时位置虽然不动，照样每秒 emit 一次 `positionSynced`）。
  3. `player/src/backend/MpvPlayerController.cpp:205–206, 225–226`：连接 `positionSynced` 的 lambda 更新 `m_position` 后，`:225` 仅检查 `if (hasMedia() && m_duration > 1.0 && !m_isLiveStream)` 就发射 `progressSnapshot(...)` —— **缺少 `!m_paused` 条件**！对比同一文件 `:131–138` 常规 `m_progressTimer`（`setInterval(5000)`）的 lambda 明确写了 `if (hasMedia() && !m_directHdrActive && !m_paused && ...)`，并且 `syncTimers()`（`:463–472`）还会在暂停时停掉 `m_progressTimer`。也就是说开发者精心在常规路径做了“5s 一次、暂停不发、Direct HDR 不走”的保护，结果被 `positionSynced` 这条 1Hz 旁路**完全架空**。
  4. `player/src/main.cpp:254–257`：`QObject::connect(&player, &MpvPlayerController::progressSnapshot, &hub, ...)` 每次信号都调用 `hub.saveProgress(path, title, pos, dur, sourceId)`，不检查位置自上次保存以来是否真的变化。
- **路径 B（每次 `saveProgress` 成功都全量回读 500 条历史）**：
  1. `player/src/ipc/HubClient.cpp:378–401`：`saveProgress` 发 `history.save`（`:388`），成功回调 `:390` 调用 `patchLibraryProgressInPlace(...)`（这个原地局部更新已经够用了），**`:391` 紧接着又无条件调用 `refreshHistory()`**。
  2. `player/src/ipc/HubClient.cpp:403–411`：`refreshHistory()` 发 `history.list` 参数 `{}`（`:405`）→ 服务端 `hub/src/api/mod.rs:572` 默认 `limit = 500` → 拉取 500 条 × **29 个字段**（含 `overview`、`actors`、`director`、`studio`、`genres` 等重字段），单次响应实测 **1.05–1.18 MB**（在 `db_audit_results.json` 600–1800 字节简介夹具下为 `1,182,137 B`）。拉到后 `:407` 把 `m_historyItems` 整个换成新列表并 `emit historyChanged()`，迫使所有依赖 `Hub.historyItems` 的 QML 绑定重新计算。
  3. 无论当前页面是不是“播放记录”页都会拉；即使用户 3 小时不看历史页，这每小时 720 次全量 500 条拉取也照跑不误。

**涉及模块**

`player`：`DirectHdrLauncher`（轮询遥测信号）、`MpvPlayerController`（`positionSynced` 处理与 `progressSnapshot` 发射条件）、`main.cpp`（`progressSnapshot` → `saveProgress` 连接）、`HubClient`（`saveProgress` 回调与 `refreshHistory`）；`hub`：`db/mod.rs` `save_progress` 与 `list_history_paged`。

**改进目标**

1. **同位置去重 + 暂停抑制**：`progressSnapshot` 发射或 `HubClient::saveProgress` 入口维护“上次成功提交的 `(path, position)`”：若距上次成功保存**位置变化 < 1.0s 且非暂停瞬间/非 EOF/非切集**，直接跳过 RPC（暂停时位置冻结，重复保存纯写库无意义）；暂停恢复播放后的第一次周期保存正常执行。
2. **修复 Direct HDR 门控**：`MpvPlayerController` 的 `positionSynced` 处理只在 `!m_paused` 且距上次快照 ≥ 5s（与 `m_progressTimer` 一致的 5s 节奏，用时间戳节流而非每个轮询信号都发）时发射 `progressSnapshot`；`positionSynced` 每秒更新 UI 进度条文本没问题（`positionChanged` 可保留按需或按位置变化发射，位置没变不必每秒 emit），但**持久化保存**必须是“5s 节流 + 位置实际变化 + 非暂停”。
3. **去掉 `saveProgress` 后的 `refreshHistory()` 全量回读**：
   - `m_historyItems` 里若已存在该 `path` 对应项，在客户端原地更新该项的 `resumeSec`/`progress`/`isWatched` 并仅对对应行发 model/字段通知（与 `patchLibraryProgressInPlace` 同理），无该项时不必每次拉全量历史；
   - 历史页 `history` 自身进入时按需拉一次（且改为轻量字段），用户在历史页查看时若收到后台自动保存，原地更新该行而**不重置其浏览位置/排序闪烁**。

**可量化验收指标**

1. Direct HDR 暂停状态下静置 **60s**：`history.save` 请求数 = **0**（暂停恢复或退出时的单次终态 flush 除外，测试窗口内纯暂停零写入），`history.list` 请求数 = **0**。
2. Direct HDR 正常播放 60s：`history.save` 请求次数在 **11–13 次**（约 5s 一次，不再 1Hz）；普通本地视频播放 60s：`history.save` ≤ **13 次**。
3. 在上述播放/听歌 60s 窗口内，因进度自动保存触发的 `history.list` 请求数 = **0**（用户停留在非历史页时），因此 60s 内进度上报总网络响应字节 **< 20 KiB**（当前同等 60s 在 Direct HDR 下为 ~63.5 MiB，减少 **99.97%**）。
4. 自动保存进行 10 分钟后回到“播放记录”页，刚播放过影片的进度值与实际播放位置误差 **≤ 5s**（原地更新生效），且历史列表顺序不因后台 5s 周期保存而反复跳动刷屏。

---

### `P1-08` 空格键在聚焦按钮上双重派发（按钮动作与全局暂停切换同时执行）；抽屉打开时全局播放快捷键未屏蔽

- **严重级别**：P1
- **证据等级**：[已动态复现]（Round 4C 稳定暂停态下精确时间线采样 Space/Return 对照；Round 4B 抽屉内 Down/Up 音量实测；`anyModalOpen`/`playerShortcutsReady` 状态直接读取）
- **影响范围**：使用键盘 Tab 焦点、遥控器方向键/确认键、无障碍辅助技术操作播放器控制栏和抽屉的用户。每次对按钮按空格都会产生“双重副作用”，破坏播放节奏。

**问题表现（实测数据）**

1. **`Space` 键双重触发（Round 4C，`/tmp/luma-audit/r4c/r4c_results.json`）**：
   - **用例 A：聚焦“字幕与双语样式”按钮（`subtitles`）**
     - 注入前确保 `Player.paused == true` 已稳定 0.6s，调用按钮 `forceActiveFocus()` 并验证 `win.activeFocusItem === b` 为 `true`（焦点 100% 确认在按钮上）。
     - 发送**一次** `Space`：
       - `t = 2 ms`：`Player.paused` 已变为 **`false`**（全局暂停切换立即生效）；
       - 随后 `playerView.activeDrawer` 变为 **`"subtitle"`**（按钮的 `toggleSubDrawer()` 也执行了）；
       - 位置轨迹：`0 → 0.033 → 0.083 → 0.167 → 0.317 → 0.617 → 1.017 → 1.517s` —— 字幕抽屉打开的同时，**影片在抽屉背后自行恢复播放并持续走动**。
   - **用例 B：聚焦“后退 10 秒”按钮（`back10`）**
     - 注入前 `paused = true, pos = 22.067` 已稳定。
     - 发送一次 `Space`：`t=2ms` 时 `paused` 变为 `false`；`t=69ms` 时 `pos` 跳到 **`8.383`**（`seekRelative(-10)` 也执行了）并继续从 `8.467 → 8.9 → 9.8` 播放前进。按一次空格，既 seek 了又取消了暂停。
2. **对照组证明问题特属于 `Space` 与全局 Shortcut 冲突，而非按钮本身坏了**：
   - 同样聚焦 `back10`、稳定 `paused=true, pos=9.8`，改发 `Return`：`paused` **始终保持 `true`**，`pos` 正确跳至 `0`（`9.8 - 10 = -0.2` 被夹到 0）——按钮点击和 seek 逻辑本身完全正常。
3. **抽屉打开时快捷键门控形同虚设（Round 4B `b2_drawer_*`）**：
   - 打开 `queue` 抽屉后实测状态：`activeDrawer: "queue"`, `win.anyModalOpen: false`, `win.playerShortcutsReady: true`。
   - 焦点放在抽屉内部一个真实 `IconButton` 上（`win.activeFocusItem === o` 验证通过，坐标在右侧抽屉区域内 `cx=1170, cy=592`）：
     - 按 `Down`：主播放器音量从 **`50` 变为 `45`**（触发全局音量减小 5）；
     - 按 `Up`：音量从 `45` 变回 `50`；
     - 由于同一 `playerShortcutsReady` 门控，`Left`/`Right`（`Main.qml:483–484`）同样会触发 `Player.seekRelative(∓seekStepSec)`（测试当时位置为 0 故 Left 被夹住未显示位移，但门控布尔值 `ready=true` 已确认放行）；
     - 附带正向确认：按 `Escape` 后抽屉正常关闭（`activeDrawer` 变为 `""`），这部分行为是对的。

**可能根因（精确到文件行号）**

- `player/qml/components/IconButton.qml:30–32`：
  ```qml
  Keys.onReturnPressed: if (btn.enabled) btn.clicked()
  Keys.onEnterPressed: if (btn.enabled) btn.clicked()
  Keys.onSpacePressed: if (btn.enabled) btn.clicked()
  ```
  三个处理器都**没有接收 `event` 参数，也没有显式设置 `event.accepted = true`**；同时 `IconButton` 没禁用 Qt Quick 默认的按键冒泡/快捷键协调，与窗口级 `Shortcut` 并存时两者都会收到触发机会。
- `player/qml/Main.qml:479`（HEAD）：`Shortcut { sequence: "Space"; enabled: win.playerShortcutsReady; onActivated: { Player.togglePause(); playerView.pokeChrome() } }`。QML `Shortcut`（基于 `QShortcut`）与焦点项的 `Keys.onSpacePressed` 在同一按键分发过程中**先后各执行了一次**（`QShortcutMap` 的 shortcut 分发不会把原始按键从后续 `QQuickWindow` 的 `Keys` 投递中移除，反之亦然），造成单键双动作。
- `player/qml/Main.qml:94–104`（HEAD）门控集合不完整：
  - `anyModalOpen`（`:94–100`）只枚举了 `confirmDlg.open`、`win.forgeOpen`、`openUrlModal.open`、`ctxMenu.open`、片库/收藏的 `detailOpen`/`showcaseOpen`，**完全没有包含 `playerView.activeDrawer !== ""`、`playerView.showStatsOverlay`、`playerView.moreMenuOpen`（或 `PlayerView` 内对应更多菜单属性）、`topBarShell.searchDropOpen`**。
  - `playerShortcutsReady`（`:102–104`）=`win.currentRoute === "player" && !win.isEditingText && !win.anyModalOpen`。由于抽屉打开时 `isEditingText` 通常为 `false`（焦点在非文本按钮上）且 `anyModalOpen` 为 `false`，于是抽屉一开 `playerShortcutsReady` 反而为 `true`。

**涉及模块**

`player`：`Main.qml`（`Shortcut` 体系、`anyModalOpen` / `playerShortcutsReady` 门控定义）、`IconButton.qml`（`Keys` 事件处理）、`PlayerView.qml`（`activeDrawer` / `moreMenuOpen` / `showStatsOverlay` 等覆盖态暴露）、各 Drawer 组件（内部键盘导航期望）。

**改进目标**

1. **Space 单一所有者原则**：当 `win.activeFocusItem` 是可激活按钮（具有 `clicked` 信号/`AbstractButton` 语义或自定义 `IconButton` 标记属性，如 `property bool isIconButton: true`）且 `btn.enabled` 时，让按钮的 `Keys.onSpacePressed` 消费掉事件（显式声明 `Keys.onSpacePressed: function(event) { if (btn.enabled) { btn.clicked(); event.accepted = true } }`），并确保 `Main.qml` 的 `Space` Shortcut 通过 `enabled: win.playerShortcutsReady && !win.focusOnInteractiveButton` 或移除 `Shortcut` 改用 `Keys` 优先级明确的统一按键路由，绝不允许一次按键同时执行两个动作。`K` 键仍可保留为“任何焦点下的播放/暂停”快捷键（K 不与按钮冲突），这样键盘用户在按钮上按 Space 执行按钮、按 K 控制播放，符合成熟播放器惯例。
2. **抽屉打开时的快捷键隔离**：把 `playerView.activeDrawer !== ""`、更多菜单打开、统计浮层打开（交互态）纳入快捷键门控：抽屉内方向键（Left/Right/Up/Down）应当交给抽屉自身的列表滚动、滑块调节或控件导航使用，而不是去改变底层播放器音量和 seek；`Space` 在抽屉内也不应切换底层播放状态（或仅在没有聚焦按钮且产品明确要求时才允许，需明确统一规则）。保留 `Escape` 关闭当前最上层抽屉/菜单的行为（当前已正常）。

**可量化验收指标**

1. 稳定暂停态下聚焦底部每一个 `IconButton`（`prev`、`back10`、`fwd10`、`next`、`sparkles`、`subtitles`、`audio`、`more`、`fullscreen` 等）逐一按 `Space`：
   - 按钮对应动作恰好执行 **1 次**（抽屉开关/菜单弹出/seek 等符合该按钮定义）；
   - `Player.paused` **保持按下前的 `true` 不变**（误触发 `togglePause` 次数为 **0**）；对 `back10` 按钮 `pos` 变化仅为预期的 seek 偏移。
2. 聚焦任意底部按钮按 `K`：`Player.paused` 正常取反（保留便捷播放控制），不触发按钮自身动作。
3. 打开 `queue`、`subtitle`、`info`/`hdr` 等任意播放器抽屉后，焦点置于抽屉内部按钮上：读取 `playerShortcutsReady` 应反映抽屉拦截（或按 `Down`/`Up`/`Left`/`Right` 实测）：主播放器 `Player.volume` 与 `Player.position` 不发生全局快捷键导致的非预期跳变（抽屉自身控件如有滑块则按抽屉设计改变对应控件值）。
4. `Escape` 在打开抽屉/菜单时单次按下只关闭最顶层浮层；连续按 Escape 不会误触发路由跳转或意外退出应用。

---

### `P1-09` 历史删除失败假成功 Toast、幽灵撤销篡改未删除记录时间戳、正常撤销破坏时间顺序并双倍拉取历史

- **严重级别**：P1
- **证据等级**：[已动态复现]（真实鼠标点击卡片垃圾桶按钮与真实鼠标点击 Toast“撤销”按钮 + MITM 精确单次故障注入 `history.remove` 返回 `{ok:false}` + SQLite 落库前后对照 + 屏幕截图铁证）
- **影响范围**：使用“删除记录（可撤销）”管理观看历史的所有用户；在磁盘写满、数据库忙/锁定、Hub 重启瞬间等删除失败的场景下产生虚假成功提示和二次数据损坏；所有正常撤销操作都会污染历史时间线并产生数 MiB 额外流量。

**问题表现（实测数据）**

测试基于隔离 3,003 条历史库，目标卡片 `HistoryAuditTargetBeta`（删除前 `last_played_at` 为 12 天前 `2026-12-16 17:45:03`、`resume_sec=220.0`、`is_watched=0`，按时间排在历史第 **2** 位 `newer_count=1`）和 `HistoryAuditTargetAlpha`（10 天前 `2026-12-18 17:45:15`、`resume_sec=450.0`）。两次点击均为脚本计算的屏幕场景坐标真实鼠标 press/release（MITM 确认 `history.remove` 请求随之触发，`click_method="real_mouse"`）：

1. **正常删除 + 正常撤销（E1）**：
   - **点击垃圾桶后**：UI 立即弹出 Toast `"已移除「HistoryAuditTargetBeta」的观看记录"`（带“撤销”按钮，`toastError=false`）。删除窗口抓包：1 次 `history.remove`（响应 46 B）+ **1 次 `history.list`（响应 1,104,995 B ≈ 1.05 MiB）**。
     - 落库核对：`last_played_at` 变为 `null`，`resume_sec` 变为 `0.0`，`is_watched` 保持 `0`（删除不仅清了“出现记录”，还顺手抹了断点 `resume_sec`）；卡片从当前 `Hub.historyItems` 中消失（`in_client_history` 变为 0）。
   - **点击“撤销”后**：落库 `resume_sec` 恢复为 `220.0`，但 **`last_played_at` 变成 `2026-12-28 17:45:12`（今天的当前时刻）**，`newer_count` 从 `1` 变成 **`0`（全库第 1 名最新记录）**。
     - 撤销窗口抓包：共 **3 次 RPC、2.1077 MiB 响应流量**：`1 × history.save`（72 B 响应）+ **`2 × history.list`（2,210,012 B = 2.11 MiB）**——一次撤销触发了两次全量 500 条历史拉取。
     - 截图 `r4_a03` 可见撤销后的 `HistoryAuditTargetBeta` 被放到了最上方 **`今天`** 分桶标题下（时间戳显示 `2026-12-28 17:45:12`），而 12 天前的前史完全丢失。
2. **删除 RPC 失败（注入 `{ok:false, error:"injected failure"}`）→ 假成功 Toast（E2 上半段）**：
   - 通过 MITM 对 `Alpha` 这一次 `history.remove` 精确返回业务失败 `result: {"ok": false, "error": "injected failure"}`（Hub 正常收到并处理失败，故障事件日志记录了 `injected_ok_false`）。
   - 实测界面与数据状态：
     - **Toast 依然弹出 `"已移除「HistoryAuditTargetAlpha」的观看记录"`，`toastError: false`，并附带可点的“撤销”按钮**；
     - 但数据库里 `Alpha` 原封不动（`last_played_at` 仍是 `2026-12-18 17:45:15`，`resume_sec` 仍是 `450.0`），且**卡片依然赫然显示在列表第 2 行**（`in_client_history = 1`）。
     - 铁证截图 `/tmp/luma-audit/r4/shots/r4_a03_failed_delete_false_toast_1798451121330.png`：**屏幕上方列表里清清楚楚列着 `HistoryAuditTargetAlpha` 卡片，底部同时飘着“已移除「HistoryAuditTargetAlpha」的观看记录 [撤销]”的 Toast**。用户第一眼就能看到系统自相矛盾。
3. **在删除失败的情况下点击“撤销”→ 幽灵写入篡改未删除记录（E2 下半段）**：
   - 紧接着点击上述假成功 Toast 上的“撤销”：抓包发出 **`1 × history.save` + `2 × history.list`（共 2.1077 MiB 响应）** 共 3 个 RPC。
   - 落库核对：原本从未被删、10 天前时间戳的 `Alpha`，其 `last_played_at` 被覆写为 **`2026-12-28 17:45:24`（现在）**，`newer_count` 从 `1` 变为 **`0`（跃升至历史第 1 名）**。
   - 换言之：**一次“撤销删除”操作把一条根本没被删除的历史记录强行改写成了“刚刚看过”，永久篡改了它的历史时间戳**。

**可能根因（精确到文件行号）**

- **先斩后奏且永不认错的乐观 Toast**（`player/qml/Main.qml:741–753`，HEAD 行号）：
  ```qml
  onDeleteHistoryRequested: function(item) {
      ...
      var snapPos = item.resumeSec || 0
      ...
      Hub.removeHistory(snapPath)                        // :749 异步 RPC 发出
      win.showUndoToast("已移除「" + snapTitle + "」的观看记录", "撤销", function() {   // :750 不等结果立即弹“已移除”
          Hub.saveProgress(snapPath, snapTitle, snapPos, snapDur, snapSid, snapWatched) // :751 撤销复用 saveProgress
          Hub.refreshHistory()                          // :752 多调一次全量刷新
      })
  }
  ```
- **`showUndoToast` 固定把错误标记设为 false**（`Main.qml:115–122`：`:117` `toastError = false`）：该函数天生只表示成功，主逻辑又无条件调用它。
- **底层已把 `{ok:false}` 识别为失败，但 UI 层与 `removeHistory` 把失败信号彻底吞掉**（`player/src/ipc/HubClient.cpp:206–214`）：`onSocketReadyRead` 已经专门写了注释 *"Treat that as a failed operation so no caller shows a success toast or mutates local state on a rejected request"* 并在 `:209–212` 把业务 `ok:false` 正确转成 `ok = false` 传给回调——结果 QML 层**根本不进入回调就提前弹了成功 Toast**，而 `removeHistory` 回调又没把 `ok=false` 通过 `toastMessage` 信号转告 QML，开发者原本的防假成功设计在这一条链路上完全落空。
- **C++ 层删除既不乐观移除也不处理失败**（`player/src/ipc/HubClient.cpp:413–420`）：
  - `removeHistory` 发 `history.remove`，回调 `if (ok)` 里才做 `patchLibraryProgressInPlace` 和 `refreshHistory()`（`:415–418`），**没有 `else` 分支，也不通过 `toastMessage` 报错**（对比同文件 `:427` 的 `clearHistory` 在成功时还会发 `emit toastMessage("播放记录已清空", false)`，`removeHistory` 成功失败都不发任何信号通知 QML）。
  - 这造成一个最别扭的中间态：QML 说“已移除”，C++ 列表 `m_historyItems` 在 RPC 确认前**根本没移除**；成功后才靠全量拉取消失，失败就永远留着卡片却弹了“已移除”。
- **撤销复用“新播放进度保存”导致时间戳污染**：
  - `undo` 调 `Hub.saveProgress(...)` → `hub/src/db/mod.rs:1952` `let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string()`、`:1958` `last_played_at = ?4` —— SQL 层 `save_progress` 根本没有“恢复原时间戳”的参数，一写就写当前时间。
  - 单条删除 SQL `hub/src/db/mod.rs:2108–2115`（`remove_history_item`）：`UPDATE media_items SET last_played_at = NULL, resume_sec = 0.0 WHERE path = ?1` 把断点也清零了（UI tooltip 只写“删除记录（可撤销）”，没说会断掉进度）。
- **撤销双倍 `history.list` 的来源**：
  - 第一处：`Main.qml:752` undo 回调里显式 `Hub.refreshHistory()`；
  - 第二处：`HubClient.cpp:391` `saveProgress` 成功回调内部已经调用了一次 `refreshHistory()`。两处叠加 → 每次撤销都拉 **2 次** 500 条全字段历史（共约 **2.11–2.36 MiB** 响应字节）。而 `refreshHistory` 只按 `seq` 判断最新（`HubClient.cpp:404–408`），两个连续 `begin()` 发出的请求都会先发到服务端执行 SQL 并传回数据（第二个到达时第一个响应即使被 seq 丢弃也已完成传输与 JSON 解析）。

**涉及模块**

`player`：`Main.qml`（`onDeleteHistoryRequested` 与 `undoMa` Toast 逻辑）、`HubClient`（`removeHistory`、`saveProgress`、`refreshHistory` 及错误信号）；`hub`：`db/mod.rs`（`remove_history_item`、`save_progress`、历史恢复专用存储路径）、`api/mod.rs`（`history.remove`/`history.save` RPC 参数）。

**改进目标**

1. **服务端真恢复语义（事务性软删除或完整快照恢复）**：删除历史时不要物理抹掉 `resume_sec` 与 `last_played_at` 元数据再靠用户重放重建，而是提供专用的 `history.restore` RPC（或让 `history.remove` 支持软删除标记/服务端短时回收站 TTL 60s）：服务端记录被删除行的完整快照，撤销时按原 `(last_played_at, resume_sec, is_watched)` **原样恢复**且不产生新“当前时间”。若保留 `saveProgress` 路径，必须允许可选的 `lastPlayedAt` 覆盖字段，禁止覆盖原时间。
2. **C++ 负责单一事实与结果回调**：`removeHistory` 在本地做带快照的真实乐观移除（或等 RPC `ok` 后原地从 `m_historyItems` 移除，避免每次拉 500 条），把结果通过明确回调/信号（带 `ok` 和错误信息）反馈给 QML：
   - 成功：只弹普通成功撤销 Toast；撤销操作直接原地恢复该行到正确时间位置并 `emit historyChanged()`（**0 次或最多 1 次按需拉取**）；
   - 失败：回滚本地移除（或本来就不动列表），弹 **`toastError = true` 的错误提示**（如 `"删除失败：Hub 未响应，记录已保留"`），**绝不弹成功撤销 Toast，绝不提供无效撤销**。
3. 合并删除/保存触发的重复刷新（`saveProgress` 内部若已原地更新，外部不再额外调 `refreshHistory`）。

**可量化验收指标**

1. 正常删除→撤销集成测试（真实鼠标点击）：
   - 删除后 DB 该 `path` 不出现于 `last_played_at IS NOT NULL` 结果；撤销后 `last_played_at` **与原字符串完全相等（精确到秒）**、`resume_sec` 恢复原值（误差 0）、`is_watched` 恢复原值、历史排名（`ORDER BY last_played_at DESC`）回到原位置（`newer_count` 恢复删除前数值）、时间分桶标题不变（12 天前的记录撤销后仍在“更早”桶，不会跳到“今天”）。
2. 失败注入测试（对 `history.remove` 返回 `{"ok":false}` 或超时 5s）：
   - 屏幕**不出现**以“已移除”开头的 Toast，出现明确错误样式提示（`toastError == true` 或错误 Toast 通道）；
   - 数据库该行 `last_played_at` 与 `resume_sec` 完全不变，客户端 `Hub.historyItems` 仍包含该行；
   - 失败后用户无法点到任何指向该行的“撤销”按钮（或点击后服务端状态不发生任何写变化）。
3. RPC 流量指标：单次删除历史引发的 `history.list` 请求数 = **0**；单次撤销历史引发的 `history.list` 请求数 = **0**（纯本地与单行恢复），单条删除+撤销整个操作流的总响应字节 **≤ 10 KB**（对比当前仅删除+撤销的 `history.list` 部分就达 **3.31 MiB**，减少 **99.7%**）。
4. `Hub.removeHistory` 失败时客户端 100% 向用户发出可见错误通知（自动化断言覆盖 `ok=false`、连接断开、5s 超时三种失败模式）。

---

### `P1-10` 历史页仅本地过滤前 500 条却宣称“共 N 条”与“无匹配”，无服务端检索/分页与真实总数

- **严重级别**：P1
- **证据等级**：[已动态复现]（真实 QML `TextInput`（Accessible 名称“筛选播放记录”）聚焦输入 + SQLite 全库精确匹配数对照 + 界面文本提取与截图）
- **影响范围**：历史记录超过 500 条的用户（重度影音用户几个月即可破 500 条，50,000 条库中更是常态）；用户在历史页搜索早期看过的电影时会被误导为“自己从没看过这部片”。

**问题表现（实测数据）**

在隔离库中预置 **3,003** 条带 `last_played_at` 的历史记录（SQLite `COUNT(*)` 实测 3,003），并额外插入一条标题为 **`DeepNeedleXYZ`**、`last_played_at` 为 60 天前（远排在前 500 条之外）、`resume_sec = 300.0` 的历史记录（SQL 确认该记录存在于历史表中，计数 `db_deep_needle_count = 1`）。

Round 4B 实测：
1. 刚进入“播放记录”页：
   - 副标题显示 **`共 500 条记录，自动保存断点时间码`**（把“客户端只缓存的前 500 条”直接表述成全部历史总条数，DB 实际有 3,003 条，差了 6 倍）；
   - 列表 `ListView.count` 为 **501**（500 张卡片 + 1 个“更早”分桶 header），没有“加载更多历史”、没有分页、也没有“仅显示最近 500 条”的提示。
2. 在真实可见的筛选输入框（`TextInput`，`Accessible.name = "筛选播放记录"`，`win.activeFocusItem` 确认聚焦在该输入框上）输入 **`DeepNeedleXYZ`** 并等 0.8s：
   - `hv.searchFilter = "DeepNeedleXYZ"`、`hv.filteredItems.length = 0`、`Hub.historyItems.length = 500`；
   - 界面副标题变成 **`共 0 条记录，自动保存断点时间码`**；
   - 列表中央空态显示 **`当前筛选下无匹配记录`**，下方副文案显示 **`播放任意本地或远程影片后，将自动记录断点时间码。`**（仿佛用户从来没播放过任何影片）；
   - 截图 `/tmp/luma-audit/r4b/shots/r4b_h_deep_search_zero_despite_db_hit_1798451290874.png` 完整记录了这一“睁眼说瞎话”的场面。
3. 再改为输入 **`Interstellar`**：
   - `filteredItems.length = 84`，副标题变成 **`共 84 条记录，自动保存断点时间码`**；
   - 而对同一 SQLite 数据库执行只读查询 `SELECT COUNT(*) FROM media_items WHERE title LIKE 'Interstellar%' AND last_played_at IS NOT NULL` 返回精确结果 **`500`** —— 界面宣称“共 84 条”，实际有 **500 条**（漏掉 83.2%）。
4. 附带检索字段窄化：本地过滤只检查 `it.title`（`HistoryView.qml:50`），如果刮削后的 `title` 是中文译名（如“星际穿越”），用户即使在前 500 条里输入英文原名 `Interstellar` 或文件名关键字也搜不到。

**可能根因（精确到文件行号）**

- `player/src/ipc/HubClient.cpp:403–411`：`refreshHistory()` 请求 `history.list` 参数写死 `{}`（不带 `limit`、`offset`、`query`），并只把返回的 `items` 赋给 `m_historyItems`（客户端没有任何历史分页状态、`historyTotal` 或 `loadMoreHistory` 方法）。
- `hub/src/api/mod.rs:571–578`：`"history.list"` 分支 `params.get("limit").unwrap_or(500)`（默认 500）、读取 `offset` 后只返回 `json!({ "ok": true, "items": items })` —— **响应里连匹配总条数 `total` 和 `hasMore` 都不返回**（尽管 `library.list` 已经有完整的 `total`/`hasMore`/`nextCursor` 体系，历史接口没有复用这套成熟模式），且不接收服务端搜索 `query` 参数做全库筛选。
- `player/qml/views/HistoryView.qml:41–54`：`filteredItems` 只遍历 `Hub.historyItems`（最多 500 条）在 JS 里做 `statusFilter` 和 `title` 子串匹配，超出 500 条的记录对筛选器完全不存在。
- `player/qml/views/HistoryView.qml:88–89`：`subtitle: Hub.historyItems.length > 0 ? ("共 " + histView.filteredItems.length + " 条记录，自动保存断点时间码") : ...` —— 把**当前过滤后的局部数组长度**冠以“共 … 条记录”的全局总量措辞。
- `player/qml/views/HistoryView.qml:158, 163`：空态文案硬编码为 `"当前筛选下无匹配记录"` 和 `"播放任意本地或远程影片后，将自动记录断点时间码。"`，不区分“库真的为空”“前 500 条内没搜到但更早记录可能有”与“全库搜索确实无结果”。

**涉及模块**

`player`：`HistoryView.qml`、`HubClient`（历史分页/查询模型）；`hub`：`api/mod.rs`（`history.list` 参数与响应结构）、`db/mod.rs`（`list_history_paged` 增加过滤与 `COUNT(*)` 分页元数据）。

**改进目标**

- **历史检索与分页服务端化**：扩展 `history.list` 支持 `query`（匹配 `title` / `file_name` 等）、`statusFilter`（`all`/`watching`/`finished` 下推 SQL，与 `is_watched`/`resume_sec` 规则一致）和游标或 `offset` 分页，响应返回 `{ok, items, total, hasMore, nextCursor}`（沿用 `MediaCursor` 或 `(last_played_at DESC, id DESC)` 复合游标保证同秒多条记录翻页稳定）。
- **UI 数字与空态说真话**：
  - 未过滤且无更多未加载记录时可显示总条数；仅加载部分时显示 `"已加载 X / 共 Y 条记录"`；
  - 搜索时发起带防抖的服务端 `history.list(query=..., limit=...)`，只有服务端 `total == 0` 时才显示“无匹配的历史记录”，绝不在仅加载前 500 条时显示“共 0 条”或“你还没播放过影片”。

**可量化验收指标**

1. 在含 3,003 条历史（含 1 条 60 天前的 `DeepNeedleXYZ`）的库上，在历史页输入 `DeepNeedleXYZ` 并等待防抖与响应完成：
   - 列表出现 `DeepNeedleXYZ` 对应卡片（`filteredItems` 或服务端返回结果含该项）；
   - 界面绝不出现 `"共 0 条记录"`，不出现 `"当前筛选下无匹配记录"`；
   - 输入 1–2 字过滤时显示真实 `total`（如输入 `Interstellar` 时显示的总数为 **`500`** 而非 84）。
2. `history.list` 响应包含准确 `total` 与 `hasMore`；使用 `offset`/游标翻页遍历全部历史（带同秒插入的多条相同 `last_played_at` 记录）时**跨页重复行 = 0、遗漏行 = 0、最终覆盖总数 = DB 总数**。
3. 历史页滚动到底部能连续加载更多历史，至少可浏览至第 2,000 条记录（远超当前硬顶 500）；滚动浏览时卡片列表无整页闪烁。
4. 搜索英文原名/文件名与中文标题：`title` 为中文译名但 `file_name` 含 `Interstellar` 的历史项，搜索 `Interstellar` 能命中。

---

### `P1-11` 列表载荷 75%–76% 是无用 `overview`；启动拉取约 9.88 MiB；`limit=0` 产生 22.07 MiB 响应超客户端 16 MiB 上限自断 socket

- **严重级别**：P1
- **证据等级**：[已动态复现]（RPC 响应精确字节与字段测量、启动 MITM 抓包、payload 结构检查）+ [代码确认]（客户端 16 MiB 触发 `abort()` 阈值分支与服务端 `limit=0→10_000` 映射衔接）
- **影响范围**：大媒体库（1 万–10 万部）用户的启动速度、内存峰值、GUI 线程解析耗时与 Hub 带宽；任何通过 RPC/MCP 传入大 `limit` 或 `limit=0` 的客户端都可能直接把桌面端整条 Hub 连接干断。

**问题表现（实测数据）**

1. **`library.list` 的 `summary: true` 名不副实**（`/tmp/luma-audit/db_audit_results.json` 与 Round 4 双重实测）：
   - `MediaSummary` 结构体（`hub/src/db/mod.rs:62–93`）有 **24 个字段**（而完整 `MediaItem` 为 29 个字段），只去掉了 `actors`、`director`、`studio`、`genres`、`tmdbId`、`imdbId` 等少数字符串字段，**却把体积最大的 `overview`（剧情简介，动辄几百上千字）原封不动保留在 `:83–84`**！
   - 实测 `library.list {limit: 300}`：
     - `summary: true`：响应 **693,138 B**（50,000 库 1800B 简介夹具）/ **659,789 B**（6,000 库 600B 简介夹具）；
     - `summary: false`（完整 `MediaItem`）：**708,739 B** / **678,390 B**；
     - `summary: true` 仅节省 **2.2%–2.74%** 字节！
     - 单在 `summary: true` 的响应里，**`overview` 字段就占了 540,600 B / 693,138 B = 78.0%**（另一组 600B 简介夹具占 495,000 / 659,789 = **75.02%**）。也就是说每次拉 300 张海报卡片，**3/4 的流量都在传海报卡片根本不显示的剧情长文**。而影片详情页其实已有独立的 `library.details` RPC 按需加载详情（`api/mod.rs:471–479` 存在 `library.details` 方法）。
2. **`history.list` 同样 76% 是无用 `overview`**（`db_audit_results.json`）：
   - 默认 500 条全字段（29 键）响应平均 **`1,182,137 B`（约 1.13 MiB）/次**；其中 `overview` 合计 **900,000 B，占比 `76.13%`**。历史列表行里只显示片名、年份、进度百分比、缩略图、时间（`HistoryView.qml` 卡片中根本没有渲染 `overview` 文本的地方），却每次都传 500 段长剧情简介。
3. **`favorites.list` 单请求 4.37 MB，启动前 20s 总响应约 9.88 MiB**（Round 1 `live_gui.startup` MITM 抓包）：
   - 冷启动窗口可见耗时 **1,149.8 ms**（约 1.15s，首窗速度本身不错），但首窗可见后的前 20s 内客户端共发起 **14 个 RPC**，响应字节总和约 **9.879 MiB（约 10.36 MB 十进制）**：
     - `library.list` × 2（`limit=300` 首屏页 + `limit=2000` 全量目录 `allLibraryItems`）：响应合计 **4,893,235 B（约 4.67 MiB）**；
     - `favorites.list` × 1：响应 **4,372,010 B（约 4.17 MiB）**（收藏夹全字段含 `overview`）；
     - `history.list` × 1：**1,092,776 B（约 1.04 MiB）**；
     - 其余 10 个 RPC（`settings.get`、`hub.mcp_info`、`cache.stats`、`iptv.list`、`fs.browse`、`tickets.list`、`sources.list` 等）合计不到几 KB。
   - 这些大 JSON 不仅占用网络/Unix Socket 带宽和 Rust 序列化时间，还要在客户端 GUI 线程执行 `QJsonDocument::fromJson` + `toVariantMap()` 深层转换（成千上万个 `QVariantMap`、字符串副本）并常驻于 `m_allLibraryItems`（2,000 项）、`m_favoriteItems`、`m_historyItems` 的内存里（实测空闲未播放任何媒体时播放器 `VmRSS` 已达 ~536 MiB、`smaps_PSS` ~348 MiB，软件光栅环境下仍包含大量 Qt/QML 数据驻留份额）。
4. **`limit=0` 触发协议上限自相矛盾（危险断连隐患）**：
   - 实测向 Hub 发送 `library.list {limit: 0, summary: true}`：服务端返回 **`returned = 10,000` 条，响应大小 `23,142,387 B`（22.07 MiB）**，单条 JSON 行耗时 246.99 ms 生成。
   - 客户端读缓冲上限是 **16 MiB**：在 `HubClient.cpp:172–176` 一旦 `m_readBuf` 超过 `16 * 1024 * 1024` 字节，直接 `m_readBuf.clear(); m_sock->abort();` **强行中止整个 Hub socket 连接**！也就是说，一次 `limit=0`（或 `limit >= ~8000`）的合法服务端响应，会让客户端把所有正在途的其他请求全部异常中断，并触发断线重连。服务端允许的最大单行响应（`limit=10,000` 约 22 MiB，`history.list limit=5000` 也有约 11 MB）与客户端硬性 16 MiB 断连阈值**没有统一契约**。

**可能根因（精确到文件行号）**

- `hub/src/db/mod.rs:62–93`（`MediaSummary` 定义含 `pub overview: String` 在 `:83–84`）与 `:95` 起 `From<&MediaItem> for MediaSummary`（直接克隆 `overview` 完整文本）：摘要结构体保留了大文本简介，未做裁剪或剔除。
- `hub/src/api/mod.rs:337–340`：`library.list` `let raw_limit = params.get("limit")...unwrap_or(5000)`，`if raw_limit == 0 { 10_000 } else { raw_limit.min(10_000) }` —— **`limit: 0` 被解释成“给我 10,000 条”**（很多 API 语义中 `limit=0` 表示只查 count 不返回行，这里反而给了最大页）；同时服务端没有任何“最大响应字节数”约束（单行响应最大 22+ MiB）。
- `player/src/ipc/HubClient.cpp:170–177`：`kMaxHubReadBufBytes = 16 * 1024 * 1024`（16 MiB），超限直接 `m_readBuf.clear(); m_sock->abort();` —— 客户端把“单条消息太大”升级成“杀死整条连接并丢掉全部其他在途请求”，且没有任何按 `reqId` 拒绝单个超大消息或分块传输的机制。
- `player/src/ipc/HubClient.cpp:362–376`（`refreshAll()`）：一次触发约 13 类 RPC，包含 `refreshCatalog()`（`limit:2000`）、`refreshLibrary()`、`refreshHistory()`（500 全字段）以及收藏/票夹/ scrapbook /sources /fs.browse 等全部非当前可见页面的数据，不做懒加载按需拉取。
- `player/src/ipc/HubClient.cpp:1596–1598`（`searchLibraryFts`）：查询下拉建议也不传 `summary:true`，拿到完整 29 字段对象（与 `P1-02` 联动）。
- `HubClient::refreshCatalog`（`player/src/ipc/HubClientLibrary.cpp:9–21`）：固定拉 `limit:2000, summary:true` 全量目录，超过 2,000 条的库目录不完整却占 4MB 级流量（也为 `P1-01` 的本地搜索残缺埋下根源）。

**涉及模块**

`hub`：`db/mod.rs`（`MediaSummary` / 历史摘要结构体）、`api/mod.rs`（`library.list` `limit` 语义与 `history.list`/`favorites.list` 字段裁剪）；`player`：`HubClient`（`refreshAll` 启动批拉、`kMaxHubReadBufBytes` 溢出策略、按页面懒加载）。

**改进目标**

- **真正的瘦身摘要模型**：`MediaSummary` 默认不含 `overview`（改为详情页 `library.details` 按需获取；Hero 轮播若确需展示 2–3 行简介，仅对 Hero 候选的那几项单独请求详情，或对列表摘要只返回截断到 ≤120 字节的 `overviewSnippet` 字段）。`history.list` 增加 `summary` 轻量模式（只返回卡片与进度展示所需的约 10 个键：`path,title,year,container,badges,posterPath,backdropPath,resumeSec,durationSec,progress,isWatched,lastPlayedAt,sourceId`），彻底去掉 `overview`、`actors`、`studio` 等 20 个无关字段。
- **启动懒加载与按需刷新**：启动只拉首屏可见页（海报墙第 1 页精简字段、必要的设置与连接状态）；收藏、历史、票根、直播、刮刮乐素材等只在进入对应路由时拉取，`allLibraryItems` 不再一次性拉 2,000 条全字段摘要用于本地搜索（配合 `P1-01` 改走服务端检索）。
- **统一协议尺寸契约**：`limit` 硬上限与最大响应字节对齐（例如保证服务端在约定的最大页大小下任何正常数据行的响应都远小于客户端读缓冲上限，如页上限压到 500–1,000 且摘要不含 `overview`，单页响应稳定在 ≤1 MB）；将 `limit=0` 语义明确为返回 0 条（仅返回 `total`/`hasMore`）或拒绝非法值；客户端对单条响应超限按 `reqId` 解析失败/丢弃并仅报错给对应请求回调，不轻易 `abort()` 整个共享连接（或仅在协议帧彻底失同步无法找到换行符时才断开）。

**可量化验收指标**

1. `library.list {limit:300, summary:true}` 响应中 **`overview` 字段不存在（或为 ≤120 字短摘要）**，单页 300 条响应字节在常规简介长度下 **≤ 200 KB**（对比当前 660–693 KB，降低 ≥ 70%）。
2. 历史页调用的 `history.list`（摘要模式）500 条响应 **≤ 200 KB**（对比当前 1.05–1.18 MiB，降低 ≥ 80%）；海报卡片和历史卡片所有现有 UI 展示字段不缺失（逐一断言 QML 绑定无 `undefined` 回归）。
3. 5 万条库冷启动：前 5s 内非必要后台列表 RPC 数量为 0；启动 20s 内累计响应流量 **≤ 1.5 MiB**（对比当前 ~9.88 MiB，下降 ≥ 85%），`allLibraryItems` 不再无条件全量拉 2,000 条。
4. 协议契约测试：客户端与服务端约定的任意合法 `limit` 取值（含边界 0、1、最大上限）下，服务端单行响应字节 **始终 < 客户端单帧缓冲硬上限**（留 ≥ 20% 余量）；传入 `limit=0` 行为明确且不会使客户端断开 socket（socket 保持 `ConnectedState`，其他并发请求正常返回）。
5. 桌面端被动收到一条超大异常响应时，受影响单请求回调返回失败，但同连接上并行发出的 `hub.ping` 和后续 `library.list` **100% 正常完成**。

---

### `P1-12` 断点自动保存 RPC 失败/超时无 `else`、无重试；暂停时最后一次 `flushProgress` 若失败将永久丢失本次暂停断点

- **严重级别**：P1
- **证据等级**：[代码确认]（`setPaused` → `flushProgress` → `saveProgress` → 超时/失败无重试的完整代码路径闭环逐行核实）+ [设计判断]（据此推断关机丢断点后果；本项未专项做丢包注入后关机重启落库实测，故不虚标“已动态复现”）
- **影响范围**：所有在 Hub 繁忙（如 `P1-03` 搜索 LIKE 挤占导致 p95 超 100ms、或 `rpc_sem` 饱和超过 5s）、NAS 抖动、Hub 短暂重启时暂停影片或退出播放的用户。用户在片尾某个精彩处暂停去吃饭，回来后（或重启应用后）发现进度倒退回了几十秒甚至几分钟前。

**问题表现（代码路径与条件推演）**

1. **常规周期保存失败后**：`HubClient::saveProgress` 的超时为 **5s**（`HubClient.cpp:388`），回调仅处理 `if (ok)`（`:389`），失败或超时时**既不保留“脏标记待重试”**，也不向用户提示。下一次机会只能干等下一个 5s 周期（前提是视频还在播放）。
2. **暂停瞬间的最后一次保存失败后（最危险）**：
   - 用户按下暂停 → `MpvPlayerController::setPaused(true)`（`:931–940`）先调用 `flushProgress()`（发出一次 `progressSnapshot` → `saveProgress`），再向 mpv 发送 `pause`。
   - 紧接着 mpv 返回 `pause=true` 属性事件（`:3143–3152`）→ `syncTimers()`（`:463–472`）发现 `activeEmbedded` 为 `false`（因为 `m_paused` 已变 true），**立即停止 `m_progressTimer`**。
   - 如果刚才 `flushProgress()` 发出的那一次 `history.save` 正好遭遇 Hub 卡顿超过 5s 超时、或者 socket 断开导致 `failAllPending` 回调 `ok=false`：那么**播放器已经暂停，周期定时器已经停了，不会再有任何自动重试**！本地内存里 `Player.position` 是新的，数据库里却永远是旧断点。
   - 此时用户合上笔记本、关机、或退出应用（`main.cpp` 退出路径只做 `saveProgress` 吗？即便退出时尝试 `flushProgress`，若是在退出断开连接过程中发出、5s 超时计时器随进程退出而销毁，同样写不进 Hub）。断点静默回退，用户毫不知情（UI 连一个“进度同步失败”的小提示都没有）。

**可能根因（精确到文件行号）**

- `player/src/ipc/HubClient.cpp:378–401`（`HubClient::saveProgress`）：
  - `:388` `callRpcAsync(QStringLiteral("history.save"), params, 5000, [this, cleanPath, ...](bool ok, ...) { if (ok) { ... } });` —— 无 `else`；函数签名返回 `void`（`.hpp` Q_INVOKABLE），调用方也无法感知失败。
  - 没有 `m_dirtyProgressMap`（`path -> 最新待写进度`）或离线重发队列；多个周期保存并发失败时也没有合并去重补写最新值的机制。
- `player/src/backend/MpvPlayerController.cpp:931–940`（`setPaused`）与 `:1701–1704`（`flushProgress`）：
  - `setPaused(true)` 先 `flushProgress()`（`:937`）再异步设 `pause`（`:939`），`flushProgress` 只是同步发射信号（`emit progressSnapshot`），实际 `HubClient` 发 RPC 是异步的；`MpvPlayerController` 完全不知道这次 flush 最后成功没有。
  - `m_progressTimer` 间隔 5s（`:133`），`syncTimers`（`:464–472`）在 `!activeEmbedded`（含暂停）时立即停止 `m_progressTimer`。
  - 切集/关闭文件/`stop()`（`:951–953` 也调 `flushProgress()`）时同样发出异步 RPC 后立即进入无周期保存状态。
- `player/src/ipc/HubClient.cpp:263–270`（超时处理 lambda）：请求超时只是从 `m_pending` 擦除、`entry.timer->deleteLater()` 并调用 `entry.cb(false, {})`，不触发重连也不重试业务写。

**涉及模块**

`player`：`HubClient`（`saveProgress` 写队列/重试/脏进度合并）、`MpvPlayerController`（`flushProgress` 与暂停/停止/退出 flush 时序）、`main.cpp`（退出生命周期等待最后一次进度落库确认）。

**改进目标**

- **引入“最新进度合并 + 持久化确认”的写回缓存（Write-behind Coalescing）**：在 `HubClient` 为进度保存维护一个按 `cleanPath` 键控的 `pendingProgress` 表（每次要保存时覆盖为最新 `(pos, dur, ts)`，保证同一路径只保留最新进度而非堆积旧请求）：
  - 定时器节流发出 `history.save`，成功后才从表中移除该 `path`（或校验响应对应版本号，若期间又有更新则立即再发最新版本）；
  - 失败/超时时**保留表项并安排有界退避重试**（如 1s、2s、5s，上限如 30s，Hub 断连时挂起待 `connected` 恢复后立即补发全部未确认断点）；
  - `flushProgress` 返回/暴露一个 Promise 式或信号式完成确认（`progressFlushed(path, ok)`），在 `aboutToQuit` 优雅退出流程中给最后一次进度落库留出短暂确认窗口（如最多等待 800ms）再关闭 socket，兼顾“不丢断点”与“退出不卡死”。

**可量化验收指标**

1. 故障注入自动化测试（MITM 对某一次 `history.save` 返回超时延迟 6s 或直接 `ok=false`）：
   - 在视频正常播放中注入 1 次失败后，客户端在 **≤ 5s** 内自动重试并成功落库，DB 中 `resume_sec` 与当前播放位置误差 **≤ 2s**（全程无需手动刷新）。
2. **暂停临界点测试**：用户把视频播放到 600s，先让 Hub 正常保存到 595s，然后注入**恰好一次** `history.save` 失败，在播放至 600s 时执行 `Player.setPaused(true)`（触发 `flushProgress`）：
   - 客户端在暂停后 **≤ 8s** 内通过重试把 **600s（±1s）** 写入数据库；此时 `Player.paused` 一直为 true（无周期定时器也照样能补写成功）。
3. 重连补写测试：暂停前断掉 Hub 连接（`m_connected=false`），暂停后触发 `flushProgress` 失败入待发表，10s 后恢复 Hub 连接：连接恢复后 **≤ 5s** 内数据库自动补齐到暂停位置（±1s）。
4. 退出保护测试：播放到新位置后立刻触发应用退出（`aboutToQuit`），在正常网络下退出后数据库 `resume_sec` 与退出时 `Player.position` 误差 **≤ 1.5s**；应用退出卡顿额外耗时 **≤ 1s**。

---

## 4. P2 中严重度问题（10 项）

### `P2-01` 缩略图队列排空时重拉首页导致懒加载窗口塌缩；`thumb_status` 单次失败即永久停表

- **严重级别**：P2
- **证据等级**：[已动态复现]（运行时窗口 `loaded`/`modelCount` 测量 + 缩略图队列触发至排空全过程 MITM 抓包）；`!ok` 永久停表分支为 [代码确认]
- **影响范围**：扫描新目录或批量导入影片后，后台缩略图仍在排队生成（大 NAS 上常持续几十秒到数分钟），期间用户往下滚动加载了多页海报——缩略图生成一结束，用户正在看的片库窗口就被悄悄重置。

**问题表现（实测数据）**

Round 1 实测（`live_gui_results.json` → `thumb_drain_collapse`）：
- 扫描前片库已加载窗口：`loaded = 1,200`（原始条目数，`Hub.libraryLoadedCount`），模型展示行数 `modelCount = 801`（剧集合并后行数）。
- 向 Hub 扫描 16 个媒体文件触发后台缩略图队列，观测到 `max_pending_thumbs_observed = 16`（缩略图工作队列有界在 16，服务端并发控制本身是优点）。
- 等待缩略图队列排空（`pending` 回到 `0`）后：
  - **`loaded` 从 1,200 掉回 `300`**；
  - **`modelCount` 从 801 掉回 `206`**；
  - 用户的无限滚动游标被清空，已加载的第 301–1,200 项从模型中消失；若用户正停留在下方浏览位置，滚动位置被迫上移/跳动。
- 该轮窗口内 RPC slice：**8 个请求、5.204 MiB 响应字节**（其中 `library.list` 3 次共 **5,456,240 B**，`library.scan` 1 次，`library.thumb_status` 3 次，`folders.list` 1 次）。

**可能根因（精确到文件行号）**

- `player/src/ipc/HubClient.cpp:52–54`：缩略图状态轮询定时器 `m_thumbPollTimer` 每 **900 ms** 触发一次 `pollThumbStatus`（仅 `m_pendingThumbs > 0` 期间活跃）。
- `player/src/ipc/HubClient.cpp:309–315`：代码注释坦诚记录了上一版的问题（“以前每 900 ms 重拉首页导致懒加载页丢失”），并改成了只在排空时重拉：
  ```cpp
  if (pending == 0) {
      m_thumbPollTimer->stop();
      refreshCurrentLibrary();   // :314 排空时依然调用清空游标的首页重拉！
  }
  ```
  对短扫描任务这只是“少重拉几次”，但把**延迟几十分钟后的毁灭性重排**集中留到了用户浏览正投入的时刻（0 帧预告突然清游标重置）。
- `player/src/ipc/HubClientLibrary.cpp:87–94`（`refreshCurrentLibrary`）：`:89` `m_libraryHasMore = false`、`:90` `m_libraryNextCursor.clear()`、`:92` `m_libraryLoaded = false`、`:93` `fetchLibraryPage(seq, false)` 只拉首页 300 条；`HubClientLibrary.cpp:78–79` 收到首页后直接 `m_libraryItems = page; m_libraryModel->setRawItems(m_libraryItems)` 整体替换模型。
- 附带缺陷（代码确认）：`HubClient.cpp:301–303` `pollThumbStatus` 里 `if (!ok) { m_thumbPollTimer->stop(); return; }` —— 任何一次 `library.thumb_status` 轮询超时（3s）或网络抖动，定时器就永久停止，而 `m_pendingThumbs` 成员值并未清零（`:306` 未执行）→ **客户端 `pendingThumbs` 计数永久卡在非 0 的陈旧值**（UI 若有依赖该状态的徽标/进度将永远显示“处理中”），直到下次 `startThumbPolling` 被外部重新拉起。

**涉及模块**

`player`：`HubClient`（`pollThumbStatus` 状态机与缩略图就绪通知）、`MediaLibraryModel`（海报路径原地更新）；`hub`：`library.thumb_status` 与缩略图生成完成通知（可选推送或按 path 批量查询）。

**改进目标**

- **原地刷新缩略图 URL，绝不重置分页游标与滚动位置**：缩略图生成完成时，不需要重拉整个片库列表。可选择：
  - 对当前 `m_libraryItems` 已加载的 `path` 批量查询一次缩略图元数据（或 Hub 增加轻量 `library.thumb_versions` / `thumb_status` 携带刚完成 path 列表），只更新匹配行的 `posterPath`/`backdropPath` 字段并对对应行发 `dataChanged`（保留 `QImage` URL 缓存版本参数或直接刷新图片缓存）；或
  - 若必须重新拉取元数据，按已有游标分块拉取前 `ceil(loadedCount/300)` 页合并，**不缩短 `m_libraryItems` 长度、不动 `m_libraryNextCursor`、不改变 `contentY`**（为防一次拉几千条，优先方案是只查 `posterPath` 映射）。
- `pollThumbStatus` 的 `!ok` 分支做有界退避重试（如连续失败 3 次才暂停并在重连后恢复），且清空/修正 `m_pendingThumbs` 与实际服务端状态保持一致。

**可量化验收指标**

1. 自动化回归：片库加载至 `loaded >= 1,200` 后触发新扫描使 `pendingThumbs` 从 >0 降到 0：
   - 排空后 `Hub.libraryLoadedCount` **保持 `>= 1,200`**（不跌回 300），`libraryModel.count` 不下跌，`m_libraryNextCursor` 不变；
   - 新加入的影片或已有影片的缩略图在生成完成后 **≤ 3s** 内自动显示到对应海报卡片上（无需用户手动下拉刷新）；
   - 浏览位置（`contentY`）在排空前后变化 **≤ 2px**；整个排空刷新引起的 `modelReset` 次数 = **0**，`removeRows` = **0**；额外网络响应流量 **≤ 1.5 MiB**（对比当前单轮 slice 5.2 MiB 与整页重置）。

2. 故障注入：连续注入 2 次 `library.thumb_status` 失败（第 3 次恢复 `pending=0`）：定时器不会永久停死，`m_pendingThumbs` 最终准确归零。

---

### `P2-02` 排序切换连续赋 `sortBy`/`sortAsc` 触发双 `library.list`（首请求方向错误），客户端解析完 JSON 后才丢弃过期响应

- **严重级别**：P2
- **证据等级**：[已动态复现]（MITM 抓包两个请求间隔与参数方向）+ [代码确认]（QML 两次属性赋值各自触发 `sortChanged` 与客户端先解析后判 `seq` 的时机）
- **影响范围**：每次用户在片库切换排序字段（如从“最近添加”切到“标题”）或切换灯台/光谱视图时。

**问题表现（实测数据）**

Round 1 `sort_switch_double_rpc` MITM 抓包（`live_gui_results.json`）：一次切换排序操作在 **`19.3 ms`** 内连续发出 **2 个 `library.list` 请求**：
1. `t = ...257.41`：`{limit: 300, summary: true, sort: "title", asc: false, filter: "all"}`（方向 `asc: false`）；
2. `t = ...276.71`：`{limit: 300, summary: true, sort: "title", asc: true, filter: "all"}`（方向 `asc: true`）。

第一个请求带着**旧的 `asc` 方向**发出，刚发出去 19 ms 就因第二个属性赋值变成废请求。它白白执行了一次服务端 SQL 查询、白白传输约 **0.65 MB** 响应，并在 GUI 线程做完整 JSON 解析与 `QVariantMap` 转换后才被丢弃。同时两次 `Hub.setSetting` 也连发两个设置写请求。

**可能根因（精确到文件行号）**

- `player/qml/views/LibraryView.qml:2035–2036`：排序菜单项 `onClicked` 里顺序写两个属性：
  `Hub.libraryModel.sortBy = modelData.id`（`:2035`）后紧接 `Hub.libraryModel.sortAsc = (modelData.id === "title")`（`:2036`）。
- 同样的双属性顺序写在 `LibraryView.qml:29–30`（`onViewModeChanged` 切灯台：`sortBy = "spectrum"` 再 `sortAsc = true`）和 `:230–231`（`onSettingsChanged` 中连续赋 `sortBy`/`sortAsc`）也存在。
- `player/src/ipc/HubClient.cpp:65–68`：C++ 构造函数中直接连接 `m_libraryModel` 的 `sortChanged` 信号：`if (!m_connected) return; refreshCurrentLibrary();` —— `sortBy` 变化发一次 `sortChanged`、`sortAsc` 变化又发一次 `sortChanged`（`MediaLibraryModel` 两个 setter 各自独立发同一信号），没有任何同事件循环合并（debounce/coalesce）。
- `player/src/ipc/HubClient.cpp:186–205` 与 `player/src/ipc/HubClientLibrary.cpp:58`：
  - `onSocketReadyRead` 一读到完整行就执行 `:187 QJsonDocument::fromJson(line, &err)`，并在 `:204` 执行 `obj.value("result").toObject().toVariantMap()` 把 300 条×24 字段全转成 Qt 容器；
  - 直到 `:214` 才执行 `entry.cb(ok, result)` 进入 `fetchLibraryPage` 的回调 lambda，在 `HubClientLibrary.cpp:58` 才判断 `if (!m_libRequest.isCurrent(seq)) return;` 丢弃结果。也就是说**过期响应的传输和 JSON/QVariantMap 解析成本一分没少**。

**涉及模块**

`player`：`MediaLibraryModel`（排序 setter 信号合并）、`LibraryView.qml`（排序菜单/视图切换赋值顺序）、`HubClient`（`sortChanged` 合并、过期响应提前过滤）。

**改进目标**

- 给 `MediaLibraryModel` 增加原子接口 `setSort(const QString &key, bool asc)`：同时设置内部 `m_sortBy/m_sortAsc`，**仅发一次 `sortChanged`**；所有 QML 调用点统一改用 `setSort(...)`（或 C++ 端对 `sortChanged` 用 `QTimer::singleShot(0)` / 0ms 防抖合并同一事件循环内的多次触发）。
- 在 `onSocketReadyRead` 解析出顶层 `id`（或做轻量扫描）找到 `m_pending` 项后，若该项属于已知可作废的列表请求（或携带单调 `seq` 元数据），在深层 `toVariantMap()` 之前就能丢弃过期负载（次优但通用的方案是只解析 `id` 与判断 pending 存活——已作废请求的回调立即 cancel 掉，不再 deep convert 整个 `items` 数组）。

**可量化验收指标**

1. 点击切换任意排序选项（覆盖 `recent → title`、`title → year`、重复点击同一排序切换升降序）：MITM 抓包确认从点击开始到 500 ms 后，`library.list` 请求数**恰好为 1**，且参数中的 `sort` 与 `asc` 与用户选择的最终状态一致。
2. 连续快速点击 5 个不同排序选项（每 30 ms 一次）：`library.list` 实际发出请求 **≤ 2 次**（合并到停顿后的最终排序）。
3. 模拟旧请求响应在新请求发出后才到达：旧响应不触发任何 `libraryModel` 的 `rowsInserted`/`modelAboutToBeReset` 信号，GUI 主线程不产生针对旧响应 300 个 `items` 的 `toVariantMap` 深拷贝耗时（用性能计时断言旧响应处理耗时 < 0.5 ms）。

---

### `P2-03` “暗房光谱 (Oklab)” 只对服务端最近页子集做本地色相排序，滚动追加即打散色序

- **严重级别**：P2
- **证据等级**：[代码确认]（完整客户端排序路由、服务端排序枚举与错误分支代码闭环核实）
- **影响范围**：使用“暗房光谱 (Oklab)”灯台/排序视图的用户；任何影片总数超过单页 300 条的片库（当前 50,000 测试库中 98.2% 的影片根本不在首屏色序计算范围内）。

**问题表现（代码机制推导）**

- 界面菜单明确提供 `{ id: "spectrum", label: "暗房光谱 (Oklab)" }`（`LibraryView.qml:282`），进入灯台视图（`viewMode === "lighttable"`）也会自动设置 `sortBy = "spectrum"`（`LibraryView.qml:24–31`）。
- 由于服务端 `MediaSort` 枚举根本没有 `spectrum`，客户端为了避开服务端报错，在发请求时把排序参数偷换成 `sort: "recent", asc: false`（即拉“最近更新的 300 条”），拿到这 300 条后再在客户端按 Oklab 色相值排序。
- 结果是：
  1. **首屏色序只代表“最近 300 部影片”的色相分布，而不是整个片库的色相光谱**。对于一个 50,000 部的片库，用户看到的所谓“暗房光谱”实际上是最近入库的一小撮片子的颜色，永远无法浏览到第 301 部往后那些影片在全谱中的位置。
  2. 无限滚动继续加载第 2 页（服务端游标仍按 `recent` 游标推进）后，`appendRawItems` 把这 300 条新 recent 项并入后按 Oklab 重新排序（叠加 `P0-01` 的 `stable_sort` 触发 `removeRows`/`insertRows`）：原本已经形成的一段平滑色带会被新加入的异色影片插入打散、整屏卡片飞位，光谱视图随着滚动越滚越乱。

**可能根因（精确到文件行号）**

- `hub/src/db/cursor.rs:20–28`：`MediaSort::parse` 只支持 `recent / title / year / rating / size / duration` 六种字符串，其他一律返回 `None`。
- `hub/src/api/mod.rs:468`：当 `MediaSort::parse(sort_raw)` 为 `None` 时直接返回 `{"ok": false, "error": "unsupported sort: ...", ...}` —— 服务端不支持按预计算的色相/颜色键做游标分页。
- `player/src/ipc/HubClientLibrary.cpp:45–50`：
  ```cpp
  const bool spectrumSort = rawSort == QStringLiteral("spectrum");     // :46
  ...
  params[QStringLiteral("sort")] = spectrumSort ? QStringLiteral("recent") : rawSort; // :49 偷换成 recent
  params[QStringLiteral("asc")] = spectrumSort ? false : ...;                         // :50
  ```
  客户端知道服务端不支持 `spectrum`，选择“拉最近页再本地排”作为临时绕路实现。
- `player/src/core/MediaLibraryModel.cpp:351–354`：`sortBy == "spectrum"` 分支调用 `oklabSpectrumKey(a)` 对当前 `nextDisplay`（本地已加载子集）做本地 `stable_sort`；`HubClientLibrary.cpp:51` 的游标 `m_libraryNextCursor` 却是服务端 `recent` 游标，与本地色相顺序完全脱钩。

**涉及模块**

`player`：`HubClientLibrary`（`spectrum` 分页参数替换）、`MediaLibraryModel`（`oklabSpectrumKey` 本地排序）、`LibraryView`（`lighttable` / `sortOptions`）；`hub`：`db/cursor.rs` 与 `db/mod.rs`（`accent_color` / Oklab 色相键是否已入库可排序，或是否只支持有限窗口的无分页视图）。

**改进目标**

- 两条路线二选一并把产品语义做实，不留“伪全库排序”：
  - **方案 A（全库色序，推荐）**：数据库已为每条 `media_items` 存 `accent_color`（代码里可见 `m.accent_color` 字段），入库/补全时为每条计算确定性的 `oklab_hue_key`（浮点列）并建索引，服务端支持 `sort: "spectrum"` 的 keyset 分页（含与客户端一致的平局 tiebreaker），客户端走统一游标分页、绝不在本地二次重排。
  - **方案 B（纯灯台精选视图）**：如果灯台定位就是“挑一面好看的颜色墙”而非可无限滚动的完整片库，则**关闭灯台/光谱模式下的无限滚动与 `loadMoreLibrary`**（固定一次取一个有代表性的有界集合，如 240 部并按色相一次排好），并在 UI 上明示视图范围（如“精选色墙 · 240 部”），杜绝边滚边散架。

**可量化验收指标**

- 若采用方案 A：在 50,000 条库上连续加载 10 页 `spectrum` 数据，任意相邻两项的 `oklabSpectrumKey` 单调不降（升序）/单调不增（降序）比例 **100%**；加载更多后已展示项顺序变动比例 **0%**（`removeRows` = 0）；单次游标页查询 p95 **≤ 20 ms**。
- 若采用方案 B：光谱/灯台模式下滚动到底部不再触发任何额外 `library.list` 请求，色带色相序列在静止与反复进出视图后保持 **100% 不变**，UI 明示样本数量。

---

### `P2-04` 非片库页面 Loader 硬切销毁导致筛选/滚动状态丢失，路由往返重复拉取非可见页历史

- **严重级别**：P2
- **证据等级**：[已动态复现]（页面切换前后 `HistoryView` 对象数量与内存实例指针变化 + MITM 往返请求字节实测）；组件内部状态重置为 [代码确认]（Loader 销毁重建的直接结果）
- **影响范围**：在“历史 / 收藏 / 票夹 / 媒体源 / 设置 / 片库”之间来回切换查看的用户。每次从历史点进影片详情再返回、或切去片库看一眼再切回历史，刚输入的筛选词、选好的状态分段（未看完/已看完）和滚动到的位置全部归零，且后台重新拉一遍全量历史。

**问题表现（实测数据）**

Round 4 Section A 实测（隔离 3,003 条历史库）：
1. 进入 `history` 路由：拉取 **1 次 `history.list`**，响应 **`1,105,006 B`（约 1.054 MiB）**，`HistoryView` 实例指针为 `HistoryView_QMLTYPE_301(0x7f15140210c0)`。
2. 切到 `library` 路由：在整个 `win` 对象树里查找 `HistoryView` 对象，存活数量为 **`0`**（组件已被销毁）。
3. 再切回 `history` 路由：`HistoryView` 重新创建，新实例指针变为 **`0x7f151c06e990`**（旧指针实例不复存在）；由于 `HistoryView.qml:11–12` 中 `property string statusFilter: "all"`、`property string searchFilter: ""` 都是组件局部属性（`ListView` 的 `contentY` 也随新 `ListView` 实例归零），代码上必然全部恢复默认初始状态。
4. 一次 `history → library → history` 往返路由切换窗口内 MITM 抓包：
   - 共发出 **4 个 RPC**，响应字节合计 **`2.1077 MiB`**；
   - 其中 **`history.list` 共 2 次**，响应字节合计 **`2,210,012 B`**（一次是在**切到片库 `library`** 时拉的，一次是在**切回历史 `history`** 时拉的）；另有 `folders.list` 1 次、`tickets.list` 1 次（这两个是在切到 `library` 时由 `syncRouteData` 顺带拉的）。
5. 对比同文件里片库自身的待遇：`Main.qml:657` 给 `libLoader` 特意设计了 `active: win.currentRoute === "library" || win.libraryWarmed`（`:658` 仅把 `visible` 设为路由匹配，组件保活），注释写明目的是路由重访保留窗口与滚动位置（`HubClientLibrary.cpp:28–30` 同样注释“Route revisit with unchanged filter: keep the already loaded page window and scroll position”）。**片库做了保活，其他页面却一刀切销毁**，体验割裂明显。

**可能根因（精确到文件行号）**

- `player/qml/Main.qml`（HEAD）各路由 Loader 的 `active` 硬绑定当前路由，离开即销毁 `sourceComponent` 实例：
  - `history` Loader：`:734` `Loader {` / `:736` `active: win.currentRoute === "history"`；
  - `favorites` Loader（`favLoader`）：`:761–764` `active: win.currentRoute === "favorites"`；
  - `tickets` Loader（`ticketsLoader`）：`:783–786` `active: win.currentRoute === "tickets"`；
  - `servers` Loader（`serversLoader`）：`:718–721` `active: win.currentRoute === "servers"`；
  - `iptv` Loader（`iptvLoader`）：`:805–808` `active: win.currentRoute === "iptv"`。
  与之形成对比，`libLoader` 在 `:657–658` 使用 `active: ... || win.libraryWarmed` + `visible: win.currentRoute === "library"` 实现保活。
- `player/qml/Main.qml:38–57`（HEAD `syncRouteData`）在每次路由变化时无差别重拉整包数据：
  - `library` 分支（`:40–44`）除了刷新片库/文件夹，还调用 `:43 Hub.refreshHistory()`（拉 1.05–1.18 MiB）和 `:44` 刷新票根——即便历史页面根本不可见；
  - `history` 分支（`:49–50`）每次进入都重新 `Hub.refreshHistory()`。
- `player/qml/views/HistoryView.qml:11–12, 169–178`：状态保存在组件实例属性与 `ListView` 内部滚动状态里，没有镜像到 `Main.qml` 的持久属性或窗口级状态存储（不像 `win.savedLibraryScrollY`、`win.activeSearchQuery` 那样在外层持有）。

**涉及模块**

`player`：`Main.qml`（路由 Loader `active`/`visible` 策略、`syncRouteData` 按需刷新范围）、`HistoryView`/`FavoritesView`/`TicketsView`（状态外置或保活支持）。

**改进目标**

- **状态保留与内存占用平衡**（不能把所有重页面都盲目永久保活导致内存只涨不降——那会造成新的内存问题）：
  - 对轻量/中量页面（如 `history`）在会话内保留上次访问的 UI 状态（把 `searchFilter`、`statusFilter`、滚动锚点 `contentY` 提升到 `Main.qml` 属性或 `QtObject` 路由状态仓，组件销毁后下次创建时自动恢复；`HistoryView` 首次恢复时若数据未变可跳过重拉或只做后台静默增量同步）。或者采用与 `libLoader` 一致但带上限的保活策略（如最多保活最近 2 个非播放器路由页面，超出 LRU 销毁但保存状态快照）。
  - **精简 `syncRouteData`**：切到 `library` 只刷新 `library` 与 `folders`，不要每次进片库都拉 1.1 MB `history.list`（历史进度变化已经由 `P1-07` 的原地更新机制覆盖；需要最新历史时只在进入 `history` 页拉一次，或拉增量游标）。

**可量化验收指标**

1. 用户在历史页输入搜索词 `"abc"`、选择“未看完”分段、向下滚动 `contentY` 到 1,200px，切去 `library` 再切回 `history`（间隔 1s）：
   - 返回后 `statusFilter === "watching"`、`searchFilter === "abc"`、滚动位置与离开前偏差 **≤ 20px**（或锚定在同一卡片 item id，重新布局后对齐误差 ≤ 20px）；其他如收藏/设置页的分段与选中项状态同理保留。
2. 一次 `history → library → history` 往返（无新播放记录写入时）：
   - 若历史页数据在本地缓存有效期内（如 5s 内重访）且已是最新：往返 `history.list` 请求数 = **0**；
   - 即便重访都刷新：总 `history.list` 次数 **≤ 1 次**（切到 `library` 不附带拉 `history.list`），`library` 页切换绝不发出与历史/票根相关的列表请求。

---

### `P2-05` `Player.stop()` 后内存与线程水位不回落（较基线多约 +135 MB PSS、+15 常驻线程）

- **严重级别**：P2
- **证据等级**：[已动态复现]（`/proc/<pid>/status` 与 `smaps_rollup` 在 4 个生命周期阶段的实测采样；环境含 llvmpipe 软件光栅，数值含平台映射，跨阶段**差值**更具参考意义）
- **影响范围**：长时间不关闭播放器、反复打开/关闭不同影片的用户（如客厅 HTPC 连续开机数周）。播放会话本身 CPU 能降到极低（这点很好），但线程数和内存驻留逐次垫高，长期有内存压力与 OOM 风险。

**问题表现（实测数据）**

Round 4 Section C（`sC_memory_power` 与 `mem_M0_startup_idle_library`）在 4 个连续生命周期状态下实测进程内存与线程：

| 阶段 | `VmRSS` (KiB) | `smaps_Pss` (KiB) | `Private_Dirty` (KiB) | 线程数 `Threads` |
|---|---|---|---|---|
| **M0：启动后片库空闲（从未加载媒体）** | **549,000**（约 536 MiB） | **356,392**（约 348 MiB） | 273,216（约 267 MiB） | **18** |
| **M1：播放 1080p H.264 视频（player 页）** | 898,976（约 878 MiB） | 630,224（约 615 MiB） | 467,412（约 456 MiB） | **53** |
| **M2：同一视频暂停（player 页）** | 910,568（约 889 MiB） | 641,703（约 626 MiB） | 478,912（约 468 MiB） | **55** |
| **调用 `Player.stop()` 回到片库页静置后** | **760,476**（约 743 MiB） | **494,865**（约 483 MiB） | 333,092（约 325 MiB） | **33** |

- **正向确认**：`Player.stop()` 后播放会话状态确实被清理（`m_currentPath` 清空、`position=0`），后续暂停态 CPU 实测能降到 **1.25%–1.5% 单核**（极低），不存在“停了还在解码烧 CPU”的问题。
- **负向问题**：
  - 相比未播放基线 M0，执行 `stop()` 后线程数从 **18 → 33**（多出 **15 个常驻线程**，例如 mpv 内部线程池/`cuda-EvtHandlr`/字体或渲染辅助线程未回收）；
  - `smaps_Pss` 比基线高出约 **+138.5 MB（+38.9%）**，`Private_Dirty` 高出约 **+59.9 MB**，`VmRSS` 高出约 **+207 MB**；
  - 暂停时线程数比播放时还略多（53 → 55），说明线程回收不是随暂停即做、而是惰性保留；停止后虽然 mpv 卸载了文件 demuxer，libmpv 的持久引擎线程池、渲染上下文/FBO 纹理、图形驱动缓存和堆分配保留仍使水位停留在高位（软件光栅 llvmpipe 的帧缓冲/纹理驻留也占了一部分，故本结论强调的是**停止后未收敛的差值**而非把 536 MB 裸基线全算成应用业务内存）。

**可能根因（精确到文件行号）**

- `player/src/backend/MpvPlayerController.cpp:951–990`（`stop()`）：发送 mpv `"stop"` 异步命令（`:960–961`），清空路径/进度/状态字符串并设 `m_paused = true`（`:964–988`），但**保持 libmpv `mpv_handle`、渲染上下文、`MpvVideoItem` GPU 纹理/FBO、mpv 解码/滤镜工作线程池常驻**（出于下次热启动快的取舍）。
- mpv 默认 demuxer 缓存与解码线程池配置：实测 `http_initial.cacheMB` 为 **32 MB**，解码器内部参考帧队列、postproc 缓冲与 mpv 的 `demuxer`/`vd`/`ad` 子系统在线程池层面在 `stop` 后并不全部释放；同时 C++ 堆分配器（glibc malloc arena）在播放峰值分配后倾向保留空闲块（`Private_Dirty` 与 RSS 不归还给内核）。
- 主窗口 `PlayerView` 在 `stop()` 后依旧常驻于 `Main.qml`（`:578`），包含 `MpvVideoItem` 对应的场景图资源和图像缓存（Qt `QQuickPixmap` 缓存/字体图集也未在停止时收缩）。

**涉及模块**

`player`：`MpvPlayerController`（`stop()` 引擎空闲回收策略、mpv 缓存与线程配置）、`MpvVideoItem`（渲染目标纹理生命周期）、`HubClient`（非必需缓存上限）。

**改进目标**

- **保留热启动体验的同时设“内存水位收敛”机制**：不必每次 `stop()` 都销毁 mpv 实例，而应做到：
  - `stop()` 后通过 mpv 命令收缩 `demuxer-max-bytes`（或在 stop 态调低缓存并清理 demuxer 缓存）、显式 `mpv_command_async("vo", ...)` 不可用时通过 `QQuickWindow` 场景图节点释放策略清理大尺寸离屏 FBO；
  - 为 libmpv 配置有界软解线程数（依据片源分辨率/CPU 而非无节制默认），确保空闲后不残留多余忙等/休眠大栈线程（每个 pthread 默认 8 MB 虚拟栈，脏页触碰后会变成驻留 RSS）；
  - 在 `stop()` 后空闲超时（如 10s）调用一次 `malloc_trim(0)` 让 glibc 把顶层空闲堆页 `madvise` 还给内核；
  - 明确监控关键指标是**多次循环后的收敛平台**而不是单次硬归零。

**可量化验收指标**

1. 在同一进程内连续执行 **50 轮“打开不同 1080p 影片 → 播放 5s → `Player.stop()`”** 压力测试，记录每 10 轮后的 `smaps_Pss` 与 `Threads`：
   - 第 50 轮后的 `smaps_Pss` 相比第 10 轮（预热稳定后）增长 **≤ 5%**（无随次数线性/阶梯无限上涨）；
   - `Threads` 稳定在 **≤ 25 个**（或未播放基线 + 固定少量常驻引擎线程，且不随循环次数增加）。
2. 单次播放后调用 `Player.stop()` 并静置 15s（允许空闲延时清理）：`smaps_Pss` 回落到未播放基线 PSS 的 **+10% 以内**（或明确给出保留引擎上下文的固定预算值并通过长期压测证明收敛）；`stop()` 后 5s 窗口内 CPU 保持 **≤ 3% 单核**（不破坏现有优秀的低 CPU 待机表现）。
3. 在真实物理 GPU（非 llvmpipe）环境下补测同一矩阵并记录基线对比（GPU 驱动上下文内存单列说明）。

---

### `P2-06` Hub Unix Socket 连接无全局上限、无空闲超时；2,000 空闲连接吃 FD 与内存且关闭后 RSS 不归还 OS

- **严重级别**：P2
- **证据等级**：[已动态复现]（2,000 真实 Unix Socket 连接洪泛测试与连接前后 `/proc` FD / `smaps_rollup` / `ping` 延迟测量）
- **影响范围**：本地存在异常/写错循环重连的客户端脚本、AI MCP 桥接工具或恶意低权限本地进程时；Hub 作为桌面常驻守护进程，会被无限堆积的空闲连接耗光 FD 或物理内存。

**问题表现（实测数据）**

Round 2 Phase 7（`phase7_idle_connections`，`hub_nofile_limits` 软硬限制均为 **65,536**）：
- **基线**（正常桌面端 + 少量连接）：Hub FD 数 **23**，内存 `RSS = 182,404 KiB`、`PSS = 172,456 KiB`、`Private_Dirty = 166,376 KiB`；`hub.ping` p50 `1.673 ms`。
- **测试**：在 0.068 秒内尝试发起 **2,000** 个空闲 Unix Socket 连接（连接后不发任何请求、保持挂着）：
  - **2,000 个全部连接成功，0 拒绝，耗时仅 `0.068 s`**；
  - Hub FD 数从 `23` 涨到 **`2,023`**；
  - Hub 内存 `RSS` 涨到 `254,820 KiB`（**净增 +72,416 KiB ≈ +70.7 MiB**，平均 **约 36 KiB RSS/连接**）；`PSS` 净增 `+20,959 KiB`（平均每连接 **`10.48 KiB PSS`**）。
  - 正向确认：这 2,000 个空闲连接挂着期间，`hub.ping` p50 仍为 `1.713 ms`（健康连接响应尚未受明显影响，说明单连接异步挂起本身较轻量，问题出在**无上限**与**释放不归还**）。
- **全部关闭 2,000 个连接后**：
  - FD 数正确回落到 `23`（连接断开回收代码工作正常，无 FD 泄漏！这是优点）；
  - **但 Hub `RSS` 停在 `254,840 KiB`（一分未降，与峰值 254,820 持平）**，`PSS` 也停在 `193,436 KiB`（较初始基线仍高出约 **+20.6 MiB**），`Private_Dirty` 为 `169,820 KiB`（仍高于基线 `166,376 KiB`）——内存分配器把释放出的块留在进程堆/arenas 中没有还给 OS。

**可能根因（精确到文件行号）**

- `hub/src/api/mod.rs:104–120`：`loop { listener.accept().await ... tokio::spawn(...) }` **没有任何全局连接信号量**（比如 `Semaphore::new(256)`），也没有任何对 accept 速率的限制；每个连进来的 socket 都立刻创建一个 `handle_client` 任务、双向 buffer、每连接 `Semaphore(8)` 等对象。
- `hub/src/api/mod.rs:137`：`while let Some(line_res) = read_rpc_line_bounded(&mut reader, MAX_RPC_LINE_BYTES).await?` —— 读取下一行**没有任何 `tokio::time::timeout` 空闲超时包裹**。一个连上后一言不发的客户端可以**无限期占用一个连接任务、一对 socket FD 和读写缓冲区**，直到进程退出或客户端自己关闭。
- `hub/src/main.rs:144`：`sandbox::raise_nofile_limit()`（以及 `player/src/main.cpp:100–110` 同样把 `RLIMIT_NOFILE` 提到 65,536）：本意是防止大媒体库缩略图/Vulkan 文件描述符耗尽（合理目的），但在没有应用层连接数上限配合时，等于把“洪泛能开多少连接”的上限抬高到了 65,536 条。按每连接 ~10.5 KiB PSS（任务栈/缓冲区增长后还会更高）估算，数万连接可造成数百 MB 至 GB 级内存驻留；而 `malloc` 释放后碎片不归还 OS 让峰值水位永久驻留。

**涉及模块**

`hub`：`api/mod.rs`（`serve`/`accept` 连接准入与 `handle_client` 空闲超时）、`main.rs`（连接配额与内存分配器配置）。

**改进目标**

- **全局连接准入上限 + 单 IP/UID 配额（可选）+ 空闲超时**：
  - 在 `accept` 处用一个全局 `conn_count_sem`（例如硬上限 **128–256** 个并发连接；单机桌面 Hub 正常只需几条到十几条连接，MCP/多窗口也就几十条，128–256 极其宽裕）做 `try_acquire`：满额时立即给客户端发一个明确错误或直接关闭新连接（不排队积压，避免 FD 被排队 socket 占满）。
  - 在 `read_rpc_line_bounded` 外包一层 `tokio::time::timeout(Duration::from_secs(300), ...)`（比如 300s 完全无任何字节才关闭空闲连接；有正常请求的数据连接不受影响，或按滑动空闲时间计算）。
- **缓解峰值后 RSS 不归还**：在 Tokio 连接任务正常清理后（或在统计到内存回落/连接数大幅下降的维护定时器中）周期性调用 `malloc_trim(0)`（Linux glibc，通过轻量 FFI 或条件编译）归还顶层空闲堆页，使 RSS 能回落到接近基线。

**可量化验收指标**

1. 洪泛测试：从测试脚本同时发起 **10,000** 个空闲 Unix 连接：
   - Hub 同时保持的客户端连接数**硬上限 ≤ 设定上限（如 256）**；超出上限的连接被**立即关闭/拒绝**（不挂起积压）；
   - Hub 的 `/proc/<pid>/fd` 总数增量 **≤ 设定上限 + 40**；Hub `PSS` 增量 **≤ 40 MiB**；测试全程外部正常连接发送的 `hub.ping` p99 **≤ 10 ms**、0 超时。
2. 空闲超时测试：建立 50 个连接后完全静默不发数据，连接应在配置的**空闲超时时间（如 300s，或测试环境可配置为 5s）± 10%** 内被服务端主动关闭，FD 回收至基线 +2 以内。
3. 内存归还测试：洪泛 5,000 个连接（分批在上限内滚动建立并关闭）后等待 30s：Hub `smaps_PSS` 回落到测试前基线 PSS 的 **+15% 以内**（对比当前永久滞留在 +21 MB / +12% 或更高比例），FD 数精确回到基线值。

---

### `P2-07` 慢源 Seek 进度条先行跳变与真实取流滞后脱节，同字节区间重复请求 2 次；180ms `scrubHoldTimer` 存在晚到回弹隐患

- **严重级别**：P2
- **证据等级**：[已动态复现]（1.45s 延迟 HTTP Range 服务器下真实鼠标拖拽进度条 + 10ms 级 `startTimeline` 曲线采样 + 服务端 HTTP 请求时间戳/字节范围日志）；明确说明**未复现进度条数值回跳**；180ms 晚到回弹为 [代码确认] 的条件性机理风险
- **影响范围**：播放 HTTP / NAS / WebDAV / 远程 SMB 挂载影片的用户拖动进度条时；以及任何 `time-pos` 属性通知晚于 180ms 到达的播放后端/直出切换场景。

**问题表现（实测数据）**

Round 3 Section S3（`/tmp/luma-audit/r3/r3_results.json` → `s3_slow_seek_rebound`）：
- 播放本地 HTTP Range 服务器提供的 50s 长视频（`dur = 50s`，`cacheMB = 32`）。设置慢源规则：凡是偏移 ≥ 12 MB 的 Range 请求都**延迟 1.45s 才返回响应**。
- 初始播放到约 6s 后暂停在 `pos = 5.0s`（ratio `0.10`），随后用真实鼠标序列按下并拖动到进度条 **0.92** 比例位置（目标 `0.92 × 50 = 46s`）松开。

**实测曲线（`PlayerControlBar` `scrubbing`、`progressRatio`、`Player.position`）**：

| 时间 `t` (ms，相对采样起点) | `scrubbing` (`s`) | 进度条比例 `ratio` | `Player.position` (s) | 解读 |
|---|---|---|---|---|
| 82 | `true` | 0.08 | 4 | 鼠标按下开始拖动 |
| 167 | `true` | 0.92 | 4 | 拖到 0.92 目标位置 |
| **200** | **`true`** | **0.92** | **46** | 鼠标释放后不久 mpv `time-pos` 已跳到 46s |
| 319/327 | **`false`**（转为 false） | **0.92** | 46 | `scrubHoldTimer` 结束拖拽态，比例依然 0.92 |
| 526 ～ 2,206 | `false` | 0.92 | 46 | 进度条长时间稳定在 0.92 |

- **诚实结论 1（未复现数值回弹）**：`rebound_analysis` 显示 `ratio_at_scrub_false = 0.92`、`min_ratio_after_scrub_false = 0.92`、`ms_in_rebound_window_lt_target_minus_0_25 = 0` —— 在 1.45s 慢 HTTP 场景下**进度条数值没有从 0.92 掉回 0.10**（因为 libmpv 的 `time-pos` 在收到 `seek` 命令后**乐观地先行更新到了目标位置**，约在 t=200ms 就返回了，比 180ms 定时器晚一点点但已被 `progressRatio` 平滑衔接）。我们**绝不把代码上的回弹机理伪报成“已复现回弹”**。
- **真实动态问题 1（进度跳变与画面/数据严重脱节）**：用户松手后 **约 0.2s** 内进度条和当前时间文案就已经显示在 **46s（92%）**，仿佛瞬间秒开；但服务端 HTTP 日志显示：
  - 为了取 46s 对应的码流数据，客户端发起了针对字节区间 **`59.9 MB – 71.78 MB`** 的 Range 请求；
  - 同一字节区间被请求了 **2 次**：第 1 次在序列后 `dt = 173.3 ms` 到达（耗时 1,450.1 ms 返回），**第 2 次又在 `dt = 1,626.1 ms` 再次请求同一区间 `59.9–71.78 MB`**（又耗时 1,450.2 ms，服务端发送完成时序列时间已过去约 **3.08 s**）。
  - 也就是说，进度条早已欢快地跳到 92%，而底层播放器为了这个画面足足拉了**两遍 11.88 MB 的远端数据**（第 1 次请求因新的 seek 或超时策略被取消重发），直到约 **3 秒后**才拿齐数据。慢网络下用户看到“进度条到了但画面卡死/黑屏数秒”，体验落差极大。
- **代码条件风险（[代码确认]，未实测触发）**：`scrubHoldTimer` 固定 180ms 硬切 `scrubbing = false`。`seekAbsolute` 在嵌入式 mpv 分支（`MpvPlayerController.cpp:1010–1023`）**不立即更新 `m_position`**（只有 Direct HDR 分支 `:1015` 才乐观写 `m_position` 并发 `positionChanged`）。如果某类流或后端（如严格等 demuxer 跳转确认才更新 `time-pos` 的网络流、或 `positionSynced` 延迟较大的 Direct HDR 返回路径）超过 **180 ms** 才更新 `time-pos`，那么 `scrubbing` 被强置 false 后，`progressRatio` 就会从 `scrubRatio` 切回**尚未更新的旧 `Player.position`** —— 造成进度条瞬间回跳再弹回的真实闪跳。

**可能根因（精确到文件行号）**

- `player/qml/player/PlayerControlBar.qml:117–122`：
  ```qml
  Timer { id: scrubHoldTimer; interval: 180; repeat: false; onTriggered: bar.scrubbing = false }
  ```
  `onTriggered` 是无条件把 `scrubbing` 置 false 的硬超时，不看 `Player.position` 是否已经到达 `pendingSeek` 目标。
- `player/qml/player/PlayerControlBar.qml:575–584`：`scrubMa.onReleased` 拖拽后调用 `Player.seekAbsolute(r * Player.duration)` 并 `scrubHoldTimer.restart()`，没有记录 `pendingSeekTarget` 或等待 seek 完成事件。
- `player/qml/player/PlayerControlBar.qml:454–456`（进度条 `progressRatio`）与 `:378`（`curTimeTxt`）：`bar.scrubbing` 一旦 false，显示值立刻只取决于 `Player.position`；组件没有独立的“正在缓冲目标 seek 位置”指示（缓冲菊花/半透明遮罩/目标刻度线与实际缓冲进度区分）。
- `player/qml/player/PlayerControlBar.qml:124–143`（`seekThrottle`）：拖动过程中 `queueSeek` 每 **60 ms** 允许发起一次 `Player.seekAbsolute`（节流器本身存在是好的），但在慢 HTTP 源上拖动会每秒向 mpv 投递最多 **16 次 seek**，每次 seek 都会打断上一次还没拉完的 HTTP Range 读取，造成大量半截连接取消与重连重下（解释了同区间多次请求的来源之一；松手时 `:578` 停掉 `seekThrottle` 再发最终 seek 若与上一次在途 seek 间隔极短，也会触发前一次请求作废重发）。
- `player/src/backend/MpvPlayerController.cpp:1010–1023`（`seekAbsolute`）：embedded 分支仅 `mpv_command_async(m_mpv, 0, {"seek", sec, "absolute", nullptr})` 并**不立即更新 `m_position`**，完全依赖异步 mpv 属性回调 `:3155–3156` 更新 `m_position` 并发 `positionChanged`。另外 mpv 缓存配置实测 `cacheMB` 为 32 MB（`MpvPlayerController` 网络缓存默认策略下，拖动远端视频时的 `cache`/`demuxer-cache-duration` 与 `network-timeout` 未针对慢链路交互式 seek 优化）。

**涉及模块**

`player`：`PlayerControlBar.qml`（拖拽状态机、seek 节流与缓冲状态展示）、`MpvPlayerController`（`seekAbsolute` 代次/seek 状态追踪与 mpv 网络缓存参数配置）。

**改进目标**

1. **用“Seek 完成确认”替代 180ms 盲猜定时器**：
   - 记录 `seekTargetSec` 与单调递增 `seekSeq`，松开拖动后进入 `seekPending` 状态：进度条可以显示**目标指示虚线/手柄**停在用户松手位置，同时主进度或缓冲条明确显示当前已缓冲位置，或者让主进度条平滑过渡但叠加醒目的 **“缓冲中”菊花/百分比**（避免“进度已到 92% 却卡画面”的错觉）。
   - 退出 `seekPending` 的条件改为：**收到 mpv `seek` 完成后的首次 `playback-restart` / 解码帧渲染事件，且 `positionChanged` 到达目标容差（±1.5s）内**；设置一个较长的兜底超时（如 **2.0s**）而不是 180ms 就贸然把 `scrubbing` 切回旧位置。这样无论 `time-pos` 在 50ms 还是 1s 到达都绝不回跳。
2. **慢源拖动减负**：对远程 HTTP/WebDAV 流（`path` 以 `http://`/`https://` 开头）拖动过程中降低 `queueSeek` 频率（如从 60ms 放宽到 **300ms**，或拖动期间只更新预览缩略图不发真实 seek，松手再一次性 seek——若已有缩略图预览图功能，配合预览图是最流畅的方案）；给 mpv 配置合理的 HTTP 连接复用与请求取消策略，避免拖动一次产生大量重下区间。

**可量化验收指标**

1. 慢源测试（对目标 seek 位置字节区间注入 **1.5s 响应延迟**）：
   - 拖拽松手后 UI 出现明确的“缓冲/加载中”可见反馈，进度条不再给用户“已瞬间播放至目标”的误导（目标位置与实际已解码位置在视觉上有区分，或主进度在确认前维持拖动值并显示 spinner）；
   - 在 **50ms–2s** 内任意延迟送达 `time-pos` 的单元/集成测试里，进度条显示比例**始终不出现回落到旧位置再弹回的反向跳变**（`min_ratio_after_release >= min(before_ratio, target_ratio) - 0.01` 或保持目标值直到数据就绪）；
   - 用户单次不来回晃动的拖拽（松手后固定目标）：针对目标字节区间的完整 Range 请求数 **≤ 1–2 次**（无因 60ms 节流追逐产生的大量半截取消请求）。
2. 本地 SSD 快速 seek 体验不退化：本地 1080p 视频拖拽松手后画面更新 p95 **≤ 150 ms**，无多余 loading 闪烁（目标到达在 50ms 内完成时不显示加载指示）。

---

### `P2-08` 软解时 `hwdec-current = "no"` 未归一化，直接渲染为 `"1920×1080 · no"`、`"硬件解码 (no)"`

- **严重级别**：P2
- **证据等级**：[已动态复现]（播放 1080p H.264 软解实测属性值与界面文本 + 屏幕截图）
- **影响范围**：所有没有启用硬件解码、或当前视频编码/色彩格式不被硬解支持而回退软解的播放会话（在 Linux 无 VA-API/NVDEC 环境、软件渲染环境、部分 HDR/10bit 格式回退场景中是**常态**）。一播放就能看到怪异的英文 `"no"` 插在中文界面里。

**问题表现（实测数据）**

Round 3 Section S4（截图 `/tmp/luma-audit/r3/shots/r3_m01_player_chrome_1280x780_1798450521930.png`）：
- C++ 侧字段实测：`codec = "h264"`，`Player.hwdecActive = "no"`，`Player.mediaInfo.hwdec`（`infoHwdec`）同样为 `"no"`。
- 播放器底部控制栏中间信息栏真实显示文本： **`1920×1080 · no · ~27.7 Mbps`**（`PlayerControlBar` 抓取的可见 `Text.text` 值与截图完全一致）。
- 同一字符串还流向其他界面位置（静态代码核实 QML 表达式）：
  - `TrackDrawer.qml:494`：`"硬件解码 (" + (Player.hwdecActive || "software") + ")"` → 在软解时用户看到的标题将是 **`"硬件解码 (no)"`** —— **标题写着“硬件解码”括号里却写“no”**，自相矛盾程度拉满；
  - `StatsOverlay.qml:217, 366`：信息浮层显示 `" · no"` 和 `"libmpv no"`；
  - `MediaInfoSheet.qml:77, 94`：媒体信息面板 `"HwDec: no (...)"` 和 `"v: no"`。
- 另一个相邻小瑕疵：`m_hwdecActive` 初始值（`MpvPlayerController.hpp:670`）是 `"auto"`，在收到第一次属性事件之前或某些遥测路径下，同样因为非空字符串直接显示 `"auto"` / `"硬件解码 (auto)"`。

**可能根因（精确到文件行号）**

- `player/src/backend/MpvPlayerController.cpp:3200–3202`（mpv 属性变化处理 `case 8`，监听 `hwdec-current`）：
  ```cpp
  if (*static_cast<char **>(prop->data)) {
      m_hwdecActive = QString::fromUtf8(*static_cast<char **>(prop->data));   // :3201 无任何归一化
      emit mediaInfoChanged();
  }
  ```
  libmpv 的 `hwdec-current` 属性在未使用硬件解码时的标准返回值就是字符串 **`"no"`**，于是 `m_hwdecActive` 被直接赋值为 `"no"`。
- `player/src/backend/MpvPlayerController.cpp:270–271`（Direct HDR / 遥测同步路径）：`const QString normHw = hw.isEmpty() ? QStringLiteral("software") : hw;` —— 只处理了空字符串，**没处理 `"no"` 和 `"false"`**。
- `player/src/backend/MpvPlayerController.hpp:670`：`QString m_hwdecActive = QStringLiteral("auto");` —— 初始哨兵值混入了对外展示属性，而不是用空或 `"software"`。
- QML 端错误地使用 JS 真值判断兜底：`Player.hwdecActive || "software"`（`PlayerControlBar.qml:762` 等）——在 JS 里 **`"no"` 是非空字符串，`Boolean("no") === true`**，`|| "software"` 根本不会触发！

**涉及模块**

`player`：`MpvPlayerController`（`hwdec-current` 归一化与初始值）、`PlayerControlBar.qml` / `TrackDrawer.qml` / `StatsOverlay.qml` / `MediaInfoSheet.qml`（解码模式本地化标签展示）。

**改进目标**

- 在 C++ 层做**唯一归一化出口**（例如静态函数 `normalizeHwdecName(const QString &raw)`）：
  - `raw` 为空、`"no"`、`"false"`、`"none"` → 返回 `"software"`；
  - `"auto"`（尚未启动探测完的瞬态）→ 在 UI 展示前也映射或单独状态处理为 `"software"`（或直接透传真实解码器如 `"vaapi"`/`"nvdec"`/`"vulkan"`，仅非软解硬件值原样保留）；
  - 同时提供人类可读的本地化展示属性（如 `hwdecDisplayLabel` 返回 `"软件解码"` / `"VAAPI 硬解"` / `"NVDEC 硬解"`），`TrackDrawer` 在软解时标题改为 `"解码方式（软件解码）"` 而不是 `"硬件解码 (software)"`（目前即使把 `"no"` 修成 `"software"`，`TrackDrawer` 仍会显示 `"硬件解码 (software)"` —— **括号里是 software 但标题叫硬件解码依然语义矛盾**，必须一并修）。
- QML 全部统一绑定归一化后的展示标签，删掉散布 5 处的 `|| "software"` 字符串拼接重复逻辑。

**可量化验收指标**

1. 软解播放 H.264（`hwdec=no`）时遍历 `PlayerView` 全对象树所有可见 `Text`，**不存在任何文本包含裸 `"no"` 或 `"auto"` 作为解码器值**；底部信息栏匹配格式为 `"<宽>×<高> · 软件解码 · ..."`（或明确本地化等价文案），**不出现 `" · no"`**。
2. 打开音轨/解码抽屉（`TrackDrawer`）：软解状态下不出现 `"硬件解码 ("` 开头的标签；应显示 `"解码方式：软件解码"`（或等价无矛盾表述）。
3. 若启用硬件解码（在具备 VA-API/NVDEC 的真实机器上）：底部信息栏正确显示对应硬解名称（如 `VAAPI`），不出现误判为 `software` 的情况（条件测试，标注在有 GPU 的环境执行）。

---

### `P2-09` `io_uring` 单测用编译期 `available()` 断言运行期回退导致 `cargo test` 失败；CI 不装 `liburing-dev` 零覆盖该路径

- **严重级别**：P2（开发者测试阻断 + CI 假绿盲区）
- **证据等级**：[已动态复现]（本机 `cargo test` 实跑 53/54 失败、`io_uring_setup` syscall 实测 `errno=1 EPERM`；CI 配置静态核实）
- **影响范围**：所有本机安装了 `liburing-dev` 的开发者在容器、Docker（默认 seccomp profile 拦截 `io_uring_*`）、CI 沙箱、gVisor 或禁用 io_uring 的系统上运行 `cargo test`；同时 CI 从未真正编译和执行过 `has_liburing` 分支代码。

**问题表现（实测数据）**

- `cargo test` 输出（`/tmp/luma-audit/baseline.log`）：`running 54 tests` → `53 passed; 1 failed`，失败项：
  ```text
  thread 'scanner::uring::tests::statx_batch_matches_std_metadata_when_available' panicked at src/scanner/uring.rs:144:13:
  assertion failed: !available()
  ```
- 环境探针实测：当前内核 `7.4.0-6-cachyos` 非常新，`/proc/sys/kernel/io_uring_disabled = 0`；直接用 Python `ctypes` 调用 Linux syscall `io_uring_setup`（x86_64 编号 425）返回 **`fd = -1, errno = 1 (Operation not permitted / EPERM)`** —— 即**系统支持 io_uring，但当前沙箱 seccomp 策略禁止该 syscall**。这正是 Docker 默认 seccomp、CI 容器、沙箱构建环境的典型状态。
- 检查生产回退逻辑：`scanner/mod.rs:149–166` 在 `statx_batch` 返回 `None` 或某项为 `None` 时逐条回退 `std::fs::metadata` —— **生产扫描功能本身没有出错，回退设计是健壮、正确的**（这点要明确肯定，不报成扫描数据丢失 bug）；问题纯粹出在**测试断言写错**和 **CI 配置没覆盖**。
- 对比 CI 配置（`.github/workflows/ci.yml:31–37`）：`rust-hub` job 安装测试依赖时只安装了 `ffmpeg libturbojpeg libpng16-16t64 libwebp7`，**没有安装 `liburing-dev`**（GitHub `ubuntu-24.04` runner 默认也不预装 `liburing-dev`）。因此 CI 上 `build.rs` 检测 `pkg-config --exists liburing` 失败，根本不编译 `uring_shim.c`，测试里的 `statx_batch` 永远走 `#[cfg(not(has_liburing))]` 桩函数返回 `None` → `available()` 为 `false` → CI 测试“绿灯通过”，**`has_liburing` 下的全部 Rust FFI 代码和 C shim 在 CI 一次都没被编译或测试过**。直到开发者在自己装了 `liburing-dev` 的机器上跑 `cargo test` 才突然爆雷。

**可能根因（精确到文件行号）**

- `hub/src/scanner/uring.rs:116–120`：`pub const fn available() -> bool { cfg!(has_liburing) }` —— 注释也写得很清楚：“Returns true when **this build includes** the io_uring/liburing fast path”，是**编译期链接能力**，不是运行期 `io_uring_setup` 可用性。
- `hub/src/scanner/uring_shim.c:23–24`：`if (io_uring_queue_init(batch_max, &ring, 0) < 0) return -1;` —— 运行期因 seccomp/内核/权限返回 `-1`。
- `hub/src/scanner/uring.rs` `ffi::statx_batch` 内 `if rc != 0 { return None; }`：把 shim 的 `-1` 转成 `None` 返回（这符合“回退”设计）。
- `hub/src/scanner/uring.rs:134–145`：单测写：
  ```rust
  if let Some(stats) = statx_batch(&paths) {
      ... // 验证 statx 结果正确
  } else {
      // Non-Linux/older kernel fallback path.
      assert!(!available());   // :144 错误假设“返回 None 必然意味着编译时没启用 liburing”！
  }
  ```
  当编译时启用了 `has_liburing`（`available() == true`）而运行时 `io_uring_queue_init` 失败（返回 `None`）时，恰好进入 `else` 撞上 `assert!(!available())` panic。
- `hub/build.rs`（整个脚本，约 1–20 行）：通过 `pkg-config --exists liburing` 决定是否编译 `uring_shim.c` 并输出 `cargo::rustc-cfg=has_liburing` 和 `cargo::rustc-link-lib=uring` —— 纯构建期环境检测。
- `.github/workflows/ci.yml:31–37`：`rust-hub` 测试安装步骤遗漏 `liburing-dev`，导致 CI 配置与本地完整依赖配置不一致，产生“CI 绿、开发机红”的环境漂移。

**涉及模块**

`hub`：`scanner/uring.rs`（测试断言逻辑）、`scanner/uring_shim.c`（运行期错误返回与可选的诊断）；CI：`.github/workflows/ci.yml`。

**改进目标**

- **修正测试语义**：`else`（`statx_batch` 返回 `None` 的回退分支）本来就是设计用来处理“运行期不可用”的合法情况，断言应当验证**回退路径的等价正确性**（例如直接拿 `std::fs::metadata` 对每个 path 再算一遍对照，或在 `None` 时仅确认调用不 panic、不泄露 fd/内存），而**绝不能断言 `!available()`**（编译期特性与运行期是否被 seccomp 拦截无关）。
- **让 CI 同时覆盖两种构建模式**：CI `rust-hub` job 安装 `liburing-dev`（一行 apt 依赖即可），这样默认 CI 编译 `has_liburing` 代码并用本测试覆盖 FFI 正确性；再加一个 matrix 变体（或不装 liburing 的对照 job）覆盖无 liburing 的桩回退分支。这样无论 seccomp 是否拦截 `io_uring`，测试都能验证实际行为（可用时校验批量结果与 `std` 一致；EPERM 时校验安全回退返回 `None`），且两种代码路径都真正进入 CI 编译门禁（配合 `-D warnings` 还能检查 FFI 未用代码警告）。

**可量化验收指标**

1. 三种环境分别运行 `cargo test --manifest-path hub/Cargo.toml` 全部 **54/54 通过（rc=0）**：
   - (a) 本机已装 `liburing-dev` 且 seccomp 放行 `io_uring`；
   - (b) 本机已装 `liburing-dev` 但 seccomp 拦截 `io_uring`（当前环境 `errno=EPERM`，或通过 `unshare`/seccomp 测试包装模拟 EPERM）；
   - (c) 未安装 `liburing-dev`（`has_liburing` 关闭）。
2. CI 流水线 `ci.yml` 中有 job 显式安装 `liburing-dev` 并通过 `pkg-config --exists liburing` 前置断言确认 `has_liburing` 确实开启（防止以为测了实际没编译进去）；CI 日志中 `statx_batch_matches_std_metadata_when_available` 在两条路径（可用/EPERM 回退）均被真实执行且结果一致。

---

### `P2-10` 自动化测试金字塔断层：CI 不跑 E2E/压测、QML 测试仅 1 个文件；E2E 管道缓冲/socket 探活/信号清理脆弱

- **严重级别**：P2（质量工程防线缺失，直接导致本报告大量 P0/P1 问题能在 CI 全绿下合入主干）
- **证据等级**：[已动态复现]（`verify_e2e.py` 失败日志、`SIGTERM` 后 socket 文件残留于磁盘、基线 ctest 仅 2 项）+ [代码确认]（CI workflow、CMake `add_test`、PIPE 未实时排空的阻塞条件与 `wait()` 不排空管道的条件）
- **影响范围**：整个项目的持续集成与发布可信度；所有未来回归缺陷的拦截能力。

**问题表现（实测与配置核实）**

1. **CI 完全不运行端到端测试和压测**：
   - 通读 `.github/workflows/ci.yml` 全部 3 个 job（`rust-hub`、`color-and-packaging`、`cpp-player`）：
     - `rust-hub` 只跑 `cargo fmt`、`cargo clippy`、`cargo test`（且没覆盖 liburing，见 `P2-09`）；
     - `color-and-packaging` 只跑 `test_color_math.py`、`py_compile`、shell `bash -n`、desktop/AppStream 校验；
     - `cpp-player` 只跑到 `ctest --test-dir build --output-on-failure`（`ci.yml:94–95`）就结束了 —— **没有任何一步运行 `tests/verify_e2e.py` 或 `tests/performance_stress.py`**！
   - 讽刺的是 `verify_e2e.py` 头部注释明确写着它专门验证“ZERO QML stderr TypeError/ReferenceError on startup & across all routes”、空库内存基线 RSS、线程数、FTS5 检索、MCP 安全等核心指标 —— 这些断言**在 CI 里从未被执行过**。
2. **C++ / QML 自动化测试覆盖极窄**：
   - `ctest` 只有 **2 个测试项**（基线实测 `100% tests passed out of 2`）。
   - `player/CMakeLists.txt:359–369`（HEAD 行号）的 `luma_qml_tests` 只把 `-input ${CMAKE_CURRENT_SOURCE_DIR}/tests/qml` 传给 QuickTest runner（并在 `:371` 设置 `QT_QPA_PLATFORM=offscreen` 离屏运行）；而 `player/tests/qml/` 目录下**只有 1 个文件 `tst_luma_components.qml`（4,108 B，运行耗时仅 0.15s）**。
   - 项目有 41+ 个 QML 文件（现在含未跟踪更多）、复杂的 `Main.qml` 快捷键矩阵、路由 Loader、`MediaLibraryModel` 与 HubClient 交互、历史删除撤销、`SearchDropdown` 双防抖 —— **QML 交互层几乎裸奔**，因此 `Ctrl+K` 暂停播放、Space 双触发、历史删除假成功、分页 reverse 错序全部在测试盲区里自由生长。
3. **`verify_e2e.py` 测试脚手架自身脆弱（[代码确认] + 部分已复现）**：
   - **stdout/stderr PIPE 从不实时排空**：
     - `hub_proc = subprocess.Popen(..., stdout=subprocess.PIPE, stderr=subprocess.PIPE)`（`:361`）：从启动到 `:701–702` 结束时 `hub_proc.send_signal(SIGTERM); hub_proc.wait(timeout=5)`，**整个过程中没有任何线程或 `communicate()` 读取 `hub_proc.stdout` / `hub_proc.stderr`**。Linux 管道缓冲默认只有 **64 KiB**（本环境内核甚至常配 16–64 KiB），一旦 Hub 在测试期间打印的日志超过管道容量，Hub 进程会在 `write()` 上**阻塞**——轻则测试变慢/假超时，重则因写日志阻塞导致运行时锁等待而挂死，`wait(timeout=5)` 抛 `TimeoutExpired`（`:702` 处没有 try/except 包裹 `TimeoutExpired`，直接崩溃；`finally` 里虽然做了 `kill()` 但前面的断言失败已经产生误导）。
     - `player_proc` 同样 `stdout=PIPE, stderr=PIPE`（`:399`）直到 `:687` 最后一步才 `player_proc.communicate()`；`luma-cinema` 开启 mpv debug/verbose 或 libplacebo shader 编译日志后很容易突破 64 KiB 提前阻塞 mpv 线程。
   - **探活只看文件存在**（`:401` `wait_for_file(verify_sock, 10.0)`），不检查进程存活也不尝试 RPC 握手；异常路径 `unix_rpc`（`:122` `connect`）抛错时没有把已缓冲的 stderr 带出（已在 `P0-02` 实测踩中并给出 `verify_e2e.log` 铁证）。
   - **播放器 SIGTERM 后 socket 文件残留**（已在 `P0-02` 中实测确认 `/tmp/luma-audit/r4/rt/lumacinema-verify.sock` 和 `r4b/rt/lumacinema-verify.sock` 在 `terminate()` 后依然留在磁盘上，根因为 `main.cpp` 无 `SIGTERM` 处理器导致 `VerificationServer.cpp:97–102` 析构清理不执行）。虽然 `VerificationServer` 下次启动时 `:91` 有 `removeServer` 清理（这一点是对的，不会永久卡死下次启动），但在测试并跑或快速重启的窗口期，旧 socket 文件会让 `wait_for_file` 瞬间误判“新进程已就绪”。

**可能根因（精确到文件行号）**

- `.github/workflows/ci.yml`（全文 1–97 行，见文件末尾 `:94` `Run CTest`）：缺少 E2E 与 stress 测试执行步骤，也没有安装运行 E2E 所需的 `xvfb` / `mesa-utils` / Vulkan lavapipe（`mesa-vulkan-drivers`）或软件 OpenGL 运行依赖。
- `player/CMakeLists.txt:346–370`（HEAD 行号）：CTest 只注册 `luma_unit_tests` 和 `luma_qml_tests` 两个目标。
- `player/tests/qml/tst_luma_components.qml`：唯一 QML 测试文件，仅 4,108 字节，只覆盖少量组件静态属性而非完整交互链路。
- `tests/verify_e2e.py:361, 399, 687, 700–703`：PIPE 句柄只写不读直至末尾，Hub 收尾用 `wait()` 而非 `communicate()`；`:401–405` 文件存在性探活与未包装的 `unix_rpc`；`tests/verify_e2e.py:122` 连接异常直接上抛。
- `player/src/main.cpp`（无 `SIGTERM` 信号处理）与 `player/src/verify/VerificationServer.cpp:94, 97–102`（socket 创建在窗口/RHI 就绪前，析构清理依赖 Qt 正常退出）。

**涉及模块**

`ci`：`.github/workflows/ci.yml`；`player`：CMake 测试配置、`player/tests/`（C++ 与 QML 测试）、`main.cpp` / `VerificationServer.cpp` 退出清理；`tests`：`verify_e2e.py` 与 `performance_stress.py` 接入。

**改进目标**

- **把测试做成能抓虫的防线，而不是摆设**：
  - 修复 `P0-02` 后，在 CI 的 `cpp-player` job 中加入无头运行环境（安装 `xvfb` / `libgl1-mesa-dri` / `mesa-vulkan-drivers`（lavapipe 软件 Vulkan 可在 CI 无 GPU 跑通 Vulkan 路径！`mesa-vulkan-drivers` 提供 `lvp_icd`），并允许 `QSG_RHI_BACKEND=opengl`/`software` 作为对照矩阵），实际执行 `python3 tests/verify_e2e.py` 并要求 **退出码 0**。
  - 扩充 QML 测试：新增 `tst_shortcuts_and_routes.qml`（覆盖 `Ctrl+K` 不暂停播放、Space 在聚焦按钮上只触发一次、`anyModalOpen` 抽屉门控、Escape 层级）、`tst_search_dropdown.qml`（防抖、关闭残留）、`tst_history_model.qml`（加载更多与过滤）——纯 QML `QtTest` 写这类逻辑测试不需要重型视频解码（用 mock `Hub`/`Player` 单例测试上下文即可在 2s 内跑完）。
  - C++ 层给 `MediaLibraryModel` 补针对**服务端预排序 keyset 页序列**的直接单元测试（复现 `P0-01`），保证 CI 不依赖图形环境也能 100% 抓住分页错序。
- **修复 `verify_e2e.py` 测试脚手架自身**：
  - `hub_proc` 和 `player_proc` 的 `stdout`/`stderr` 重定向到临时日志文件（`open(..., 'w')`）而非无人读取的 `PIPE`（彻底消除 64 KiB 管道写满死锁）；或者起一个后台守护线程持续 `readline()` 追加到内存 ring buffer（保留末尾 500 行供报错打印）。
  - 探活改为“进程存活检查 + 真正完成一次 `hub.ping`/`dump_process_stats` RPC”而非只看文件存在；任何异常在 `except` 中统一附带读取的 player/hub 日志尾部 100 行再抛出带上下文的 `AssertionError`。
  - Hub 收尾改为 `hub_proc.communicate(timeout=5)`（若仍用 PIPE）替代裸 `wait()`。

**可量化验收指标**

1. CI `ci.yml` 包含真实运行 `tests/verify_e2e.py` 的步骤，且在被审计主干 HEAD 上能稳定通过（在 CI runner 无物理 GPU 情况下连续跑 3 次，成功率 **100%**，单次耗时 ≤ 3 min）。
2. CI 具备覆盖 `Main.qml` 快捷键/路由、搜索下拉、历史模型的 QuickTest 用例（至少新增 **15 个**针对交互行为的 `test_*` 函数，QML 测试总运行时间 **≤ 10s**），并纳入 `ctest` 随 `cpp-player` job 强制运行；人为在 `Main.qml` 重新引入 `Ctrl+K` 切路由或 `Space` 双触发任一缺陷时，CI 必须在 5 分钟内变红。
3. `MediaLibraryModel` 12 种排序×方向游标分页一致性测试进入 `luma_unit_tests`（`ctest` 必跑），再引入 `std::reverse` 或错误平局键立刻测试失败。
4. `verify_e2e.py` 在测试期间向 player/hub 注入产生 > 2 MB stderr 日志的负载时，测试依然正常完成不死锁（证明 PIPE 阻塞已根除）；人为杀掉 player 进程时，错误输出 100% 包含 player stderr 尾部日志。

---

## 5. P3 低严重度 / 细节打磨问题（7 项）

### `P3-01` Escape 一次/两次或点击外部关闭搜索下拉后查询与海报墙过滤残留；最近搜索词点击不收起下拉

- **严重级别**：P3
- **证据等级**：[已动态复现]（Escape 1 次、Escape 2 次与外部鼠标点击后属性实测与截图）；最近搜索词点击路径为 [代码确认]
- **影响范围**：通过全局搜索过滤片库后想快速恢复全库视图的用户；Esc 是 PC 用户取消/复位搜索最本能的按键，连续按两次 Esc 仍保留过滤容易让人困惑。

**问题表现（实测数据）**

Round 4B `b5_*`（在输入 `"Interstellar"` 后 `activeSearchQuery = "Interstellar"`、`topBarShell.searchText = "Interstellar"`、`searchDropOpen = true`）：
- 按第 1 次 `Escape`：`dropOpen` 变 `false`，`searchText` 仍为 `"Interstellar"`，`activeSearchQuery` 仍为 `"Interstellar"`，搜索输入框失去焦点（`isEditingText` 变 `false`）。
- 再按第 2 次 `Escape`：`dropOpen` 仍为 `false`，`searchText` 与 `activeSearchQuery` **依旧保持 `"Interstellar"`**（第二次 Esc 落在 `Main.qml` 的全局 Escape 处理上，非全屏且无抽屉时不返回也不清搜索）。
- 重新打开下拉后在窗口空白处点击（模拟真实鼠标 `(640, 400)`）：`dropOpen` 从 `true` 变 `false`，但 `searchText` 和 `activeSearchQuery` **依然都是 `"Interstellar"`**。
- 截图 `/tmp/luma-audit/r4b/shots/r4b_after_2_escapes_1798451320752.png`：右上角搜索框里留着 `"Interstellar"`，Hero 主视觉停留在 **`Interstellar 0078`**，下方海报墙也全是过滤后的结果（且标题栏截断成 `典藏片库 · 300（已加载 30…`，用户一眼看去以为全库就只有 300 部，并不知道是处于搜索过滤状态——见 `P3-02`）。
- 附带代码确认的不一致：`SearchDropdown.qml:230` 点击“最近搜索”词标签触发 `drop.queryPicked(...)` → `ProgressiveTopBar.qml:419–422` 的 `onQueryPicked` 只设置 `searchInput.text = q` 和 `bar.searchSubmitted(q)`，**没有把 `bar.searchDropOpen` 置回 `false`** —— 点击最近搜索词后下拉框不收起，而在输入框里按 Enter（`:355`）却会收起。

**可能根因（精确到文件行号）**

- `player/qml/components/ProgressiveTopBar.qml:373–376`：
  `Keys.onEscapePressed: { bar.searchDropOpen = false; searchInput.focus = false }` —— 只关闭下拉、撤焦点，不清除 `bar.searchText` 与 `bar.searchSubmitted("")`（也未触发 `activeSearchQuery` 复位）。
- `player/qml/components/ProgressiveTopBar.qml:90–95`：全窗口透明背景遮罩 `MouseArea.onClicked` 同样只执行 `bar.searchDropOpen = false; searchInput.focus = false`。
- `player/qml/Main.qml:21, 870`：`win.activeSearchQuery` 只在 `onSearchSubmitted(q)`（`Main.qml:866–870`）里被改写；清空输入框（手动全选按 Delete/Backspace）会经 `searchDebounce` 160ms 后触发 `searchSubmitted("")` 才清除过滤，但按 Esc 不会触发 `searchSubmitted`。
- `player/qml/components/SearchDropdown.qml:230` 与 `ProgressiveTopBar.qml:419–422`：`queryPicked` 信号路径漏了 `bar.searchDropOpen = false`（对比 `onAccepted` 和 `onClosed` 都有收起处理）。

**涉及模块**

`player`：`ProgressiveTopBar.qml`（Escape、背景点击、`onQueryPicked` 处理）、`Main.qml`（`activeSearchQuery` 生命周期）。

**改进目标**

- 采用分级 Esc 语义并做到**视觉状态可感知**：
  - 第 1 次 Esc（下拉打开且输入框聚焦时）：关闭下拉、输入框失焦，若 `searchText` 与当前已应用的 `activeSearchQuery` 不一致（用户改了字但没回车）则回滚显示文本；
  - 下拉已关闭但 `win.activeSearchQuery` 非空时，再按 Esc（或点击搜索框旁显式出现的 **`×` 清除按钮**）应**清除搜索词与 `activeSearchQuery` 恢复全库**（并通过 `Hub.refreshLibrary("", ...)` 立即刷新）；
  - 当 `activeSearchQuery` 非空时，在片库标题栏旁显示一个醒目的可点击清除筛选胶囊（如 `搜索："Interstellar" ×`），让用户永远知道当前不是全库视图。
- `onQueryPicked` 与按 Enter 选中行为对齐：点击最近搜索词后立即执行搜索并收起下拉。

**可量化验收指标**

1. 搜索 `"Interstellar"` 使海报墙处于过滤状态后：关闭下拉（按 Esc 或点空白）后，用户能从搜索框清除按钮或筛选胶囊一键清空；对连续按两次 Esc 的产品定义行为做测试断言（若定义为第二次清过滤，则第二次 Esc 后 `activeSearchQuery === ""` 且 `searchText === ""`）。
2. `activeSearchQuery.length > 0` 时界面上存在**可见的激活搜索状态指示/清除入口**（不只是搜索框里一行未聚焦的小字）；点击清除入口后 500ms 内 `Hub.libraryModel` 恢复为无 `query` 的首页结果（抓包确认发出 `query` 为空或不带 `query` 的 `library.list`）。
3. 点击“最近搜索”列表中的任意词：立即提交该词查询且 `searchDropOpen` 在 100ms 内变为 `false`。

---

### `P3-02` 片库标题栏计数混用“显示行数”与“原始加载数”且 210px 定宽把真实总数截成省略号

- **严重级别**：P3
- **证据等级**：[已动态复现]（截图截断文本）+ [代码确认]（两个计数变量的不同量纲与宽度截断）
- **影响范围**：所有浏览片库的用户在查看库规模、加载进度或过滤结果数量时。

**问题表现（实测数据）**

- 实测多张运行截图（如 `/tmp/luma-audit/r4b/shots/r4b_after_2_escapes_1798451320752.png`）：片库工具栏左侧标题显示为 **`典藏片库 · 300（已加载 30…`** —— 末尾直接是省略号，真正的总数部分被切掉。
- 产生混淆的双重原因：
  1. **宽度截断**：文本被强制限制在最大 `210px` 并 `elide: Text.ElideRight`（右侧省略）。当 `libraryHasMore == true` 时字符串形如 `"典藏片库 · 300（已加载 300 / 6,003）"`，在 15px 中文字体下前 13 个字符就吃掉 210px，括号里的 `/ 6,003` 永远显示不出来，用户只读到“典藏片库 · 300（已加载 30…”。
  2. **两个数字单位（量纲）不一致**：表达式前半段用 `Hub.libraryModel.count`（`LibraryView` 开启默认 `groupSeries=true` 剧集合并后的**展示卡片/行数**），括号里“已加载”却用 `Hub.libraryLoadedCount`（**未合并的原始媒体文件条目数**）。实测 `P2-01` 里 `loaded=1200` 时 `modelCount=801`：于是界面会出现自相矛盾的 **`典藏片库 · 801（已加载 1200 / ...）`** —— 前面的数（801）比“已加载”（1200）还小，读者根本看不懂哪个是影片数。

**可能根因（精确到文件行号）**

- `player/qml/views/LibraryView.qml:1423`：
  `text: (...) + " · " + Hub.libraryModel.count + (Hub.libraryHasMore ? "（已加载 " + Hub.libraryLoadedCount + " / " + Hub.libraryTotal + "）" : "")`
- `player/qml/views/LibraryView.qml:1425`：`width: Math.min(implicitWidth, 210); elide: Text.ElideRight`。
- `player/src/core/MediaLibraryModel.hpp:68`（`m_groupSeries = true`）与 `MediaLibraryModel::rebuildDisplayItems`（把同剧集分集折叠为代表卡片）：导致 `model.count`（分组后行数）与 `libraryLoadedCount`（原始条目数）口径不同（工具栏旁边的过滤器 chips 还横向占据空间，`Row` 挤压时 210px 上限更容易触发）。

**涉及模块**

`player`：`LibraryView.qml`（工具栏标题文本与宽度自适应）、`HubClient` / `MediaLibraryModel`（统一口径的总数展示字段）。

**改进目标**

- **只向用户呈现一个清晰、口径统一的数字**：
  - 默认按“影片/剧集卡片数”或“总媒体文件数”二选一，文案明确区分（例如统一用服务端 `libraryTotal` 作为当前过滤下的匹配总数，格式为 `典藏片库 · 6,003` 或 `典藏片库（共 6,003）`；加载中追加简短轻提示 `已加载 1,200`，并用 `Layout.fillWidth` / 去掉 210px 硬上限、给足可用宽度避免把数字截断在半截）。
  - 若产品希望表达剧集合并后的结果数，标题就直接显示合并后的统计总数（需要服务端给出 grouped total，或仅显示 `已加载 X 部` 而明确单位是“部”），不要把 `model.count` 和原始 `loadedCount` 塞进同一个分式里。

**可量化验收指标**

1. 在 50,000 条原始库（默认 `groupSeries=true`）与搜索过滤（如 `Interstellar` 对应总数 1,000）两种情况下，标题栏文本**完整显示无省略号截断**（`text` 实际渲染宽度 ≤ 可用布局宽度，且截图 OCR/文本匹配不含 `"…"` 截断 `libraryTotal` 数字）。
2. 标题栏展示的数字口径唯一且与过滤条件一致：过滤 `"Interstellar"` 时标题里的总数等于当前过滤下服务端 `libraryTotal`（1,000）或明确标注的合并后总数，不再出现 `· 801（已加载 1200` 这种前后倒挂数字。

---

### `P3-03` 历史卡片并列展示三个时间，静态历史展示“从现在起算的播完时刻”易误导

- **严重级别**：P3
- **证据等级**：[已动态复现]（界面文本提取与截图 `r4_a03`）+ [代码确认]（`Theme.formatEndsAt` 公式与原始字段拼接）
- **影响范围**：查看“播放记录”页每条记录信息的用户。

**问题表现（实测数据）**

- 历史卡片第二行实测呈现格式为（截图 `r4_a03` 及属性抓取一致）：
  `看到 07:30 / 20:00 · 17:57 播完` 紧接着在右侧 12px 间距外放着 `2026-12-18 17:45:15`（三个时间紧挨着连成一串）。
- 两个体验问题：
  1. **“17:57 播完”是动态墙钟推算值，放在静态历史卡片上没有语境**：`Theme.formatEndsAt` 的算法是 `当前系统时间(Date.now()) + 剩余播放秒数` —— 它表达的本意是“**如果现在立刻接着看，大约几点能看完**”。但历史页里的影片此刻根本没在播放，旁边的卡片可能还停留在 10 天前；显示一个孤立的 `17:57 播完` 紧挨着历史时间戳，用户容易困惑“它是 17:57 看完的吗？”（如果是今天 17:57 播完的，那旁边又有个日期时间，语义重叠混乱）。
  2. **原始 SQL 时间戳直接上屏**：`lastPlayedAt` 原样输出 `YYYY-MM-DD HH:MM:SS`（带连字符、带精确到秒的 `:15`），而左侧片长格式又是 `MM:SS`，格式风格混杂，视觉上偏“开发者调试数据”而非打磨后的影音产品文案。

**可能根因（精确到文件行号）**

- `player/qml/views/HistoryView.qml:306–313`：
  - `:306` `endClock: !histCard.finished ? Theme.formatEndsAt(...) : ""`；
  - `:309–310` 拼出 `"看到 " + ... + " · " + endClock + " 播完"`；
  - `:313` `text: histCard.it.lastPlayedAt || ""` 原样绑定数据库字符串，未做任何日期本地化格式化（如“10 天前”“昨天 18:30”或相对时间）。
- `player/qml/theme/Theme.qml:248–255`：`formatEndsAt` 第 `:251` 行 `var end = new Date(Date.now() + rem * 1000)` 用当前时间推算，函数本身适合播放器当前播放 HUD 右上角（正在播放时提示“几点播完”非常贴心），只是被直接复用到了历史列表卡片上。

**涉及模块**

`player`：`HistoryView.qml`（副信息文案与日期格式化）、`Theme.qml`（`formatEndsAt` 使用场景约定，函数本身无需改公式）。

**改进目标**

- 播放器内的“几点播完”留在播放 HUD；历史卡片左侧保留简洁清晰的 `"看到 07:30 / 20:00（38%）"` 或进度条+百分比（当前右侧已有 `38%` 和进度条，左侧不必再重复堆砌），右侧时间统一用友好的本地化相对日期格式（如 `今天 17:45`、`昨天 21:10`、`12 月 16 日` / `2026-12-16`，鼠标悬停 tooltip 再显示精确到秒的完整时间）。

**可量化验收指标**

1. 未播放状态的历史列表卡片上不再出现“XX:XX 播完”字样的墙钟预测文本（除非明确冠以“现在续播约 … 播完”的完整说明，但推荐历史页直接去掉）。
2. 卡片上的 `lastPlayedAt` 不再直接显示裸 `YYYY-MM-DD HH:MM:SS`（含冒号秒数），而是按相对日/短日期格式化；格式化后悬停提示仍可见精确时间。所有日期解析正确处理无效/空值（不显示 `"Invalid Date"`）。

---

### `P3-04` 控制栏 `prev`/`next` 图标在单视频时执行 ±30s seek 且硬编码 30s 不随 `seekStepSec`；队首“上一项”回退为 -30s

- **严重级别**：P3
- **证据等级**：[代码确认]（控制栏按钮图标、tooltip 条件表达式、`onClicked` 分支逻辑与实测 `seekStepSec` 默认值核对）
- **影响范围**：单视频播放时看底部图标猜功能的用户，以及多文件队列首部点击“上一项”的用户。

**问题表现（代码逻辑推导）**

- 底部控制栏左侧第一和第四个跳转按钮图标固定写死为 `prev`（⏮，通用的“上一集/回到开头”图形）和 `next`（⏭，“下一集”图形）：
  - 在**单视频、无章节、队列为 1** 的常见场景下，它们的 tooltip 变成 `"后退 30 秒"` / `"前进 30 秒"`，点击执行 `Player.seekRelative(-30)` / `(+30)` —— **用“切集”图标表达“30 秒快退/快进”动作**，与旁边紧挨着的 `back10`（双三角回退 10 秒图标）视觉语义冲突，图标系统里若有专门的 `rotate-left`/`seek-30` 弯曲箭头图标才符合直觉。
  - **步长硬编码不一致**：这两个按钮回退/快进写死了 **30 秒**（`:629` `-30`、`:671` `30`），而紧挨着的 `back10`/`fwd10` 用的是用户可配置的 **`Player.seekStepSec`**（实测默认值为 **10s**）。用户进入设置把快进步长改成 60s 后，外侧两个按钮依然跳 30s，内测两个跳 60s。
  - **队列首部假“上一项”回退**：代码 `else if (!Player.playPrevInQueue()) Player.seekRelative(-30)`（`:629`），当 `queueCount > 1` 但当前已经在队列第 1 项时，tooltip 显示 `"上一项"`，用户点击它预期“没反应或回到本条开头”，结果 `playPrevInQueue()` 返回 false 后**在当前影片里倒退了 30 秒**（同样右端 `next` 在队尾时 tooltip 写“下一项”，点击却快进了 30 秒）。

**可能根因（精确到文件行号）**

- `player/qml/player/PlayerControlBar.qml:623–631`：
  - `:624` `iconName: "prev"` 固定图标；
  - `:625` tooltip 三分支条件（live / chapters>1 / queueCount>1 取“上一项” / 默认“后退 30 秒”）；
  - `:627–629` `onClicked`：`if (Player.isLiveStream) ... else if (Player.chapters.length > 1) ... else if (!Player.playPrevInQueue()) Player.seekRelative(-30)` —— 注意 `onClicked` 分支条件和 tooltip 的分支条件**不对应**：tooltip 第 3 个分支判断的是 `Player.queueCount > 1`，`onClicked` 第 3 个分支却是无条件的 `playPrevInQueue()` 返回值，导致 `queueCount == 1`（单项队列）时只要 `playPrevInQueue()` 内部逻辑在边界返回 false 也走 seek，而在 `queueCount > 1` 处于首项时 tooltip 说“上一项”实际却 seek -30。
- `player/qml/player/PlayerControlBar.qml:665–673`：右侧 `next` 完全对称的代码（`:667` tooltip、`:671` `seekRelative(30)`）。

**涉及模块**

`player`：`PlayerControlBar.qml`（左侧 prev/next 按钮组图标与分支逻辑）。

**改进目标**

- 图标跟随当前实际行为动态切换（tooltip 有 4 种含义，图标就应对应切换：频道/切集用 `prev`/`next`，章节用章节图标，纯 seek 用弯曲箭头或 `back10` 同款快退快进图标并标注 30s 数字）。
- 统一 seek 步长：纯 seek 分支也使用 `Player.seekStepSec`（或与 `seekStepSec` 明确区分但 tooltip 一致，不要让用户改设置不生效）；`queueCount > 1` 时按钮严格只执行“上一项/下一项”语义（在队首/队尾禁用按钮 `enabled: false` 或执行明确的“回到本片开头”，不要静默变成 ±30s seek）。

**可量化验收指标**

1. 单视频（`queueCount=1`、`chapters.length=0`、非直播）：外侧两按钮的图标名与 seek 动作一致（或明确使用快退/快进图标而非切集图标），点击后 `position` 变化量 = **`Player.seekStepSec`**（或 UI 上明示且固定的配置步长），修改 `Player.seekStepSec` 后两对按钮步长同步变化。
2. 多视频队列 `queueCount >= 2`：tooltip 为 `"上一项"`/`"下一项"` 时，点击（在非禁用状态下）**只切队列项、绝不触发当前视频内 ±30s seek**；处于队首/队尾时按钮视觉与交互状态明确（禁用或 tooltip 如实提示“已是第一项”）。

---

### `P3-05` 顶部胶囊在非 Vulkan/OpenGL 软光栅会话仍显示“Vulkan 直出”灰点文案，点击启动外部直出进程却无 tooltip 说明

- **严重级别**：P3
- **证据等级**：[已动态复现]（截图实测文案与运行时后端属性不符）+ [设计判断]（用户对“状态徽标 vs 动作按钮”的误读程度）
- **影响范围**：播放页顶部状态胶囊阅读者，以及好奇点击右上角“Vulkan 直出”胶囊的用户。

**问题表现（实测数据）**

- 本次审计 GUI 会话实际运行在 `QSG_RHI_BACKEND=opengl`、`LUMA_RHI_BACKEND=opengl`、`LIBGL_ALWAYS_SOFTWARE=1`（桌面 OpenGL + llvmpipe 软件光栅），且 `Player.directHdrActive == false`、`Player.mediaInfo.isHdr == false`、`hwdecActive == "no"`。
- 截图 `/tmp/luma-audit/r3/shots/r3_m01_player_chrome_1280x780_1798450521930.png` 右上角胶囊清晰可见：灰色圆点 + **`Vulkan 直出`**。
- 用户视角歧义：旁边是一个表示状态的圆点、文案是某种技术管线名称（很像“当前正在以 Vulkan 直出渲染”的状态灯，类似显示器 OSD 的输入源标识），但实际上当前根本没在用 Vulkan。更关键的是点击这颗胶囊会直接调用 `Player.launchCinemaDirectHdr()` **拉起一个独立的外部 mpv (`vo=gpu-next`) 原生窗口接管播放** —— 这是一个重大的播放模式切换动作，胶囊却没有任何 `tooltip` 说明“点击切换至独立 Vulkan Direct HDR 直出窗口（原生 mpv 接管）”，首次使用的用户点下去画面突然跳到另一个窗口会手足无措。

**可能根因（精确到文件行号）**

- `player/qml/player/PlayerView.qml:419–447`（HEAD 工作区此文件未改动，行号一致）：
  - `:420` `visible: !Player.isAudioOnly` —— 非纯音频就显示；
  - `:441` 状态圆点颜色：`Player.directHdrActive ? "#60a5fa" : (Player.mediaInfo.isHdr ? "#f5c451" : "#9aa2b1")`；
  - `:445–447` 文案三元式：`Player.directHdrActive ? "Direct HDR" : (Player.mediaInfo.isHdr ? "HDR 直出" : "Vulkan 直出")` —— 两个条件都不满足时**硬编码返回 `"Vulkan 直出"`** 作为普通 SDR 影片的默认文案，没有表达“当前为普通 libmpv 渲染，点击可切换至 Vulkan 直出”的动作含义。
- `player/qml/player/PlayerView.qml:454–462`：`MouseArea { id: directMa; onClicked: { if (Player.directHdrActive) Player.stopCinemaDirectHdr() else Player.launchCinemaDirectHdr() } }` —— 内部没有 `ToolTip` 或调用外部 `tooltip` 组件（对比紧邻下面的 `:466–474` 置顶 `IconButton` 有清晰的 `tooltip: "窗口置顶"` 和 `shortcutHint`）。

**涉及模块**

`player`：`PlayerView.qml`（右上角 `topRightRow` 直出胶囊文案与提示）。

**改进目标**

- 明确区分“当前状态”与“可执行动作”：
  - 胶囊文案在普通内嵌播放且未启用直出时改为动作/模式名，如 **`影院直出`** 或 **`切换原生直出`**（并配一个表示“外部窗口/切换”的小图标而非状态圆点，或保留圆点但 tooltip 完整说明）；
  - 增加明确 tooltip：未开启时显示 `"切换至独立 Vulkan Direct HDR 窗口播放（原生 mpv gpu-next 渲染；当前内嵌渲染：OpenGL/libmpv）"`，已开启时显示 `"退出独立直出并返回内嵌播放器 (快捷键 ...)"`；
  - 只有当前确实运行在 Vulkan RHI 后端时才在 tooltip 里写当前 Vulkan 渲染，避免文案名不副实。

**可量化验收指标**

1. 在非 Vulkan 后端运行时，悬停右上角直出胶囊出现的提示文本同时包含“当前后端/内嵌”与“点击将切换到独立 Vulkan 直出窗口”两个明确语义，不再让用户误以为当前正处于 Vulkan 渲染状态。
2. `directHdrActive` 为 true 与 false 两种状态下 tooltip 文案不同且与点击后的实际行为一致（开启 ↔ 关闭独立直出）。

---

### `P3-06` `HubClient` GUI 线程读缓冲逐行 `left`+`remove(0,...)`+`trimmed` 产生 O(n²) memmove 与多重拷贝；Hero 绑定每次拷贝最多 600 行 map

- **严重级别**：P3
- **证据等级**：[代码确认]（缓冲区切片与头部移除算法的复杂度与内存拷贝路径核实）
- **影响范围**：当多页 `library.list`、全量 `history.list`、`favorites.list` 等多条大 JSON 响应在相近时间到达并合并进一次 `readyRead` 事件时，GUI 线程解析循环会出现不必要的内存搬移峰值；Hero 轮播数据更新时的列表拷贝开销。

**问题表现（代码机制推导）**

- 假设一次 `m_sock->readyRead` 事件里 `m_readBuf` 拼接进了 8 条 `history.list`（各约 1.1 MiB）或若干 `library.list` 响应（总缓冲约 10 MB）：
  - 循环第 1 行：`m_readBuf.left(nl)` 先复制一份 1.1 MB `QByteArray`，`.trimmed()` 又产生一份副本字符串；随后 `m_readBuf.remove(0, nl + 1)` 把剩余约 9 MB 数据在内存里整体向前 `memmove`。
  - 循环第 2 行：再 memmove 剩余约 8 MB…… 处理 N 行总 memmove 量约为 `(N² / 2) × 平均行长`。N=10、行长 1 MB 时需搬移约 **55 MB** 内存并额外复制约 **20 MB** 字符串（而这些都是每帧 16ms 预算内的 GUI 主线程开销）。
  - 目前实测单次 `library.list` 解析本身在几毫秒级（未成为当前最大瓶颈，因此列为 P3 微优化而非 P1），但若大载荷（`P1-11`）叠加多请求并发回包，这一段属于“完全可以零拷贝/单次移动解决的白白浪费”。
- `LibraryView` 的 `displayItems` 绑定：每次任何依赖属性（`Hub.libraryItems`、`Hub.libraryModel.count`、`groupSeries`、`sortBy`、`sortAsc`）变化，都会调用 C++ `Hub.libraryModel.displayItems(0, 600)` —— C++ 用 `m_displayItems.mid(offset, limit)` 切出最多 **600 个 `QVariant`（每个内含一个 `QVariantMap`）** 组成新列表返回给 QML，而 `LibraryView` 的 Hero 轮播实际一屏只需要极少几个 Hero 项（Hero 自身只取前几位作为轮播候选，如缩略图轨 `: thumbnail strip` 显示 6 张图），却每次拉 600 行完整 map 转成 JS 对象供绑定访问。

**可能根因（精确到文件行号）**

- `player/src/ipc/HubClient.cpp:173`：`m_readBuf.append(m_sock->readAll())` 先把本次所有可读字节拼进累计缓冲；`:180–183` 循环用 `indexOf('\n')` 定位后每次 `left(nl)` + `trimmed()` + `remove(0, nl + 1)` 原地删头 —— 典型的 O(n²) 删头队列模式。
- `player/qml/views/LibraryView.qml:340–346`：
  ```qml
  readonly property var displayItems: {
      var _dep1 = Hub.libraryItems
      var _dep2 = Hub.libraryModel.count
      var _dep3 = Hub.libraryModel.groupSeries
      var _dep4 = Hub.libraryModel.sortBy
      var _dep5 = Hub.libraryModel.sortAsc
      return Hub.libraryModel.displayItems(0, 600)   // :346 每次取最多 600 行完整 map
  }
  ```
- `player/src/core/MediaLibraryModel.cpp:540`（`MediaLibraryModel::displayItems(int offset, int limit)`）：实现中返回切片列表拷贝（`mid` 分配新容器并逐项复制 `QVariant` 句柄，进入 JS 引擎时再把遍历到的 map 包装为 JS 对象）。

**涉及模块**

`player`：`HubClient`（`onSocketReadyRead` 行切分器）、`MediaLibraryModel`（专用轻量视图接口）、`LibraryView`（Hero 数据源绑定）。

**改进目标**

- `onSocketReadyRead` 用**偏移游标 + 单次压缩**：维护 `qsizetype readPos = 0`，在 `m_readBuf` 上从 `readPos` 起 `indexOf('\n', readPos)` 扫描整帧，仅对单行内容做视图/切片解析，循环结束后一次性 `m_readBuf.remove(0, readPos)`（整批最多 memmove 1 次而不是每行 1 次），并去掉多余的 `.trimmed()` 拷贝（JSON 解析器本身忽略首尾空白）。
- Hero 数据切片大小按 Hero 实际消费数量收敛（例如只提供 `heroItems(limit=12)` 的专用只读 Q_PROPERTY/接口返回精简字段，避免在 `countChanged` 等信号下频繁拷贝 600 行）。

**可量化验收指标**

1. 合成压力测试：一次性向 `m_sock` 灌入 **10 行各 1 MiB** 的合法 JSON-RPC 响应（约 10 MiB 合并缓冲）：`onSocketReadyRead` 在 GUI 线程内的缓冲处理+解析耗时较改造前基线**下降 ≥ 40%**（消除 55 MB 级 memmove），且 10 个请求回调**全部按序、内容完整、无丢包触发**。
2. Hero 绑定刷新时从 C++ 拷贝的列表长度 **≤ Hero 实际所需上限**（如 ≤ 20），不再为 Hero 拉取 600 行；Hero 海报与缩略图渲染结果与改造前完全一致。

---

### `P3-07` `test_color_math.py` 硬依赖 `numpy` 但 README 与依赖清单均未声明，本地按文档运行直接报错

- **严重级别**：P3
- **证据等级**：[已动态复现]（实跑 `python3 tests/test_color_math.py` 返回 rc=1 `ModuleNotFoundError`；README 与 CI 配置对比核实）
- **影响范围**：新加入项目的开发者、按 README 执行测试的贡献者、无全局 numpy 的发行版打包测试环境（如 Nixpkgs / AUR 在纯净 `make check` chroot 里跑测试会直接失败）。

**问题表现（实测数据）**

- 直接按 `README.md:45–46` 的说明执行 `python3 tests/test_color_math.py`：
  - 第 5 行 `import numpy as np` 立即抛出 **`ModuleNotFoundError: No module named 'numpy'`**，进程退出码 **1**（记录于 `baseline.log` `=== color math ===` 段）。
- 仓库根目录和 `tests/` 下**均不存在** `requirements.txt`、`requirements-dev.txt` 或 `pyproject.toml` 来声明这个 Python 依赖。
- `README.md:32–48` 的 “Build, Test & Install” 测试段落直接列出 `python3 tests/test_color_math.py` 而不提需要先装 `numpy`。
- CI（`.github/workflows/ci.yml:48`）在 `color-and-packaging` job 里单独做了 `python3 -m pip install --break-system-packages --no-cache-dir numpy`，所以 CI 里不会报错 —— 又一处“CI 自己做了隐式准备、本地按 README 就踩坑”的环境不一致（与 `P2-09` 的 `liburing-dev` 属同一类问题模式）。

**可能根因（精确到文件行号）**

- `tests/test_color_math.py:5`：`import numpy as np`（用于 3×3 矩阵构建、矩阵相乘和误差范数断言，如 `< 1e-8`）。
- `README.md:45–46`：直接给出运行命令但未声明前置依赖安装步骤。
- `.github/workflows/ci.yml:48`：CI 在步骤内联安装 `numpy`，未提取为共享依赖文件供本地和 CI 共用，导致依赖声明漂移。
- 本质审视：该测试只是解析 GLSL 着色器源码里的 **3×3 矩阵系数**并验证 4 色域 Oklab 正逆变换矩阵往返误差 `< 1e-8`、恒色夹角步进等 —— 3×3 矩阵乘法与 Frobenius 误差计算用 **20 行纯 Python `math` 标准库浮点运算**就能精确实现（双精度浮点精度达 `1e-15`，完全满足 `< 1e-8` 断言，CI 要求 `< 1e-8` 而 README `:11` 宣称 roundtrip `< 1e-8`），**根本不需要为一个矩阵乘法拉进 30+ MB 的 numpy 科学计算包**。

**涉及模块**

`tests`：`test_color_math.py`；文档与依赖管理：`README.md`（测试说明段）或新增 `requirements-dev.txt`（若团队坚持保留 numpy）。

**改进目标**

- 首选**零依赖去 numpy 化**：把 `test_color_math.py` 中使用的 `np.array`（3×3 reshape）、`@` 矩阵乘、矩阵求逆/范数替换为纯 Python `math` 实现的紧凑辅助函数，使 `python3 tests/test_color_math.py` 在**任何装了 Python 3 标准库的裸机/打包 chroot** 下直接可跑（也可顺手接入 `ctest` 或 CI 主测 job，减少环境特例）。
- 若保留 numpy：在仓库根提供 `requirements-dev.txt`（锁定最低版本），README 测试段第一步明确写出 `python3 -m pip install -r requirements-dev.txt`，CI 改为 `pip install -r requirements-dev.txt` 与文档共用同一事实源。

**可量化验收指标**

1. 在一个**未安装 numpy** 的全新 Python 虚拟环境（`python3 -m venv` 后确认 `pip list` 无 numpy）中：按 README 的步骤运行色彩数学测试，**退出码为 0**、全部断言通过（roundtrip 误差仍 `< 1e-8`）。
2. 测试脚本接入 CI 的方式与 README 命令**逐字一致**（CI 不执行任何 README 中没写的特殊 pip 安装步骤；或者 README 与 CI 都统一引用同一个依赖文件）。

---

## 6. 用户指定关键场景的交叉评估矩阵

用户特别要求覆盖“高负载场景、长时间使用、页面切换、复杂动画和资源释放”。下表将上述 32 项编号问题按这 5 类关键场景 + 启动/容错两个补充场景交叉归类，并标出尚受环境限制未实测的子项：

| 关键场景 | 本场景下暴露的核心问题（按严重度） | 关键实测证据摘要 |
|---|---|---|
| **高负载场景**（大库 5 万+、字幕百万级、多客户端并发、慢源/慢 NAS） | `P0-01`（客户端跨页排序崩塌、追加 300 行阻塞 GUI 最高 293.6ms）；`P1-03`（2 字 LIKE 扫百万字幕烧 3.85 核、全局信号量顺序缺陷拖慢 ping 至 3.73–5.73s）；`P1-01`（子串召回 0）；`P1-02`（键入单词 35 RPC / 7.7 MiB）；`P1-07`（进度回读放大）；`P2-06`（连接无上限洪泛） | `library.list` p95 在持续搜索压测下 `7.13 → 120.09 ms`；A 连接第 9 请求 parked 后新连接 ping `0.49 → 3,734.72 ms`；2,000 空闲连接 68ms 内全部接入 |
| **长时间使用**（连续播放数小时、后台听歌挂机、反复开关影片、连接长跑） | `P1-06`（隐藏页动画+PipeWire 频谱持续空转）；`P1-07`（Direct HDR 暂停亦 1Hz 保存 + 全量历史回读 ≈ 3.72 GiB/h）；`P1-12`（暂停最后一次保存失败无重试）；`P1-04`（一次假在线后数据永久陈旧）；`P2-05`（`stop()` 后 PSS 与线程数水位滞留）；`P2-06`（连接洪泛后 RSS 不归还 OS） | 纯音频在片库页播放 CPU 40.71%（0.41 核，其中真实音频链路 <0.02 核）；Direct HDR 暂停 10s 内 10 次 save + 10 次 list / 10.58 MiB；`stop()` 后 PSS 比基线高 ~138 MB、线程多 15 个 |
| **页面切换与路由导航** | `P1-05`（`Ctrl+K` 观影被切路由到片库并暂停）；`P1-06`（切离 `player` 仅改 opacity，后台子树继续动画与 meter）；`P1-11`（`syncRouteData` / `refreshAll` 大载荷批拉）；`P2-04`（History 等 Loader 销毁丢筛选与滚动，往返拉 2 次历史共 2.11 MiB）；`P3-01`（Esc/外点后搜索过滤残留） | `history→library→history` 往返销毁并重建实例（指针 `0x...210c0` → `0x...e990`），产生 4 RPC / 2.11 MiB 响应；`Ctrl+K` 后 `route=library, paused=true` |
| **复杂动画与动效流畅度**（拖拽进度条、黑胶旋转、视图切换过渡、加载更多） | `P0-01`（续页 remove/insert 万行级区间或 modelReset 打断滚动惯性并重建 delegate；主线程长列表重排）；`P2-07`（慢源拖动 60ms 节流追逐产生重复区间请求，180ms 硬超时）；`P1-08`（按钮动画/抽屉开启同时底层播放状态意外切换）；`P3-06`（大响应行切分 memmove） | `groupSeries=true` 默认排序续页 `insert 7,002 / remove 5,599`、平均位移 400.7 行；`year` N=40,000 单次追加 293.6ms；`Theme.reducedMotion=true` 停黑胶旋转使软件光栅环境整进程 CPU 从 9.10 核降至 1.70 核 |
| **资源释放与生命周期**（关闭文件、SIGTERM 退出、连接断开、委托销毁、QTimer） | `P2-05`（mpv 引擎线程池/堆内存 stop 后不回收至基线）；`P2-10`/`P0-02`（`main.cpp` 无 SIGTERM 处理导致 verify socket 残留、析构清理跳过；E2E 子进程 PIPE 不实时读可能撑满 64 KiB 管道）；`P1-04`（断连重连后状态机与计时器停摆）；`P2-06`（连接无空闲超时） | SIGTERM 后 `/tmp/.../lumacinema-verify.sock` 实测残留；正向确认：`HubClient` 的 per-RPC QTimer 在响应/超时/析构/`failAllPending` 均正确 `deleteLater()`，**无 QTimer 泄漏**；Hub 客户端断开后 FD 数能准确从 2,023 回落到 23（无 FD 泄漏） |
| **错误恢复与数据一致性**（补：Hub 重启、RPC 业务失败、磁盘/超时异常） | `P1-04`（假在线死锁）；`P1-09`（删除失败假成功 Toast + 幽灵撤销改库 + 撤销篡改时间戳）；`P1-12`（进度写失败静默丢弃）；`P0-03`（服务端规则主动清断点） | 注入 `history.remove` `{ok:false}` 后界面仍弹“已移除…”成功 Toast（卡片还在），点撤销把未删记录 `last_played_at` 改为 now |

### 6.1 受当前环境限制未实测的项（诚实声明，未纳入 32 项问题计数）

以下特性因当前测试机没有对应物理硬件，**本次没有做真实硬件验证，不对其下“有缺陷”的结论**；但建议在拥有硬件的实验室按括号内建议指标补测：

1. **真实 Vulkan 物理设备上的 `GL ↔ Vulkan external memory` 零拷贝互操作**（`main.cpp:111–115` 注释描述的架构）：无物理 Vulkan 设备，本次只能测 OpenGL 软件回退路径；建议在 Intel/NVIDIA/AMD 真机测 4K 120fps 播放时帧间 copy 次数、渲染延迟与 `hwdecActive` 准确性。
2. **原生 HDR 显示器 + Direct HDR `vo=gpu-next` 输出画质与切换衔接**：本环境为 SDR Wayland 输出且无 HDR 面板；建议在真 HDR 屏上测 SDR↔HDR 切换黑屏时长、Direct HDR 往返位置同步误差（验证 `P1-07` 修复后位置回传与进度保存一致性）。
3. **Practical-RIFE / NVOF 光流补帧在真实显卡上的功耗与显存占用**：代码依赖 `libvulkan` 计算着色器/NVOF，当前无 GPU 不可实测；建议测补帧开关开启/关闭时 4K 播放整机功耗增量（W）与掉帧率。
4. **HDMI TrueHD Atmos / DTS:X 源码直通（bitstream passthrough）**：无 AVR 功放与直通 EDID 音频设备，`PULSE_SERVER` 普通桌面接收端无法验证直通；建议在直通功放上测声道映射、采样率切换爆音（pop/click）与直通开启时 `MusicStage` 电平表逻辑是否误启解码（注意 `P1-06` 的 `wantSpectrum` 在直通模式下是否需要强制关闭 FFT）。

---

## 7. 已验证的工程优点（修复时请勿误伤）

为避免“为了修一个 bug 把好的设计改坏”，以下经代码与测试双重确认的优点应在重构时明确保留：

1. **服务端 keyset 游标分页 SQL 设计正确**：12 种排序×方向连拉 8 页零重复 ID、页大小完整，Rust 游标单测覆盖全排序；`LIMIT n+1` 探测 `hasMore` 精确。修复 `P0-01` 应让客户端去适配服务端顺序，而不是反过来改掉正确的 SQL。
2. **WAL 读写分离与写串行保护**：`db/mod.rs` 单写 `Arc<Mutex<Connection>>` + 4 读连接池（`lock_reader`）在普通负载下让列表 p50 维持在 ~5ms；Rust 单测 `wal_read_pool_serves_reads_without_blocking_on_writer_lock` 通过。修复 `P1-03` 的重点是把慢 LIKE 隔离出这个池，而不是废除读写分离。
3. **RPC 慢读保护、写超时与报文边界**：`api/mod.rs:171–174` 在 `dispatch_rpc` 完成后立即 `drop(permit)` 再序列化/写响应，保证不读响应的慢客户端不白占查询许可；`:182` 给正常响应写入包 5s 超时；`:137–155` 对单行超 1 MiB 与非法 UTF-8 返回明确 JSON-RPC `-32600` 错误帧而非静默截断。
4. **定时器按需启停设计（常规路径）**：`MpvPlayerController` 的 `m_progressTimer`（5s）只在 `hasMedia() && !m_directHdrActive && !m_paused` 时运行，`m_bitrateTimer`（1s）只在 `activeEmbedded && m_statsOverlayActive`（统计浮层打开）时运行（`MpvPlayerController.cpp:463–478`）——统计浮层不开就完全停掉码率轮询，这是很棒的功耗意识。`PipeWireController` 的 33ms `m_meterTimer` 也只在 `spectrumActive` 时运行（`PipeWireController.cpp:485–487`）——问题只在 QML 层在隐藏页一直传 `true`。
5. **暂停态极低 CPU 占用**：实测暂停视频/音乐并隐藏控制栏后，进程 CPU 仅 **1.25%–1.5% 单核**（`QSGRenderThread` 为 0.0%），说明 Qt Quick 场景图脏检查在画面静止时非常省电。
6. **原地进度更新与委托稳定性**：`HubClient::patchLibraryProgressInPlace`（`:319–346`）能直接更新 `MediaLibraryModel` 行进度而不触发 `modelReset`；Round 3 实测对 `Hub.refreshHistory()` 手动刷新且数据未变时，预先打标的 10 个历史卡片 **10/10 保持同一实例存活（100%）**。
7. **生命周期内 QTimer 与 FD 无泄漏**：
   - `HubClient` 为每个 RPC 创建的 `QTimer` 在正常响应（`:198–201`）、`failAllPending`（`:263–266`）和析构（`:79–84`）中均 `stop()` + `deleteLater()`，确认无定时器泄漏。
   - Hub 连接断开后 FD 能精确从 2,023 降回基线 23（无 socket FD 泄漏）；`VerificationServer` 启动前主动 `QLocalServer::removeServer` 清理旧 socket（`VerificationServer.cpp:91`）也是正确实践（仅缺优雅退出时的清理）。
8. **安全测试与参数化 SQL 素养高**：`cargo test` 53 个通过的用例中包含 SSRF loopback 拦截、DNS rebinding 防护、WebDAV 跨源凭据防泄漏、SQL `LIKE` 通配符 `%`/`_` 转义、密钥 keyring sentinel 0600 原子权限、Landlock 子进程沙箱隔离、迁移失败不推进 `user_version`、损坏行解码错误如实传播等高质量安全与健壮性测试。
9. **拖拽 seek 已有基础节流与键盘过滤意识**：`PlayerControlBar` 有 `seekThrottle`（`:124–143`）节流器，`Main.qml` 对文本输入焦点做了 `isEditingText` 检查（`:69–73`）防止在打字时按 `Space` 误暂停 —— 只是 `Shortcut` 与 `Keys` 之间以及抽屉状态之间还缺精细协调（见 `P1-08`）。
10. **最小窗口尺寸约束与核心布局鲁棒性**：实测 `minimumWidth=960 / minimumHeight=600` 生效且不可拖小；在 960×600 下片库首页、播放页、播放器抽屉（queue）均未出现可见控件越出窗口或互相压盖（详见第 8 节误报排除对详情页越界/重叠数据的甄别）；迷你播放条（mini player）在非播放页能正确显示媒体标题、进度与播放状态。

---

## 8. 误报排除与诚实修正记录

按“近乎苛刻”的标准，审计同样要审查审计者自身。以下假设在深入验证后被**证伪、修正证据等级或确认为探针伪影**，特此明确记录并从问题清单中剔除，避免团队浪费精力去修不存在的问题：

1. **【排除】“慢 HTTP seek 已实测复现进度条从目标值回弹到旧值”**
   - 假设来源：`scrubHoldTimer` 固定 180ms 切回 `scrubbing=false` 的逻辑推断。
   - 实际测量：在注入 1.45s HTTP 延迟的真实鼠标拖拽测试中，由于 libmpv 对 `time-pos` 做了乐观更新（t≈200ms 即到目标），`scrubbing` 转为 `false` 前后 `progressRatio` 一直保持在 `0.92`（`min_ratio_after_scrub_false = 0.92`，低于目标 0.25 以上的毫秒数为 **0**）。因此报告 `P2-07` **只把“进度提前跳变与取流滞后脱节/重复区间下载”标为已动态复现**，把 180ms 回弹明确降级为 **[代码确认] 条件性风险**，绝不混为一谈。
2. **【排除】“历史页每次 `history.list` 刷新都会销毁并重建全部卡片 delegate”**
   - 实际测量：Round 3 给 10 个可见卡片 `histCard` 写入唯一临时 `objectName` 标签后手动触发 `Hub.refreshHistory()`，刷新完成后 **10 个实例全部存活（存活率 100%）**，`ListView` 没有整表 reset 重建卡片。
   - 真正的问题是 **离开历史路由** 时 `Loader.active=false` 销毁整个 `HistoryView`（已单独列入 `P2-04`），而不是每次刷新重建委托。
3. **【排除】“历史卡片 `it.progress` / `item.durationSec` 字段名不存在导致进度显示 NaN”**
   - 核实：`hub/src/db/mod.rs:13–14` `MediaItem` 标注了 `#[serde(rename_all = "camelCase")]`，实测 `Hub.historyItems[0]` 的 29 个键中确实包含 `progress` 和 `durationSec`；截图中 `22%`、`38%` 等进度数字与卡片进度条显示正常。
   - `Theme.formatEndsAt` 也不是日期解析 bug（它做的是 `Date.now() + 剩余秒数` 推算“几点播完”），只是用在静态历史页文案歧义（已按 P3 如实归入 `P3-03`）。
4. **【排除】“960×600 最小窗口下票根工坊按钮与窗口最小化/设置按钮严重重叠”及“按钮重叠检测大堆命中”**
   - 初轮脚本报告 `ticket_forge_960x600` 有 5 处 overlap（面积最大 870 px²）、`library_detail_960x600` 有 4 个 out-of-bounds。
   - 人工检视对应像素截图（`r2_08`）与坐标：**票根工坊自身的顶栏与“快速封存/退出”按钮在画面上非常干净、无任何遮挡**；脚本报出的“重叠”是因为检测函数只看 `visible` 与父链 opacity 而不做 z 序遮挡判断，把**被模态遮罩盖在下层不可交互的底层工具栏按钮**算成了可见重叠；报出的 `back` 按钮 overlap 则是 `IconButton` 与自己内部子 `Item`/`Rectangle` 的父子包含关系（父控件包含子控件 100% 面积是正常 UI 结构）；报出的 `y: 21123` “继续加载”按钮越界则是它在可滚动 `Flickable` 内容深处（屏幕外滚动内容，天经地义）。
   - 而 `library_detail` 中真正值得注意的现象是测试脚本在打开详情前留下了未关闭的搜索下拉（`ProgressiveTopBar` `z: 30` 高于 `shellView` 导致下拉盖在详情上方，`r2_07` 可见），但真实用户点击下拉项会先 `drop.closed()`（`SearchDropdown.qml:269` 已确认所有点击项都先 emit `closed()` 并收起），因此不作为高优先级交互缺陷上报。
5. **【排除】“播放器左上角出现调试 OSD 时间码小框并与返回按钮重叠”**
   - 截图 `r3_m01` / `r3_m02` 左上角的小黑框（`00:00:23.003` 与帧号数字）经核实是测试素材生成时 **ffmpeg `testsrc2` 滤镜直接烧录进视频像素里的时间码与帧序号**（`testsrc2` 标准特征），不是应用的 UI 控件或 libmpv OSD；在 Chrome 隐藏截图 `r3_m02` 中该数字随视频帧推进（变成 `00:00:23.003` 后续帧），位置固定在视频左上角 `(0,0)`。纯属测试素材图案，已排除。
6. **【排除】“播放时 `Player.positionChanged` 信号完全不发，UI 进度全靠 1s 定时轮询”**
   - 初轮 r2 探针曾记录 `positionChanged_per_sec_while_playing: 0.0` 和 `histChanged: 0`，但该探针是通过 `Qt.createQmlObject` 临时拼接的 `Item { Connections { target: Hub ... } }`（`live_gui_round2.py:707–711`），后续轮次类似探针还出现过寻址失败 `missing:true`，说明该动态探针的信号连接未可靠工作。
   - 反向硬证据：`MpvPlayerController.cpp:3155–3156` 源码明确在收到 mpv `time-pos` 属性变化时执行 `m_position = ...; emit positionChanged()`；且 2s 内以约 10ms 间隔高频采样 `Player.position`（共 68 次采样）观测到属性值有 **53 次不同变化**（约 26Hz 更新，符合 mpv `time-pos` 上报频率）。故排除“`positionChanged` 不发射”误报（播放时每帧重绑定的 UI 开销主要是 QML 绑定求值本身，正常机制）。
7. **【排除】“`fetchLibraryPage` 回调先检查 `isCurrent(seq)` 后清 `m_libraryLoading=false` 会导致加载状态永久卡死”**
   - 代码路径闭环排查：`m_libRequest.begin()`（使旧 seq 失效）只发生在 `refreshCurrentLibrary()`（`HubClientLibrary.cpp:88`），该函数在发起新请求前已经把 `m_libraryLoading = false`（`:91`）；`loadMoreLibrary` 用的是 `token()`（不 bump seq），断连时 `failAllPending` 触发回调也不改变 seq。因此不存在因旧 seq 提前 return 而把 `m_libraryLoading` 永远卡在 true 的路径（`HubClientLibrary.cpp:58–59` 顺序安全），排除误报。
8. **【修正】“`history.list` 每次返回 28 个字段 / 有 QTimer 泄漏 / 卡片垃圾桶图标只有悬停才显示”**
   - 字段数：实测 `Object.keys(Hub.historyItems[0]).length` 为 **29**（`MediaItem` 有 30 个 Rust 字段，其中 `mtime_sec` 标了 `#[serde(skip)]`），报告中统一按精确 **29 个序列化键**书写。
   - QTimer：逐行核查确认所有 per-RPC 定时器均正确销毁，无泄漏（见第 7 节优点 7）。
   - 垃圾桶常显：截图确认每张历史卡右侧垃圾桶图标常显且对比度适中，属于良好的可发现性设计选择，不作为缺陷上报。
   - 清空历史“暗改断点”：核实 `Main.qml:755` 清空确认弹窗已明确写明 **“确定清空所有历史观看进度？此操作不可撤销。”**（`Main.qml:755`），开发者已如实披露清空会抹断点，因此**不报“隐瞒清空进度”**。真正的问题是单条删除同样清了 `resume_sec` 但撤销时间线被改以及失败假成功，已精准归入 `P1-09`。

---

## 9. 分阶段修复路线图与全局量化验收门禁

建议严格按依赖顺序推进，**不要在分页模型与搜索/载荷契约未稳定前先去微调像素动画时长**，否则底层抖动会让上层动效优化事倍功半。

### 第一阶段：止血与数据/启动底线（目标：消除全部 3 个 P0 + 直接丢数据/假数据项）

**范围**：`P0-01`、`P0-02`、`P0-03`、`P1-09`、`P1-12`、`P1-04`、`P1-08`、`P1-05`。

**推进要点与顺序**：
1. 先修 `P0-01`（片库客户端停止二次反转/排序，直接消费服务端 keyset 顺序 + 原子 `setSort` 合并双请求顺带解决 `P2-02`；`identityFor` 去全分集路径拼接）。这一项改完后片库滚动逻辑立即恢复确定性，后续 UI 验收才有稳定基准。
2. 修 `P0-03`（解耦自动保存进度与 `is_watched`：自动保存不置已看、不随意清断点；短片比例保护）与 `P1-12`（`HubClient` 按 path 合并的脏进度写回缓存 + 失败退避重试 + 暂停/退出确认窗口）。两项共同保证“用户看到哪，回来就在哪”。
3. 修 `P1-09`（历史删除/撤销改走服务端快照恢复/软删除或显式 `lastPlayedAt` 保留参数 + C++ 结果回调驱动 Toast + 原地增删 `m_historyItems`，去掉撤销双 `history.list`）——注意与 `P1-07` 共享同一个 `historyItems` 原地更新 helper，代码一起改最干净。
4. 修 `P1-04`（三态连接机 + 单次探测 ping + ping 失败 `abort` 并 `scheduleReconnect` + 低频看门狗心跳 + `m_statusMessage` 同步）和 `P1-08`（`IconButton` 事件消费 + `playerShortcutsReady` 纳入抽屉/菜单/搜索浮层 + 按钮聚焦时 Space 门控）、`P1-05`（`Ctrl+K` 改播放器上层浮层不切路由不暂停）。
5. 修 `P0-02`（RHI 自动回退链 + 尊重 `software` + SIGTERM 优雅退出 + `verify_e2e.py` 探活/日志/无头环境改造），让 E2E 测试从“必崩且看不懂原因”变成**可运行的底线门禁**。

**本阶段退出门禁（全部满足才可合入并进入下一阶段）**：
- 无任何 Vulkan 环境裸启动 5/5 成功；`verify_e2e.py` 在无 GPU 环境连续 3 次 9/9 通过；`SIGTERM` 后 verify socket 1s 内清除。
- 12 种排序×升降序各加载 10 页游标一致性测试：**0 次续页 modelReset、0 重复 ID、顺序一致率 100%**；N=40,000 追加 300 行主线程 p95 **≤ 8 ms**。
- 短片 12s 在 10.1s 保存 `completed=false` 后 `is_watched=0` 且 `resume_sec=10.1`；`P1-12` 暂停故障注入测试中暂停后 8s 内断点补齐到 DB。
- 历史删除失败注入测试：0 假成功 Toast，DB 与列表无变化；正常撤销恢复原 `last_played_at` 原字符串与原排名，`history.list` 额外请求数为 **0**。
- 注入重连后 ping 超时：客户端 **10s 内自动恢复**新数据（canary 自动更新），每次重连仅 1 个探测 ping。
- `Ctrl+K` 播放中触发：`route == "player"` 且 `paused == false`；聚焦字幕按钮按 Space：抽屉打开且 `paused` 保持 `true`；抽屉打开按 `Down` 主音量不变。

### 第二阶段：检索、RPC 调度与载荷/能耗治理（目标：消除核心 P1 性能与功耗根因）

**范围**：`P1-01`、`P1-02`、`P1-03`、`P1-06`、`P1-07`、`P1-10`、`P1-11`，同步覆盖 `P2-01`（缩略图原地更新）、`P2-03`（光谱排序语义）、`P2-06`（连接上限与空闲超时）、`P2-09`（uring 测试修正 + CI 覆盖）。

**推进要点**：
1. 先治理 Hub RPC 并发地基（`P1-03`）：修复 `conn_sem`/`rpc_sem` 获取顺序（消除持锁等锁与 reader 停读）、`hub.ping` 独立快速通道、慢 LIKE 专用小信号量与扫描预算限制、大 JSON 序列化移入 `spawn_blocking`、`worker_threads` 合理上调。
2. 同时做搜索召回修复（`P1-01` 拉丁子串走 trigram、放宽 ASCII 纯字母数字的受限回退策略）与前端单防抖链路统一（`P1-02` 合并 160ms/150ms 双防抖、下拉 `summary:true`、取消 ≥2 拉丁字符即查字幕）。
3. 历史数据模型服务端化（`P1-10`：`history.list` 支持 `query` + 筛选 + 返回 `total`/`hasMore` + 复合游标稳定翻页）与列表摘要瘦身（`P1-11`：`MediaSummary` 去 `overview`、历史摘要精简字段、`favorites.list` 摘要化、`limit=0` 语义修正与最大响应契约对齐客户端 16 MiB）。这一步落地后，第一阶段历史页相关逻辑再复用新的 `history.list` 接口做一次联调即可（因此若团队人力集中，也可把 `P1-10` 接口先行实现，第一阶段 UI 直接对接）。
4. 隐藏页资源治理（`P1-06`：给 `PlayerView` 增加 `foreground` 或过渡结束后 `visible:false` 策略，`MusicStage` `spinning/wantSpectrum` 纳入前台与用户开关）与进度遥测治理（`P1-07`：`positionSynced` 非暂停且 ≥5s 节流才发 `progressSnapshot`，`saveProgress` 后删掉 `refreshHistory` 改原地更新）。

**本阶段退出门禁**：
- 搜索 6,000/50,000 库测试：`"ar"`/`"ste"`/`"nter"` 结果覆盖全部预期匹配且分页完整；键入 `"Interstellar"`（0.19s/字）总 RPC **≤ 8 次**、总响应 **≤ 1.5 MiB**、所有 `library.list` 均带 `summary:true`。
- 100 万字幕压测：2 字/0 命中 `dialogue.search` p95 **≤ 20 ms**；持续 60s 压测下 `library.list` p95 **≤ 15 ms**、`hub.ping` max **≤ 15 ms**、Hub CPU **≤ 2.0 核**；单连接 9 慢请求下新连接 ping p95 **≤ 5 ms**。
- 片库隐藏页纯音频播放 5s 后：`MusicStage.spinning == false`、`spectrumActive == false`、`lumacinema-spectrum-monitor` 无活动链路，进程 CPU **≤ 5% 单核**（且 `QSGRenderThread ≤ 1%`）。
- Direct HDR 暂停 60s：`history.save` = **0**、`history.list` = **0**；普通播放 60s 非历史页因进度保存触发的 `history.list` = **0**，进度上报响应总字节 **< 20 KiB**。
- 历史页搜索 60 天前的 `DeepNeedleXYZ`：能正确返回展示该卡片，不再出现“共 0 条记录/当前筛选下无匹配记录”。
- 协议测试：任意合法 `limit` 单行响应都小于客户端缓冲上限 16 MiB（余量 ≥20%）；`limit=0` 不导致 socket `abort`。
- 10,000 空闲连接洪泛：Hub 活动连接数封顶 ≤ 配置上限（如 256），`hub.ping` p99 ≤ 10 ms，峰值后内存 PSS 回落到基线 +15% 内。

### 第三阶段：体验精修与自动化防线固化（目标：清零 P2 余项与 P3，把“神级品质”固化为 CI 门禁）

**范围**：`P2-03`（若第二阶段未做）、`P2-04`（路由状态保存 + 精简 `syncRouteData`）、`P2-05`（内存水位收敛与 50 轮循环压测）、`P2-07`（Seek 状态机与缓冲指示）、`P2-08`（`hwdec` 标签归一化与本地化）、`P2-10`（E2E/压测入 CI、QML QuickTest 扩充）、`P3-01` ~ `P3-07`。

**退出门禁**：
- 全量质量门禁 **100% 绿色**：
  - `cargo fmt --check` 0 差异；`cargo clippy --all-targets -- -D warnings` 0 警告；`cargo test` **54/54（或扩充后更多）全部通过**，CI 矩阵同时覆盖带 `liburing` 与不带 `liburing` 构建；
  - `ctest` 100% 通过，包含扩充后的 QML QuickTest 交互测试（≥15 个交互 `test_*`，总耗时 ≤10s）与 `MediaLibraryModel` 分页顺序单元测试；
  - `tests/verify_e2e.py` **在 CI 中每次 push / PR 必跑且 9/9 通过**；`test_color_math.py` 在**无 numpy 纯净环境**按 README 命令直接跑通（exit 0）。
- 内存与时长稳定性压测门禁：
  - 50 轮“播放 5s → `Player.stop()`”循环后，第 50 轮 PSS 较第 10 轮（预热后）增长 **≤ 5%**，线程数稳定在基线允许上限内且不随轮次增长；
  - 连续 2 小时混合压力浸泡测试（含后台听歌切页、搜索键入、历史增删撤销、模拟 Hub 重启 3 次）结束后：无未恢复的陈旧数据，Hub FD 数回到基线 ±5，播放器与 Hub 的 PSS 无随时间单调线性增长趋势（线性拟合斜率不显著为正）。
- 交互与文案零瑕疵检查：
  - 软解播放时全界面（底栏、TrackDrawer、StatsOverlay、MediaInfoSheet）0 处裸 `"no"`/`"auto"` 解码器标签、0 处 `"硬件解码 (software)"` 矛盾标签；
  - 片库标题计数不截断且口径唯一；历史卡片无裸 SQL 时间戳与无上下文“XX:XX 播完”；搜索 Escape 行为符合定义且激活过滤时有可见胶囊；最小窗口 960×600 各主要模态/抽屉/详情无真实可见重叠。

---

## 10. 可复现测试与证据资产索引（全部位于 `/tmp/luma-audit/`，未进入仓库）

为便于开发与 QA 团队复核或一键重跑本报告的关键动态证据，以下临时资产在审计结束后保留在 `/tmp/luma-audit/`（均只作用于隔离临时目录，不修改仓库业务源码）：

### 10.1 动态测试脚本（均可用 `/usr/bin/python3 <script>` 重跑，脚本内部自建隔离环境）

| 脚本路径 | 用途与对应问题编号 |
|---|---|
| `/tmp/luma-audit/repro_rpc_sem_v2.py` | RPC 全局信号量第 9 请求 parked 持许可导致 `hub.ping` 延迟 0.49ms → 3,734.72ms / 5,731.14ms 对照复现（输出 `rpc_sem_v2_results.json`，对应 `P1-03`） |
| `/tmp/luma-audit/dialogue_scan_bench.py` / `/tmp/luma-audit/dialogue_sustained_probe.py` | 100 万字幕库 trigram FTS vs 2 字/0 命中 LIKE 基准与 4 客户端持续压测（输出 `dialogue_bench_results.json` / `dialogue_sustained_results.json`，对应 `P1-03`） |
| `/tmp/luma-audit/db_and_pages_audit.py` | `library.list` summary 对比、`history.list` 载荷、`limit=0` 23.14MB 超限载荷、服务端 12 种排序游标对照与 `save_progress` 边界落库（输出 `db_audit_results.json`，对应 `P0-03`、`P1-11`） |
| `/tmp/luma-audit/model_audit.cpp` / `/tmp/luma-audit/summarize_model.py` | 链接生产 `MediaLibraryModel` 的 C++ 基准源码与汇总脚本（产出 `model_audit_results.json`，对应 `P0-01`） |
| `/tmp/luma-audit/live_gui_audit.py` / `/tmp/luma-audit/live_gui_round2.py` | Round 1 与 Round 2 完整 GUI 动态审计脚本（启动流量、缩略图塌缩、重连假在线、Direct HDR 1Hz 保存、隐藏 MusicStage 功耗、最小窗口与 2,000 连接测试） |
| `/tmp/luma-audit/round3_focused.py` | 慢源 HTTP 1.45s Range 延迟下真实鼠标拖拽 seek 曲线、软解 `hwdecActive` 标签抓取、窗口 chrome 检查（`P2-07`、`P2-08` 原始数据） |
| `/tmp/luma-audit/round4_verify.py` | 历史真实鼠标点击删除/撤销/失败注入/幽灵撤销、服务端 `"ar"`/`"ste"`/`"nter"` 搜索召回与 `summary` 字节测量、M0–M4 生命周期内存与线程 CPU 测量（`P0-03`、`P1-01`、`P1-07`、`P1-09`、`P1-10`、`P1-11`、`P2-05`） |
| `/tmp/luma-audit/round4b_keys_history.py` | 历史 `histSearch` 真实 `TextInput` 深搜假 0 结果、`Space`/`Down`/抽屉门控/`Ctrl+K` 切路由暂停/0.19s 键入 `"Interstellar"` 35 RPC 抓包/Escape 残留（`P1-05`、`P1-08`、`P1-10`、`P1-02`、`P3-01`） |
| `/tmp/luma-audit/round4c_space.py` | 稳定暂停态下区分 `Space` 与 `Return` 在聚焦按钮上的双触发轨迹（`P1-08`） |
| `/tmp/luma-audit/inject_harness.cpp` / `inject_harness.so` / `build_harness.sh` | 进程内 `LD_PRELOAD` 输入/属性/场景坐标/时间线采样探针（只注入被测隔离进程内部，绝不向系统全局桌面注入键鼠；关键命令 `eval`、`evalOn`、`find`、`mouseSeq`、`key`、`text`、`startTimeline`、`screenshot`） |
| `/tmp/luma-audit/msg_capture.cpp` / `msg_capture.so` | Qt 消息日志捕获探针（绕过 Qt release 日志静默，抓取 QML 运行时 warning/error） |

### 10.2 机器可读结果 JSON 与日志

| 文件路径 | 内容 |
|---|---|
| `/tmp/luma-audit/baseline.log` | `cargo fmt`/`clippy`/`cargo test`（uring 失败堆栈）/`ctest`/`test_color_math.py`（numpy 缺失）/`py_compile` 完整基线输出 |
| `/tmp/luma-audit/db_audit_results.json` | `summary:true` 载荷字节与 24 键、`history.list` 29 键与 1.18MB 平均响应、`limit=0` 23.14MB 响应、服务端 12 种排序游标 8 页 `dup_ids=0` 对照、`save_progress` 95%/96% 落库 |
| `/tmp/luma-audit/model_audit_results.json` | 生产 `MediaLibraryModel` 12 种模式×`groupSeries` true/false 的 reset/insert/remove/位移/乱序指标与 N=300~50,000 扩展耗时表 |
| `/tmp/luma-audit/rpc_sem_v2_results.json` | 全局信号量第 9 请求 parked 下 `hub.ping` 0.49ms → 3,734.72ms → 5,731.14ms 对照实验 |
| `/tmp/luma-audit/dialogue_bench_results.json` / `dialogue_sustained_results.json` | 100 万字幕下 FTS 0.658ms vs LIKE ~100–105ms 基准、4 客户端持续压测 3.847 核与 `library.list`/`history.list` p95/max |
| `/tmp/luma-audit/live_gui_results.json` / `live_gui_rpc_events.json` | Round 1 启动 20s RPC 流量与首窗耗时、排序双 RPC（19.3ms）、缩略图排空窗口塌缩（1,200→300）、搜索 Escape 残留等 |
| `/tmp/luma-audit/live_gui_r2/live_gui_r2_results.json` | Round 2 重连假在线（canary/ping 抓包）、最小窗口 960×600 几何、Direct HDR 暂停 1Hz 保存、隐藏 MusicStage 频谱/CPU 对照、2,000 空闲连接测量 |
| `/tmp/luma-audit/r3/r3_results.json` / `/tmp/luma-audit/r3/qt_msgs.log` | Round 3 慢源 seek 全量 10ms 级曲线、历史委托实例存活率（10/10）、`1920×1080 · no` 文本证据 |
| `/tmp/luma-audit/r4/r4_results.json` / `/tmp/luma-audit/r4b/r4b_results.json` / `/tmp/luma-audit/r4c/r4c_results.json` | Round 4/4B/4C 全部验证原始数据（含每次真实鼠标点击方式、每次撤销/删除精确 `history.list` 次数与字节数、历史输入框聚焦状态、CPU 线程分项） |
| `/tmp/luma-audit/verify_e2e.log` | 默认环境下 `verify_e2e.py` 在 `[4/9]` 因 Vulkan 崩溃导致 `ConnectionRefusedError` 的完整 traceback |

### 10.3 关键视觉铁证截图（像素级复核用）

| 截图绝对路径 | 证明的现象 |
|---|---|
| `/tmp/luma-audit/r4b/shots/r4b_h_deep_search_zero_despite_db_hit_1798451290874.png` | `P1-10`：搜索框输入精确存在的 `DeepNeedleXYZ`，副标题却写“共 0 条记录”，中央写“当前筛选下无匹配记录”并提示“播放任意本地…后自动记录” |
| `/tmp/luma-audit/r4/shots/r4_a03_failed_delete_false_toast_1798451121330.png` | `P1-09` 双重铁证：①上方列表第 2 行赫然还是 `HistoryAuditTargetAlpha` 卡片，底部却飘着“已移除「HistoryAuditTargetAlpha」的观看记录 [撤销]”；②撤销后的 `Beta` 位于最上方“今天”分桶下，时间被改成 `2026-12-28 17:45:12` |
| `/tmp/luma-audit/r4b/shots/r4b_ctrlk_on_player_1798451314537.png` | `P1-05`：观影页按 `Ctrl+K` 后瞬间变成海报墙（“放映厅”高亮）+ 搜索下拉，影片缩进右下角迷你播放器显示“暂停中” |
| `/tmp/luma-audit/r4b/shots/r4b_after_2_escapes_1798451320752.png` | `P3-01` 与 `P3-02`：按两次 Esc 后搜索框仍留 `Interstellar`、Hero 仍显示 `Interstellar 0078`（过滤残留），底部标题显示为截断的 `典藏片库 · 300（已加载 30…` |
| `/tmp/luma-audit/r3/shots/r3_m01_player_chrome_1280x780_1798450521930.png` | `P2-08` 与 `P3-05`：底部控制栏显示 `1920×1080 · no · ~27.7 Mbps`，右上角胶囊在非 Vulkan 环境下显示灰点 `Vulkan 直出` |
| `/tmp/luma-audit/live_gui_r2/shots/r2_08_minwin_ticket_forge_960x600_1798449893427.png` | 第 8 节误报排除证据：960×600 票根工坊界面本身排版干净，证伪脚本重叠误报 |

---

## 11. Linux 全生态兼容性与特性引用专项审计（第二轮扩展）

### 11.0 审计方法、运行环境边界与证据口径说明

本轮专项严格沿用第 0 节的代码基线（Git `HEAD = 2bae56fe8e2429dfe77a75c47c87039ccc221465`）、工作区隔离红线与证据等级标签（§0.3），**未修改任何业务源码、未触碰并行工作区改动、未在仓库 `build/` 内执行构建**。所有代码引用行号一律以固定基线提交 `2bae56fe` 为准（`git show 2bae56fe:<path>`，包括工作区中曾被并行会话改动的 `player/CMakeLists.txt`、`player/qml/views/SettingsView.qml`、`player/qml/Main.qml`）。**特别说明**：第二轮审计进行中（19:41:07），并行会话将其 Home 改版提交为新提交 `b1c9fc0ddafa76560f88af5ee92e46bab72d0c77`，仓库 `HEAD` 由 `2bae56fe` 前移至 `b1c9fc0d`（原未提交的工作区修改随之入库）；本节及第 1.3、12–14 节**不追随新 `HEAD`**，全部行号锁定在最初受测的 `2bae56fe` 快照上，并已用脚本对 120 余处 `文件:行号` 引用逐条回读 `git show 2bae56fe:<path>` 核对。如需在新 `HEAD`（`b1c9fc0d`）上复核，请先用 `git diff 2bae56fe b1c9fc0d -- <path>` 确认该文件是否被 Home 改版触碰。

**本轮实测主机的 Linux 栈指纹**（与首轮 §0.2 同一沙箱宿主，补充精确版本核实）：

| 组件 | 实测版本 / 值 | 核实来源 |
|---|---|---|
| 发行版 / 内核 | CachyOS（Arch 系滚动，x86_64）；内核 `7.4.0-6-cachyos`；本执行沙箱 seccomp 拦截 `io_uring_setup`（`EPERM`），无 `/dev/dri` 物理渲染节点 | `uname -r`、`/etc/os-release`、直接 syscall |
| 桌面 / 显示服务 | KDE Plasma `6.8.4`、KWin `6.8.4`（Wayland 会话；KWin 6.8.4 已不广播 `org_kde_kwin_blur_manager`，广播 `ext_background_effect_manager_v1`、`wp_color_manager_v1` v3 等） | `plasmashell --version`、`pacman -Q kwin`、`wayland-info` |
| Qt / 图形 | Qt `6.12.1`（`qt6-base` / `qt6-declarative`）、Mesa `26.3.3`、libplacebo `7.387.0`、VapourSynth `81` | `pacman -Q` |
| mpv / FFmpeg | `mpv 1:0.42.0-4.1`（`/usr/bin/mpv`，`libmpv.so.2` 链接 `libplacebo.so.387`）、FFmpeg `2:9.1-4.1`（`libavfilter.so.12`） | `pacman -Q`、本机 mpv/FFmpeg 实测 |
| 音频 / 内核 LSM | PipeWire `1.6.12`、libva `2.24.1`、liburing `2.15`；Landlock `ABI v12`；`ptrace_scope=1` | `pacman -Q`、`landlock_create_ruleset(NULL,0,VERSION)` |

**补充证据口径**（沿用 §0.3 四类主标签，括号内注明外部核查来源）：
- 标注 `[代码确认]` 且注明“官方手册 / 逐 tag 源码 / 官方 `Packages.xz` / `.deb` 解包核实”的条目，代表不依赖特定硬件即可由权威一手资料或确定性文件解析闭环证明的事实（例如 mpv 未知命令行选项 `rc=1` 退出已用本机二进制实测，参数在各 tag 是否存在由 v0.34.1–v0.42.0 原始 `options.rst`/`vo.rst` 与 `m_option.c` 源码核实）。
- **凡涉及物理 GPU 硬件解码输出、CUDA/NVDEC 画面伪影、HDR 面板实际亮度、双显卡 Optimus 零拷贝互操作的效果项**，均明确标注 `[环境受限未实测]`，绝不把“扩展名存在”或“文档支持”伪称为“本机 GPU 实测通过”。

### 11.1 严重度统计

| 严重度 | 数量 | 编号 |
|---|---|---|
| **P0** | **0** | （Direct HDR 的跨版本全灭按 §0.4 归为 P1 功能阻断，见 `LNX-03`） |
| **P1** | **8** | `LNX-01` ~ `LNX-08` |
| **P2** | **10** | `LNX-09` ~ `LNX-18` |
| **P3** | **3** | `LNX-19` ~ `LNX-21` |
| **合计** | **21** | `LNX-01` ~ `LNX-21` |

---

### 11.2 P1 高严重度问题（8 项）

### `LNX-01` 预编译 ELF 要求 `qt_version_tag@Qt_6.12` 与 `log10f@GLIBC_2.43`，CMake 又强制 `Qt6 >= 6.8`，主流 LTS 二进制加载与源码配置双阻断（P1）

- **证据等级**：[代码确认]（ELF 动态符号表与版本需求实测 + Debian/Ubuntu 官方包索引核实）
- **影响面**：跨发行版直接分发预编译二进制（copy `build/player/luma-cinema` 或裸二进制打包）；在 Ubuntu 22.04 LTS、24.04 LTS、Debian 12 上按 README 从源码 CMake 配置。

**根因与源码定位**：
- `player/CMakeLists.txt:3` `find_package(Qt6 6.8 REQUIRED ...)`、`:15` `find_package(Qt6 6.8 OPTIONAL_COMPONENTS GuiPrivate)`（并在 `:16–18` 强制要求 `Qt6::GuiPrivate` 存在）、`:93` `qt_standard_project_setup(REQUIRES 6.8)`。Qt 私有头 `qrhi.h` 的使用使 Qt 版本线硬绑 6.8。
- 但在 Qt 6.8 环境中编译出来的源码，若放到 Qt 6.12 宿主（本机 Qt `6.12.1`）上构建，产物 ELF 会自动携带 `Qt_6.12` 的符号版本标签与构建机 glibc 的最新符号版本标签；这与 CMake 声明的“6.8 即可运行”并不一致。

**实测与官方版本证据**：
1. 对快照二进制 `/tmp/luma-audit/snapshot_bin/luma-cinema` 执行 `nm -D --with-symbol-versions -u`：
   - 所有 Qt 符号版本中**高于 `Qt_6.8` 的只有一个**：`U qt_version_tag@Qt_6.12`。
     `qt_version_tag` 是 Qt 为每个发行版次版本打的全局版本标记符号；Qt 6.8 / 6.10 的 `libQt6Core.so.6` 只导出 `qt_version_tag@@Qt_6.8` / `@@Qt_6.10`，不含 `Qt_6.12` 版本定义。因此该二进制在 Qt < 6.12 的机器上会在启动阶段被 `ld.so` 直接以 `version 'Qt_6.12' not found (required by ...)` 拒绝加载——**连 QML 加载、错误兜底都来不及执行**。
   - glibc 高于 2.38 的符号同样只有一个：`U log10f@GLIBC_2.43`（构建机 glibc 2.43 对 libm 数学函数进行了符号版本重编号）。
     结果是 **glibc < 2.43 的全部系统**（Debian 12 glibc 2.36、Debian 13 glibc 2.41、Ubuntu 22.04 glibc 2.35、Ubuntu 24.04 glibc **2.39**、Fedora 43 等）都会在 ELF 版本检查阶段失败。
2. 官方软件仓库 Qt6 / glibc 版本核实（来自 `packages.ubuntu.com`、`packages.debian.org` 页面与官方 `Packages.xz` / 包版本字段）：

| 发行版 | 官方 `qt6-base-dev` | 官方 `libc6` (glibc) | 源码 `cmake` 配置（`Qt>=6.8` 门控） | 本机快照 ELF 直接运行 |
|---|---|---|---|---|
| Ubuntu 22.04 LTS (jammy) | `6.2.4` | `2.35` | **失败**（6.2.4 < 6.8） | **失败**（`Qt_6.12` 与 `GLIBC_2.43` 双缺） |
| Ubuntu 24.04 LTS (noble) | `6.4.2` | `2.39-0ubuntu8` | **失败**（6.4.2 < 6.8） | **失败**（`Qt_6.12` 与 `GLIBC_2.43` 双缺） |
| Debian 12 (bookworm) | `6.4.2` | `2.36` | **失败**（6.4.2 < 6.8） | **失败**（`Qt_6.12` 与 `GLIBC_2.43` 双缺） |
| Debian 13 (trixie) | `6.8.2` | `2.41` | Qt 版本过线（但见 `LNX-02`/`LNX-09` 其它阻断） | **失败**（Qt 6.8.2 无 `Qt_6.12` 且 glibc 2.41 < 2.43） |
| Ubuntu 26.04 LTS (resolute) | `6.10.2` | `2.43-2ubuntu2` | Qt 版本过线 | **失败**（glibc 2.43 满足，但 Qt 6.10.2 无 `Qt_6.12`） |
| Debian sid / forky（当前包索引） | `6.11.2` | 滚动 | Qt 6.11.2 过线 | **仍失败**（Qt 6.11.2 < 6.12，除非宿主 Qt 升到 6.12） |
| CachyOS / Arch（本机） | `6.12.1` | 2.43+ | 通过（仍需额外依赖，见 `LNX-02`） | 可加载 ELF |

3. **API 实际底线核查**：Qt 官方文档 `QQuickRhiItem` 标注 `Since: Qt 6.7`；Luma 使用的 `QQuickGraphicsConfiguration::setDeviceExtensions` 为 Qt 6.0 起、`setPipelineCacheLoadFile` 等为 6.5 起、`QQuickGraphicsConfiguration::timestampsEnabled` 为 6.6 起。即 Luma 源码使用的 `QQuickRhiItem` 核心 API 大多在 Qt 6.7–6.8 已具备，CMake 锁 `6.8` 主要是保守下限与 `GuiPrivate` RHI 头版本对齐需要；但一旦在最新滚动 Qt 6.12 上编译再分发，二进制下限就被悄悄抬到 Qt 6.12（本机实测证明）。
4. **README 缺口**：`README.md:41–42` 只给出两行 `cmake -S . -B build ... && cmake --build build`，通篇没有声明最低 Qt 版本（6.8 / 6.12）或 glibc 要求（与 `LNX-20` 交叉引用）。

**修复建议与验收门禁**：
- 提供官方发行产物时必须做**多发行版容器矩阵构建**（如 Ubuntu 24.04/26.04 + Debian 13 容器内原生编译，或使用 `manylinux`/低版本基线工具链 + Qt 官方老版本运行时构建），禁止把滚动桌面本机 `build/` 目录产物直接拷给 LTS 用户。
- 发布 CI 增加 ELF 门禁脚本：`readelf --version-info` / `nm -D --with-symbol-versions -u` 断言所有未定义符号版本不超过目标基线（例如承诺支持 Ubuntu 24.04 则 `max(Qt_6.x) <= 6.8`、`max(GLIBC_2.x) <= 2.39`，具体数值按官方支持矩阵写死）；并在 Ubuntu 24.04 容器内用 `ldd` + 实际启动冒烟验证。
- README 明确写出 Qt / glibc / mpv 最低版本与推荐发行版构建矩阵（见 `LNX-20`）。
- **验收标准**：在 Ubuntu 24.04（或声明的最低基线容器）中，官方发布二进制 `ldd` 无 `not found`、`ld.so` 版本检查零缺失、GUI 正常启动进入首页；CMake `find_package(Qt6 ...)` 声明的版本与实际链接 `Qt_6.x` 符号上限一致。

---

### `LNX-02` CMake 强制 `VapourSynth4.h REQUIRED` 并无条件编译 NVIDIA `luma_nvof` 插件，而 Debian/Ubuntu 官方源无 `vapoursynth` 包、官方 `mpv` 也无 `vapoursynth` 滤镜（P1）

- **证据等级**：[代码确认]（CMake 源码 + Debian/Ubuntu 官方 `Packages.xz` 全量解析核实）+ [已动态复现]（本机 mpv 未知 `--vf` 退出码测试）
- **影响面**：Debian 12/13、Ubuntu 22.04/24.04/25.10/26.04 用户使用纯官方软件源从源码构建 Luma；在官方源机器上使用 RIFE / MVTools / NVOF 补帧。

**根因与源码定位**：
1. `player/CMakeLists.txt:300–319`：
   ```cmake
   find_path(VAPOURSYNTH_INCLUDE_DIR vapoursynth/VapourSynth4.h
       HINTS /usr/include /usr/local/include REQUIRED)
   add_library(luma_nvof SHARED
       src/nvof/NvOpticalFlow.hpp
       src/nvof/NvOpticalFlow.cpp
       src/nvof/VsNvOfPlugin.cpp
   )
   ```
   - `REQUIRED` 硬编码，且没有 `option(BUILD_NVOF_PLUGIN ...)` / `BUILD_INTERPOLATION` 等关闭开关：即使用户只用 Intel/AMD 集显、永远不碰 NVIDIA 光流补帧，CMake 也必须找到 `VapourSynth4.h` 并编译 `VK_NV_optical_flow` 插件。
   - `HINTS` 只写 `/usr/include` 和 `/usr/local/include` 下的子路径 `vapoursynth/VapourSynth4.h`，不支持通过 `pkg-config vapoursynth` 或 `CMAKE_PREFIX_PATH` 查找非标准前缀（如 `/usr/include/vapoursynth-4` 或 Nix store 路径——虽然 CFLAGS 未含，VapourSynth 标准头路径确实是 `<prefix>/include/vapoursynth/VapourSynth4.h`，但 CMake 官方查找方式应为 `pkg_check_modules(VAPOURSYNTH vapoursynth-script / vapoursynth)`）。
2. 官方 `mpv` 发行版构建配置差异（直接决定运行时补帧滤镜是否存在）：Luma 补帧通过 mpv 的 `--vf=vapoursynth=...`（`DirectHdrLauncher.cpp:397–406`）或内嵌 `vf` 链执行，而 `vapoursynth` 滤镜在 mpv 中是**编译期可选模块**（`meson option vapoursynth` / `HAVE_VAPOURSYNTH`）。

**官方包与运行时铁证**：
1. **开发包缺失（全量包索引扫描，非抽样网页）**：
   - 下载并 `lzma.decompress` 解析了 `ubuntu/dists/noble/{main,universe}/binary-amd64/Packages.xz`、`ubuntu/dists/resolute/{main,universe}`、`debian/dists/bookworm/main`、`trixie/main` 全量包清单：检索 `vapoursynth` / `libvapoursynth` **命中 0 个二进制包**。
   - Repology API `project/vapoursynth` 全部 68 个仓库键中，只有 `arch`、`fedora_*`、`opensuse_*`、`epel_*`、`void`、`nix_*`、第三方 `packman` 等有包，**没有任何 `ubuntu_*` 或 `debian_*` 官方仓库键**（Ubuntu/Debian 用户只能走第三方 `deb-multimedia` 或自行编译）。
   - 因此 Debian/Ubuntu 纯官方源机器运行 `cmake -S . -B build` 在 `player/CMakeLists.txt:301` **必然 FATAL_ERROR 中止**。
2. **官方 `mpv` 不含 `vapoursynth` 滤镜依赖**：
   - 官方 `Packages.xz` 中 `mpv` 与 `libmpv*` 包的 `Depends:` 列表核查（Debian 12 `0.35.1-4`、Debian 13 `0.40.0-3+deb13u1`、Ubuntu 22.04 `0.34.1-1ubuntu3`、Ubuntu 24.04 `0.37.0-1ubuntu4`、Ubuntu 26.04 `0.41.0-2ubuntu4`）均**不含任何 `vapour` 相关库**（对比：同批包依赖里明确有 `libbluray2/3`、`libplacebo...`、`libva...`，说明依赖抽取方式本身有效）。
   - 作为对照，本机 Arch/CachyOS `libswresample.so.7` 的编译配置字符串显示 `--enable-vapoursynth`，本机 mpv `--vf=help` 也确认有 `vapoursynth` 滤镜——这正是滚动发行版与 Debian/Ubuntu 官方构建配置的典型差异。
   - Luma 运行时的 `probeRifeAvailable()` / `probeMvtoolsAvailable()`（详见 `LNX-10`）只看 `vspipe` 和磁盘上的 `.so` 文件，**从不检查 mpv 是否真的编译了 `vapoursynth` 滤镜**。
3. **运行时后果实测**：用本机 `/usr/bin/mpv` 传入不存在的 `--vf` 滤镜名实测（`--vf=definitely_unknown_filter_123`）：
   ```
   Option vf: 'definitely_unknown_filter_123' isn't supported.
   Error parsing option vf (option parameter could not be parsed)
   Setting commandline option --vf=... failed.
   Exiting... (Fatal error)
   ```
   退出码 **`rc = 1`**。即在 Ubuntu/Debian 上，若用户自行装了 `vapoursynth`（有 `vspipe`）和插件 `.so`（使 `probeRifeAvailable` 返回 true），但播放器仍使用官方无 `vapoursynth` 编译的 `libmpv`/`mpv`，则开启补帧会直接造成滤镜链解析失败或启动退出（内嵌 `libmpv` 的 `vf` 设置返回值若被忽略则静默无补帧，Direct HDR 外部进程则 `rc=1` 退出——见 `LNX-03` 同源失败处理缺陷）。

**修复建议与验收门禁**：
- 将 VapourSynth 头文件与 `luma_nvof` 构建改为可选特性：`option(ENABLE_NVOF_PLUGIN "Build VK_NV_optical_flow VapourSynth plugin" ON)`，并用 `pkg_check_modules(VAPOURSYNTH IMPORTED_TARGET vapoursynth)`（或 `vapoursynth >= 3`）探测；找不到头文件时 `message(WARNING ...)` 跳过 `luma_nvof` target，**不阻断主程序 `luma-cinema` 编译**。
- 运行时补帧可用性探测增加一道真实 mpv 滤镜门控：通过 `mpv_get_property_string(mpv, "vf/..." )` 不可行时，直接 `mpv_command` 查询或解析 `mpv --no-config --vf=help` 输出（对 Direct HDR 二进制）/ 在临时 handle 上试设 `lavfi` 探测 libmpv 编译配置；内嵌 `libmpv` 与外部 `/usr/bin/mpv` 必须**分别探测**（两者可能是不同编译来源、不同版本！）。
- README 与打包元数据写明 VapourSynth 为可选补帧依赖；在 Debian/Ubuntu 上若用户需要补帧，明确提示官方源 `mpv` 不支持 VapourSynth，需使用含 `vapoursynth` 的构建。
- **验收标准**：在未安装任何 `vapoursynth` 头文件的 Ubuntu 24.04/26.04 / Debian 13 容器中（提供 Qt/mpv 其余依赖）`cmake -S . -B build` 配置成功、主程序与测试正常构建；在 mpv 不含 `vapoursynth` 滤镜的系统上，UI 的 RIFE/MVTools/NVOF 明确显示不可用原因而非“就绪”。

---

### `LNX-03` Direct HDR 外部 mpv 命令行跨版本致命不兼容：mpv ≤0.41 全部启动即 `rc=1` 退出（含 Ubuntu 26.04 LTS、Fedora 44/45），失败后不回退内嵌且先误报激活状态（P1）

- **证据等级**：[代码确认]（`DirectHdrLauncher.cpp` 精确参数拼接 + mpv v0.34.1–v0.42.0 逐 tag 官方 `options.rst`/`vo.rst` 与 `m_option.c` 源码核实）+ [已动态复现]（本机 mpv 未知选项、布尔选项退出码实测与 libmpv 枚举值校验）
- **影响面**：除 mpv **0.42.0** 之外几乎所有主流 Linux 发行版上的 Direct HDR（顶部 “HDR 直出 / Vulkan 直出” 按钮、`.desktop` 右键 `DirectHdr` 动作、`--direct-hdr` CLI、Hub/MCP 直出指令）。此外在 mpv 0.41 上关闭“HDR 字幕防刺眼压暗”亦会触发额外参数错误。

**根因与源码定位**：
1. `player/src/backend/DirectHdrLauncher.cpp` 启动参数硬编码大量 mpv 新版本参数，**没有任何对目标 `mpvBin` 版本或参数支持度的检测与条件裁剪**：
   - `:225` 无条件传 `--wayland-content-type=video`
   - `:226–228` 无条件传 `--vo=gpu-next`、`--gpu-api=vulkan`、`--gpu-context=waylandvk|x11vk`
   - `:229–230` 无条件传 `--target-colorspace-hint=<effectiveCsHint>`、`--target-colorspace-hint-mode=source-dynamic`
   - `:231–237` 无条件传 `--target-contrast=auto`、`--hdr-compute-peak=yes`、`--hdr-peak-percentile=99.995`、`--tone-mapping=...`、`--tone-mapping-knee-offset=...`、`--hdr-contrast-recovery=...`、`--gamut-mapping-mode=...`
   - `:281` 当 `p.isHdr && !p.hdrSubtitleDim`（即片源为 HDR 且用户**关闭**了默认开启的“HDR 字幕防刺眼压暗”）传 `--sub-hdr-peak=auto`（`:282` `--image-subs-hdr-peak=video` 在 0.41 合法）。
   - `:296` **无论是否使用副字幕轨**无条件传 `--secondary-sub-pos=<...>`。
   - `:1849`（`MpvPlayerController.cpp` 填充 `p.targetColorspaceHint`）：Auto 色域模式下 `m_sdrToHdrEnabled ? "yes" : "auto"`，而 `m_sdrToHdrEnabled` 默认值为 **`false`**（`MpvPlayerController.hpp` 成员初值 `bool m_sdrToHdrEnabled = false;`）→ **默认 Auto 配置传出的就是 `--target-colorspace-hint=auto`**。
2. 参数失败后无降级恢复：
   - `DirectHdrLauncher.cpp:489–495`：`m_proc->start(mpvBin, args)` 后立即 `m_active = true`，启动 IPC/状态定时器，并 `emit activeChanged(true)`、`emit pausedChanged(false)`。
   - mpv 解析命令行参数失败时立即退出（本机实测未知参数 `rc = 1`），`:426–462` 的 `finished` 回调执行清理后发出 `processError("Cinema Direct HDR 异常退出：...")`。
   - `MpvPlayerController.cpp:391–395` 对 `processError` 的处理仅为：
     ```cpp
     m_lastError = msg;
     emit errorOccurred(m_lastError);
     showOsd(msg);
     ```
     **不会调用 `loadMedia(...)` 回退内嵌播放器**——用户的播放会话停在退出态，只有一条短暂 OSD 一闪而过，在影片较长或用户没盯住屏幕时就像“点了没反应/闪退”。

**逐 tag 参数存在性与取值官方核实矩阵**（Y=存在且参数合法，N=选项不存在，V=选项存在但值不合法）：

| DirectHdr 传入的参数（代码行号） | 0.34.1 | 0.35.1 (Debian 12) | 0.36.0 | 0.37.0 (Ubuntu 24.04) | 0.38.0 (Leap 15.6 系) | 0.39.0 (Alpine 3.21 等) | 0.40.0 (Debian 13 等) | 0.41.0 (Ubuntu 26.04 / Fedora 44/45) | 0.42.0 (Arch/CachyOS) |
|---|---|---|---|---|---|---|---|---|---|
| `--wayland-content-type=video` (`:225`) | N | N | Y | Y | Y | Y | Y | Y | Y |
| `--target-colorspace-hint=auto`（默认 Auto 路径 `:1849` → `:229`） | N（无此选项） | **V**（布尔标志，仅收 `yes/no`） | **V** | **V** | **V** | **V** | Y（0.40 起 `<auto\|yes\|no>`） | Y | Y |
| `--target-colorspace-hint-mode=source-dynamic` (`:230` 无条件) | N | N | N | N | N | N | N | Y | Y |
| `--tone-mapping-knee-offset=...` (`:235` 无条件) | N | N | N | N | N | N | N | **N（0.42 才引入！）** | Y |
| `--hdr-contrast-recovery=...` (`:236` 无条件) | N | N | Y | Y | Y | Y | Y | Y | Y |
| `--secondary-sub-pos=...` (`:296` 无条件) | N | N | N | **N**（0.37 无） | Y | Y | Y | Y | Y |
| `--sub-hdr-peak=auto`（仅关“防刺眼”时 `:281`） | N | N | N | N | N | N | N | **V**（0.41 仅 `<sdr\|10-10000>`，`auto` 为 0.42 新增） | Y |
| **结论：默认参数集能否启动成功** | **不可** | **不可** | **不可** | **不可** | **不可** | **不可** | **不可** | **不可** | **可（本机实测）** |

> 核实细节说明：
> - `parse_bool`（mpv `options/m_option.c` 在 `v0.35.1` 与 `v0.37.0` 中实现完全一致）只接受 `"yes"`（或空参数）与 `"no"`，其余字符串直接 `mp_fatal("Invalid parameter for %.*s flag: %.*s")` 并返回 `M_OPT_INVALID`——因此 `"auto"` 在 0.35–0.39 上**确凿不合法**，不是手册排版省略。
> - v0.41.0 `options.rst` 原文：``--sub-hdr-peak=<sdr|10-10000>``；v0.42.0 原文变为 ``--sub-hdr-peak=<auto|sdr|10-10000>``。内嵌路径 `MpvPlayerController.cpp:1957,1977` 在 `!m_hdrSubtitleDim` 时同样 `mpv_set_property_string(m_mpv, "sub-hdr-peak", "auto")`（在 mpv 0.41 libmpv 上返回错误码但被忽略，导致字幕维持旧的 `sdr` 亮度，用户切换“防刺眼”开关无实际效果）——与外部进程不同，内嵌是静默失效而非退出。
> - 启动选项不存在时 mpv 行为（本机 `/usr/bin/mpv --no-config --nonexistent-luma-test-opt=1` 实测）：
>   ```
>   Error parsing option nonexistent-luma-test-opt (option not found)
>   Setting commandline option --nonexistent-luma-test-opt=1 failed.
>   Exiting... (Fatal error)
>   ```
>   **`rc = 1`**（`stdout` 输出致命错误后退出）。
> - 正确值替换验证：本机 mpv `0.42.0` 对 `--wayland-content-type=video`、`--target-colorspace-hint-mode=source-dynamic`、`--tone-mapping-knee-offset=1.0`、`--sub-hdr-peak=auto`、`--sub-hdr-peak=sdr`、`--image-subs-hdr-peak=video` 全部返回 `rc = 0`——这就是问题被开发环境掩盖的原因。
> - `mpv.pc` 版本号也无法在编译期拦截运行时的老外部 mpv：见 `LNX-12`，`mpv>=2.0` 在 mpv `0.35.1`（client API `2.0.0`）上照样通过，因此 Debian 12 可以合法编出 `luma-cinema`，然后 Direct HDR 运行时调 `/usr/bin/mpv`（0.35.1）当场 `rc=1`。
> - 本机环境陷阱的防护对照（已验证为正确设计，见 §13.2）：`DirectHdrLauncher` 优先使用绝对路径 `/usr/bin/mpv`、`/bin/mpv`（`:149–153`），避开本机 PATH 中损坏的 `/usr/local/bin/mpv`（`ldd` 实测缺 `libplacebo.so.360`、`libsndio.so.7`、`libdisplay-info.so.3`、`libjxl.so.0.12`、`libx265.so.217` 等非 pacman 拥有二进制），并用 `--no-config`（`:220`）隔离了 `~/.config/mpv/mpv.conf`（本机用户 `mpv.conf` 第 9 行残留 `vulkan-device='NVIDIA GeForce RTX 4060 Laptop GPU'`，不带 `--no-config` 直接跑 `/usr/bin/mpv` 实测即报 `setting option vulkan-device=... failed`）。即使防护如此到位，跨版本命令行参数依然让 Direct HDR 在非 0.42 发行版全军覆没。

**修复建议与验收门禁**：
1. **最低侵入止血（参数值与条件裁剪）**：
   - `--target-colorspace-hint` 只传 `yes`/`no`（`auto` 行为通过 `set_property` 动态决定或仅在支持 `<auto|yes|no>` 的版本传）——若要保住 `--target-colorspace-hint-mode` 等新特性，按探测出的外部 mpv 版本裁剪：`< 0.41` 不传 `target-colorspace-hint-mode` 与 `tone-mapping-knee-offset`（或用旧版替代参数）；`< 0.38` 不传 `secondary-sub-pos`；`< 0.36` 不传 `wayland-content-type` 与 `hdr-contrast-recovery`；`< 0.42` 的 `sub-hdr-peak` 仅在 `sdr`/数值范围内选择（0.41 下关闭“防刺眼”用数字 `1000` 或 `203` nits 近似替代 `auto`）。
   - 运行时在 `findWorkingMpvBinary()` 中不只跑 `--version` 判存活，还要解析版本号并缓存到 `DirectHdrLauncher`，统一生成与版本匹配的参数集；同时用 `mpv_set_property` IPC 在连接建立后下发可选参数（IPC `set_property` 失败不会导致进程退出，比命令行参数安全得多）。
2. **失败回退闭环**：启动外部 mpv 后只有在 IPC 成功连接且首帧状态确认后才 `emit activeChanged(true)`；`processError` 中若尚未建立过有效播放（或异常退出码非用户主动停止，注意 `exitCode == 4` 已被代码视为正常退出 `:452`）自动调用 `MpvPlayerController::loadMedia(...)` 回退到内嵌播放并弹出“已回退兼容模式”提示。
3. 内嵌 `applySubtitleStyle()` 根据 `mpv_get_property` / 版本判断 `sub-hdr-peak` 是否支持 `auto`，并对 `mpv_set_property_string` 返回非 0 做日志记录。
- **验收标准**：在 mpv `0.35.1`、`0.37.0`、`0.40.0`、`0.41.0`、`0.42.0` 五个真实二进制的容器中分别执行 Direct HDR 启动，5/5 成功进入播放（或在不支持 Vulkan Video 的环境明确回退内嵌而非卡死）；关闭“HDR 字幕防刺眼”在 mpv 0.41 上内嵌与 Direct HDR 均生效且不退出。

---

### `LNX-04` SoXR 高精度重采样用冒号拼接 key/value，触发重采样时 `SwrContext` 初始化失败，整条音轨被静默摘除（画面照播、全程无声、零报错）（P1）

- **证据等级**：[已动态复现]（编译 C 程序直链系统 `libmpv.so.2` 驱动事件队列实测 + mpv CLI 双重验证 + 本机 Luma 原生运行对照）
- **影响面**：开启设置页“SoXR 28-bit 高精度重采样”（`soxrEnabled`）的所有 Linux 用户。触发条件是发生任何音频重采样或格式/声道转换——最典型的场景就是 **44.1kHz 片源（CD 抓轨、绝大多数音乐与大量影视音轨）输出到 48kHz 的 PipeWire 默认时钟**（Linux 桌面 PipeWire `default.clock.rate` 出厂默认为 `48000`），以及外接 HDMI/蓝牙/USB DAC 切换输出采样率或立体声/多声道布局转换时。

**根因与源码定位**：
- `player/src/audio/PipeWireController.cpp:818–820`：
  ```cpp
  QString PipeWireController::buildMpvResamplerOption() const {
      return m_soxrEnabled ? QStringLiteral("resampler=soxr:precision=28") : QString();
  }
  ```
- 该字符串经 `applyPipeWireAudioConfig()` 写入 mpv 属性 **`audio-swresample-o`**（`MpvPlayerController.cpp:2995,3004` 附近，且 `mpv_set_property_string` 返回值未检查；`:399` 信号 `audioConfigChanged` 直连 `applyPipeWireAudioConfig`，开关一拨立即写入）。
- **格式语义错误**：mpv 手册 `--audio-swresample-o`（各 tag `options.rst` 均存在该选项）规定其类型为 **key/value 列表**：每项是 FFmpeg `libswresample` 的 `key=value` AVOption，多个键值对之间用**英文逗号 `,`** 分隔（与 mpv 通用 List Options 规则一致）。代码却写成了 ffmpeg 命令行 `-af` 滤镜参数字典习惯的冒号 `:`，使整个字符串被当成 `resampler` 这一个键的值 **`soxr:precision=28`** 传给 libswresample！
- 正确写法应为：`resampler=soxr,precision=28`（或先验证 `precision` 是否应为 `precision` 整型选项——本机逗号写法实测已被 libswresample 正常接受并初始化成功）。

**决定性动态实验（C 程序直链系统 libmpv）**：
编写 `/tmp/mpv_c_probe.c`（`gcc -O2 -Wall ... -lmpv` 编译，杜绝手写 ctypes 结构体错位），设置 `vo=null`/`gpu`、`ao=null` 或 `ao=pipewire`、`mute=yes`、`volume=0`，调用 `mpv_initialize` 后 `mpv_request_log_messages(ctx, "v")` 监听 `mpv_wait_event` 的日志事件和 `END_FILE` 事件，再用 `mpv_set_property_string(ctx, "audio-swresample-o", ...)` 设置参数并 `loadfile` 播放 44.1kHz AAC 测试片 `/tmp/luma-audit/dyn5_fix/soxr_test.mp4`：

| 测试用例（`ao` / `swr` 字符串 / 目标采样率） | `set_property` 返回 | libmpv 事件循环关键日志（逐字摘录） | 最终属性快照 |
|---|---|---|---|
| 对照组：`ao=null` / `""` / `48000` | `0` | `[swresample] 44100Hz mono floatp -> 48000Hz mono floatp`、`[af] [out] 48000Hz mono 1ch floatp`、`AO: [null] 48000Hz...` | `aid=1`, `acodec=AAC...`, `audio_params={"samplerate":44100...}` 正常解码播放 |
| **Luma 当前写法**：`ao=null` / `"resampler=soxr:precision=28"` / `48000` | **`0`**（属性层面“成功”） | `[swresample] Could not set AVOption resampler='soxr:precision=28' (Invalid argument)` → `libswresample failed to initialize.` → `[af] Cannot convert decoder/filter output to any format supported by the output.` → `[ao] dropping frame due to pin disconnect` | **`aid=no`, `acodec=(null)`, `audio_params=(null)`，`time_pos=2.125`（画面时间在走！）** |
| **Luma 当前写法（真实 PipeWire 音频设备）**：`ao=pipewire` / 同字符串 / `48000` | **`0`** | 同样 `libswresample failed to initialize.` → `[af] Cannot convert...` → `[ao/pipewire]` 帧丢弃 | **`aid=no`, `audio_params=(null)`，时间继续推进** |
| **修正写法（仅改逗号）**：`ao=pipewire` / `"resampler=soxr,precision=28"` / `48000` | `0` | 无 `swresample` 报错，`[af] [out] 48000Hz mono 1ch floatp` 正常输出 | **`aid=1`, `acodec=AAC...` 正常有声播放** |
| Luma 写法但不触发重采样：`ao=pipewire` / 同字符串 / 原生 `44100`（AO 直接收 44100） | `0` | `[af] [convert] (disabled)`（libswresample 的 `SwrContext` 未创建，错误字符串未被解析） | `aid=1` 正常播放（**解释了为何在 48k 源或原生同采样率下开发者完全测不出问题！**） |

- mpv CLI 独立复现（`--audio-samplerate=48000` 强制 `SwrContext` 创建）同样验证：冒号写法 `rc=2`（`Exiting... (Errors when loading file)`），逗号写法与 `cutoff=0.91` 对照组均 `rc=0` 跑完。
- 在真实 Luma GUI（冻结二进制）里打开 `soxrEnabled=True` 播放同一 44.1kHz 片源，因本机 PipeWire 恰好接受 `44100 Hz`，日志显示 `[mpv] Set property: audio-swresample-o="resampler=soxr:precision=28" -> 1`（mpv 内部布尔“设置成功”为 1），随后 `pos` 从 `3.625` 正常走到 `5.625`、`lastError=""`——与上面原生采样率不触发 `SwrContext` 的结论**完全吻合**，证明这是潜伏型触发缺陷而非必现于每一首歌。
- **已排除的干扰假设**：此前怀疑“Debian/Ubuntu 官方源未编 `libsoxr` 导致 SoXR 不可用”——经官方 `Packages.xz` 核查 `libswresample4`（Debian 12/Ubuntu 24.04）、`libswresample5`（Debian 13）、`libswresample6`（Ubuntu 26.04）的 `Depends` **均明确包含 `libsoxr0 (>= 0.1.0)`**，本机 `libswresample.so.7` 亦链接 `libsoxr.so.0` 且 `--enable-libsoxr`。**因此 SoXR 引擎在各主流官方发行版本来就可用，唯一根因就是 Luma 自己的冒号拼接与忽略异步开流错误**（修正一个字符即可在各官方源恢复 SoXR）。

**修复建议与验收门禁**：
1. `PipeWireController::buildMpvResamplerOption()` 返回 `QStringLiteral("resampler=soxr,precision=28")`（并确认 SoXR 在 `libswresample` 中精度参数名：`precision=28` 已在本机 libswresample 实测合法接受）。
2. 在写入 `audio-swresample-o` 前做一次**真实重采样自检**：在临时 mpv handle（或用 `av_opt` / 内嵌滤镜链测试）上用 44.1k→48k 验证 `SwrContext` 能成功初始化；失败则回退空字符串并给出 OSD/日志提示，绝不带着坏字符串进主播放链。
3. 监听 mpv 的 `MPV_EVENT_AUDIO_RECONFIG` / `aid` 属性变化与 `mpv` 日志中的 `libswresample failed` / `Cannot convert`：若发生非用户主动切轨导致的 `aid` 突变为 `"no"`（或 `audio-out-params` 为空而 `time-pos` 持续增长），在 UI 弹出明确“音频输出初始化失败（可能为重采样配置不兼容）”警告并提供一键恢复默认重采样。
- **验收标准**：开启 SoXR 后强制 `audio-samplerate=48000` 及多声道→立体声混音，音轨保持 `aid != "no"`、`audio-params` 非空，实际输出经过 SoXR 且无 `swresample` 报错；切回关闭后恢复默认 `swr`。

---

### `LNX-05` 图形回退矩阵黑洞：`QSG_RHI_BACKEND=software` 被覆盖仍走 Vulkan 崩溃（`rc=-6`）；`QT_QUICK_BACKEND=software` 下陷入 `hasMedia=true/pos=0` 永久“假播放”死锁（P1）

- **证据等级**：[已动态复现]（隔离环境 M1–M11 平台矩阵 + 进程内注入播放探针与 `LD_PRELOAD` Qt 消息捕获）+ Qt 官方文档核实（Qt 6 `QQuickRhiItem` 文档）
- **影响面**：无可用 Vulkan 驱动机器上的排障用户（按 Qt 官方文档设置 `QSG_RHI_BACKEND=software` 或 `QT_QUICK_BACKEND=software`）、远程桌面/云桌面软件渲染场景、打包方在 `.desktop` 中强制 `QT_QUICK_BACKEND=software` 以规避显卡驱动的环境。与首轮 `P0-02`（默认强制 Vulkan 崩溃）部分交织，但**新增了 `P0-02` 未覆盖的软件场景图“假活着”死锁路径**，因此独立成项。

**根因与源码定位**：
1. `player/src/main.cpp:116–134`：
   ```cpp
   const QString rhiRequested = qEnvironmentVariable("LUMA_RHI_BACKEND").trimmed().toLower();
   const QByteArray qsgRequested = qgetenv("QSG_RHI_BACKEND").trimmed().toLower();
   const bool useVulkan = rhiRequested != QStringLiteral("opengl")
                          && rhiRequested != QStringLiteral("gl")
                          && qsgRequested != "opengl"
                          && qsgRequested != "gl";
   if (!useVulkan) {
       qputenv("QSG_RHI_BACKEND", "opengl");
       QSurfaceFormat glFmt = QSurfaceFormat::defaultFormat();
       glFmt.setRenderableType(QSurfaceFormat::OpenGL);
       glFmt.setVersion(4, 5);
       glFmt.setProfile(QSurfaceFormat::CompatibilityProfile);
       QSurfaceFormat::setDefaultFormat(glFmt);
   }
   ...
   QQuickWindow::setGraphicsApi(useVulkan ? QSGRendererInterface::Vulkan : QSGRendererInterface::OpenGL);
   ```
   - 只识别 `"opengl"` / `"gl"`，**完全不识别 `"software"`**！当用户设 `QSG_RHI_BACKEND=software` 时，`useVulkan` 仍为 `true`，随后 `QQuickWindow::setGraphicsApi(Vulkan)` 覆盖用户意图，直接进入 Vulkan 初始化并在无 Vulkan 设备时 SIGABRT。
   - `QT_QUICK_BACKEND`（Qt 传统环境变量）也没有被显式置为 `OpenGL`：当外部已设置 `QT_QUICK_BACKEND=software` 且用户按 README/提示设 `LUMA_RHI_BACKEND=opengl` 时，Qt Quick 场景图用软件适配器（software adaptation），但 `MpvVideoItem` 是 `QQuickRhiItem`。
2. Qt 官方 `QQuickRhiItem` 文档原文明确：**`"QQuickRhiItem will not be functional when using the software adaptation of the Qt Quick scene graph"`**。
3. `MpvPlayerController.cpp:816–822` 的延迟加载逻辑与 `m_renderContextReady` 门控形成死锁：
   ```cpp
   if (!m_renderContextReady) {
       m_session.deferUntilRenderContextReady(req);
       emit mediaStateChanged();
       emit mediaInfoChanged();
       emit tracksChanged();
       return;
   }
   ```
   - 代码在未 `m_renderContextReady` 时把请求塞进 `m_session` 延迟队列，**却先置好了 `m_currentPath`、`m_mediaTitle` 等媒体状态并 `emit mediaStateChanged()`**，于是外部读到 `hasMedia() == true`、`paused() == false`。
   - 而 `m_renderContextReady` 只能由 `MpvVideoItem::notifyRenderReady()`（`MpvVideoItem.cpp:706–714` → `setRenderContextReady(true)`）置真；`notifyRenderReady` 又只在 `ensureMpvContext()` 创建 mpv 渲染上下文成功时通过 `emitter->post` 触发（`:362–364`）。在软件场景图下 `QQuickRhiItem` 根本不工作（无 QRhi），这一步**永远不会发生**，也没有超时检测或降级提示。
   - 同时 `main.cpp:341` 的 Wayland 休眠抑制同步读取 `!player.paused()`（恒真），会把 Wayland `zwp_idle_inhibitor` 和屏幕唤醒抑制一直挂在一个画面根本没动的“假播放”会话上（若 Wayland 原生桥已编译）。

**M1–M11 平台矩阵实测数据**（运行于 HEAD 冻结二进制快照 `/tmp/luma-audit/snapshot_bin/luma-cinema` + HEAD 冻结 QML 模块，详细 JSON 在 `/tmp/luma-audit/platform_matrix_results.json`）：

| 用例 | 环境覆盖 | Qt platform | 1s 存活 / 最终 rc | 关键 Qt 日志与播放探针结果 |
|---|---|---|---|---|
| `M1_wayland_default_vulkan` | 默认 | `wayland` | 存活 / `-6`（SIGABRT） | `Failed to create RHI (backend 1)`、`Failed to initialize graphics backend for Vulkan.`（与 `P0-02` 一致） |
| `M2_wayland_opengl` | `LUMA_RHI_BACKEND=opengl`, `QSG_RHI_BACKEND=opengl`, `LIBGL_ALWAYS_SOFTWARE=1` | `wayland` | 存活 / 被测试主动 SIGTERM 清理（`-15`） | 正常启动并连上探针；日志 `Qt Quick RHI backend: OpenGL (LUMA_RHI_BACKEND fallback)`；Wayland 线上报文成功绑定 `ext_background_effect_manager_v1`（见 `LNX-09`）；日志含 `This plugin does not support setting window opacity`（Wayland QPA 不支持窗口透明度 API） |
| `M3_wayland_qsg_software` | **`QSG_RHI_BACKEND=software`**（未设 `LUMA_RHI_BACKEND`） | `wayland` | 存活 / **`-6`（SIGABRT）** | `Failed to create RHI (backend 1)`、`Failed to initialize graphics backend for Vulkan.`——**`software` 被忽略，仍强制走 Vulkan 崩溃** |
| `M4_offscreen_default` | 默认 | `offscreen` | 探针连上 / `-15`（主动清理） | 日志显示 `Qt Quick RHI backend: Vulkan; device extensions: VK_KHR_external_memory_fd, ...`（offscreen 下 Qt 场景图不创建真实呈现目标，未触发真机 Vulkan 崩溃路径） |
| `M5_offscreen_opengl` / `M6_minimal_opengl` | `LUMA_RHI_BACKEND=opengl` | `offscreen` / `minimal` | 探针连上 / `-15` | 正常报 `OpenGL` RHI backend；最小平台可用于无显示环境探针，但不验证真实渲染 |
| `M7_xcb_default_vulkan` | 默认（Xvfb X11） | `xcb` | 存活 / **`-6`** | 同样 Vulkan 初始化失败 SIGABRT |
| `M8_xcb_opengl_glx` / `M8b_xcb_opengl_auto_gl` | `LUMA_RHI_BACKEND=opengl`（+`QT_XCB_GL_INTEGRATION=xcb_glx` 对照） | `xcb` | 存活 / `-15` | **播放正常**：`hasMedia:true, dur:15, paused:false, pos:3.667, hasVideoFrame:true, lastError:""`，`MpvVideoItem` `visible/effVisible=true, effOpacity=1`（同时暴露 `LNX-18` 的按帧日志刷屏：捕获尾部 25/25 行全是同一句 RHI backend 日志） |
| `M9_xcb_qsg_software` | `QSG_RHI_BACKEND=software` | `xcb` | 存活 / **`-6`** | 同 M3，`software` 被忽略走 Vulkan 崩溃 |
| `M10_xcb_qtquick_software` | **`LUMA_RHI_BACKEND=opengl`, `QT_QUICK_BACKEND=software`, `LIBGL_ALWAYS_SOFTWARE=1`** | `xcb` | 进程活着且探针连上 / `-15`（清理） | Qt 日志：**`No QRhi found for window ..., QQuickRhiItem will not be functional`**；播放探针：**`hasMedia:true, paused:false, hwdec:"software", dur:0, pos:0, hasVideoFrame:false, lastError:""`**——UI 显示已加载媒体且未暂停，却永远零帧零进度零报错 |

> 补充说明（诚实界定环境效果）：本机无物理 GPU，M2/M8 的画面输出建立在 llvmpipe 软件光栅 + OpenGL RHI 上，已证明 OpenGL 内嵌渲染管线（`MPV_RENDER_API_TYPE_OPENGL` + RGBA16F FBO）本身能跑通；M4 `offscreen` 平台能连上探针不代表物理 Vulkan 设备上可行，具体物理 GPU 呈现依赖见 §12.3 矩阵。

**修复建议与验收门禁**：
1. `main.cpp` 完整支持 Qt 标准后端语义：
   - 识别 `QSG_RHI_BACKEND` 值为 `"software"` 或 `QT_QUICK_BACKEND=software` 时：不要调用 `setGraphicsApi(Vulkan)` 硬压过去；可选择明确提示“本播放器视频管线基于 `QQuickRhiItem`，不支持纯软件场景图，已切换至 llvmpipe OpenGL 软件 GL 渲染”，并把 `QSG_RHI_BACKEND` 强制设为 `opengl`（清除冲突的 `QT_QUICK_BACKEND=software`，同时设 `LIBGL_ALWAYS_SOFTWARE=1` 走 Mesa llvmpipe GL——它提供的是真正的 GL 上下文，与 `QQuickRhiItem` 兼容！M8 已实测 llvmpipe GL 下视频正常出帧）。
   - 这样既能尊重用户“无硬件 GPU”的环境约束，又不会掉进 `QQuickRhiItem` + software scenegraph 的不兼容死区。
2. 给 `m_renderContextReady` 延迟加载加**超时与错误闭环**：若 `deferUntilRenderContextReady` 超过如 5 秒仍未 ready，回退状态并设置 `m_lastError` / 发出 `errorOccurred("图形渲染上下文初始化失败")` 和 OSD，而不是无限期 `hasMedia=true / pos=0`。同时提供一个不依赖 `QQuickRhiItem` 的 `MpvVideoItem` 显隐兜底（或提示切换后端）。
- **验收标准**：
  - `QSG_RHI_BACKEND=software` 在无 GPU 机器上**不再 SIGABRT**（要么自动切 llvmpipe GL 正常出图，要么明确报错退出码非 `-6` 并打印人类可读原因）。
  - `QT_QUICK_BACKEND=software` 与 `LUMA_RHI_BACKEND=opengl` 同时设置时，应用清除冲突软件场景图配置（或显式拒绝并说明），不再出现 `hasMedia=true / pos=0 / lastError=""` 永久悬挂。

---

### `LNX-06` Hub HTTP 客户端默认继承环境代理且不自动绕过内网，局域网 NAS/WebDAV Basic Auth 被代理截获；代理返回 502 时 `sources.add` 仍返回 `ok:true`（P1）

- **证据等级**：[已动态复现]（自建 HTTP 代理服务器完整捕获请求方法与 `Authorization` 头并做 Base64 解码对照 + 修正 `NO_PROXY` 对照组）+ [代码确认]（`vfs/mod.rs` 客户端构造源码）
- **影响面**：在桌面会话、`/etc/environment`、systemd user service 环境或 shell 配置中设置了 `http_proxy`/`https_proxy`/`HTTP_PROXY`/`HTTPS_PROXY`（如 Clash、V2Ray、公司代理）但**未给局域网网段配置 `NO_PROXY`** 的所有 Linux 桌面/服务器用户。表现为：① 本地 NAS 的账号密码明文（Base64 可逆）交给第三方代理软件甚至远端代理节点；② NAS 在本地正常在线，Luma 内却显示离线/502。

**根因与源码定位**：
- `hub/src/vfs/mod.rs:195` 附近的 `shared_client()`（被 WebDAV/VFS HTTP 请求复用的全局 `reqwest::Client`）按 reqwest 默认策略构建，**未调用 `.no_proxy()`，也未实现任何 RFC1918 / 内网域名（`.local`、`lan`）代理绕过策略**。
- reqwest 默认开启系统/环境代理检测：只要环境变量存在 `HTTP_PROXY`/`http_proxy`（或 `ALL_PROXY`）且 `NO_PROXY` 未匹配目标主机，请求就会被发往代理地址；而 **RFC1918 私有地址（`192.168.x.x`、`10.x.x.x`、`172.16-31.x.x`）并不会被 reqwest 默认视为 `localhost` 绕过**。
- `sources.add` 的 API 语义问题：`hub/src/api/mod.rs` 在添加源时会尝试连通性探测，但即便探测拿到 `WebDAV HTTP 502 Bad Gateway`，返回值仍然是 `{"ok": true, "online": false, "message": "WebDAV HTTP 502 Bad Gateway"}`——前端若只根据 `ok` 提示“添加成功”，用户完全不知道源其实没连上。

**决定性抓包实验**（干净重跑自 `/tmp/luma-audit/batch5_clean_fix.py` 的 `proxy_clean` 用例，结果存于 `/tmp/luma-audit/dyn5_fix/results.json`）：
- 实验拓扑：在本机 `127.0.0.1` 随机高端口启动一个记录型 HTTP 代理，为 Hub 子进程设置 `HTTP_PROXY` 与 `http_proxy` 指向该代理（**显式不设置 `NO_PROXY`**），然后向隔离 Hub Unix Socket 发送 `sources.add` 请求，目标为局域网内网地址 `http://192.168.123.46:5005/webdav/`，凭据为用户名 `nasuser`、密码 `LanSecretPass999`。
- 结果对照：

| 环境配置 | `sources.add` RPC 返回 | 代理服务器收到的请求次数 | 代理抓到的 Basic Auth Base64 解码后与 `nasuser:LanSecretPass999` 完全匹配次数 |
|---|---|---|---|
| **有 `HTTP_PROXY`，无 `NO_PROXY`** | `{"id":1,"result":{"message":"WebDAV HTTP 502 Bad Gateway","ok":true,"online":false}}` | **1 次**（代理收到 `PROPFIND http://192.168.123.46:5005/webdav/ ...` 绝对 URI 请求） | **1 次（完整匹配！）** |
| **加上匹配的 `NO_PROXY=192.168.123.46`** | `{"ok":true,"online":false,"message":"error sending request for url (http://192.168.123.46:5005/webdav/)"}`（直连目标 IP 被拒/不可达） | **0 次**（代理完全不再收到请求） | **0 次** |

- 这一组正反对照**排除了“消息没发出去只是超时”之类的模糊解释**，明确证明：内网请求的完整凭据确实离开了本机信任边界、到达了环境变量指定的代理进程；加上 `NO_PROXY` 后立刻恢复直连行为。
- 附带测试环境观察（不计为 Luma 缺陷）：本机审计沙箱本身默认注入 `HTTP_PROXY=http://127.0.0.1:40391` 且未设 `NO_PROXY`，导致前一轮早期 PoC 里连 `http://127.0.0.1:1/webdav` 都返回了代理的 `502 Bad Gateway` 而非本地连接拒绝——这恰好说明在真实用户桌面（例如设置了全局代理但不写 `NO_PROXY` 的用户）里，这类问题会被日常遇到且极难排查。

**修复建议与验收门禁**：
- 短期（配置/默认值层）：Hub 启动时若检测到用户配置了 HTTP 代理但未设置 `NO_PROXY`，自动为内网请求客户端构建一个**禁用代理的本地客户端**（`reqwest::Client::builder().no_proxy()`）专门用于 RFC1918 / link-local（`169.254.0.0/16`）/ loopback 以及 `.local` mDNS 主机名（可用 `ipnet` 对解析后的目标 IP 做私网判断，解析后仍防 DNS Rebinding 应复用现有 SSRF 防护解析逻辑）；公网 HTTP 流（如远程直链）是否走代理由专门设置项决定，默认私网源一律直连。
- `sources.add` 返回值区分“已成功保存但未连通”：增加字段如 `"saved": true, "probeOk": false, "warning": "源已保存但当前无法连接（HTTP 502，若使用系统代理请检查局域网绕过设置）"`，前端据此显示警告色而非纯成功 Toast；若把 `ok` 定义为操作是否成功，至少保证文案如实。
- **验收门禁**：在 `HTTP_PROXY` 指向抓包代理、无 `NO_PROXY` 的测试进程中添加 `http://192.168.x.x` WebDAV 源，断言代理抓包计数为 **0**、请求直接到达内网目标 mock 服务器；对公网域名源按需走代理。

---

### `LNX-07` `secret-tool` 属于独立 `libsecret-tools` 包（`libsecret-1-0` 不含它）；Keyring 失败静默把密码明文写入 SQLite 且无任何 UI 提示（P1）

- **证据等级**：[已动态复现]（隔离 Hub 中 `sources.add` 后直接读取 `library.db` 核对原文与权限、`sources.list` 返回核对）+ [代码确认]（`keyring.rs`、`db/mod.rs`）+ 官方 `Packages.xz` 包依赖核实
- **影响面**：Debian / Ubuntu / Fedora / Arch 上未安装 `secret-tool` CLI 的用户；或装有 `secret-tool` 但会话没有运行 Secret Service 实现（如裸 Openbox/i3 未启动 `gnome-keyring-daemon`/`kwalletd6` 并提供 Secret Service D-Bus 服务）、Keyring 长时间锁定导致 1.8s 超时、headless 运行 Hub 的用户。用户以为密码安全存进了系统钥匙串，实际**明文躺在 `~/.local/share/lumacinema/library.db`（或 XDG_DATA_HOME 对应目录）里**。

**根因与源码定位**：
1. 环境预判只看 D-Bus 环境变量，不看 `secret-tool` 是否存在：
   `hub/src/keyring.rs:44–54` `is_environment_eligible()` 只检查 `DBUS_SESSION_BUS_ADDRESS` 非空，或者 `$XDG_RUNTIME_DIR/bus` 文件存在。在任何正常 Linux 图形登录会话中这两个条件几乎 100% 为真，**完全不能说明系统有 Secret Service 守护进程，更不能说明 `secret-tool` 已安装**。
2. 外部进程调用 `secret-tool`：
   `hub/src/keyring.rs:83`（`store`）、`:123`（`lookup`）、`:164`（`delete`）使用 `Command::new("secret-tool")`。
   - 凭据通过 stdin 传递（`stdin.write_all(secret)`，`:98–102`）而不是命令行 argv（**这点是优点**，避免 `ps` 泄露，应保留）；超时控制 1800ms（`store`/`lookup`）与 1500ms（`delete`）超时后 `kill()`（有界等待也是优点）。
   - 但若 `secret-tool` 未安装，`.spawn()` 返回 `Err(ENOENT)` → `store` 返回 `Err("secret-tool spawn failed: ...")`；若 Secret Service 未运行或弹窗授权超 1.8 秒未完成，同样返回 `Err`。
3. 存储层无告警的明文回退：
   `hub/src/db/mod.rs:2891–2901`（`add_source`）：
   ```rust
   let key = make_source_key(url);
   if self.secret_store.store(&key, secret).is_ok() {
       format!("{KEYRING_SENTINEL_PREFIX}{key}")
   } else {
       // Transparent fallback when Secret Service daemon is unavailable (e.g. headless CI)
       secret.to_string()
   }
   ```
   注释写的是“例如 headless CI”场景的回退，但代码对**所有桌面用户的任意一次 keyring 失败**都无条件执行 `secret.to_string()` 明文落库。落库位置是 `remote_sources.secret` 列（`INSERT INTO remote_sources ...` `:2905`）。
4. 为什么 Debian/Ubuntu 上极易触发（官方包依赖核实）：
   - 解析官方 `Packages.xz` 确认：Debian 12/13 与 Ubuntu 22.04/24.04/26.04 中 `secret-tool` 可执行文件单独打包在 **`libsecret-tools`**（版本 `0.20.5` / `0.21.x`）中。
   - 而运行库包 `libsecret-1-0` 的 `Depends`（已在 Debian 12 `0.20.5-3`、Debian 13 `0.21.7-1`、Ubuntu 24.04 `0.21.4-1build3`、Ubuntu 26.04 `0.21.7-2build1` 核实）只有 `libsecret-common` 及其他运行库（glib 等），**不包含也不反向依赖 `libsecret-tools`**（依赖方向是 `libsecret-tools` 依赖 `libsecret-1-0`）。
   - 也就是说：一个用户完全按常规安装了桌面环境或 `libsecret-1-0`，完全可能**没有 `secret-tool`**。由于 Luma 没有任何发行版依赖声明（无 `.deb`/`rpm` Depends 打包控制文件，README 也没写），这条路径在真实用户机器上命中率极高。

**动态复现结果**（`/tmp/luma-audit/keyring_plaintext_poc2_results.json`）：
- 在隔离 Hub 中通过 Unix JSON-RPC 调用 `sources.add`（WebDAV，URL `http://127.0.0.1:1/webdav`，用户名 `alice`，密码 `PlaintextPass!234-XyZ`）：
  - RPC 响应：`{"result": {"message": "WebDAV HTTP 502 Bad Gateway", "ok": true, "online": false}}`（耗时 9.0ms；另一次模拟假 D-Bus 环境耗时 33.7ms，均未报错凭据降级）。
  - 直接打开隔离数据库 `library.db` 查询：
    `secret_raw = "PlaintextPass!234-XyZ"`，`plaintext_match: true` —— **密码原文逐字写入 SQLite**，没有 `__luma_keyring__:` 前缀。
  - 随后调用 `sources.list` 返回：`{"hasSecret": true, "username": "alice", "protocol": "webdav", ...}`——`hasSecret` 在 keyring 哨兵与 SQLite 明文字符串两种情况下都返回 `true`，**前端没有任何字段可以分辨密码究竟存在钥匙串里还是明文数据库里**。
- **诚实缓解因素**：同一数据库文件在磁盘上的权限模式实测为 **`0o600`**（`sec_poc_results.json` 中 `"mode": "0o600"`），因此不会被同机其他普通用户直接读取；风险主要是同用户下的任意本地进程、桌面搜索/索引器、备份同步工具（如把 `~/.local/share` 备份到云端）、未加密磁盘导出或恶意脚本读取明文密码。综合凭据敏感度与用户完全不知情的事实，定为 **P1**。

**修复建议与验收门禁**：
- 默认**禁止静默明文落库**：`add_source` 遇到 `secret_store.store()` 失败时，**不要写入明文 `secret`**，而是返回明确结构化错误/警告（例如 `"ok": false, "errorCode": "keyring_unavailable", "message": "系统钥匙串不可用，密码未保存。请安装 libsecret-tools 并启动 Secret Service（gnome-keyring / kwallet），或显式允许会话级临时保存"`），或者只在内存中临时保留本次会话（不落盘），由用户在 UI 勾选“我了解风险，仍要明文保存到本地数据库”后才显式写入，且数据库行增加标记字段使 `sources.list` 返回 `secretStorage: "keyring" | "plaintext_fallback" | "memory"`。
- 消除对外部 `secret-tool` 二进制的硬依赖：在 Rust 中直接使用 `zbus`（纯 Rust D-Bus 客户端）调用 `org.freedesktop.secrets`（Secret Service D-Bus API）或通过 `secret-service` crate 直接通信，避免额外要求系统安装 `libsecret-tools` CLI 包；至少应先用 `which`/PATH 检查 `secret-tool` 可用并在启动自检报告中如实提示。
- **验收门禁**：在存在 `DBUS_SESSION_BUS_ADDRESS` 但 PATH 中无 `secret-tool` 的环境中调用 `sources.add`（带非空密码），断言 `library.db` 的 `remote_sources.secret` 列**绝不出现明文密码**，且 RPC/UI 明确提示 keyring 不可用及原因。

---

### `LNX-08` 休眠抑制写死 KDE 4.11.8 前历史遗留路径 `/ScreenSaver`（freedesktop 规范为 `/org/freedesktop/ScreenSaver`），异步失败零日志无回退；CMake `AND` 门控把 GNOME Wayland 也拖入失效区（P1）

- **证据等级**：[代码确认]（源码行号 + freedesktop Idle Inhibition 规范 v0.1 原文 + Xfce 官方 `dbus-interface.xml`）+ [已动态复现]（宿主 KDE Plasma 6.8.4 只读 `gdbus introspect` 两路径对照实测）
- **影响面**：
  - **纯 X11 桌面会话**（XFCE 4.x、Cinnamon X11、MATE、i3/Openbox/Fluxbox 搭配 `xfce4-screensaver`/`xscreensaver`）及 **XWayland（`QT_QPA_PLATFORM=xcb`）回退**：`WaylandNativeBridge` 在非 wayland 平台直接返回（`WaylandNativeBridge.cpp:113`），`zwp_idle_inhibit` 完全不生效，只剩写死 `/ScreenSaver` 的 D-Bus 路径。
  - **Wayland 桌面但 `LUMA_HAS_WAYLAND_NATIVE` 未编译或 `zwp_idle_inhibit` 不可用时的非 KDE 环境**（典型实例：**Debian 13 GA 官方源 `wayland-protocols 1.44` 编译**——其 `1.44-1` 包内没有 `ext-background-effect-v1.xml`，触发 `CMakeLists.txt:70` 的 `AND` 门控导致 `idle-inhibit` 也被编译剔除；又如 **GNOME 开发机未安装 KDE 专属包 `plasma-wayland-protocols`** 时源码构建）：GNOME 的 D-Bus Idle Inhibition 对象在标准路径 `/org/freedesktop/ScreenSaver` 而非 `/ScreenSaver` → 两条路径同时失效，**看电影中途屏幕熄灭/锁屏**。

**根因与源码定位**：
1. `player/src/ipc/MprisService.cpp`：
   - 构造函数 `main.cpp` 中 `MprisService` 在所有平台无条件实例化；`onPlaybackChanged()`（`:209–212`）在播放状态变化时调用 `updateScreenSaverInhibit(playingVideo)`，`playingVideo = m_player && m_player->hasMedia() && !m_player->paused() && !m_player->isAudioOnly()`（只看是否有媒体、未暂停、非纯音频，**不判断全屏/窗口、不判断当前平台**）。
   - `updateScreenSaverInhibit(true)`（`:286–291`）与 `sendUnInhibit(cookie)`（`:265–270`）发出的 D-Bus 消息四元组写死为：
     - Service：`org.freedesktop.ScreenSaver`
     - **Object path：`/ScreenSaver`** ← 问题核心
     - Interface：`org.freedesktop.ScreenSaver`
     - Method：`Inhibit`（参数 `"LumaCinema"`、`"Playing video"`） / `UnInhibit`
   - 状态机本身写得不错（`:279–307` 有 `m_inhibitInFlight` 防并发重复、暂停发生在异步回复到达前会立即 `sendUnInhibit(cookie)` 释放 cookie，避免泄漏抑制），**但回复处理只写了 `if (reply.isValid()) { ... }`（`:297–305`），没有 `else` 分支**：
     - 对象路径不存在（`org.freedesktop.DBus.Error.UnknownObject`）或服务名不存在（`ServiceUnknown`）时，`reply.isValid()` 为 `false`，`m_inhibitCookie` 保持 `0`，**不打印任何 warning、不尝试标准路径 `/org/freedesktop/ScreenSaver`、不调 `xdg-screensaver` 或 X11 `XScreenSaverSuspend`、不通知用户**。
2. 与 `WaylandNativeBridge` 的分工重叠（设计本意的“双保险”变成“跨平台互踩盲区”）：
   - `main.cpp:340–346` 把 `playbackStateChanged` / `mediaStateChanged` / `backendChanged` 连到 `syncWaylandPlaybackHints` → `waylandBridge.setVideoPlaybackActive(activeVideo)`，`activeVideo = hasMedia && !paused && !isAudioOnly && !directHdrActive`。
   - `WaylandNativeBridge::setVideoPlaybackActive`（`WaylandNativeBridge.cpp:171–178`）在 `m_impl->idleInhibitMgr` 非空时创建 `zwp_idle_inhibit_manager_v1` 的 inhibitor，离开播放则 destroy。注意：它在 Wayland 非 KDE 桌面**仅依赖 `LUMA_HAS_WAYLAND_NATIVE`**，而 `MprisService` 的 D-Bus 抑制在 Wayland 下也会同时触发（两条路径并行在 KDE 上都能各自正确释放，无害；但代码显然把 D-Bus `/ScreenSaver` 当成了“回退 DBus”——`SettingsView.qml:1103` 状态文案就写着 `"Wayland 协议: 休眠抑制 ... 回退 DBus"`，而这个回退 DBus 在非 KDE 上路径是错的）。
3. **官方标准与非 KDE 真实接口证据**：
   - **freedesktop《Idle Inhibition Service》v0.1 规范原文**（`https://specifications.freedesktop.org/idle-inhibit/0.1`）：
     > “Implementations of this well-known bus name must have an object **`/org/freedesktop/ScreenSaver`** which implements the `org.freedesktop.ScreenSaver` interface.”
     > “KDE's implementation until kde-workspace 4.11.8 lived on the `/ScreenSaver` object, not on `/org/freedesktop/ScreenSaver` as described in this specification. This is fixed in later releases.”
     即 **`/ScreenSaver` 是 KDE 4.11.8 之前的废弃旧路径**（现代 Plasma 保留它仅为兼容老程序别名），写死它本身就违反了现行规范。
   - **KDE 宿主实测核对**（只读 `gdbus introspect`，绝不调用 `Inhibit` 打扰用户屏幕）：
     - `/ScreenSaver`：`rc=0`，接口 `org.freedesktop.ScreenSaver`（含 `Inhibit`/`UnInhibit`）存在。
     - `/org/freedesktop/ScreenSaver`：`rc=0`，接口完全一致。
     - **因此若在报告里写“`/ScreenSaver` 在 KDE Plasma 上不存在”将是误报——这里明确排除**；问题仅在于跨非 KDE 实现的兼容性。
   - **XFCE 官方文档核实**（`xfce4-screensaver` 仓库 `doc/dbus-interface.xml` 与 `docs.xfce.org/apps/screensaver/dbus`）：
     - `xfce4-screensaver` 原生 D-Bus 接口三元组为：Service **`org.xfce.ScreenSaver`**、Object Path **`/org/xfce/ScreenSaver`**、Interface **`org.xfce.ScreenSaver`**（其文档同时明确 `Inhibit` 语义：直到 `UnInhibit` 或调用进程退出才解除）。
     - 它原生文档接口并不是 `org.freedesktop.ScreenSaver` @ `/ScreenSaver`（在依赖 `xfce4-screensaver` 的 X11 会话里，要么服务名未占用 `org.freedesktop.ScreenSaver`，要么即便兼容代理也只挂在标准路径 `/org/freedesktop/ScreenSaver` 而非废弃 `/ScreenSaver`）。此外 `xscreensaver` 本身历史上主要通过 X11 Screensaver 扩展/`xset`/`xdg-screensaver` 控制，纯 D-Bus 单点依赖在轻量 WM 上极脆弱。
   - **系统级挂起（Suspend）边界说明**（freedesktop 规范明确说明）：规范原文指出该 ScreenSaver/Idle Inhibition API **不支持抑制系统 suspend、hibernate 或用户切换**（`For the same reasons, inhibition of suspend, hibernation, or user-switching (amongst others) is not supported in the API`）。Luma 全仓库 `git grep` `login1` / `org.freedesktop.login1` / `systemd-inhibit` 均为 **0 命中**——笔记本合盖或触发系统级自动休眠时播放会被挂起。这属于边界能力限制（多数桌面播放器靠全屏/播放状态经 logind 电源配置豁免），在此一并如实记录，修复时可按用户需求选用 `org.freedesktop.login1.Manager.Inhibit("sleep", ...)`（需谨慎，避免过度阻止合盖睡眠）。

**修复建议与验收门禁**：
1. D-Bus 服务自动探测 + 多路径回退链：
   - 首选 Wayland `zwp_idle_inhibit_manager_v1`（若平台为 Wayland 且全局存在），不依赖 D-Bus。
   - D-Bus 回退时**先探测再调用**：优先按规范调用 `org.freedesktop.ScreenSaver` @ **`/org/freedesktop/ScreenSaver`**；若返回 `UnknownObject`/`ServiceUnknown`，依次尝试：
     (a) 兼容旧 KDE 的 `/ScreenSaver`；
     (b) `org.xfce.ScreenSaver` @ `/org/xfce/ScreenSaver` 接口 `org.xfce.ScreenSaver`（在 XFCE 会话，`XDG_CURRENT_DESKTOP` 含 `XFCE` 时直接优先）；
     (c) 最后回退 `QProcess::startDetached("xdg-screensaver", ...)`（X11 下 `xdg-screensaver reset` 定时心跳）或 X11 XScreenSaver 扩展，并保证暂停/停止时停止心跳。
   - 所有 `QDBusPendingCallWatcher` 失败分支必须记录 `qWarning` 错误名与错误消息，并更新一个可查询的 `screenInhibitState` 属性（不要再让设置页只凭协议全局是否存在就写“休眠抑制 就绪”）。
2. **拆掉 CMake 四协议 `AND` 门控对 `idle-inhibit` 的连坐**（与 `LNX-09` 同步修复）：`idle-inhibit`、`content-type` 各自独立判断 XML 是否存在并独立 `add_compile_definitions` / 宏开关，不再因为一个模糊扩展 XML 缺失而把整个 Wayland 原生桥废掉；CMake 查找 XML 使用 `pkg-config --variable=datadir wayland-protocols` 而非写死 `/usr/share`。
- **验收标准**：
  - 在模拟 XFCE 的私有 D-Bus 测试总线上仅挂载 `/org/xfce/ScreenSaver` 服务、在模拟 GNOME 的总线上仅挂载 `/org/freedesktop/ScreenSaver` 时，播放视频均能成功拿到非 0 inhibit cookie，暂停/停止/退出进程后对应 cookie 释放。
  - 在 Debian 13 GA（`wayland-protocols 1.44`）或 Ubuntu 24.04 GA（`1.34`）纯官方包构建时，生成的二进制**依然启用 `zwp_idle_inhibit_manager_v1`**（即使不支持 `ext-background-effect` 模糊扩展）。

---

### 11.3 P2 中严重度问题（10 项）

### `LNX-09` Wayland 原生模糊协议实现完整但生产代码 0 调用、设置页谎报“合成器背景模糊 就绪”；CMake 四 XML `AND` 连坐与硬编码 `/usr/share` 路径误伤多类桌面构建（P2）

- **证据等级**：[代码确认]（`git grep` 全仓库调用点核查 + CMake 源码）+ [已动态复现]（M2 环境手动调用模糊接口并抓取 Wayland 线上协议报文 + 发行版 `.deb` 解包 XML 列表与 `wayland-scanner`/`gcc` 编译实测）
- **影响面**：设置页“运行环境/图形诊断”信息的真实度（KWin 6.7+ 用户看到“合成器背景模糊 就绪”却永远得不到背景模糊）；Wayland 原生桥各协议（休眠抑制、内容类型标记、模糊）在不同发行版/桌面构建环境下的可用性。

**根因与源码定位**：
1. **0 生产调用的完整协议实现 + 误导性状态文案**：
   - `player/src/core/WaylandNativeBridge.cpp` 对模糊协议的实现本身相当完备：
     - `onBgCapabilities`（`:64–68`）正确解析 `EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR` 位；
     - `m_nativeBlurAvailable`（`:136–138`）判断为 `(bgEffectMgr && bgEffectSupportsBlur) || (kwinBlurMgr)`，并且构造时做了**两次 `wl_display_roundtrip`**（`:129–133`）以确保异步 `capabilities` 事件在读取前到达（这是非常正确的 Wayland 同步写法，见 §13.2 优点）；
     - `setBlurRegions`（`:197–253`）优先走标准 `ext_background_effect_surface_v1_set_blur_region`（`:223–229`），回退 KWin 私有 `org_kde_kwin_blur_set_region` + `commit`（`:230–238`）；`clearBlurRegions()` 传空表清除（`region=nullptr`，协议允许 NULL 移除模糊）。局部坐标、引用与销毁顺序均正确。
   - 但在全仓库 HEAD `git grep` 核查下：`setBlurRegions` / `clearBlurRegions` **没有任何一处生产调用点**（只有 `WaylandNativeBridge.hpp` 的声明与 `.cpp` 的函数体）；QML 中也没有任何模糊开关。
   - 与之矛盾的是 `player/qml/views/SettingsView.qml:1102–1106`（HEAD 行号）：
     ```qml
     text: "Wayland 协议: 休眠抑制 " + (... ? "就绪" : "回退 DBus")
           + " · 视频内容标记 " + (... ? "就绪" : "无")
           + " · 合成器背景模糊 " + (WaylandBridge.nativeBlurAvailable ? "就绪" : "无")
     ```
     `nativeBlurAvailable` 表达的是“**合成器协议能力存在**”，UI 却把它写成了**本应用的功能状态“合成器背景模糊 就绪”**——协议就绪 ≠ 应用开启了模糊。M2 实测中我们的测试脚本手动调用 `setBlurRegions` 时，返回 `{"b1": {"result": "\"set\""}, "b2": {"result": "\"cleared\""}}`，Wayland wire 日志确证发出了 `ext_background_effect_manager_v1` 绑定与模糊调用报文；而不调用时（生产真实运行），模糊区域永远是空。
2. **CMake 四个 XML 文件 `AND` 连坐与硬编码路径**（`player/CMakeLists.txt:61–91, 273–277`）：
   - `_wl_bg_xml`、`_wl_idle_xml`、`_wl_ct_xml`、`_wl_kblur_xml` 四个文件被写死为绝对路径 `/usr/share/wayland-protocols/...` 与 `/usr/share/plasma-wayland-protocols/blur.xml`，`:69–70` 用 **`AND` 条件一次性判断**：
     - 任意**一个** XML 不存在（哪怕只是 KWin 模糊扩展缺失），`LUMA_HAS_WAYLAND_NATIVE` 就是 `FALSE`，导致**与模糊无关、彼此独立的 `idle-inhibit`（休眠抑制）与 `content-type`（视频内容类型标记）也一起不被编译生成代码与宏定义**（`:273–275` 宏 `LUMA_HAS_WAYLAND_NATIVE` 是四者共用的唯一宏）。
     - `plasma-wayland-protocols` 是 **KDE 专属开发包**。在 Fedora/Ubuntu 的 GNOME 开发机上，开发者完全可以只用 GNOME（`zwp_idle_inhibit` 和 `content-type` 在 Mutter 中都有支持），但如果没有额外安装 KDE 的 `plasma-wayland-protocols` 包，CMake 就会因为 `_wl_kblur_xml` 不存在而把 GNOME 本可使用的 `idle-inhibit` 和 `content-type` 一起关掉！
     - 硬编码 `/usr/share/...` 不使用 `pkg_check_modules(WAYLAND_PROTOCOLS wayland-protocols)` 的 `pkg_get_variable(datadir ...)` 查询，也不考虑 CMake toolchain `CMAKE_SYSROOT`：在 NixOS（协议 XML 在 `/nix/store/...-wayland-protocols-x.y/share/...`）、交叉编译 sysroot、自定义前缀 Linux 发行版（如 LFS）上，即便系统安装了新版 `wayland-protocols` 也检测不到。

**发行版 `wayland-protocols` 官方 `.deb` 包实测核查表**（直接从 Debian/Ubuntu 官方软件源 `Packages.xz` 的 `Filename` 下载对应 `.deb` 解包列出真实文件；XML 内容用 `wayland-scanner` 生成头文件后用 `gcc -c` 测试 `CAPABILITY_BLUR` 与 `set_blur_region` 编译）：

| 发行版 / 仓库 | 包版本 | 有 `ext-background-effect-v1.xml` | 有 `content-type-v1.xml` | 有 `idle-inhibit` XML | 当前 `AND` 门控结果（对 `idle-inhibit` / `content-type` 的影响） |
|---|---|---|---|---|---|
| Debian 12 (bookworm main) | `1.31-1` | **无** | 有 | 有 | **整桥关闭**：原生 `idle-inhibit`、`content-type` 被连坐编译剔除（`blur.xml` `1.10.0-1` 本身齐全且接口 v1 含 `commit/set_region`） |
| Debian 13 GA (trixie main) | `1.44-1` | **无** | 有 | 有 | **整桥关闭**（同上；`plasma-wayland-protocols 1.17.0-1` 齐全） |
| Ubuntu 22.04 (jammy main) | `1.25-1` | **无** | **无** | 有 | **整桥关闭**（Qt 6.2 也编不过，见 `LNX-01`） |
| Ubuntu 24.04 GA (noble main) | `1.34-1` | **无** | 有 | 有 | **整桥关闭**（只有用户安装 `noble-updates` 的 `1.45-1~ubuntu0.24.04.2` 才会开启整桥） |
| Ubuntu 24.04 updates (`noble-updates`) | `1.45-1~ubuntu0.24.04.2` | **有**（含 `blur` 能力枚举） | 有 | 有 | 开启；`CAPABILITY_BLUR` 与 `set_blur_region` `gcc` 测试编译 `rc=0` |
| Ubuntu 25.10 (questing main) | `1.45-1` | **有**（含 `blur` 能力枚举） | 有 | 有 | 开启；`gcc` 测试编译 `rc=0` |
| Ubuntu 26.04 (resolute main) | `1.47-1` | **有**（含 `blur` 能力枚举） | 有 | 有 | 开启；`gcc` 测试编译 `rc=0` |

> **自我纠偏声明**：审计中间推理曾猜测“1.45 的 XML 存在但 `CAPABILITY_BLUR` 枚举为 0/不存在导致编译失败”。经下载 `1.45` 与 `1.47` 真实 `.deb`、运行 `wayland-scanner` 并用 `gcc` 编译引用 `EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR` 与 `ext_background_effect_surface_v1_set_blur_region` 的测试代码验证（两者 `rc=0` 通过），该假设**正式作废**（详见 §13.1 误报排除表）。真实的编译/功能问题只有上面的 **XML 文件存在性 `AND` 门控连坐**与硬编码路径。

**桌面合成器协议支持时间线（联网官方与多方交叉核实）**：
- **KDE KWin**：
  - KWin **6.7** 移除了旧的 `org_kde_kwin_blur_manager` 全局（多方交叉证实：kitty #10475、alacritty #8987、zed #59842 等第三方客户端兼容报告）；本机 **KWin 6.8.4** `wayland-info` 实测确认全局列表中已无 `org_kde_kwin_blur_manager`，已改为提供标准 `ext_background_effect_manager_v1`（本机 `capabilities` 事件值为 `1` 即包含 `BLUR`）。Luma 桥代码的 `bgEffectMgr` 优先分支（`WaylandNativeBridge.cpp:223`）在协议层面是匹配 KWin 6.7+/6.8 的。
- **GNOME Mutter**：
  - `ext-background-effect-v1` 直到 **GNOME 51**（2026-09 发布）才合入 Mutter。Ubuntu 26.04 LTS 与 Fedora 44 默认搭载的 GNOME **50**（以及 Ubuntu 25.10 的 GNOME 49）均**不支持** `ext-background-effect-v1`，也没有 KWin 的 `org_kde_kwin_blur_manager` → Luma 在这些系统上 `nativeBlurAvailable=false`、设置页显示“无”，**这一点 UI 是诚实的，不算误报**。风险只在未来 GNOME 51+ 或用户安装了扩展桥接后 `nativeBlurAvailable=true` 变成“就绪”却依然 0 调用。
- `onRegistryGlobalRemove` 回调在 `WaylandNativeBridge.cpp:96` 是空函数 `{}`（见 `LNX-19`）。

**修复建议与验收门禁**：
- 在 `WaylandNativeBridge` 内增加**基于窗口玻璃拟态区域几何**的真实模糊区域同步：根据 QML 毛玻璃卡片/抽屉的屏幕坐标（或全窗/顶部栏固定区域）在布局变化、页面切换时调用 `setBlurRegions(rects)`，在切到无透明毛玻璃界面或隐藏窗口时调用 `clearBlurRegions()`；若短期不打算接入生产，就把 `SettingsView.qml:1105` 文案改为如实的 `"合成器模糊协议支持（应用未启用）"`，区分“协议能力”与“功能开启状态”。
- 将 `CMakeLists.txt` 四个 Wayland XML 拆成**四个独立的探测与独立宏**（`LUMA_HAS_WL_IDLE_INHIBIT`、`LUMA_HAS_WL_CONTENT_TYPE`、`LUMA_HAS_WL_BG_EFFECT`、`LUMA_HAS_KWIN_BLUR`），并用 `wayland-scanner` + `pkg-config wayland-protocols` 定位 datadir；找不到 KWin `blur.xml` 绝不连带关闭 `idle-inhibit` 与 `content-type`。
- **验收门禁**：在只装 `wayland-protocols`（无 `plasma-wayland-protocols`、无 `ext-background-effect` XML）的 Debian 13 GNOME 容器里构建后，`WaylandBridge.idleInhibitAvailable` 在 GNOME Wayland 会话中仍为 `true`；在 KWin 6.8 上设置页模糊状态与实际窗口模糊渲染一致（可通过截图模糊前后对比验证）。

---

### `LNX-10` 补帧可用性探测双向失真：不验证 mpv 的 `vapoursynth` 滤镜和插件 ABI 导致假阳性“就绪”；只认 `libmvtools.so` 文件名漏掉 CachyOS/Arch 官方包 `mvtools.so` 导致假阴性“未装”（P2）

- **证据等级**：[已动态复现]（本机 CachyOS 包管理器归属、`/usr/bin/python3` VapourSynth R81 实际插件注册、Python 复刻 C++ 路径探测逻辑实测对照）+ [代码确认]（`MpvPlayerController.cpp` 三个探测函数源码）
- **影响面**：设置页“计算特性”状态行（`SettingsView.qml:1100` 显示 `RIFE 就绪/未装 · MVTools 就绪/未装 · NVOF 就绪/未装`）以及补帧下拉选项的可选状态：用户在有的机器上看到“MVTools 未装”而实际插件早已装好能用；在另一些机器上看到“RIFE 就绪 / NVOF 就绪”而一开启就回退不生效或 mpv 报错。

**根因与源码定位**（`player/src/backend/MpvPlayerController.cpp`）：
1. **假阴性（MVTools）**：`probeMvtoolsAvailable()`（`:1993–2013`）硬编码查找文件名 **`libmvtools.so`**：
   - 先查 `/usr/lib/vapoursynth/libmvtools.so`、`/usr/local/lib/vapoursynth/libmvtools.so`、`/usr/lib64/vapoursynth/libmvtools.so`；
   - 再查 `/usr/lib/python3*/site-packages/vapoursynth/plugins/libmvtools.so`（注释还特意提到“Arch/CachyOS packages also install plugins under ...”，但把文件名猜错了！）。
2. **假阳性（MVTools / RIFE / NVOF）**：三个函数都只做**静态文件存在性探测**（注释自称 “Fast, zero-crash filesystem probe”），缺少三类关键检查：
   - **不检查 mpv（内嵌 libmpv 与外部 `mpv`）是否编译了 `vapoursynth` 滤镜**（见 `LNX-02`：Debian/Ubuntu 官方 mpv 没有该滤镜，`--vf` 不支持时外部进程 `rc=1` Fatal error 实测）。
   - **不检查插件 `.so` 能否真正被动态加载（依赖库 ABI 是否断裂）**：插件文件在磁盘上 ≠ VapourSynth 能 `LoadPlugin` 成功。
   - **`probeNvofAvailable()`（`:2072–2091`）不检查当前 GPU 是否为 NVIDIA、不支持 `VK_NV_optical_flow` 能力或驱动版本**：只检查 `vspipe` 存在、`luma_nvof_interp.vpy` 存在（`shaderPath`）以及 `libluma_nvof.so` 在某个目录存在（共 9 个硬编码候选路径），在 AMD/Intel 机器上只要这个插件文件被装进系统，UI 同样显示 `NVOF 就绪`。
   - 运行时失败被 `.vpy` 的 `try/except` 包装成**静默绕过（bypass）**（例如 `luma_nvof_interp.vpy:79,84,103,146` 的 `bypass=plugin-missing` / `bypass=plugin-load-failed` / `bypass=vulkan-unavailable`，`luma_rife_interp.vpy:388` 的 `bypass=no_backend_or_model`）——补帧实际没跑，UI 却继续显示“就绪”，除非用户专门打开终端看 stderr 日志否则无从得知。

**本机（CachyOS 官方包）实测对照铁证**：
1. MVTools 假阴性在本机 **100% 复现**：
   - 文件系统事实：`/usr/lib/vapoursynth` 和 `/usr/lib64/vapoursynth` 下**没有 `libmvtools.so`**；真实文件位于 **`/usr/lib/python3.14/site-packages/vapoursynth/plugins/mvtools.so`**（**不带 `lib` 前缀**）。
   - 包管理器归属核实：`pacman -Qo /usr/lib/python3.14/site-packages/vapoursynth/plugins/mvtools.so` 返回 **`由 vapoursynth-plugin-mvtools 29-1.1 所拥有`**——这是 CachyOS 官方打包的正规安装路径与文件名，不是用户乱放的野文件。
   - VapourSynth 引擎实测（用系统 Python `/usr/bin/python3`，而非 PATH 里 WorkBuddy 运行时自带的 Python 3.13）：
     ```python
     import vapoursynth as vs  # R81
     # vs.core.plugins() 输出包含：
     # ns: mv   id: com.nodame.mvtools
     ```
     说明 **`mv` 插件命名空间已被 VapourSynth 正常加载并可调用**！
   - 按 C++ `probeMvtoolsAvailable` 相同路径逻辑逐条复刻执行：`os.path.exists` 对所有 `libmvtools.so` 候选均为 `False` → **`probeMvtoolsAvailable` 在本机返回 `false`**，UI 显示 **`MVTools 未装`**。
2. 动态加载依赖断裂的真实案例（就在本机）：运行 `/usr/bin/python3` 导入 VapourSynth 时，标准错误直接打印：
   ```
   Failed to load /usr/lib/python3.14/site-packages/vapoursynth/plugins/libakarin.so. Error given: libLLVM.so.22.1: cannot open shared object file: No such file or directory
   ```
   这生动展示了 Linux 滚动发行版的真实生态：插件 `.so` 文件明明存在于 VapourSynth 插件目录中，但因系统升级 LLVM 后 soname 从 22.0 变成 22.1 而**动态链接失败**——若 Luma 管理的某个插件也遭遇同样问题，纯文件存在探测会把“加载即失败”的插件误报为“就绪”。（`libakarin` 本身非 Luma 使用的滤镜，此处作为同类机制的实机例证。）
3. **已验证为“不误报”的部分（保持诚实）**：RIFE 的 C++ 模型目录探测在本机是**能正确命中**的，不要误报为坏：
   - `vapoursynth-plugin-rife-ncnn-vulkan 9_mod_v33-4` 包（经 `pacman -Qo` 核实）拥有目录 `/usr/lib/python3.14/site-packages/vapoursynth/plugins/models/rife-v4.26_ensembleFalse/`（同样本机也有 `/usr/lib/vapoursynth/models/rife-v4.26_ensembleFalse` 目录）。
   - `probeRifeAvailable()`（`:2017–2025`）把 `/usr/lib/python3*/site-packages/vapoursynth/plugins` `prepend` 进了 `pluginRoots`，随后检查 `root + "/models/rife-v4.26_ensembleFalse"`（`:2035, 2059–2063`）与 `root + "/librife.so"` —— 这两处在本机确实存在，因此本机 `probeRifeAvailable` 返回 **true**（且 `luma_rife_interp.vpy:97–101` 的模型搜索根目录与之一致）。**问题仅在于它不验证 `librife.so`/`libvsort.so` 动态加载与 mpv `vapoursynth` 滤镜支持，而非模型目录找不到。**

**修复建议与验收门禁**：
- 探测从“纯文件路径猜测”改为**一次性缓存的真实加载/能力探测**（放在后台线程、带超时与 `fork` 子进程隔离，避免插件崩溃带崩主进程——VapourSynth 加载 C 插件本就应隔离在子进程里做）：
  - 用 `QStandardPaths::findExecutable("vspipe")` 定位 `vspipe` 后，运行 `vspipe -c 1 <临时最小脚本> -`（脚本里尝试 `LoadPlugin` / `core.mv` / `core.rife` / `core.nvof` 并输出 JSON 诊断）在**子进程**里做真实探测：这样无论是 `libmvtools.so` 还是 `mvtools.so`、无论装在 `/usr/lib/vapoursynth`、`lib64`、multiarch 还是 Python `site-packages` 目录，VapourSynth 自己的 autoload 机制都会正确加载，`core.mv`/`core.rife`/`core.nvof` 命名空间是否存在一目了然！
  - NVOF 额外叠加 `isNvidia` 与 `VulkanTelemetry.supportsNvOpticalFlow()`（即 `VK_NV_optical_flow` 扩展支持）与驱动版本检查，AMD/Intel 显卡直接显示“NVOF 仅限 NVIDIA”。
  - 分别检测**内嵌 libmpv 的 `vapoursynth` 滤镜**与 **Direct HDR 外部 `mpvBin` 的 `vapoursynth` 滤镜**（各自独立判定）。
- UI 区分“插件已装但运行时 bypass（原因）”与“未安装”：解析 `.vpy` 的 `bypass=...` stderr 标记并显示在设置页 tooltip / 状态文本里（`.vpy` 已经设计了单行 `bypass=` 诊断协议，非常好，只是 UI 没消费！）。
- **验收门禁**：在 CachyOS 当前环境（`mvtools.so` 位于 `site-packages` 且无 `lib` 前缀）中，`probeMvtoolsAvailable`（或其替代接口）返回 **true**；在人为删除 `libnvidia-*`/遮挡 `libLLVM` 模拟插件断链的环境中返回 **false** 或带具体加载错误原因，绝不返回假“就绪”。

---

### `LNX-11` NVOF `.so` 安装路径与 C++ 探测、`.vpy` 搜索三方路径不一致：`CMAKE_INSTALL_LIBDIR` multiarch 全不查、`~/.local` 前缀 C++ 命中而 `.vpy` 漏掉，跨前缀残留旧库优先错配（P2）

- **证据等级**：[代码确认]（`CMakeLists.txt` GNUInstallDirs 规则、C++ `pluginPaths`、`.vpy` `candidates` 逐行比对）+ [已动态复现]（对候选路径函数做干净隔离前缀模拟测试）
- **影响面**：非 `/usr/local` 自定义前缀安装（最常见的是用户无 root 权限装到 `~/.local` 或 `/opt/lumacinema`）；在 Debian/Ubuntu 上以标准 `.deb` 包形式（`CMAKE_INSTALL_PREFIX=/usr` + GNUInstallDirs multiarch）打包 Luma 并分发 `luma_nvof` 插件的用户。表现：`nvofAvailable` 为 true 或 false 混乱，实际运行时 `.vpy` 打印 `bypass=plugin-missing` 绕过补帧，或者错误加载了另一个前缀残留的旧版 `.so`。

**根因与三方路径对照**：
1. **安装方**（`player/CMakeLists.txt`）：
   - `:319` `install(TARGETS luma_nvof LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/lumacinema)` —— `CMAKE_INSTALL_LIBDIR` 来自 `include(GNUInstallDirs)`（`:1`）。
   - `:328` 把 `luma_nvof_interp.vpy` 安装到 `${CMAKE_INSTALL_DATADIR}/lumacinema/shaders`（即 `<prefix>/share/lumacinema/shaders/luma_nvof_interp.vpy`）。
   - 因此：
     - 普通前缀（如 `~/.local`）：库安装到 `~/.local/lib/lumacinema/libluma_nvof.so`，脚本位于 `~/.local/share/lumacinema/shaders/luma_nvof_interp.vpy`。
     - **Debian/Ubuntu multiarch 惯例**（`CMAKE_INSTALL_PREFIX=/usr` 且系统为 Debian 系开启 multiarch）：GNUInstallDirs 默认把 `CMAKE_INSTALL_LIBDIR` 设为 **`lib/x86_64-linux-gnu`**（在 64 位 ARM 上则是 `lib/aarch64-linux-gnu`），于是库实际安装到 **`/usr/lib/x86_64-linux-gnu/lumacinema/libluma_nvof.so`**！
2. **C++ 探测方**（`MpvPlayerController.cpp:589–603` `shaderPath` 与 `:2072–2091` `probeNvofAvailable`）：
   - `shaderPath`（`:592–596`）候选：`appDir/shaders/`、`appDir/../share/lumacinema/shaders/`（覆盖 `<prefix>/share/lumacinema/shaders`）、`appDir/../../shaders/`、`/usr/share/lumacinema/shaders/` → `.vpy` **脚本文件本身在常规前缀安装下能找到**（这一点不要误伤）。
   - `pluginPaths`（`:2079–2087`）：`appDir/libluma_nvof.so`、`appDir/../lib/lumacinema/libluma_nvof.so`（**包含 `<prefix>/lib/lumacinema`**）、`appDir/../lib64/lumacinema/...`、硬编码 `/usr/local/lib/lumacinema`、`/usr/lib/lumacinema`、`/usr/lib64/lumacinema`、`/usr/*/lib/vapoursynth` —— **完全不包含 Debian/Ubuntu multiarch 三元组目录 `<prefix>/lib/<triplet>/lumacinema`**。
3. **VapourSynth 脚本执行方**（`shaders/luma_nvof_interp.vpy:46–71` `_find_nvof_plugin()`）：
   ```python
   here = os.path.dirname(os.path.abspath(__file__))   # <prefix>/share/lumacinema/shaders
   ...
   candidates += [
       os.path.join(here, "libluma_nvof.so"),                     # .../shaders/libluma_nvof.so
       os.path.join(os.path.dirname(here), "libluma_nvof.so"),    # .../lumacinema/libluma_nvof.so
       os.path.join(here, "..", "libluma_nvof.so"),               # 与上一条完全相同的 .../lumacinema/libluma_nvof.so（重复项！）
       "/usr/local/lib/lumacinema/libluma_nvof.so",
       "/usr/lib/lumacinema/libluma_nvof.so",
       "/usr/lib64/lumacinema/libluma_nvof.so",
       ... "/usr/*/lib/vapoursynth/libluma_nvof.so",
   ]
   ```
   - 前三个相对候选里第 2 和第 3 条**是同一个目录（去 `..` 后重复）**，且三个候选全部落在 `<prefix>/share/...` 树下！**没有任何一条指向 `<prefix>/lib/lumacinema/libluma_nvof.so`**（也就是 CMake `:319` 真正安装的位置）！
   - 也没有 multiarch `<prefix>/lib/<triplet>/lumacinema` 路径。
   - 另外 `.vpy` 搜索顺序先查 `here` 附近、再查 `/usr/local/lib/lumacinema`：如果系统 `/usr/local` 曾经手动装过旧版插件，而新包装到了 `/usr` 或 `~/.local`，`.vpy` 会**先命中 `/usr/local` 的旧插件**（版本新旧颠倒）。

**模拟实测结果**（`/tmp/luma-audit/dyn5_fix/results.json` 中的干净隔离用例 `nvof_prefix_matrix_clean`，通过限定候选根目录的 `isfile` 存根精确复刻两套候选列表）：

| 模拟安装布局 | C++ 候选列表命中（`cpp_probe_hit`） | `.vpy` 候选列表实际返回（`vpy_return`） | 结论 |
|---|---|---|---|
| `~/.local`（`<P>=~/.local`，`.so` 位于 `<P>/lib/lumacinema/`） | **`true`**（命中 `<P>/lib/lumacinema/libluma_nvof.so`） | **`""`**（返回空串，`vpy_found_expected: false`） | **UI 显示 NVOF 可用，运行时 `.vpy` 直接 `bypass=plugin-missing`** |
| `~/.local` 模拟测试 + 宿主存在真实 `/usr/local` 库 | `true`（指 `~/.local` 那份） | **`"/usr/local/lib/lumacinema/libluma_nvof.so"`**（不是测试前缀那份！） | **跨前缀错配**：忽略刚装的新版，加载系统残留的另一版本插件 |
| Debian multiarch（`usr/lib/x86_64-linux-gnu/lumacinema/libluma_nvof.so` 在模拟前缀内） | **`false`**（multiarch 不在 C++ 列表） | **`""`** | C++ 与 `.vpy` 双双找不到 `.deb` 标准 multiarch 安装产物 |

- 本机真实文件系统也印证跨前缀残留：当前宿主机同时存在 **`/usr/local/lib/lumacinema/libluma_nvof.so`**（`pacman -Qo` 不归属任何包，手动安装残留）和 **`~/.local/lib/lumacinema/libluma_nvof.so`**，两者时间戳相差近 3 小时——这正是该路径优先级混乱导致新旧混用的活标本。

**修复建议与验收门禁**：
- 统一使用唯一权威路径来源，消灭“三处各写一份硬编码列表”：
  - C++ 端探测到 `.so` 的绝对路径后，**把该绝对路径直接传给 `.vpy`**：通过环境变量（在启动 `vapoursynth` 滤镜时设置 `LUMA_NVOF_PLUGIN=/abs/path/libluma_nvof.so`，`.vpy` 第 49–51 行已经支持 `LUMA_NVOF_PLUGIN` 环境变量优先，只需 C++ 侧真正去设置它！）或通过 `vapoursynth` 滤镜的 `user-data` / 脚本变量传入。**这是最小改动且能 100% 根治三方不同步的方案**。
  - 同时修正 `.vpy` 去掉重复候选 `here/../libluma_nvof.so`，补充 `<prefix>/lib/lumacinema` 与 `glob.glob("<prefix>/lib/*/lumacinema/libluma_nvof.so")` multiarch glob，并优先使用**当前脚本所属前缀**下的库再回退系统路径（避免 `/usr/local` 旧库劫持 `/usr` 新脚本）。
  - CMake 查找 VapourSynth 时遵循 `GNUInstallDirs` 与 `pkg-config`，打包时可选只装插件（把 `luma_nvof` 拆成独立的可选子包/构建目标，见 `LNX-02`）。
- **验收门禁**：分别以 `-DCMAKE_INSTALL_PREFIX=/tmp/prefix_user`（模拟 `~/.local`）和 `= /tmp/deb_stage/usr`（在 Debian 系模拟 multiarch `CMAKE_INSTALL_LIBDIR`）执行 `cmake --install`，两处安装出的 `luma-cinema` 探测与 `.vpy` `_find_nvof_plugin()` 返回的路径**严格一致且指向本次安装的 `.so`**（即便故意在 `/usr/local` 放一个干扰 `.so` 也不被劫持）。

---

### `LNX-12` `mpv.pc >=2.0` 是 client API 版本而非 mpv 发行版版本（0.35.1 照样放行）；跨 mpv 0.35–0.42 `hwdec` 白名单与 `vulkan` 优先级剧变导致路由漂移；补帧 `-copy` 模式被硬解开关覆盖（P2）

- **证据等级**：[代码确认]（mpv 各 tag `libmpv/client.h`、`video/decode/vd_lavc.c` 源码与官方 `options.rst` 核实）+ [已动态复现]（libmpv 属性读写返回码测试）
- **影响面**：跨发行版硬解行为一致性（尤其是 Debian 12 mpv 0.35.1、Ubuntu 24.04 mpv 0.37.0、Fedora 42/43 mpv 0.40.0、Ubuntu 26.04 mpv 0.41.0 与 Arch mpv 0.42.0 之间同一配置表现不同）；开启补帧后用户手动关闭再开启“硬件视频解码”开关的场景。

**根因与源码核实**：
1. **`CMakeLists.txt:24` 的 `mpv>=2.0` 检查无法保证 mpv 发行版版本**：
   `pkg_check_modules(MPV REQUIRED IMPORTED_TARGET mpv>=2.0)` 比较的是 `mpv.pc` 中的 `Version:` 字段，而这个字段直接取自 `MPV_CLIENT_API_VERSION`（`include/mpv/client.h` 或 `libmpv/client.h` 的宏值）而不是 mpv 的 `0.xx.0` 版本号。逐 tag 核实 `libmpv/client.h` 中的 `MPV_CLIENT_API_VERSION` 宏：

   | mpv 发行版版本 | `MPV_MAKE_VERSION(major, minor)` | `client_api_version`（即 `mpv.pc` 版本） | `CMake mpv>=2.0` 结果 |
   |---|---|---|---|
   | v0.33.0 / **v0.34.1**（Ubuntu 22.04） | `MPV_MAKE_VERSION(1, 109)` | `1.109.0` | **拦截**（不满足 `>=2.0`） |
   | **v0.35.1**（Debian 12 官方源） | **`MPV_MAKE_VERSION(2, 0)`** | **`2.0.0`** | **放行（尽管 mpv 只有 0.35.1）** |
   | v0.36.0 | `(2, 1)` | `2.1.0` | 放行 |
   | v0.37.0（Ubuntu 24.04） | `(2, 2)` | `2.2.0` | 放行 |
   | v0.38.0 / v0.39.0 | `(2, 3)` | `2.3.0` | 放行 |
   | v0.40.0（Debian 13） / v0.41.0（Ubuntu 26.04） | `(2, 5)` | `2.5.0` | 放行 |
   | v0.42.0（Arch / CachyOS） | `(2, 6)` | `2.6.0` | 放行 |

   因此 CMake 的 `mpv>=2.0` **只保证 mpv ≥0.35.0**，完全不保证 `hwdec`、色彩、HDR 参数层面的新特性。代码里也没有任何 `#if MPV_CLIENT_API_VERSION >= MPV_MAKE_VERSION(...)` 编译期分支或运行期 `client-api-version` 分支。

2. **mpv `vd_lavc.c` 的 `hwdec=auto` 与 `auto-safe` 语义跨版本剧变**（取自官方 `video/decode/vd_lavc.c` 逐 tag 源码）：
   - **v0.35.1 / v0.37.0**：
     - `hwdec_auto_all`（`auto`、`""`；v0.35 的 `yes` 也在内，而 v0.37 把 `yes` 改映射到 `auto_safe`）只令 `hwdec_auto=true`，而循环里的白名单检查为 `if (hwdec_auto_safe && !(hwdec->flags & HWDEC_FLAG_WHITELIST)) continue;`（v0.37 `:527`）——**`hwdec=auto` 不检查 `HWDEC_FLAG_WHITELIST`**，且循环准入条件 `if (!hwdec_auto && !strcmp(opt, ...))`（`:506`）在 `hwdec_auto=true` 时直接放行，因此 `auto` 会遍历**所有方法**（含非白名单的 `vdpau`、`flags=0` 的方法），mpv 自己在手册里都警告 `vdpau` 可能套 `vdpau-va-driver` 低效包装。
     - `auto-copy` 在 0.37 同样不属于 `hwdec_auto_safe`（`hwdec_auto_safe` 只含 `auto-safe`/`auto-copy-safe`/`yes`），因此 **0.35/0.37 的 `auto-copy` 也不过滤 `WHITELIST`**（只过滤 `copying`）。
   - **v0.40.0 起**（含 0.41、0.42）：`hwdec_auto_safe` 改为包含 `auto`、`yes`、`""`、`auto-copy` 等，**`auto` 与 `auto-copy` 变成只选 `WHITELIST`**，同时新增 `auto-unsafe` 负责旧行为。
   - **`vulkan` 在 `hwdec_autoprobe_info[]` 表中的位置与 flags**（决定 `auto_pos` 排序与是否被 `auto-safe` 选中；不在表中时 `add_hwdec_item` 把 `auto_pos` 设为 `INT_MAX` 且 flags 保持 0）：

     | mpv tag | 表中是否有 `"vulkan"` | 表内位置（`auto_pos`） | flags | 对 Luma 传给 mpv 的 `"...,auto-safe"` 回退的实际影响 |
     |---|---|---|---|---|
     | `v0.35.1` / `v0.37.0` / `v0.38.0` | **不在表中** | `INT_MAX` | `0` | 不含 `WHITELIST`，`auto-safe` **不会**自动选 `vulkan`；但若用户/其他路径传 `auto`（0.35/0.37）则会扫到末尾尝试它（前提 FFmpeg 支持；FFmpeg Vulkan 解码 hwaccel 自 **FFmpeg 6.1** 引入，Debian 12 的 FFmpeg 5.1 尚无，而 Ubuntu 24.04 的 FFmpeg **6.1.1** 已有！） |
     | `v0.39.0` / `v0.40.0` | **在表中** | **第 8 项（index 8）**，排在 `nvdec`(4)、`vaapi`(6) 之后 | `AUTO \| WHITELIST` | 显式方法失败后进入 `auto-safe`，`vulkan` 在 `nvdec`/`vaapi` 之后才尝试 |
     | `v0.41.0` | **在表中** | **第 1 项（index 1）**，紧挨 `d3d11va`，**排在 `nvdec`(3) 与 `vaapi`(4) 之前**！ | `AUTO \| WHITELIST` | **行为突变**：`HwDecRouter` 传的 `"vaapi,auto-safe"`（非 N 卡内嵌）或 `"nvdec,nvdec-copy,auto-safe"`（N 卡）在 `vaapi`/`nvdec` 初始化失败后，进入 `auto-safe` **会先尝试 Vulkan Video `vulkan` 而不是另一个硬解 API**；但在内嵌路径 libmpv 渲染上下文是 **`MPV_RENDER_API_TYPE_OPENGL`（OpenGL FBO）**（`MpvVideoItem.cpp:349`），而 mpv 官方 `options.rst` 明确写 `:vulkan: requires --vo=gpu-next`——多半失败再落软解，白白拉长黑屏切换与错误重试时间 |
     | `v0.42.0` | **在表中** | 数组 index 1 | **`HWDEC_FLAG_AUTO`（被移除了 `WHITELIST`！）** | **`auto`/`auto-safe` 又不再自动尝试 `vulkan`**（尽管显式 `--hwdec=vulkan` 仍可通过 `:546 bstr_equals0` 匹配），与 0.41 行为再次相反 |

   - 补充 `vdpau` 在全部核查 tag 中都是 `HWDEC_FLAG_AUTO`（不含 `WHITELIST`）——所以 `auto-safe` 不会选 `vdpau`（这点 Luma 用 `auto-safe` 是对的），但 `hwdec=auto` 在 mpv ≤0.37 会选到它。
   - `HwDecRouter.cpp` 本身与 UI 的跨平台注释/文档未考虑这套 `auto-safe` 语义漂移；且 `HwDecRouter.cpp:11` 注释写 `Modern 2026 NVIDIA/AMD/Intel Vulkan Video supports HEVC, AV1, and dynamically probed ... VP9`——Luma 在传入 `HwDecRouter` 前确实用了 `m_vulkan->supportsVulkanVideoCodec(codec)` 做按编解码器判断（`MpvPlayerController.cpp:638, 1817` — **这一点做得好，不要误报为“不分 codec 盲开”**）。

3. **补帧要求的 `-copy` 硬解模式会被 `setHwdecEnabled` 开关覆盖丢失**：
   - 补帧路径把 `hwdec` 强制为 copy 模式：`DirectHdrLauncher.cpp:204–206`（`useVsInterp` 时 `effectiveHwdec = "nvdec-copy,vaapi-copy,auto-copy"`）与 `MpvPlayerController.cpp:2212, 2224, 2236, 2277, 2299, 2313`（补帧开启时设 `nvdec-copy,vaapi-copy,auto-copy`，因为 VapourSynth/软件补帧滤镜需要帧在系统内存中或可进行 filter 处理）。
   - 但当用户在开着补帧的情况下到设置页或按快捷键关闭再开启“硬件视频解码”时，`setHwdecEnabled(true)`（`MpvPlayerController.cpp:1136–1148`）：
     - 在 Direct HDR 下直接发 `set_property hwdec = dec.hwdecOption`（即普通路由如 `vulkan,nvdec,auto-safe` 或 `vaapi,auto-safe`，**不含强制 `-copy`**）；
     - 在内嵌下调用 `applyHwDecRouting(...)` 也设置普通 `dec.hwdecOption`。
   - 而另一条路径（开启/切换补帧模式时）又会把 `hwdec` 覆盖成 `"nvdec-copy,vaapi-copy,auto-copy"`（`setHwdecEnabled` 与补帧 setter 互相不知道对方状态，只是各自裸写 `hwdec` 属性，不是单一函数统一合成）。结果：**“补帧开关 + 硬解开关”的最终 `hwdec` 取决于用户操作先后顺序**，而非两个开关的逻辑状态。
   - 同时 `"nvdec-copy,vaapi-copy,auto-copy"` 把 `nvdec-copy` 放在 `vaapi-copy` 前面——在 Intel/AMD 纯显卡上每次都会先尝试一次注定失败的 NVDEC（有硬件/驱动时浪费一次初始化探测，无 N 卡驱动时快速失败）；此外内嵌路径从不走 `vulkan` 硬解（`HwDecRouter.cpp:34–39` 非 Direct 模式只返回 `nvdec...` 或 `vaapi,auto-safe`）。

**修复建议与验收门禁**：
- 单一事实源合成 `hwdec`：写一个 `computeEffectiveHwdec(bool enabled, bool interpolationActive, QString codec, BackendKind backend)` 纯函数，根据当前全部输入状态（硬解开关、补帧模式是否激活、是否 Direct HDR、编解码器）一次性生成字符串——当 `enabled && interpolationActive` 时永远生成带 `-copy` 的列表（且按 `isNvidia` 决定把 `nvdec-copy` 还是 `vaapi-copy` 放前面：`isNvidia ? "nvdec-copy,vaapi-copy,auto-copy-safe" : "vaapi-copy,nvdec-copy,auto-copy-safe"`，并用 `auto-copy-safe` 避免在 mpv 0.35/0.37 上落入非白名单 `auto-copy`）。所有修改硬解或补帧的入口统一调用这一个合成函数。
- 编译期通过 `MPV_CLIENT_API_VERSION` 做必要的 `#if` 分支，运行期查询 `mpv` 的 `client-api-version` 或版本字符串决定路由与参数表；CMake 明确最低支持的 mpv 发行版（如要求 Direct HDR 需 mpv ≥0.41/0.42，但内嵌基本播放可放宽到 ≥0.37），不要用一个含糊的 `mpv>=2.0` 制造“已经检查过兼容性”的假象。
- **验收门禁**：单测覆盖 `(硬解开/关) × (补帧 开/关) × (内嵌/Direct) × (NVIDIA/非 NVIDIA)` 的任意操作顺序排列（共 64 种状态序列），断言最终 `hwdec` 字符串只取决于终态而非操作顺序；在 mpv 0.37 与 0.42 上分别验证回退列表不意外选中不符合渲染上下文的 `vulkan` 非预期模式。

---

### `LNX-13` 色彩管理强依赖 KWin 私有配置文件 `~/.config/kwinoutputconfig.json` 与 `/sys/class/drm` 文件名猜测：非 KWin 桌面失真或读旧会话残留配置并实际改变输出原色/色域转换，colord ICC 不识别，`WAYLAND_DISPLAY` 残留变量还会把 X11 误判为 Wayland（P2）

- **证据等级**：[代码确认]（`DisplayColorProbe.cpp`、消费方 `MpvPlayerController.cpp` 与 `main.cpp` 完整控制流追踪）
- **影响面**：GNOME Wayland（Ubuntu 26.04 LTS GNOME 50、Fedora 44 GNOME 50）、wlroots/Hyprland 等合成器、纯 X11 会话，以及**在同一用户目录下既用过 KDE Plasma 又切换到 GNOME 的 Linux 多桌面用户**（Linux 用户共享 `$HOME`，`~/.config/kwinoutputconfig.json` 一旦在 KDE 会话写过就不会因登出而删除）。

**根因与源码定位**：
1. `player/src/core/DisplayColorProbe.cpp`：
   - `refresh()`（`:406–430`）判断 Wayland 会话的逻辑：
     ```cpp
     rep.waylandSession = platform.contains(QStringLiteral("wayland"), Qt::CaseInsensitive)
                          || !qEnvironmentVariable("WAYLAND_DISPLAY").isEmpty();
     ```
     **漏洞点**：第二个条件 `!WAYLAND_DISPLAY.isEmpty()` 在 `QT_QPA_PLATFORM=xcb` 强制走 X11/XWayland、或某些桌面在 X11 会话启动脚本中全局 export 了 `WAYLAND_DISPLAY` 的情况下，会把**纯 X11 窗口**判成 `waylandSession=true`（X11 窗口完全不受 Wayland 合成器色彩管理协议管理！）。
   - `readKwinOutputConfig`（`:351–386`）只读取 **`~/.config/kwinoutputconfig.json`**（KDE Plasma 6 私有配置文件）中的 `iccProfilePath`、`colorProfileSource`、`highDynamicRange`、`wideColorGamut`：
     - 在 GNOME / Cinnamon / MATE / Hyprland / XFCE 下该文件不存在 → `kwinHdr`、`kwinWcg`、`kwinIcc` 全空 → `compositorManagesColor = false`（`:430`）→ **即使用户在 GNOME 设置了显示器 ICC 配置文件或开启了 GNOME HDR**，Luma 也完全不知道：既忽略系统 ICC 配置，也不识别 HDR/WCG 开启状态。
     - 更糟的是**跨会话残留**：用户白天登录 KDE Plasma 开启 HDR（`kwinoutputconfig.json` 写入 `"highDynamicRange": true` 或 ICC `colorProfileSource`），晚上注销登录 GNOME（`XDG_CURRENT_DESKTOP=GNOME`），Luma 在 GNOME 里读到旧文件，`kwinUsesIcc || kwinHdr || kwinWcg` 为真 + `rep.waylandSession` 为真 → **`compositorManagesColor` 在 GNOME 中被错误地判为 `true`**（`refresh()` 没有检查当前 `XDG_CURRENT_DESKTOP` 是否真的是 KDE/KWin！）。
   - `readDrmEdidForConnector`（`:320–348`）直接扫描 `/sys/class/drm/card*-*` 按名字后缀匹配 `connectorName`（匹配不到时 fallback 取**第一个 `status=connected` 的接口**）：
     - 多显示器环境（笔记本内屏 `eDP-1` + 外接 HDR 显示器 `DP-1`）下，若窗口所在屏名字与 DRM connector 名称映射因大小写或驱动命名不同而未匹配上（`:331–339`），fallback 会拿到**另一块显示器的 EDID 色域**。
     - `/sys/class/drm` 在 Flatpak/Snap 沙箱或严格容器命名空间下也不可见，直接返回空。
2. **消费者链（已追踪确认确实影响真实色彩输出，而非只是闲置属性）**：
   - `MpvPlayerController::effectiveTargetPrimaries()`（`MpvPlayerController.cpp:2375–2385`）：
     - 内嵌 OpenGL 面路径中，当 `compositorManagesColor()` 为 **true** 时返回 `bt.709`（注释写明：假设合成器 KWin Wayland ICC 会把 sRGB 映射到面板 ICC）；
     - 当 `compositorManagesColor()` 为 **false** 时返回 `m_displayColor->detectedGamut()`（直接朝面板原生色域输出）！
     - **后果推演（按源码确定逻辑）**：在非 KWin 桌面（例如 GNOME Wayland 的 HDR/广色域输出或 KDE+GNOME 残留误判），一旦 `compositorManagesColor` 与实际桌面状态不符，输出目标原色就会在 `bt.709` 与面板原生 `p3`/`bt.2020` 之间切错，引发**颜色过饱和（宽色域在 sRGB 映射下偏艳）或颜色发灰（BT.709 输出被当成面板广色域直通）**。同理 `main.cpp:280–286` 的 `syncArtworkColorSpace` 用 `unmanagedP3 = !displayColor.compositorManagesColor() && player.effectiveTargetPrimaries().contains("p3")` 决定是否对海报封面 `rounded` 图片提供器做 Display P3 色彩目标转换——同一误判也会波及 UI 海报颜色。
   - `MpvPlayerController.cpp:2426–2435` `applyColorManagement()` 也读取 `m_displayColor->iccPath()` 与 `compositorManagesColor()` 决定 `target-prim`/`target-trc`/ICC 相关设置；`MpvPlayerController.cpp:1827–1837` Direct HDR 同样使用 `m_displayColor->iccPath()`（仅来自 KWin JSON）设置外部 mpv 的 `--icc-profile`（`DirectHdrLauncher.cpp:239–241`）。
   - GNOME 与其他桌面遵循 freedesktop **colord**（`org.freedesktop.ColorManager` D-Bus 服务）管理 ICC 配置文件，Luma 全仓库没有 colord D-Bus 查询，也没有查询 Wayland 标准 `wp_color_manager_v1`（本机 KWin 6.8.4 `wayland-info` 实测支持 v3）。
   - **范围边界（避免夸大）**：`hdrEnabled` 与 `wcgEnabled` 两个 Q_PROPERTY（`DisplayColorProbe.hpp:67–68`）在当前 HEAD 的 QML 中没有被直接引用（仅暴露属性与 `snapshot()` 字段）；真正产生实际输出差异的是 `compositorManagesColor()`、`iccPath()`、`detectedGamut()` 这三条消费链。

**修复建议与验收门禁**：
- 移除对 `WAYLAND_DISPLAY` 环境变量的 `||` 判断：`waylandSession` 只应看实际 QPA 平台（`QGuiApplication::platformName() == "wayland"` 或 `QGuiApplication::platformNativeInterface()->nativeResourceForIntegration("wl_display") != nullptr`）。
- `compositorManagesColor` 仅当确认当前桌面确实是 KWin Wayland（例如检查 `XDG_CURRENT_DESKTOP` 含 `KDE` 且 QPA 为 wayland，并用 `wl_display` 上是否存在 KWin 色彩管理全局或 `wp_color_manager_v1` 交叉验证）才读取 `kwinoutputconfig.json`；其他桌面查询 freedesktop `org.freedesktop.ColorManager`（colord `FindDeviceByProperty` / `GetIccProfiles` 获取当前显示器 ICC）或回退到 Qt `QScreen` 色彩空间信息，在无法确认合成器色管状态时保守返回 `false`（宁可按非色管处理也不要假装有色管）。
- 多显示器 EDID 读取通过 `QScreen` 与 `edid` 的显示器名/序列号（EDID 描述符中的 Monitor Name/Serial）交叉匹配，避免纯按 DRM 目录第一个 connected 项兜底错配。
- **验收门禁**：在 `HOME` 下预置一份 `highDynamicRange: true`、`colorProfileSource: "ICC"` 的 `kwinoutputconfig.json`，分别在 `XDG_CURRENT_DESKTOP=GNOME`、`XDG_CURRENT_DESKTOP=KDE`（但 `QT_QPA_PLATFORM=xcb`）两组隔离会话中运行，前者 `compositorManagesColor` 必须保持 `false`，且 poster 色域目标不触发 `unmanagedP3` 误判。

---

### `LNX-14` GPU 硬解生态矩阵适配缺口：Intel 默认 free VA-API 驱动缺 AV1 media kernels 无提示；OpenGL 回退强制关闭全部硬解（含 VA-API）但 UI 开关仍显示开启；UI 对 Intel/AMD 硬编码 `NVDEC` 文案；双显卡 `VulkanTelemetry` 选中设备与 Qt 实际场景图设备可能不同源（P2）

- **证据等级**：[代码确认]（源码控制流）+ [已动态复现]（`gl_matrix` 中 `hwdec:"no"` 与 `SettingsView` `Player.hwdecEnabled` 默认 `true` 不一致的源码/运行对照）+ 官方驱动包与厂商文档核实 + 部分项标注 **[环境受限未实测]**（本机无物理 GPU）
- **影响面**：Intel 核显（尤其是 N100/Alder Lake 及更新的 AV1 硬解用户）、OpenGL 回退路径用户、NVIDIA/AMD 硬解状态文案阅读者、Optimus/混合显卡（Intel iGPU + NVIDIA dGPU 或 AMD iGPU + NVIDIA/AMD dGPU）笔记本用户。

**根因与实测/官方证据分项**：

1. **OpenGL RHI 回退无条件 `hwdec=no`，连 VA-API 一起关，UI 开关状态却不变**（本项前半部分 `[代码确认]` + 与实测一致）：
   - `MpvPlayerController.cpp:642–651`（`applyHwDecRouting`）：
     ```cpp
     const bool glRhiFallback = (qgetenv("QSG_RHI_BACKEND").trimmed().toLower() == "opengl");
     if (glRhiFallback && !m_directHdrActive) {
         // Qt's OpenGL QRhi context cannot safely share CUDA/EGL hardware-decoder surfaces ... nvdec corrupts ...
         decision.hwdecOption = QStringLiteral("no");
         decision.reason = QStringLiteral("OpenGL RHI compatibility fallback: software decode ...");
     }
     ```
   - 注释说明作者是因为在 OpenGL RHI 回退中观察到 **NVDEC 帧在最初几帧呈现后损坏**（代码注释原话：`nvdec/nvdec-copy frames visibly corrupt after the first presents`），因此禁用了 NVDEC——**这个观察和保护动机是合理的**（防止花屏）。
   - 但实现上**一刀切把 `decision.hwdecOption` 写成 `"no"`**，连理论上可在 VA-API EGL/dmabuf 或 `vaapi-copy` 下工作的 Intel/AMD 解码也全部关掉；而成员变量 `m_hwdecEnabled` 依然是 `true`（用户设置开关状态未改），`SettingsView.qml:678` 的 `ToggleSwitch` `checked: Player.hwdecEnabled` 依然显示**开启**，控制栏 `hwdec-current` 则显示 `"no"`（再叠加上首轮 `P2-08` 把 `"no"` 原样渲染成 `1920×1080 · no`）——用户看到“开关开着、软件解码”，无法从 UI 得知是 OpenGL 回退策略强关了硬解。M8 和 `gl_matrix` 实测也全部呈现 `hwdec: "no"`（本机 llvmpipe 下软解本身正常，`pos` 正常推进）。

2. **Intel VA-API 驱动包与代际的打包陷阱（无探测、无引导）**（官方包/厂商资料核实）：
   - 在 Debian / Ubuntu 官方源中，Intel 现代核显（Gen8 起）的 VA-API 驱动包是 `intel-media-va-driver`（`iHD` 驱动的 **free 开源构建版**）与 `intel-media-va-driver-non-free`（**包含闭源 media kernels 的完整构建**）二选一。Intel 官方 `media-driver` GitHub README 及 issue #1921 明确：**free 版本缺少 AV1 解码所需的闭源 media kernels（部分平台 HEVC 特性也受限）**，因此 **N100（Alder Lake-N）/ Alder Lake / Meteor Lake 等具备 AV1 硬件解码电路的机器，在 Ubuntu/Debian 默认安装 `intel-media-va-driver`（free）后，`vainfo` 里没有 AV1 profile 或硬解初始化失败、回退 CPU 软解高占用**。
   - 按 ArchWiki 图形/硬件加速对照表与 Intel 驱动包结构：Gen 7 / 7.5（Ivy Bridge / Haswell）VA-API 走旧 `libva-intel-driver`（`i965` 驱动），Gen 8 起走 `intel-media-driver`（`iHD`）；部分无 AV1/HEVC 硬件单元的老核显天然只有 H.264 硬解。
   - Luma 只通过 `HwDecRouter` 盲试 `"vaapi,auto-safe"`，**从不调用 `vainfo` 或查询 VA-API profile 列表**来识别当前 Intel 装的是不是 free 版驱动、是不是缺少 AV1 profile；当 AV1 落回软解时 `hwdec-current` 只显示 `"no"`（无原因提示，用户不知道是片源问题还是驱动包不对）。

3. **双显卡设备选择不同源：`VulkanTelemetry` 选一块 GPU，Qt 场景图/mpv 可能实际跑在另一块 GPU 上**（`[代码确认]` 控制流 + 双 GPU 实际表现 `[环境受限未实测]`）：
   - `VulkanTelemetry.cpp:183–302` 遍历所有 `VkPhysicalDevice` 打分：`VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU` **+1000**、`VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU` **+500**（`:195–196`），选 `bestScore` 最大的设备作为 `m_primaryGpuName`、`primaryDevice` 与 `m_supportsVulkanVideo` 等特性的来源（`:284–302`）。
   - 但 `main.cpp` **从未把 `VulkanTelemetry` 选出的 `primaryDevice` 通过 `QWindow::setGraphicsDevice()` 或 `VK_ICD_FILENAMES` 传给 Qt Quick 场景图**——Qt Quick 自己根据显示输出、wayland surface、环境变量或内部排序选择它自己的 `VkPhysicalDevice`。
   - 在双显卡笔记本（例如 AMD/Intel 核显负责接屏显示、NVIDIA dGPU 独立计算）上：
     - `VulkanTelemetry` 因为 `DISCRETE +1000` 选出 **NVIDIA dGPU**，于是 `MpvPlayerController` 判断 `isNvidia = primaryGpuName.contains("NVIDIA")` 为 `true`（`MpvPlayerController.cpp:637, 1141, 1816`），`HwDecRouter` 把硬解路由到 `nvdec`；
     - 而 Qt 的场景图/呈现设备很可能在**核显（iGPU）**上（接显示器的是 iGPU），libmpv 的 OpenGL 上下文若在核显上则无法使用 NVDEC 直接零拷贝，跨 GPU dmabuf 互操作失败或退回低效拷贝。
     - 反向情况同样存在（混合显卡下 Qt 选到了 NVIDIA 而 `VulkanTelemetry` 探测的设备环境变量受 `VK_ICD_FILENAMES` 影响）。
   - 另外 `VulkanTelemetry` 计算了 `m_supportsVkH264`（`VulkanTelemetry.cpp:291`），但 `HwDecRouter` 有意不使用 Vulkan Video 解 H.264（注释明确为规避 Linux Vulkan Video H.264 伪影，路由 NVDEC/VA-API，见 §13.2 优点）；`hasVkVideo`（`m_supportsVulkanVideo` 初判）只检查物理设备是否列出 `"VK_KHR_video_decode_queue"` 扩展字符串（`:215`），未进一步检查队列族 `VK_QUEUE_VIDEO_DECODE_BIT_KHR` 标志与 `VK_KHR_video_queue` 依赖（由于按 codec 判断时还会分别检查 `m_supportsVkH265/Av1/Vp9`，实际按 codec 门控仍有效，只是基础标志略粗）。

4. **UI 文案在 AMD/Intel 上硬编码 NVIDIA 专有名词**（`[代码确认]`）：
   - `SettingsView.qml:675`（HEAD 行号）硬解总开关标题为 `"硬件视频解码 (NVDEC / Vulkan Video)"` —— AMD/Intel 主力硬解方式 **VA-API** 在标题里完全缺席（尽管非 N 卡默认路由就是 `vaapi`，`HwDecRouter.cpp:38`）。
   - `SettingsView.qml:1099`：
     `text: "硬解分流: " + (Vulkan.supportsVulkanVideo ? ("Direct HDR 下 HEVC/AV1" + ... + " 走 Vulkan Video，H.264 走 NVDEC") : "NVDEC / VA-API")`
     只要检测到 `supportsVulkanVideo`（AMD RDNA 或 Intel Arc/Xe 也支持 Vulkan Video），就会对 **Intel/AMD 用户**显示“**H.264 走 NVDEC**”——实际上 `HwDecRouter.cpp:29–31` 非 NVIDIA 分支根本不返回 `nvdec`（走的是 `vulkan,vaapi,auto-safe` 或 `vaapi,auto-safe`，H.264 落在 `vaapi`）。

**修复建议与验收门禁**：
- OpenGL 回退只禁用已被确认损坏的 NVDEC 零拷贝模式（或按能力尝试 `vaapi-copy`/`vaapi` EGL），并在 UI 上把 `hwdecEnabled` 与实际生效解码器解耦展示：开关保留用户偏好，但在下方明确显示“当前因 OpenGL 兼容回退使用 CPU 解码”及原因（复用 `m_hwdecReason`，把它暴露为只读属性显示在开关副标题，替换现在静态的 `"关闭后切至 CPU 软解..."`）。
- 接入一次轻量 `vainfo`（或 `ffmpeg -hwaccels` / `vainfo --display ...` 子进程）探测实际支持的 profile（`VAProfileH264Main/High`、`HEVCMain10`、`AV1Main` 等）与驱动名，识别 Intel free 驱动缺失 AV1 时给出明确提示：“Intel AV1 硬解需要 `intel-media-va-driver-non-free` 包（当前驱动为 free 版）”。
- `SettingsView` 文案按 `isNvidia` 分支渲染：NVIDIA 显示 `NVDEC / Vulkan Video`，AMD/Intel 显示 `VA-API / Vulkan Video`；`:1099` 的 `H.264 走 NVDEC` 改为仅 `isNvidia` 时显示，非 N 卡显示 `H.264 走 VA-API`。双显卡设备对齐：探测或记录 Qt RHI 实际使用的 `VkPhysicalDevice`（通过 `QSGRendererInterface::getResource(win, "vk_physical_device")`）并以其为准做 `isNvidia` 与 `supportsVulkanVideoCodec` 判断。
- **验收门禁**：在 AMD/Intel 设备信息 mock 下 `SettingsView` 不出现 `NVDEC` 字样；OpenGL 回退开启硬解开关时 UI 明示“当前会话实际软解（原因）”；`QSGRendererInterface` 返回的物理设备 vendorID 与 `isNvidia` 判定一致。

---

### `LNX-15` `loudnorm` 后未串 `aresample` 还原采样率，输出被推高到 192kHz double（音频设备采样率跳变重锁或 PipeWire 二次降采样）；`af` 滤镜链单点失败会拖垮整条音轨（`aid=no`）（P2）

- **证据等级**：[已动态复现]（C 程序直链系统 libmpv 在 `ao=null` / `ao=pipewire` 下驱动滤镜链实测 + 本机 FFmpeg `libavfilter.so.12` 滤镜表核实 + mpv CLI 对照）
- **影响面**：
  - 开启设置页“响度归一化（`loudnorm`）”的所有用户：全部播放音轨被重采样并转为 **192kHz 双精度浮点**输出。
  - 开启夜间模式/人声增强或 `headphones-sofa` 空间音效的用户：只要 `af` 链中某一个 libavfilter 滤镜在目标发行版的 FFmpeg 构建里缺失或参数初始化失败，整条 `af` 链初始化失败 → **音轨被静默禁用（`aid=no`），视频照走时间轴、全程无声**。

**根因与源码定位**（`player/src/audio/PipeWireController.cpp:770–809` `buildMpvAudioFilter()`）：
- 滤镜链组装逻辑：
  - 夜间模式：`highpass=f=42`、`equalizer=f=2300...`、`acompressor=...`、`alimiter=...`（`:779–782`）；
  - 人声增强：`equalizer`、`alimiter`（`:784–785`）；
  - 响度归一化：`loudnorm=I=-16:TP=-1.5:LRA=11`（`:788–790`）——**后面没有任何 `aresample=<目标采样率>` 或 `aformat` 把采样率降回 44.1/48kHz**！
  - 空间音效 `headphones-sofa`：当 `m_sofaPath` 非空时串 `lavfi=[sofalizer=sofa='...':type=freq:radius=1.5]`（`:797–802`）；其余耳机模式下串 `lavfi=[aformat=channel_layouts=stereo,bs2b=profile=jmeier]`（`:806`）。
  - 最后 `return chain.join(QLatin1Char(','))`（`:808`），同时包含 `lavfiParts` 时用 `lavfi=[part1,part2,...]`（`:794`）。
- **为什么 `loudnorm` 会输出 192kHz double**：FFmpeg 官方 `loudnorm` 滤波器内部固定以 **192,000 Hz** 过采样率做线性处理以满足真峰值（True Peak）检测精度，其默认输出采样率就是 `192kHz`（这也是 FFmpeg 官方文档明确说明的特性：建议在 `loudnorm` 后显式加 `aresample` 把采样率降回目标值）。Luma 没有加，于是这个 192kHz 直接流到了 mpv 输出 AO（PipeWire）：
  - 如果用户的 DAC/音频接口支持 192kHz：PipeWire/ALSA 就把声卡硬件时钟切到 **192kHz**——播放中开关一次“响度归一化”，声卡就要重新锁定采样率，外接 DAC/USB 界面容易出现**爆音/咔哒声、HDMI/AV 功放重新握手黑屏无声数秒、蓝牙不在支持列表时断连重连**；同时 DSP 处理数据量是原来的 4 倍以上（48k→192k）且是 double（8 字节/样本，内存带宽翻倍）。
  - 如果输出链路只接受 48kHz：则由 PipeWire 或 mpv `swresample` 在末端再把 192kHz 降回 48kHz——**平白多做一次 44.1/48k → 192k 升采样 + 一次 192k → 48k 降采样**，不仅 CPU 功耗上升，线性相位滤波器的预振铃在两次重采样叠加下也会损失音质（违背了用户开 SoXR 追求高精度低失真的初衷：`LNX-04` 坏掉或关掉 SoXR 时，`loudnorm` 依然每次触发 libswresample——若 SoXR 开启，还会顺带撞上 `LNX-04` 的冒号 bug 直接把整条音轨弄没！`loudnorm` + `soxrEnabled` **两个设置叠加时 100% 触发重采样路径，两条 bug 直接串联**）。
- **为什么 `af` 链一个环节坏掉会丢掉整条音轨（动态实测证实）**：
  - mpv 的 `af` 属性是 `m_option_type_filter` 列表；当 `mpv_set_property_string(mpv, "af", ...)` 被调用时，mpv 在**设置属性当下只保存字符串并返回 `0`（MPV_OK）**（实测 `r_af=0`），真正的 `avfilter_graph_parse` 发生在随后 `af` 滤波器实例化/流重配时。
  - 一旦图内任一滤镜名不存在或初始化失败，mpvp 的 `[user_filter_wrapper]` 报 `Creating filter 'lavfi' failed` 与 `Audio filter initialized failed!`——在**内嵌 libmpv** 中其恢复策略是把输出 pin 断开、将 `aid` 置为 `"no"`，**视频解码播放继续、错误不进 `lastError`**；在**外部 mpv CLI** 中则是直接 `Exiting... (Errors when loading file)`（`rc=2`）。

**决定性动态实测记录**（`/tmp/luma-audit/c_libmpv_probe_results.json` 与 mpv CLI 输出）：

1. **`loudnorm` 采样率实测**（`af = "lavfi=[loudnorm=I=-16:TP=-1.5:LRA=11]"`，源为 44.1kHz AAC）：
   ```
   [af] [in] 44100Hz mono 1ch floatp
   [af] [lavfi] 44100Hz mono 1ch floatp
   [af] [userspeed] 192000Hz mono 1ch double
   [af] [convert] 192000Hz mono 1ch double
   AO: [null] 192000Hz mono 1ch double
   [af] [out] 192000Hz mono 1ch double
   ```
   属性 `aid=1`（有声轨），`audio-out-params` 采样率变为 **192000 Hz**。即音轨还在，但采样率被抬到了 192kHz。
2. **缺失滤镜拖垮整条音轨实测**（在本机真实 CachyOS FFmpeg `2:9.1-4.1` / `libavfilter 12.8.100` 环境）：
   - 本机 `avfilter_get_by_name("sofalizer", ...)` 返回 **`NULL`（不存在）**，`ffmpeg -filters` 中也没有 `sofalizer`（说明本机这份 FFmpeg 编译时**未启用 `--enable-libmysofa`**；其余 `loudnorm`、`acompressor`、`alimiter`、`equalizer`、`bs2b`、`highpass`、`bass`、`treble`、`rubberband` 在本机均存在 = `true`）。
   - 在本机运行 `--af=lavfi=[sofalizer]`（对应 Luma 在 `m_sofaPath` 非空时生成的 `sofalizer` 分支 `:802`）：
     - mpv CLI 输出（逐字）：
       ```
       [ffmpeg] AVFilterGraph: No such filter: 'sofalizer'
       [ffmpeg] AVFilterGraph: Error creating filters
       [lavfi] parsing the filter graph failed
       [user_filter_wrapper] Creating filter 'lavfi' failed.
       Audio filter initialized failed!
       Exiting... (Errors when loading file)
       ```
       `rc = 2`。
     - libmpv（C 程序 `ao=null`）同滤镜实测：`r_af=0`（设置返回值成功！），随后日志报 `Audio filter initialized failed!`，最终快照 **`aid=no`, `acodec=(null)`, `audio_params=(null)`, `time_pos=2.125`** —— **音轨被摘除、视频继续无声播放、无任何错误状态**。
   - **跨发行版精确边界（不夸大）**：我们也核查了 Debian/Ubuntu 官方 `libavfilter*` 包的 `Depends`：Debian 12 `libavfilter8`、Debian 13 `libavfilter10`、Ubuntu 22.04 `libavfilter7`、Ubuntu 24.04 `libavfilter9` **均依赖 `libmysofa` 与 `libbs2b`**（即官方 Debian/Ubuntu 源构建是有 `sofalizer` 和 `bs2b` 的）。但**本机 CachyOS 的官方 `ffmpeg 2:9.1-4.1` 包就恰好没有 `sofalizer`**，加上第三方 `deb-multimedia`、自编译最小 FFmpeg、AppImage 内嵌 FFmpeg 等生态差异，说明“假设 FFmpeg 滤镜全都有”在 Linux 全生态下确实会踩雷——本机自身就是反例。因此 `sofalizer` 分支在本机一旦填入 `.sofa` 路径即可直接复现无声。

**修复建议与验收门禁**：
1. `loudnorm` 后强制补采样率还原：把 `"loudnorm=I=-16:TP=-1.5:LRA=11"` 改为同一 `lavfi` 图内串联 **`loudnorm=I=-16:TP=-1.5:LRA=11,aresample=48000:resampler=swr,aformat=sample_fmts=fltp`**（或者根据 PipeWire 当前 sink 采样率用 `48000`/`44100` 参数化目标采样率——既然 `loudnorm` 内部已经把带宽统一到 192k，末端直接降到固定 `48000` 对音乐/电影都是标准高质量选择，还能配合 `LNX-04` 修好的 SoXR 避免重复转换；同时确认 `resampler` 若用了 `soxr` 也遵守 `,` 分隔规范）。
2. 所有 `af` 链在启用前做**轻量能力自检 + 安全降级**：
   - 通过 `avfilter_get_by_name`（Luma 已通过 libmpv 间接链接 libavfilter，或动态 `dlopen` 当前进程加载的 `libavfilter.so` 查询符号）检测 `sofalizer`、`bs2b`、`loudnorm` 等可选滤镜是否存在；不存在则**只跳过该功能并弹 OSD 说明（“当前 FFmpeg 构建未含 sofalizer，已切换基础耳机交叉反馈”）**，绝不把不存在的滤镜塞进 `af` 毁掉整条音轨。
   - 监听 `aid` 属性变化与 mpv 日志中的 `Audio filter initialized failed`：若因应用自身下发的 `af` 导致 `aid` 异常变 `"no"`，立即把 `af` 重置为 `""` 并重载当前音轨恢复声音，同时提示用户。
- **验收门禁**：开启 `loudnorm` 后查询 `audio-out-params`（或 AO 日志采样率），输出采样率稳定在目标值（如 48000Hz），不再是 192000Hz；在故意移除 `sofalizer`（`LD_PRELOAD` 屏蔽 `avfilter_get_by_name` 返回 NULL 模拟）环境下选择 `headphones-sofa` 并指定 `.sofa` 路径，播放仍保持 `aid=1` 有声并给出降级提示。

---

### `LNX-16` Hub Landlock 沙箱只限文件系统、不约束网络与抽象 Unix Socket（实测沙箱内 TCP 外联成功传出数据）；`pre_exec` 内所有 syscall 失败静默放行未沙箱化子进程且启动横幅仍报 `enabled`；无 seccomp BPF（P2）

- **证据等级**：[已动态复现]（Python `ctypes` 精确按 `sandbox.rs` 规则集在子进程复刻 Landlock 限制后实测网络连接与文件读取）+ [代码确认]（`hub/src/sandbox.rs` 与全部 `Command::new` 调用点核查）
- **影响面**：Hub 解析不可信媒体文件/封面/字幕时拉起的 `ffmpeg` / `ffprobe` 子进程沙箱的**防御纵深**（防 RCE/漏洞利用后的数据外泄与横向移动）；以及在特定内核、容器或 systemd 沙箱策略下用户以为开了 Landlock 沙箱、实际子进程**完全裸奔**的静默失效场景。

**根因与源码定位**（`hub/src/sandbox.rs`）：
1. **只处理文件系统权限，未处理网络与跨进程抽象作用域**：
   - `LandlockRulesetAttr` 结构体（`:122–125`）只有 `handled_access_fs: u64`（大小 16 字节 = `u64 + u64` 结构体大小 16B，传给 syscall 的 size 是 16 字节——只覆盖到 ABI 3 及以前的 attr 布局长度）：
     ```rust
     #[repr(C)]
     struct LandlockRulesetAttr {
         handled_access_fs: u64,
     }
     ```
     内核 UAPI 的 `struct landlock_ruleset_attr` 布局为：`__u64 handled_access_fs`（偏移 0，大小 8）、`__u64 handled_access_net`（偏移 8，ABI v4 引入，大小 8，连同 fs 字段结构体共 16 字节），后续扩展还有 `scoped` / `handled_permissions` 等字段。而 Luma 的 Rust 结构体只有一个 `u64` 字段，`std::mem::size_of::<LandlockRulesetAttr>()` 等于 **8 字节**。`sandbox.rs:350–358` 调用 `landlock_create_ruleset` 时传入的正是 `size = 8`；按照 Landlock 官方的向后兼容规则（用户传入较短的旧版 ABI 结构体长度时，内核将未覆盖的尾部字段按 `0` 零扩展处理），`handled_access_net` 与后续 `scoped` 全部被内核零填充为 `0`——即**显式不处理网络访问权限，也不启用作用域隔离**。
     - 结果：该 ruleset **只处理文件系统访问**（外加 ABI 1 隐式规则）。网络（TCP `connect`/`bind`）完全不限制；**Linux 抽象命名空间 Unix Socket**（`\\0` 开头的 socket 名，如部分本机服务/X11/数据库/系统守护进程）不属于文件系统路径，**不受 Landlock 文件系统规则约束**，除非设置 `LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET`（ABI 6，内核 6.12 引入）；信号 `kill`/`pidfd_send_signal` 跨沙箱边界同样未被 `LANDLOCK_SCOPE_SIGNAL` 限制。
2. **所有沙箱安装错误都被 `pre_exec` 静默吞掉并继续启动子进程**（`:346–378`）：
   ```rust
   cmd.pre_exec(move || {
       if libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 {
           return Ok(());              // <-- NO_NEW_PRIVS 失败：静默继续！
       }
       let ruleset_fd = libc::syscall(SYS_LANDLOCK_CREATE_RULESET, ...);
       if ruleset_fd < 0 {
           return Ok(());              // <-- create_ruleset 失败：静默继续（exec 正常执行！）！
       }
       for p in &ro_dirs { add_rule_raw(rfd, p, ro_dir_access); }   // <-- add_rule_raw 返回 void，忽略每个 syscall 返回值
       ...
       let _ = libc::syscall(SYS_LANDLOCK_RESTRICT_SELF, rfd, 0u32); // <-- restrict_self 返回值直接丢弃！
       libc::close(rfd);
       Ok(())                          // <-- 即使 restrict_self 失败（如 EPERM/EAGAIN/EINVAL），子进程照样 exec 未沙箱化的 ffmpeg！
   });
   ```
   - `add_rule_raw`（`:171–190`）返回类型为 `()`，`libc::open(O_PATH)` 失败直接 `return`，`SYS_LANDLOCK_ADD_RULE` 的结果赋给 `let _ = ...`——**全部失败也不报错**。
   - 这些发生在 `pre_exec`（fork 之后、exec 之前的子进程里），如果它们返回 `Err(std::io::Error)`，Rust 的 `std::process` / `tokio::process` 会让父进程 `spawn()` 失败（这才是“沙箱装不上就拒绝运行子进程”的 fail-closed 正道）；而代码却选择 `return Ok(())`，**让未受限制的 `ffmpeg` 带着用户的完整权限照常执行**。
   - **而且外部完全看不出来**：Hub 启动时的日志横幅（`hub/src/main.rs:171–174`）只调用 `sandbox::landlock_abi_version()`（它调用的是只读 `landlock_create_ruleset(NULL, 0, VERSION)` 版本查询，`:133–151`，在 ABI 上成功就返回 ABI 号），然后无条件打印：
     `[luma-hub] Landlock LSM ABI v12 enabled for FFmpeg/ffprobe child sandboxing` —— 它**只证明内核有这个系统调用，完全不证明任何一个 `ffmpeg` 子进程真的被限制了**！
   - 现实触发场景：旧版 Docker/containerd/Kubernetes 的默认 seccomp profile 只放行当时已知的 syscall 编号（`444/445/446` 是 Linux 5.13 新增 Landlock syscall，老 seccomp profile 对未知 syscall 常返回 `EPERM` 或 `SCMP_ACT_ERRNO`），此时子进程内 `landlock_create_ruleset` 或 `restrict_self` 返回 `-1 (EPERM)`，按 Luma 代码全部静默跳过沙箱、横幅照样报 `enabled`。（注意：本机审计沙箱自身 seccomp 拦截的是 `io_uring_setup` 而非 `444–446`，所以我们直接用子进程成功 restrict 的实验验证沙箱内权限边界；seccomp 拦截导致的静默逃逸属于由代码控制流可严格推导出的 `[代码确认]` 部分，诚实区分标注。）
3. **无 seccomp BPF 系统调用过滤**：全仓库 `hub/src` 中 grep `seccomp` / `SECCOMP_SET_MODE_FILTER` 为 **0 命中**（首轮沙箱 seccomp 只在外部测试执行环境观察到，不是 Luma 自己安装的）。子进程只有 `PR_SET_NO_NEW_PRIVS` + Landlock，文件系统内仍保留 `EXECUTE` 权限在 `/usr`（`ro_dir_access` 含 `EXECUTE`，`:319–320`），能启动 `/usr` 下任意程序（如 `python3`、`curl`——若其动态库与配置在允许读路径内，或直接从 stdin/内存执行载荷）配合未受限的网络连接外传数据。
   - 附带的代码健壮性细节（不作为安全失效夸大）：`sandbox.rs:127–131` 的 `LandlockPathBeneathAttr` 使用了 `#[repr(C, packed)]`（`u64 + i32` 紧凑排布为 **12 字节**），而内核原生 `struct landlock_path_beneath_attr` 按 C 对齐为 **16 字节**（末尾 4 字节匿名填充）。内核 `copy_from_user` 固定读取 16 字节，因这 4 字节属于匿名尾部填充而非命名字段（内核不校验其值），实际规则添加仍能生效——基线 `cargo test` 54 个测试中仅 `uring` 一个失败（§1.2），沙箱拦截单测（`sandbox.rs:429` 起）确已通过即为实证。但 `packed` 布局属于不规范定义，应去掉 `packed` 使用标准 `#[repr(C)]` 以对齐 ABI 与代码可读性。

**动态实测铁证**（在隔离子进程中按 `sandbox.rs` 相同权限位执行 Landlock 限制，本机内核 Landlock **ABI v12**，`ptrace_scope=1`）：

| 实验文件 | 测试场景 | 沙箱内实测结果 |
|---|---|---|
| `landlock_net_poc_result.json` | 用与 Luma 一致的 `handled_access_fs` 安装文件沙箱（`restrict_rc = 0`，确认沙箱已生效！），然后子进程尝试读取被授权的测试媒体文件并**向本机另一个监听端口发起 TCP `connect` 并发送数据** | `restrict_rc: 0`；被授权媒体文件读取 **57 字节成功**；**`tcp_connect_succeeded_inside_sandbox: true`**；**`server_received_exact_secret_bytes: true`**（57 字节全部到达监听服务器）——**沙箱内网络外联畅通无阻** |
| `proc_leak_clean_result.json` | 检查沙箱前后的越界读取：① 读沙箱外其他进程的 `/proc/<pid>/environ`；② 读未授权的 `$HOME` 秘密文件（如 `.gnupg`/ssh 类测试文件） | 沙箱前 `pre_sandbox_environ_readable: true`（确实能读到）；**进入沙箱后** `sandboxed_can_read_other_process_environ: false`（`errno=13 Permission denied`），未授权 `$HOME` 文件读取同样 `errno=13 Permission denied`——**已授权范围内外隔离在文件系统上真实有效！** |

**已验证正确的部分（明确写出，不在修复时误伤）**：
- **生产环境所有 `ffmpeg` / `ffprobe` 调用点都接入了 Landlock**：逐点核查 `hub/src` 全部 `Command::new("ffmpeg"/"ffprobe")`：共 13 处生产 `TokioCommand`（`scanner/mod.rs:674, 906, 1276, 1417, 1766, 2041, 2098, 2265, 2332`、`scanner/subtitles.rs:488, 580` 等，共 11 处 ffmpeg/ffprobe 生产调用全部紧随其后调用了 `crate::sandbox::configure_ffmpeg_landlock`），另有 3 处未调用的 `std::process::Command::new("ffmpeg")`（`scanner/mod.rs:3192, 3456`、`scanner/imgdecode.rs:578`）经大括号深度精确分析**确认全部位于 `#[cfg(test)]` 单元测试函数内部**，不是生产沙箱遗漏！
- `TRUNCATE` 权限位只在 `abi >= 3` 时加入 `handled_fs`（`:314–318`）与规则访问掩码（`:325–340`），符合 Landlock ABI 向后兼容规范（避免在老内核 `create_ruleset` 报 `EINVAL`）；`TRUNCATE` 单独作为权限位的必要性已由 man7 证实（`truncate` 不需要 `WRITE_FILE`，不加 `handled_fs` 会漏管）。在 Landlock ABI 1/2 内核（Linux < 6.2，如 Ubuntu 22.04 GA 5.15、RHEL 9 5.14）上，内核本身尚无 `TRUNCATE` 沙箱位，路径截断不受 Landlock 约束属**内核代际能力边界**，非 Luma 漏设（见 §12.5 矩阵）。
- **`LANDLOCK_ACCESS_FS_REFER` 未加入 `handled_fs` 不是漏洞**：此前推理中曾怀疑漏设 REFER 会放开跨目录 `rename`/`link`——经 man7 `landlock.7` 官方说明核实：*“Directory reparenting is not possible in a process restricted with Landlock ABI version 1”*，即跨目录 reparent/硬链接在 Landlock 中是**默认拒绝**的（需要显式处理 `REFER` 才能在受控目录间放行），Luma 不处理 `REFER` 反而是**更严格**（禁止 `ffmpeg` 跨目录移动/硬链接用户文件），明确归入误报排除。
- 目录白名单做了 `is_broad_home_or_root` 检查（`:158–169, 264, 274, 286, 296`），拒绝把 `/`、`/home`、`/root`、`$HOME` 整体加进读写目录，并给 `write_dirs` 加了 `canonicalize` 解析软链接；`PR_SET_NO_NEW_PRIVS` 确实调用。

**修复建议与验收门禁**：
1. **改为 fail-closed 或显式降级可观测**（视威胁模型二选一，但绝不能静默裸跑还报 enabled）：
   - 对本地文件缩略图/字幕提取等不需要网络的本地媒体解析任务：沙箱内任一步 `prctl` / `create_ruleset` / `add_rule` / `restrict_self` 失败时 `return Err(std::io::Error::from_raw_os_error(...))` 让 `spawn` 失败并向上报错（或回退到用受限的内置解码/暂停解析并明确记录 `Landlock NOT enforced (errno=...)`）。
   - 若确实需要保留“无 Landlock 也能跑”的兼容性降级，必须用原子/共享状态记录 `sandbox_enforcement_failed` 计数、打 `warn!` 级别日志，并在设置页与启动自检中如实显示 `Landlock: 未生效（EPERM）`，而不是永远打 `enabled`。
2. 收紧网络与命名空间隔离（针对**本地文件**处理子进程）：
   - 将 `LandlockRulesetAttr` 扩展为含 `handled_access_fs`、`handled_access_net` 与 `scoped` 字段，并根据 `probe_landlock_abi()` 按 ABI 版本裁剪字段长度与权限位：对**本地文件**任务（非网络流输入）在 ABI ≥4（内核 ≥6.7）时设置 `handled_access_net = LANDLOCK_ACCESS_NET_BIND_TCP | LANDLOCK_ACCESS_NET_CONNECT_TCP` 且不授予任何端口规则（即禁止一切 TCP 连接/监听；UDP 用同样方式在 ABI 13+ 若支持则约束），对纯本地进程在 ABI ≥6（内核 ≥6.12）时设置 `scoped = LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET | LANDLOCK_SCOPE_SIGNAL`；对远程 URL/网络流输入任务单独保留所需网络权限并在任务结束时回收。注意 ffmpeg 对本地文件的 HLS 外部引用（恶意 m3u8 引用内网 URL 的 SSRF）也需要这层网络限制或 `-protocol_whitelist file` 配合（建议本地文件任务直接限制协议白名单 `file,pipe,crypto` 并在沙箱网络层双保险）。
   - 在 `restrict_self` 前追加 seccomp BPF 过滤器：禁掉 `ptrace`、`process_vm_readv/writev`、`keyctl`、`bpf`、`perf_event_open`、`mount`/`pivot_root` 等高权限系统调用族（保留 ffmpeg 正常解码所需的 `read/write/mmap/futex/ioctl` 等），Linux 内核头文件和 `seccompiler` crate 可安全生成。
- **验收门禁**：在模拟 seccomp 拦截 `landlock_restrict_self`（`LD_PRELOAD` 或外层 seccomp 返回 EPERM）的测试中，Luma 不再打印虚假的纯绿 `Landlock enabled`，且能检测并报告子进程沙箱未生效；在 ABI ≥4 的测试内核上，本地媒体沙箱子进程发起 TCP `connect` 返回 `EACCES`，而未授权文件读取仍保持 `EACCES`。

---

### `LNX-17` MPRIS 总线名硬编码：桌面自带菜单“新建独立窗口”（`--new-instance`）启动的第二实例根本不注册 `/org/mpris/MediaPlayer2` 对象，首实例退出后总线名永久消失、媒体键对存活窗口永久失联（P2）

- **证据等级**：[已动态复现]（独立 D-Bus session bus 下真实启动两个 HEAD 二进制实例并用 `gdbus` introspect/调用/杀进程追踪总线状态）
- **影响面**：使用桌面文件管理器右键菜单 LumaCinema 条目下的 **“新建独立窗口”（`NewWindow`）**（`packaging/io.lumacinema.LumaCinema.desktop` 明确定义 `Actions=NewWindow;DirectHdr;`，`[Desktop Action NewWindow]` 的 `Exec=luma-cinema --new-instance`）或命令行 `luma-cinema --new-instance` 的用户，以及同时开启 `--enable-verify`（`main.cpp:230` 在 `--enable-verify` 下也会绕过 `SingleInstanceGuard`）的调试/自动化会话。后果：第二个窗口没有桌面媒体卡片控制、不支持键盘媒体键/`playerctl` 控制；关闭第一个窗口后，**仍在运行的第二个（或剩余）窗口也从系统媒体控制中彻底消失，直到整个应用重启**。

**根因与源码定位**：
- 单实例机制本身设计良好（先给优点以明确边界）：`SingleInstanceGuard.cpp:115–143` 用 `flock`（`LOCK_EX` 与 `LOCK_NB` 按位或） 文件锁保护 Unix socket（消除 TOCTOU）、`tryForwardToPrimary` 带 ACK 确认转发（`:71–104`）。但 `main.cpp:230` 明确规定：
  ```cpp
  if (!verifyEnabled && !parser.isSet(newInstanceOpt)) {
      if (instanceGuard.tryForwardToPrimary(firstMedia, launchDirect)) return 0;
      instanceGuard.startPrimary();
  }
  ```
  `--new-instance` 是产品**正式对外提供**的“开多个独立窗口”特性，而 MPRIS 模块没有按多实例设计。
- `player/src/ipc/MprisService.cpp:148–166`：
  ```cpp
  auto bus = QDBusConnection::sessionBus();
  if (bus.isConnected()) { ... 
      if (bus.registerService(QStringLiteral("org.mpris.MediaPlayer2.lumacinema"))) {   // :155 硬编码唯一名字！
          m_registered = bus.registerObject(QStringLiteral("/org/mpris/MediaPlayer2"), this); // :156 只在 registerService 返回 true 时才注册对象！
      }
  ```
  - 总线名固定为 `org.mpris.MediaPlayer2.lumacinema`（无实例后缀），只有 `bus.registerService(...)` 返回 `true` 才会调用 `bus.registerObject("/org/mpris/MediaPlayer2", ...)`。
  - 当实例 2 也执行这段代码时：实测实例 2（`:1.1`）的 `introspect /org/mpris/MediaPlayer2` 返回 **`org.freedesktop.DBus.Error.UnknownObject`**——说明 `bus.registerService` 在实例 2 上返回了 `false`（Qt 的 `registerService` 在名字已被其他连接拥有且未指定替换时的返回值行为），导致 **`registerObject` 根本没执行**，实例 2 的连接上连 `/org/mpris/MediaPlayer2` 对象路径都不存在（不只是名字没抢到那么简单）。
  - 同时 MPRIS 代码**没有连接 `QDBusConnectionInterface::serviceOwnerChanged` 信号**：当首实例退出、well-known name 被释放后，实例 2 没有任何逻辑重新调用 `registerService` + `registerObject` 去接管总线名（即使它的对象路径存在也不会注册，何况它根本没注册对象）。
  - 另外 `MprisService` 析构函数（`:170–181`）在 `m_registered` 为真时调用 `bus.unregisterObject("/org/mpris/MediaPlayer2")` 与 `bus.unregisterService(...)`——若两个实例中后一个把 `m_registered` 状态搞混，也可能误注销同路径（本次实测 `:1.1` 从一开始就没注册，故主要是“不注册 + 不接管”问题）。

**隔离 D-Bus 实测完整时间线**（`/tmp/luma-audit/dyn5_fix/results.json` 的 `mpris` 字段，实测 `gdbus` 不带非法参数版本）：
- 测试环境：独立 `dbus-run-session` / 隔离 session bus，两个 `luma-cinema` 进程使用**各自独立的 `XDG_RUNTIME_DIR`**（确保它们确实绕开彼此单实例 socket 而以独立进程运行），均带 `--new-instance`（与桌面菜单 `NewWindow` 参数一致），`QT_QPA_PLATFORM=offscreen`、`LUMA_RHI_BACKEND=opengl`、`LIBGL_ALWAYS_SOFTWARE=1`，连接同一个 session D-Bus。两进程 PID 分别为 `8` 与 `37`，`alive_initial = [true, true]`（确认两个实例都活着）。
- **阶段 1（两实例同时存活）**：
  - `org.freedesktop.DBus.ListNames` 中含 `org.mpris.MediaPlayer2.lumacinema`，`GetNameOwner` 返回 **`(':1.0',)`**（属于实例 1，PID 8）；
  - 对该总线名读取 `org.mpris.MediaPlayer2.Player.PlaybackStatus` 返回 `(< 'Stopped' >,)`（正常工作）；
  - 直接 `gdbus introspect` 实例 1 唯一连接名 `:1.0` 的 `/org/mpris/MediaPlayer2`：`rc=0`，含 `org.mpris.MediaPlayer2.Player` 接口（`has_mpris_player_obj: true`）；
  - 直接 `gdbus introspect` 实例 2 唯一连接名 **`:1.1`**（PID 37）的 `/org/mpris/MediaPlayer2`：**`rc=1`，报错 `GDBus.Error:org.freedesktop.DBus.Error.UnknownObject: No such object path '/org/mpris/MediaPlayer...'`（`has_mpris_player_obj: false`）**——铁证证明实例 2 上根本没有创建 MPRIS 服务对象！
- **阶段 2（`SIGTERM` 杀掉实例 1，确认实例 2 仍然存活 `inst2_alive_after: true`）**：
  - `well_known_mpris_names: []` —— 总线上**再无任何 `org.mpris.*` 名字**！
  - `GetNameOwner("org.mpris.MediaPlayer2.lumacinema")`：`rc=1`，错误 **`org.freedesktop.DBus.Error.NameHasNoOwner`**；
  - 调用 `PlaybackStatus`：`rc=1`，错误 `ServiceUnknown`（无人接管）；
  - 再次 introspect 存活的实例 2（`:1.1`）的 `/org/mpris/MediaPlayer2`：依然 **`UnknownObject`**，不会自愈！

**修复建议与验收门禁**：
- 多实例 MPRIS 命名遵循 MPRIS v2 规范的实例唯一命名规则：标准允许实现使用 `org.mpris.MediaPlayer2.<instance>`（例如 `org.mpris.MediaPlayer2.lumacinema` 由主实例使用，后续实例使用 `org.mpris.MediaPlayer2.lumacinema-<pid>` 或 `-instance2`）。
- **不要以 `registerService` 返回值作为是否 `registerObject` 的前提**：每个实例都应在**自己的 session bus 连接上先 `registerObject("/org/mpris/MediaPlayer2", this)` 再 `registerService(name)`**（Qt 官方 MPRIS 示例的顺序也是先注册对象再请求服务名，这样即便总线名被占，对象依然可通过该实例的唯一连接名 `:1.x` 访问，也可供后续名字接管直接使用）。
- 若希望桌面环境只显示一个主媒体源，可在实例 2 上配置 `QDBusServiceWatcher` 监听主实例名的消失（`serviceUnregistered` 信号）并自动把实例 2 注册为 `org.mpris.MediaPlayer2.lumacinema`（或将所有实例都注册为独立的 MPRIS 实例名让桌面媒体中心全部列出——GNOME/KDE 媒体控件天然支持多个 MPRIS 源并存列表切换）。推荐方案：始终使用 `org.mpris.MediaPlayer2.lumacinema`（首个）和 `org.mpris.MediaPlayer2.lumacinema-<pid>`（其余），这样每个窗口都有自己稳定的媒体卡片、切换器里都能选，退出互不干扰。
- **验收门禁**：用桌面菜单对应的参数 `--new-instance` 启动 2 个实例，断言总线上存在 **2 个** `org.mpris.MediaPlayer2.*` well-known 名字且各自可调用 `PlaybackStatus`/`PlayPause`；`SIGKILL` 第一个实例后，第二个实例的 MPRIS 卡片仍可正常控制，且崩溃/退出不串改其他实例的 MPRIS 状态。

---

### `LNX-18` `MpvVideoItem` 在每次场景图同步都会调用的 `initialize()` 中无条件 `qInfo` 并跨线程 `emitter->post`：日志按视频帧率刷屏（24fps 实测 10s 240 行），60fps 下外推约 21.6 万行/小时（P2）

- **证据等级**：[已动态复现]（`LD_PRELOAD` Qt 消息捕获钩子计数与 Qt 日志时间戳统计）+ [代码确认]（Luma `MpvVideoItem.cpp` 与 Qt 官方 `qquickrhiitem.cpp` 源码核实）
- **影响面**：所有使用内嵌播放器的 Linux 会话。Qt 日志写入 stderr/journald 的桌面会话产生大量无用 I/O 与日志噪音（若重定向到日志文件或 journald 持久化，每小时十几万至几十万行），并且每次 `initialize()` 都在**渲染线程、GUI 线程被阻塞的场景图同步阶段**分配闭包并向 GUI 线程事件队列 `post` 一个跨线程事件，增加每帧 GUI 事件队列唤醒与锁竞争。

**根因与源码定位**：
1. `player/src/backend/MpvVideoItem.cpp:128–150`（`MpvRhiRenderer` 的 `initialize(QRhiCommandBuffer *cb) override` 实现）：
   ```cpp
   void initialize(QRhiCommandBuffer *cb) override {
       Q_UNUSED(cb);
       m_rhi = rhi();
       if (!m_rhi) { ... return; }
       m_isVulkan = (m_rhi->backend() == QRhi::Vulkan);
       const int backendKind = m_isVulkan ? 1 : ((m_rhi->backend() == QRhi::OpenGLES2) ? 2 : 3);
       if (m_bridge && m_bridge->emitter) {
           m_bridge->emitter->post([backendKind](MpvVideoItem *item) {
               item->notifyRenderBackendKind(backendKind);
           });
       }
       if (!m_shadersLoaded) { ... }
       qInfo().noquote() << "[LumaCinema] MpvVideoItem RHI backend:"
                         << QString::fromLatin1(m_rhi->backendName())
                         << "(QQuickRhiItem RGBA16F present pipeline)";
   }
   ```
   - 代码显然把 `initialize()` 当成了“只调用一次的一次性初始化”来用（在函数体末尾打启动横幅 `qInfo` 并 post 一次 `backendKind` 给 GUI 线程）。
2. **但 Qt 的 `QQuickRhiItem` 契约与实现并非如此**：
   - Qt 官方文档对 `QQuickRhiItemRenderer::initialize(QRhiCommandBuffer *cb)` 的描述（已从 Qt 官方 `qquickrhiitem.cpp` 注释原文核对）：
     > “Called when the item is initialized for the first time, when the associated texture's size, format, or sample count changes, or when the QRhi or texture change for any reason. The function is expected to **maintain (create if not yet created, adjust and rebuild if the size has changed)** the graphics resources used by the rendering code in render().”
     它是**图形资源维护钩子**，不是“一次性日志点”，随时可能被再次调用。
   - 而在 Qt 6.8.2 的官方实现 `src/quick/items/qquickrhiitem.cpp` 的 `QQuickRhiItemNode::synchronize()` 中，`m_renderer->initialize(cb);` 位于 `if (newSize != itemD->effectiveTextureSize)` 分支**之外**——每次节点 `synchronize`（场景图同步）都会调用 `m_renderer->initialize(cb)`；视频播放时每来一个新帧 `MpvVideoItem::onMpvUpdateRequested()` 都调用 `update()`（`MpvVideoItem.cpp:716–721`）驱动一帧场景图同步 → **`initialize()` 以视频帧率被反复调用**。
3. 每次调用的成本：
   - 一条完整的 `qInfo().noquote() << ... << QString::fromLatin1(...) << ...`（构造 `QDebug` 流、多次堆分配/拼接字符串、全局 Qt 消息处理器加锁格式化输出）。本机实测里看到消息处理器把 Qt 日志写到了日志文件并加时间戳与线程号（因此普通 stderr 重定向是 0 字节，需 `LD_PRELOAD` 捕获才能看到真实日志量）。
   - 一次 `emitter->post(...)`（跨线程向 GUI 线程事件循环投递 functor 事件；在 `synchronize` 阶段 GUI 线程本身处于阻塞等待渲染线程的状态，投递后下一轮 GUI 循环又要处理这批重复事件）。虽然接收端 `setEmbeddedBackendKind` 只是做一次原子写（`MpvPlayerController.hpp:258` `m_embeddedBackendKind.store(kind)`，所以**没有造成信号死循环或额外 QML 重绘**，这一点实测核查清楚、不夸大），但投递事件本身的分配与调度是纯浪费。
   - 对比同文件 `ensureMpvContext()`（`:355–368`）：真正只执行一次的 `mpv_render_context_create` 成功日志只打印一次，且 `notifyRenderReady` 有 `if (!m_renderReady)` 去重保护（`:706–713`）——说明项目其他部分有良好去重意识，唯独 `initialize()` 漏了。

**实测数据**（干净测量脚本与结果存于 `/tmp/luma-audit/final_dynamic_proofs.json` 的 `log_rate_measurement`）：
- 测试条件：隔离 `Xvfb` 显示、`LUMA_RHI_BACKEND=opengl`、`LIBGL_ALWAYS_SOFTWARE=1`、播放标准 15s **24fps** 测试视频（`testsrc2 ... rate=24`），通过 `LD_PRELOAD=msg_capture.so` 捕获全部 Qt 消息，统计 Qt 日志：
  - **片库未加载视频静止基线 5 秒窗口**（脚本将 `win.currentRoute` 置为 `'library'`，无媒体加载）：该窗口捕获 Qt 日志行数 = **0 行**（`idle_5s_qt_log_lines: 0`）。
  - **加载视频播放后 10 秒窗口**（调用 `Player.loadMedia` 后等待 3s 稳定再计时 10s；10s 结束探针读数为 `route:"player"`、`pos:12.667`、`dur:15`、`paused:false`、`hasVideoFrame:true`）：捕获 Qt 日志总数 = **240 行**，其中等于 `"[LumaCinema] MpvVideoItem RHI backend: OpenGL (QQuickRhiItem RGBA16F present pipeline)"` 的行数 = **240 / 240（100%）**（`top_messages_in_10s` 首项计数 `240`）！平均每秒 **24.0 行 = 恰好等于视频帧率 24fps**。
  - 同机 M8 平台矩阵捕获的 Qt 日志尾部抽样：尾部 25 行里 **25/25** 全是这一条消息，时间戳间隔约 40ms 上下浮动（对应 24fps 帧间隔 41.7ms 加软件渲染调度抖动）。
- 换算后果：在 **60fps** 片源上该日志为每分钟 **3,600 行**、每小时 **216,000 行**（120Hz 插帧或 120fps 片源下还会翻倍到每小时 43.2 万行）；在 Debian/Ubuntu 默认 systemd journald 持久化（默认上限数 GB）环境下会加速冲刷正常系统日志配额，在把 stderr 重定向到文件的 `.desktop` 包装启动器下更是持续吃磁盘写入。

**修复建议与验收门禁**：
- 在 `initialize()` 中对日志和跨线程 `post` 做去重缓存：
  - 只在 `m_lastLoggedBackendKind != backendKind`（初次为 `-1`，变化时才触发）时才执行 `emitter->post(...)` 并打印 `qInfo`；后续重复 `initialize()` 直接跳过 `post` 与日志。
  - `initialize()` 的保留职责只应放 Qt 文档要求的图形资源维护（本例中加载一次 qsb shader `m_shadersLoaded` 的去重写法就是正确示范，`:142–146`）。
  - 同时把生产构建中的 `qInfo` 级别调试横幅收敛到类别日志（如 `qCInfo(lcLumaRender)`）或 Debug 级别，便于 `QT_LOGGING_RULES` 按需关闭。
- **验收门禁**：在 60fps 视频连续播放 60 秒后统计 Qt 日志输出，该 RHI backend 消息出现次数为 **1 次**（或在真实切换 RHI 后端时至多 2–3 次），而不是 3600 次；渲染期间 `emitter->post` 的 `backendKind` 通知次数在稳定播放时恒为 0 增量。

---

### 11.4 P3 低严重度 / 细节打磨问题（3 项）

### `LNX-19` `setGraphicsConfiguration` 在 `loadFromModule`（`Main.qml` 已 `visible: true` 触发 `show()`）之后才调用，违背 Qt 官方 `show()` 前设置契约；`WaylandNativeBridge::onRegistryGlobalRemove` 为空实现（P3）

- **证据等级**：[代码确认]（源码顺序与 Qt 官方文档契约比对）+ [环境受限未实测]（在本机已测的 Wayland/Xvfb 场景中未复现因此导致的失败）
- **影响面**：窗口初始显示暴露时序敏感的 X11/混合驱动环境（可能使期望的 3 个 Vulkan 外部内存设备扩展未在首次设备创建时生效，导致内嵌 Vulkan 路径外部内存导入降级或失败）；Wayland 合成器动态移除/重注册全局协议对象时（罕见但协议明确要求的场景）。

**根因与源码定位**：
1. `player/src/main.cpp:309` 先执行：
   `engine.loadFromModule(QStringLiteral("LumaCinema"), QStringLiteral("Main"));`
   而 `player/qml/Main.qml:7–13` 根对象是一个 `Window { id: win ... visible: true }` —— QML 组件创建时 `visible: true` 会立即触发窗口 `show()`。直到 `loadFromModule` 返回后，`main.cpp:313–327` 才取出 `mainWindow` 执行 `win->setGraphicsConfiguration(gfxCfg)`（向其中加入 `VK_KHR_external_memory_fd`、`VK_EXT_external_memory_dma_buf`、`VK_EXT_image_drm_format_modifier`）。
2. Qt 官方 `QQuickWindow::setGraphicsConfiguration` 文档明确写有 **Warning**（已从本地下载的 Qt 6.12 与 Qt 6.8 官方文档 HTML 中逐字核对）：
   > “Setting a QQuickGraphicsConfiguration on a QQuickWindow must happen early enough, before the scene graph is initialized for the first time for that window. With on-screen windows this means **the call must be done before invoking show()** on the QQuickWindow or QQuickView.”
3. 诚实界定影响：在 Qt 的实际窗口实现中，场景图的底层 QRhi 设备初始化通常推迟到首次 `exposeEvent`（窗口真正映射暴露）时才发生，而 `loadFromModule` 与 `setGraphicsConfiguration` 在同一轮主线程调用栈中完成、尚未回到事件循环处理 MapNotify/Expose——因此在多数 X11/Wayland 环境下“虽然晚于 `show()` 但仍早于首次暴露场景图初始化”，这正是本机测试（如 `M4` 日志能看到打印了三个扩展名）没有报错的原因。然而这是依赖 Qt 未承诺的内部时序侥幸，且：
   - Qt 6.8 的 `QRhiVulkan` 源码已核实对不支持的设备扩展只打印 `qWarning("Device extension %s ... is not supported")` 并**优雅忽略**（不会导致 `vkCreateDevice` 崩溃，`LNX` 中**不把盲加扩展当作崩溃误报**）；但如果 `setGraphicsConfiguration` 真正被忽略（例如 Qt 内部在 `show()` 阶段已提前实例化了部分配置），外部内存扩展将完全不在设备上启用，后续 `EGLImage`/dmabuf 导入 Qt `VkImage` 时才会失败。
   - 正确的写法是在 `QML` 加载前创建 `QQuickWindow`（或让 QML 根窗口先 `visible: false`，设置完 `graphicsConfiguration` 后再 `win->setVisible(true)` / `show()`），保证 100% 符合官方契约。
4. `WaylandNativeBridge.cpp:96`：
   `static void onRegistryGlobalRemove(void *, wl_registry *, uint32_t) {}`
   - Wayland 客户端规范要求处理 `wl_registry.global_remove`：当合成器移除一个已绑定全局接口时，客户端应销毁对应代理并把本地缓存指针（`bgEffectMgr`、`kwinBlurMgr`、`idleInhibitMgr`、`contentTypeMgr`）置空、刷新可用性状态（`m_idleInhibitAvailable` 等）。
   - 目前空实现意味着若运行中发生 global 移除（例如合成器重启插件或热重载），`WaylandNativeBridge` 仍持有已失效的服务端全局对象代理指针，`idleInhibitor` 等绑定对象可能在后续 `setVideoPlaybackActive` 中向已销毁的全局请求方法或向服务端发送对已失效对象的引用（触发 Wayland 协议错误导致连接断开，或休眠抑制静默失效）。日常 KWin/Mutter 运行期很少移除这些核心全局，故定为 **P3**。

**修复建议与验收门禁**：
- 在 `engine.loadFromModule` 之前准备好 QML 的初始 `visible: false`（或用 `QQmlComponent` 先 `create` 但不 show），设置完 `graphicsConfiguration` 后立即调用 `show()`；或者最干净地：在 `main.cpp` 用代码直接 `new QQuickWindow()`（或 `QQmlApplicationEngine` 创建非 Window 根对象后手动 `QQuickView`）先 `setGraphicsConfiguration` 再 `show()`。
- 为 `onRegistryGlobalRemove` 实现按 `name` 匹配已记录全局 id 的处理：销毁对应 manager/子对象、把指针置 `nullptr`、更新 `m_nativeBlurAvailable` / `m_idleInhibitAvailable` / `m_contentTypeAvailable` 并 `emit capabilitiesChanged()`；若正持有 `idleInhibitor` 且正在播放，先安全销毁再在下一轮 roundtrip 后按需重建。
- **验收门禁**：Qt 开启 `QT_LOGGING_RULES="qt.qpa.*=true;qt.quick.*=true"` 运行时无 `setGraphicsConfiguration` 相关 late 警告；代码路径审查确认 `show()` 严格发生在 `setGraphicsConfiguration` 之后。

---

### `LNX-20` README 无跨发行版系统依赖与最低版本清单；`.desktop` 把通用 `application/x-cd-image` 关联到无法播放普通数据光盘 ISO 的入口（P3）

- **证据等级**：[代码确认]（`README.md` 与 `.desktop` 原文）+ [已动态复现]（纯 Python 构造合法 ISO9660 光盘镜像并用 `file` 验证格式、再用本机 mpv 0.42 实测退出码与输出）
- **影响面**：按 README 从零在 Debian/Ubuntu/Fedora/openSUSE 上构建 Luma 的新贡献者；在文件管理器（Dolphin、Nautilus、Thunar）里双击 `.iso` 光盘镜像被 Luma 关联接手的用户（与首轮 `P3-07` `numpy` 依赖未声明属于同一类文档/依赖治理问题）。

**根因与实测证据**：
1. **README 依赖清单缺失**：
   - `README.md:4` 只列出技术栈关键词（`Qt 6 Quick · libmpv (gpu-next + libplacebo) · Vulkan · PipeWire · VapourSynth ...`），`:41–42` 直接给出 `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON` 与 `cmake --build build`。
   - 全文 `git grep` / 正则检索确认 README 中**没有任何** `apt` / `apt-get` / `dnf` / `pacman` 安装命令，也没有列出编译与运行所需系统包：
     - CMake 硬性要求（从 `player/CMakeLists.txt` 与根 `CMakeLists` 汇总）：Qt 6 `>= 6.8`（含私有头 `qt6-base-private-dev` / `qt6-qtbase-private-devel`，否则 `:16–18` 直接 `FATAL_ERROR`）、`ShaderTools`（`qsb`）、`Vulkan` headers & loader（`libvulkan-dev` / `vulkan-headers`）、`OpenGL`/`EGL` 开发库、`mpv` 开发包（`libmpv-dev` / `libmpv-devel`，且 `mpv.pc >= 2.0` 即 mpv ≥0.35）、`libpipewire-0.3-dev` / `pipewire-devel`、C++23 编译器、`pkg-config`、`wayland-scanner`（可选，影响原生 Wayland 桥）、Rust `cargo`（构建 `hub`）、`vapoursynth` 头文件（当前无条件 `REQUIRED`，见 `LNX-02`）、Python 3（脚本 `gen_vector_icons.py` 依赖）。
     - 运行期关键外部依赖：外部 `mpv`（Direct HDR 需要 mpv **0.42.0** 才能原样跑当前参数表，见 `LNX-03`）、`libsecret-tools`（`secret-tool` 钥匙串命令行，见 `LNX-07`）、D-Bus Secret Service 守护进程、`libva` 驱动包（`mesa-va-drivers` / `iHD` non-free 等，见 `LNX-14`）、VapourSynth + `vapoursynth-plugin-*` 补帧包（见 `LNX-10`）、`test_color_math.py` 的 `numpy`（`P3-07`）。
   - 开发者在 Ubuntu 24.04 上按 README 照敲命令，会连续撞上 Qt 版本（6.4.2 < 6.8）与 `VapourSynth4.h` 缺失，完全不知道这是预期版本底线而非“漏装了一个普通库”。
2. **`.desktop` MIME 过度关联实测**（`packaging/io.lumacinema.LumaCinema.desktop:14`）：
   - `MimeType=` 中包含 **`application/x-cd-image`**。freedesktop shared-mime-info 对 `application/x-cd-image` 的定义覆盖**通用光盘镜像 ISO 文件（`.iso`），其中绝大多数是数据光盘、系统安装盘或普通 ISO9660 数据镜像，而非带 BDMV/VIDEO_TS 结构的蓝光/影碟镜像**；同时文件选择器 `Main.qml:553–554` 写着 `"选择视频、音频或蓝光 ISO 文件"` 并在过滤器中包含 `*.iso`，`DropGuide.qml:54` 与 `PlayerView.qml:658` 宣传“蓝光 ISO”。
   - Luma 的 C++ / Rust 源码中没有任何 `.iso` 后缀特殊处理（不挂载 loop、不重写为 `bd://` 或 `dvd://` 光盘协议地址，只把原始文件路径直接传给 mpv `loadfile`）。
   - 早期审计脚本曾用 `xorriso` 不可用时回退把 MP4 字节写进 `.iso`（`file` 实际检测为 `ISO Media, MP4 Base Media v1`）做测试，那是**无效测试样本，已作废排除**。
   - 为取得真实证据，我们用纯 Python `struct` 严格按 ECMA-119（ISO9660）规范（修正双字节序 32 位长度字段与目录记录偶数对齐规则后）构造了一个带根目录与内部文件的**合法 ISO9660 光盘镜像**（`file` 鉴定逐字输出：`ISO 9660 CD-ROM filesystem data 'LUMA_TEST_DISC'`），然后用本机 `/usr/bin/mpv`（`--no-config` 避免用户配置干扰）直接播放该 `.iso` 路径：
     - 结果：**`rc = 2`**，标准输出尾部：`Failed to recognize file format.` / `Exiting... (Errors when loading file)`，stderr：`udfread ERROR: ECMA 167 Volume Recognition failed`。
     - 非 root 无 loop 权限环境下 `mount -o loop` 亦失败（`rc=32`，`failed to set up loop device`，需要 `CAP_SYS_ADMIN`）。
   - **诚实界定范围**（避免反向误报）：这个 ISO9660 是纯数据文件系统，没有 UDF 卷结构也没有蓝光 `BDMV` 目录，mpv 不能播放它是**正常行为**，不能据此声称“Luma 连蓝光 ISO 都不能播”。我们核查了 Debian/Ubuntu 官方 `libmpv` 包 `Depends`：`libbluray2` / `libbluray3` 均在其直接依赖中，而 `libbluray2/3` 又依赖 `libudfread0` / `libudfread3`（UDF 文件系统读取库）——说明 Debian/Ubuntu 官方 libmpv **具备读取 UDF 蓝光文件系统的底层库依赖**。真正的蓝光 UDF+BDMV ISO（尤其是商业 AACS 加密盘，还需要 `libaacs` 与有效 `KEYDB.cfg`）能否在 libmpv `loadfile("...iso")` 直接路径下打开播放，本轮**未构造含完整 BDMV 导航结构与 UDF 文件系统的真实测试盘，标注 `[环境受限未实测]`**（见 §13.3）。
   - 即便真实蓝光 ISO 在部分装有 `libbluray`/`libudfread` 的系统上能直接播放，把通用的 `application/x-cd-image`（涵盖所有数据 ISO）注册为播放器处理类型，也会让用户在双击 Ubuntu ISO 安装镜像、普通数据备份 ISO 时默认调用 LumaCinema 然后收获“无法识别文件格式”。

**修复建议与验收门禁**：
- README 新增“Linux 构建与运行依赖（按发行版）”小节：给出 Ubuntu/Debian、Fedora/openSUSE、Arch/CachyOS 三组 `apt`/`dnf`/`pacman` 依赖安装命令块；明确列出最低 Qt（`>= 6.8` 以及预编译包实际绑定的版本）、最低/推荐 mpv（内嵌基线 vs Direct HDR 需要 `0.42` 的现状及修复后的下限）、VapourSynth 可选插件说明、`libsecret-tools`、`libva` 驱动包（含 Intel `intel-media-va-driver-non-free` 提示）与测试依赖 `python3-numpy`。
- 从 `.desktop` 的 `MimeType=` 移除笼统的 `application/x-cd-image`（或在确认对 `bd://` / ISO 蓝光做了专门识别与失败引导前移除）；文件选择器的 `蓝光 ISO` 文案如果未做专门 BD 光盘处理，改为如实描述支持范围，或实现对 ISO 的特殊打开逻辑（对包含 `BDMV` 的镜像传 `bd://` 或调用 libbluray 播放列表解析）并对非视频数据 ISO 提示“该镜像不包含蓝光影片结构”。
- **验收门禁**：新贡献者在干净的 Ubuntu 24.04（或 README 声明的最低支持发行版）容器中按 README 命令逐行执行即可完成构建；在 `xdg-mime query default application/x-cd-image` 检查中 Luma 不再接管非视频数据光盘 ISO（除非已实现专门处理与测试样本验证通过）。

---

### `LNX-21` 字幕“背景框透明度”只改 `sub-back-color`（其阴影别名）而未设置 `sub-border-style=background-box`：用户调 35% / 65% 背景框只得到更深的阴影、没有背景底框（P3）

- **证据等级**：[已动态复现]（用 mpv `--vo=image` 将带字幕的画面直接渲染为 PNG 并做像素级目检与参数正反对照）+ mpv 官方手册 `options.rst` 核实
- **影响面**：在播放字幕抽屉中调节“背景框透明度”（`TrackDrawer.qml:348–354`，提供 `0 / 0.35 / 0.65` 三档）期望给 SRT 字幕加上半透明底框以提升复杂画面可读性的用户（尤其浅色雪地、高亮爆炸、白底画面下看字幕的场景）。ASS 字幕在默认开启的“保留 ASS 特效原样”下不受影响是**有意的正确设计**（UI 已如实说明，见 §13.1 误报排除第 17 条），本条仅指 UI 明确承诺的 SRT/纯文本“背景框”本身没有画出来。

**根因与源码定位**：
1. UI 文案与入口：`player/qml/player/TrackDrawer.qml:348` 标签明确写 **`"背景框透明度"`**，`:352–354` 档位为 `0.0`、`0.35`、`0.65`，通过 `Player.setSubBgOpacity(v)` 设置并持久化到 Hub。
2. 内嵌与 Direct HDR 两条路径的样式下发（`MpvPlayerController.cpp:1953–1955, 1975–1986` 与 `DirectHdrLauncher.cpp:287–290`）：
   - 计算 `alpha = round(m_subBgOpacity * 255)`，拼成颜色字符串 `#<AARRGGBB>` 中的 `backColor = "#" + alphaHex + "000000"`（颜色格式 `#AARRGGBB` 本身正确，alpha 在前——这点不要误报）。
   - 然后只设置了：
     `sub-color`、`sub-border-size`、`sub-back-color`、`sub-hdr-peak`、`image-subs-hdr-peak`、（可选 `sub-font`）、`sub-gray`、`sub-ass-override`、`sub-ass-style-overrides`、`secondary-sub-pos`。
   - **唯独没有设置 `--sub-border-style`（属性 `sub-border-style`）**！mpv 的默认值是 `outline-and-shadow`。
3. mpv 官方 `options.rst` 对 `sub-back-color` / `sub-shadow-color` 与 `sub-border-style` 的定义：
   - mpv 手册原文明确：**`--sub-shadow-color` is an alias for `--sub-back-color`**（`--sub-back-color` 与阴影颜色是同一个属性的两个名字）。
   - 在默认的 `outline-and-shadow` 边框样式下，这个颜色只作用于**文字阴影**；要绘制真正的背景底框矩形，必须设置 **`--sub-border-style=background-box`**（或 `opaque-box`）。
   - 因此 Luma 把 UI 叫“背景框透明度”，实际效果只是**调整字幕黑色阴影的不透明度**（0 档透明无阴影，35%/65% 档阴影变深灰/深黑，字形周围不会出现包裹整条字幕的方框背景）。

**动态像素级实测证据**（使用本机 `/usr/bin/mpv --no-config --vo=image --vo-image-format=png` 对同一测试画面与同一 SRT 字幕进行离屏渲染，输出单帧 PNG）：
- 生成文件保存在 `/tmp/luma-audit/dyn5_fix/subtitle/<case>/00000001.png`，并已通过图像查看工具逐张目检确认：
  1. **`v2_luma_srt_default`**（完全按 Luma 当前逻辑传参，仅改 `sub-back-color` alpha 而不改 `sub-border-style`）：
     - 画面中的文字周围**只有描边与文字右下方的一条阴影**，字幕整条下方**没有矩形底色块**——放大查看字幕行区域确认无包裹方框。
  2. **`v2_fixed_srt_bgbox`**（其余参数完全相同，**只额外加 `--sub-border-style=background-box`**）：
     - 画面中的字幕行下方**立即出现完整、清晰的半透明深色矩形背景框**，底框边缘整齐包裹整行文字——与第 1 张形成肉眼一眼可辨的对照。
  3. **`v2_luma_ass_preserve_default`**（ASS 字幕 + 默认 `sub-ass-override=no`）：
     - 完整保留 ASS 脚本自身的样式特效，Luma 的字幕样式覆盖未破坏 ASS（符合预期，证明工具链参数确实生效、并非测试方法无效）。

**修复建议与验收门禁**：
- 二选一明确产品语义：
  - **方案 A（兑现“背景框”文案，推荐）**：当 `subBgOpacity > 0.01` 时，对 SRT/纯文本路径把 `sub-border-style` 设为 `background-box`（Direct HDR 启动参数追加 `--sub-border-style=background-box`，内嵌 `mpv_set_property_string(m_mpv, "sub-border-style", "background-box")` 及 Direct IPC `set_property` 同步设置），当 `subBgOpacity == 0` 时恢复默认 `outline-and-shadow`（避免 0 透明度下改变阴影/描边行为）；若担心 `background-box` 覆盖掉用户想要的描边，可同时保留合理的 `sub-border-size`。
  - **方案 B（若设计本意只是加深阴影）**：把 `TrackDrawer.qml:348` 标签改为如实的 `"字幕阴影浓度"`（不要写“背景框”）。
- **验收门禁**：在 SRT 字幕、`subBgOpacity=0.35` 条件下实际渲染截图，字幕文字外缘之外的背景区域内存在连续且符合设定 alpha 的矩形底框像素（像素均值与原始背景相比显著变暗），`subBgOpacity=0` 时该底框消失。

---

## 12. Linux 全生态兼容性矩阵（发行版 / 桌面环境 / 显示协议 / 图形与计算 API / GPU 代际 / 内核接口）

> 本章把分散在第 11 节各项问题中的“生态差异事实”横向汇总成可直接查询的对照矩阵，覆盖用户指定的全部维度：所有主流发行版家族与软件包版本跨度、不同内核版本与内核接口、主要桌面环境、X11 / XWayland / Wayland 三种运行形态、OpenGL / Vulkan / CUDA / DMA-BUF 路径、NVIDIA / AMD / Intel 各代际硬件特性与引用边界。
> **数据来源原则**：发行版仓库版本来自本轮实抓的 Repology API（原始数据 `/tmp/luma-audit/repology_raw.json`）、Ubuntu/Debian 官方 `Packages.xz` 与 `.deb` 解包；硬件与协议特性来自 Khronos、NVIDIA、AMD、Intel 官方文档及 freedesktop 规范。未逐包抓取的字段标 `—`，不作编数。

### 12.1 跨发行版关键软件包版本矩阵与 Luma 兼容性速查

| 发行版 / 渠道 | `mpv`（已核实的官方包精确版本 / Repology 观测） | `mpv.pc` client API（决定 CMake `mpv>=2.0` 是否放行） | `libplacebo`（Repology） | Qt 6（官方源核实值） | `wayland-protocols`（GA 包核实值；updates 另注） | PipeWire（Repology 观测主流版本） | Luma 内嵌播放 / Direct HDR / 源码构建 关键结论 |
|---|---|---|---|---|---|---|---|
| **Ubuntu 22.04 LTS** (jammy) | `0.34.1`（`0.34.1-1ubuntu3`） | `1.109.0`（CMake **拒绝**） | `4.192.1` | `6.2.4` | `1.25-1`（缺 `ext-bg` 与 `content-type` XML） | `0.3.48`（Repology 观测） | 内嵌源码 CMake 因 Qt 6.2.4 + `mpv.pc` 双拒编不过；Direct HDR 即使装上其他 Qt 跑外部 0.34.1 也因多项参数缺失 `rc=1` 退出；原生 Wayland 桥编译剔除；系统 `libva`/PipeWire 0.3 老栈 |
| **Ubuntu 24.04 LTS** (noble) | `0.37.0`（`0.37.0-1ubuntu4`） | `2.2.0`（放行） | `6.338.2` | `6.4.2` | GA `1.34-1`（缺 `ext-bg`）→ `noble-updates` `1.45-1~ubuntu0.24.04.2`（有，含 blur 枚举） | `1.0.5` | 源码 CMake 因 Qt 6.4.2 < 6.8 配不过（除非装较新 Qt）；本机预编译 ELF 因 `Qt_6.12`+`GLIBC_2.43` 跑不了；Direct HDR 外部 mpv **0.37** 因 `tone-mapping-knee-offset` 缺失 + `target-colorspace-hint-mode` 缺失 + `secondary-sub-pos` 缺失 + 布尔 `target-colorspace-hint=auto` 非法 **必败**；GA `wp` 包下原生桥四协议全灭 |
| **Ubuntu 25.10** (questing) | `0.40.0` | `2.5.0`（放行） | `7.349.0` | （非 LTS，包未单独抓 Qt 版本；仓库观测为 Qt 6.9 系，未核精确值不填） | `1.45-1`（`gcc` 实测 `CAPABILITY_BLUR` 编译通过） | `1.4.7` | 若 Qt 满足 >=6.8 且自装 VapourSynth：Direct HDR 外部 mpv **0.40** 因 `target-colorspace-hint-mode` 与 `tone-mapping-knee-offset` 缺失 **必败**；已移除 GNOME on Xorg 登录项（见 §12.2） |
| **Ubuntu 26.04 LTS** (resolute) | `0.41.0`（`0.41.0-2ubuntu4`） | `2.5.0`（放行） | `7.360.0`（官方依赖 `libplacebo360`） | `6.10.2` | `1.47-1`（`gcc` 测试编译通过） | `1.6.2` | 源码 Qt 6.10.2 过 6.8 线（仍需解决 `VapourSynth4.h REQUIRED`）；预编译 ELF **仍因 `qt_version_tag@Qt_6.12` 拒绝启动**；Direct HDR 外部 mpv **0.41.0** 因 `tone-mapping-knee-offset`（0.42 引入）无条件传 **必败**（且关“防刺眼”时 `sub-hdr-peak=auto` 在 0.41 非法）；默认桌面 **GNOME 50** 不支持 `ext-background-effect` 且已彻底移除 X11 会话 |
| **Debian 12** (bookworm) | `0.35.1`（`0.35.1-4`） | **`2.0.0`（放行！）** | `4.208.0`（官方依赖 `libplacebo208`） | `6.4.2` | `1.31-1`（缺 `ext-bg`） | `0.3.65`（官方 stable；backports 有更高） | 若自备 Qt>=6.8 与 VapourSynth 头文件，CMake 的 `mpv>=2.0` **会在 mpv 0.35.1 上放行**；Direct HDR 外部 0.35.1 因 `--wayland-content-type`、`--hdr-contrast-recovery`、`--secondary-sub-pos`、`target-colorspace-hint-mode`、`tone-mapping-knee-offset` 多个选项不存在而 **必败**；FFmpeg 官方为 `5.1`（`libavfilter8 7:5.1.9-0+deb12u1`），**FFmpeg 5.1 无 Vulkan 解码 hwaccel**（6.1 才引入） |
| **Debian 13** (trixie) | `0.40.0`（`0.40.0-3+deb13u1`） | `2.5.0`（放行） | `7.349.0`（`libplacebo349`） | `6.8.2`（过 Qt 6.8 线） | `1.44-1`（**缺 `ext-bg`**，`idle-inhibit`/`content-type` XML 本身都在） | `1.4.2`（官方 stable） | Qt 版本满足但 CMake 仍卡 `VapourSynth4.h REQUIRED`（官方源无包）；原生 Wayland 桥被 `wp 1.44` 缺 `ext-bg` 连坐关闭 → GNOME Wayland 下若 D-Bus `/ScreenSaver` 也失败则**观影黑屏**（`LNX-08`）；Direct HDR 外部 mpv **0.40** **必败**；FFmpeg `7.1.5`（支持 Vulkan 解码 hwaccel，但不等于 mpv 0.40 上下文支持） |
| **Debian sid / unstable** | `0.42.0` | `2.6.0`（放行） | `7.360.1` / `7.387.0` | `6.11.2`（当前索引值） | `1.50` | `1.6.12` | mpv 参数可支持 Direct HDR（0.42）；但源码需装 VapourSynth 头文件（官方源若已进 sid 以包管理器为准，本轮 Repology 68 键未见 `debian_*` 的 `vapoursynth` 条目——sid 状态以本报告抓取时点为准）；预编译 ELF 在 Qt 6.11.2 下仍差 `Qt_6.12` 版本标签 |
| **Fedora 41** | `0.39.0`（Repology） | `2.3.0`（放行） | `—`（未抓 41 的 placebio 行） | `—` | `—` | `—` | Direct HDR 0.39 **必败**（同 0.37/0.38 一组断点） |
| **Fedora 42 / 43** | `0.40.0`（Repology） | `2.5.0`（放行） | F43 `7.351.0` | `—` | F43 观测 `1.45` / `1.49`（updates 推进） | F43 `1.4.8` / `1.4.11` | Direct HDR 0.40 **必败**（缺 `target-colorspace-hint-mode` 与 `tone-mapping-knee-offset`） |
| **Fedora 44 / 45** | `0.41.0`（Repology） | `2.5.0`（放行） | `7.360.1` | `—` | `1.47`–`1.50` 区间（Repology） | `1.6.2`–`1.6.12` 区间 | Direct HDR 0.41 **仍必败**（仅 `tone-mapping-knee-offset` 一项就无条件炸，关“防刺眼”再加 `sub-hdr-peak=auto`）；默认 **GNOME 50**（44 起）无 `ext-background-effect` 且移除 X11 会话 |
| **openSUSE Leap 15.6** | Repology 观测 `0.36.0` / `0.38.0`（随仓库/打包渠道不同） | `2.1.0` / `2.3.0` | `6.338.2` | `—` | 观测 `1.32` / `1.36`（均缺 `ext-bg`） | `1.0.5` | Direct HDR 无论 0.36 还是 0.38 **均必败**；原生 Wayland 桥因 `wp<1.45` 关闭；Leap 15.6 内核较老（见 §12.5） |
| **openSUSE Tumbleweed** | `0.42.0`（Repology） | `2.6.0` | `7.387.0` | 滚动 Qt 6.12 系（与 mpv 同代滚动） | `1.50` | `1.6.12` | 与 Arch/CachyOS 最接近，Direct HDR 当前参数表可用；仍需 VapourSynth 头文件（openSUSE 官方源 Repology 有 `vapoursynth` 包） |
| **Arch / CachyOS（本机家族）** | `0.42.0`（本机 `1:0.42.0-4.1`） | `2.6.0` | `7.387.0`（本机 `libplacebo 7.387.0-2.1`） | `6.12.1`（本机） | `1.50`（本机） | `1.6.12`（本机） | **开发者基准环境，功能最容易全部“看起来正常”**，从而掩盖上述所有跨发行版断点；但本机也存在 `mvtools.so` 命名假阴性（`LNX-10`）、FFmpeg 未含 `sofalizer`（`LNX-15`）、`/usr/local/bin/mpv` 历史残留坏库二进制（`LNX-03` 旁注） |
| **Alpine 3.21** (musl / apk) | `0.39.0`（Repology） | `2.3.0`（放行） | `6.338.2` | `—` | `1.38`（Repology，缺 `ext-bg`） | `1.2.7` | musl libc 与 glibc 二进制完全不兼容（任何 glibc 预编译 ELF 在 Alpine 上需 gcompat 或直接不可运行）；Direct HDR 0.39 **必败**；musl 下 `dlopen`/VapourSynth 插件 ABI 亦需 musl 专用包 |

> **数据清洗与使用说明**：
> - Repology 聚合单个项目的多个源包/子包时会混入子包自身版本号（例如 `pipewire` 项目键下观测到 `0.2.7`），上表 PipeWire 列已剔除明显属于非主程序版本的异类值，仅保留 `0.3.x` / `1.x` 主版本序列并注明“Repology 观测”，精确到补丁号的包清单请以目标系统 `apt policy` / `dnf info` / `pacman -Q` 为准。
> - 对 Ubuntu 与 Debian，本轮用官方 `Packages.xz` 对关键包（`mpv`、`libmpv*`、`qt6-base-dev`/`libc6` 版本页、`wayland-protocols`、`plasma-wayland-protocols`、`libswresample*`、`libbluray*`、`libavfilter*`、`libsecret-1-0`、`libsecret-tools`）做了**逐包版本与 `Depends:` 直接解析**；表中写明 `0.x.y-...ubuntu/deb...` 精确修订号的均来自官方包索引原文，非第三方估计。
> - **跨发行版结论的清晰分层**：
>   - **源码构建全通的现实交集非常窄**：需要官方源同时提供 `Qt >= 6.8`（含私有头 `qt6-base-private-dev`）与 `vapoursynth/VapourSynth4.h`（Debian/Ubuntu 官方源即缺后者），外加 `libmpv`（`mpv.pc>=2.0`）、PipeWire 开发头、liburing（可选）等。
>   - **Direct HDR 可用现实交集目前只有 mpv ≥0.42 的发行版**（Arch/CachyOS、Debian unstable、openSUSE Tumbleweed 等滚动版）；Ubuntu 全系列 LTS（22.04/24.04/26.04）、Debian 12/13、Fedora 41–45 官方源 mpv 全部 <0.42 而 Direct HDR 启动即退（`LNX-03`）。

---

### 12.2 桌面环境、会话类型与显示协议矩阵（X11 / XWayland / Wayland）

| 桌面 / 合成器家族 | 典型代表与当前生态位置（含版本趋势） | 会话形态与 Qt `platformName()` | `WaylandNativeBridge` 是否激活（`m_active`） | 休眠抑制实际走哪条路、是否可靠（当前代码） | 模糊 `nativeBlurAvailable` 与生产实际模糊（`LNX-09`） | `wp_content_type` / Direct HDR `gpu-context` 与色彩标注 | 色彩/ICC 信息来源（`LNX-13`） |
|---|---|---|---|---|---|---|---|
| **KDE Plasma 6.7+ / 6.8**（如 KWin 6.8.4 本机） | 现代主流 Qt/KDE 桌面；KWin 6.7 移除 `org_kde_kwin_blur_manager` 全局，转向标准 `ext-background-effect-v1`（本机 6.8.4 实测不再广播旧全局） | 原生 Wayland：`wayland` | **是**（前提是编译时 4 个 XML 齐全） | 双保险同时生效：`zwp_idle_inhibit`（`main.cpp:341`）+ D-Bus `org.freedesktop.ScreenSaver`（本机 `/ScreenSaver` 与标准 `/org/freedesktop/ScreenSaver` 两条路径经只读 `introspect` 均 `rc=0`，均可用） | `nativeBlurAvailable = true`（`bgEffectMgr` 且 `capabilities` 含 BLUR=1）→ **UI 显示“就绪”，但生产 0 调用，实际无模糊**；手动调 `setBlurRegions` 协议报文正常（M2 实测） | `content-type` 设为 `VIDEO`（桥激活时）；Direct HDR 传 `--gpu-context=waylandvk` + `--target-colorspace-hint`（mpv 0.41 手册确认 `Wayland` 上下文支持此选项） | `~/.config/kwinoutputconfig.json` + `/sys/class/drm` EDID 同源匹配（在 KWin 下基本对口） |
| **KDE Plasma 6.0–6.6 / 旧 KWin** |  Debian 13 Plasma 6.3 系、Ubuntu 25.10 KDE 等（版本区间以发行版实际包为准） | 原生 Wayland：`wayland` | 是（取决于编译 XML 门控） | `zwp_idle_inhibit` + D-Bus 均可用（KDE 一直兼容两条路径） | 若编译桥激活，走 `ext-background-effect` 或旧 `org_kde_kwin_blur` 分支均可；生产 0 调用故仍无实际模糊 | `waylandvk`；`target-colorspace-hint` 支持（KWin Wayland 协议支持以桌面版本而定） | KWin JSON 对口 |
| **KDE Plasma（X11 会话）** | 部分 LTS / 企业桌面保留 X11 登录项 | `xcb` | **否**（`:113` 非 wayland 字符串直接 return，`m_active=false`） | 只剩 D-Bus `org.freedesktop.ScreenSaver` @ `/ScreenSaver`（KDE X11 会话 KWin 仍提供 D-Bus 接口，可用） | `nativeBlurAvailable = false`（KDE 模糊在 X11 下由 KWin 合成器自动按窗口属性处理，与 Luma 的 Wayland 桥无关；UI 显示“无”） | 无 `wp_content_type`；Direct HDR 传 `--gpu-context=x11vk`，mpv 手册明确 `target-colorspace-hint` **不支持 `x11vk`** | 代码仍可能读到 KWin JSON（因路径固定），但 X11 合成器颜色行为与 Wayland ICC 不同；若 `WAYLAND_DISPLAY` 环境残留还影响 `waylandSession` 布尔值 |
| **GNOME（Mutter）49 / 50**（Ubuntu 25.10 GNOME 49；Ubuntu 26.04 LTS 与 Fedora 44 默认 **GNOME 50**） | **GNOME 50（2026 年 3 月周期发布）正式彻底移除 X11 会话代码支持**（Ubuntu 26.04 发行说明与 GNOME 移除变更已确认），只保留 XWayland 跑 X 应用；Ubuntu 25.10 起已移除 GNOME on Xorg 登录选项 | 原生 Wayland：`wayland`；X 应用走 XWayland（若用户强制 `QT_QPA_PLATFORM=xcb` 则 Luma 以 `xcb` 运行） | 是（**仅当编译时 4 XML 齐全**；在 Debian 13 GA `wp 1.44`、Ubuntu 24.04 GA `wp 1.34`、未装 `plasma-wayland-protocols` 的开发机编译的二进制上 **为否**） | - 桥激活时：Mutter 支持 `zwp_idle_inhibit_manager_v1` → **原生 inhibitor 生效，屏幕不熄**；D-Bus `/ScreenSaver` 会失败（GNOME 按规范实现于 `/org/freedesktop/ScreenSaver`），但失败后静默忽略，因有 Wayland inhibitor 兜底不出事。<br>- **桥被编译剔除时：只剩错误的 `/ScreenSaver` D-Bus → GNOME 上拿不到抑制 → 观影中途黑屏/锁屏**（`LNX-08`） | Mutter ≤50 **不支持** `ext-background-effect-v1` → `nativeBlurAvailable = false` → UI 如实显示“无”（GNOME 下 GTK4/libadwaita 自带 blur 不走这个协议，Luma QML 的毛玻璃在 Mutter 上只能依赖自身绘制/半透明，无合成器背景模糊） | 桥激活时 `content-type` 可用（Mutter 支持 `content-type` 与空闲抑制）；Direct HDR 在原生 Wayland 下传 `waylandvk`，但 **GNOME 的 Wayland HDR 色彩管理走 Mutter 自身策略**，用户显示是否开 HDR 由系统设置决定，Luma 不查 GNOME 配置 | 不读 GNOME/colord 配置：用户通过 `gnome-color-manager`/colord 配置的 ICC 被忽略（`iccPath()` 空）；KWin 旧 JSON 残留可致误判 |
| **GNOME 51+**（2026-09 发布代际，面向未来滚动版） | Mutter **51** 合入 `ext-background-effect-v1` | 纯 Wayland：`wayland` | 是（若桥编译激活） | `zwp_idle_inhibit` 生效 | 若 `CAPABILITY_BLUR` 支持 → `nativeBlurAvailable = true` → UI 显示“就绪”但 **0 生产调用，仍无模糊** | `waylandvk` | 同上（不读 GNOME/colord） |
| **XFCE 4.18（经典 X11 桌面）** | 轻量桌面/老机器与部分 LTS Xfce spin；`xfce4-screensaver` 是常见屏保/锁屏守护进程 | 纯 X11：`xcb` | **否** | **高危失效区**：`WaylandNativeBridge` 不激活；只剩 D-Bus `org.freedesktop.ScreenSaver` @ `/ScreenSaver`。而 `xfce4-screensaver` 官方文档接口是 **`org.xfce.ScreenSaver` @ `/org/xfce/ScreenSaver`**（接口 `org.xfce.ScreenSaver`）；即使存在 freedesktop 兼容服务也在标准路径而非废弃 `/ScreenSaver`。失败后无日志无 `xdg-screensaver` 回退 → **观影黑屏**（`LNX-08`） | 不适用（X11 合成器如 `xfwm4`/`picom` 处理） | 无 `content-type`；Direct HDR `x11vk` 不支持 `target-colorspace-hint`，且若用户无 Vulkan 物理设备则外部 mpv 启动必败（叠加 `LNX-03`） | 无 KWin 文件 → `compositorManagesColor=false`，使用 EDID 猜测色域直接输出（见 `effectiveTargetPrimaries` `bt.709` 分支切换） |
| **Cinnamon（X11 模式为主）/ MATE（X11）** | Linux Mint Cinnamon 默认大量用户仍在 X11 会话；MATE 桌面亦以 X11 为主 | 纯 X11：`xcb` | **否** | 只剩写死 `/ScreenSaver` 的 D-Bus：Cinnamon 的 Cinnamon Screensaver（`org.cinnamon.ScreenSaver` 为主，部分也提供 `org.freedesktop.ScreenSaver` 于标准路径）与 MATE Screensaver（`org.mate.ScreenSaver` 为主）原生路径都不是 `/ScreenSaver` → 高风险黑屏或失效无日志 | 不适用 | 同 X11 | 同 X11 |
| **Sway / wlroots 系（Wayfire、river、labwc 等部分兼容）** | 平铺 WM / 极客向 Wayland 桌面 | 原生 Wayland：`wayland` | 是（若桥编译激活） | wlroots 系普遍实现 `zwp_idle_inhibit_manager_v1`（Sway 原生支持）→ 桥激活时 `idle-inhibit` 可靠；**若 Debian 13/Ubuntu 24.04 GA 编译桥被剔除**，则退回 D-Bus `/ScreenSaver`（Sway 本体不带 `org.freedesktop.ScreenSaver` 守护进程，默认要靠 `swayidle`！没有 `swayidle` 时本身无屏保，有 `swayidle` 时它监听 Wayland idle 协议与 logind/DBus 抑制取决于版本）——跨环境行为不一致 | `ext-background-effect-v1` 在 wlroots 中的支持取决于具体合成器与版本（本轮未逐一在 Sway/Hyprland 上实测全局广播，标 `[环境受限未实测]`；代码做了能力探测所以不会误开） | 桥激活时 `content-type` 取决于合成器是否实现 `content-type-v1`（Sway/wlroots 支持情况以 `wayland-info` 实测为准）；Direct HDR `waylandvk` | 无 KWin 配置 → 裸 EDID；colord（`colord` + `colord-kde`/wlroots 集成）未被查询 |
| **Hyprland** | 独立 Wayland 合成器（非标准 wlroots 全栈） | 原生 Wayland：`wayland` | 是（若桥编译激活） | 支持 `zwp_idle_inhibit_manager_v1`（Hyprland 支持 idle-inhibit 协议）；同受编译门控连坐风险 | 合成器特定（未实机测试广播全局） | 取决于合成器 | 裸 EDID |
| **通用 XWayland 运行（`QT_QPA_PLATFORM=xcb` 强设于 Wayland 桌面内）** | 用户排障时设置 `QT_QPA_PLATFORM=xcb` 或打包方强制 xcb 运行 | `xcb`（跑在 XWayland 服务器上，外层仍是 Wayland 桌面） | **否**（QPA 名字是 `xcb` 而非 `wayland`） | `zwp_idle_inhibit` 不激活；只剩 D-Bus `/ScreenSaver` → **在 GNOME Wayland 下强制 xcb 运行 Luma 同样会因错误路径失去休眠抑制**！在 KDE Wayland 下因 KDE D-Bus 兼容路径还在而侥幸可用 | `nativeBlurAvailable=false`（KWin 对 XWayland 窗口也不走 Wayland 模糊区域协议） | 无 `content-type`（XWayland 窗口 mpv 走 `x11vk` 时 `target-colorspace-hint` 不支持） | 受 `WAYLAND_DISPLAY` 环境变量影响（`DisplayColorProbe` 的“或”判断条件在 XWayland 下因 `WAYLAND_DISPLAY` 非空把 `waylandSession` 判为 true，进一步在 KWin JSON 存在时误判为“Wayland 合成器色管中”，而 XWayland 窗口根本没走 Wayland 色管）——**逻辑自相矛盾点，已核实源码** |

> **X11 / XWayland / Wayland 小结**：
> - Luma 的休眠抑制在三种形态下的表现是**高度不稳定的三档**：① 原生 Wayland + 编译桥激活 + `zwp_idle_inhibit` 可用（最稳）；② KDE 的 X11 / XWayland / Wayland（靠 KDE 自家 D-Bus 保留兼容 `/ScreenSaver` 侥幸可用）；③ **非 KDE 的 X11/XWayland，以及桥未编译激活的非 KDE Wayland**（最危险，完全依赖错误的 `/ScreenSaver` 路径且无失败日志）。
> - 未来桌面版图纯 X11 持续收缩（GNOME 50 删除 X11 会话），但**恰恰是最依赖纯 X11 的轻量桌面（XFCE、Cinnamon、MATE、i3）用户**成了休眠抑制最薄弱的一群；与此同时，XWayland 作为 X11 应用在 Wayland 桌面上的过渡形态，也会因 `platformName()=="xcb"` 失去 Luma 所有 Wayland 原生桥功能（内容类型、空闲抑制、HDR `waylandvk` 上下文）。

---

### 12.3 OpenGL / Vulkan / CUDA / DMA-BUF 渲染与硬解路径架构核查矩阵

**先把代码真实渲染架构讲准**（纠正 README 与注释中不精确的描述，避免后续修复按错误架构图动手）：
- **README 的两处描述偏差**（`[代码确认]`）：
  - `README.md:4` 写 `libmpv` (`gpu-next` + `libplacebo`)，`:23` 写“Default Vulkan backend renders mpv into an RGBA16F dma-buf/DRM-modifier `VkImage`, imports it as an `EGLImage` for zero-copy GPU sampling inside Qt Quick”。
  - **代码真实路径**：内嵌路径 `MpvPlayerController.cpp:505` 设置 **`vo = "libmpv"`**（不是 `--vo=gpu-next`）。mpv 官方 `vo.rst` 原文说明：`gpu-next` 是 “Video renderer based on `libplacebo`”，而 `libmpv` VO “supports many of the options the **`gpu`** VO has, depending on the backend”——即内嵌 `libmpv` 走的是 **`gpu` OpenGL 渲染器系列**，不经过 libplacebo 的 `gpu-next` 渲染器（libplacebo 只在 Direct HDR 的外部 `mpv --vo=gpu-next` 中使用）。
  - 同时 `MpvVideoItem.cpp:349` **无论 `m_isVulkan` 是 true 还是 false，传给 `mpv_render_context_create` 的 API 都是 `MPV_RENDER_API_TYPE_OPENGL`**（参数 `OPENGL_INIT_PARAMS` + `ADVANCED_CONTROL=0`），渲染目标也是 `MPV_RENDER_PARAM_OPENGL_FBO`（`:412`）：
    - **内嵌 OpenGL RHI 路径**（`m_isVulkan=false`）：libmpv 用 Qt 当前 OpenGL 上下文直接画进 `MpvVideoItem` 的 `QOpenGLFramebufferObject`（`RGBA16F`，日志 `"OpenGL RHI native texture RGBA16F FBO"`，`M8`/`gl_matrix` 已实测正常出帧）。
    - **内嵌 Vulkan RHI 路径**（`m_isVulkan=true`）：代码先用独立的 EGL/GL 互操作上下文（`m_vkVideo`，`:329–342` `m_vkVideo->makeCurrent()` 和 `getEglGlProcAddress`）让 libmpv 渲染到 `m_vkVideo->glFramebuffer()`（`GL_RGBA16F`），然后走 **EGL/GL ↔ Vulkan 外部内存（`opaque-fd` / `dma-buf` + DRM format modifier）互操作导入 Qt 的 `VkDevice`**（`MpvVideoItem.cpp:366` 日志原文正是 `"Vulkan external-memory RGBA16F zero-copy via EGL/GL interop"`；`main.cpp:111–113` 注释也写的是 `libmpv's OpenGL FBO is imported into Qt's VkDevice`）。
    - 所以真实数据流方向是 **“libmpv OpenGL FBO →（EGL/GL 外部内存导出）→ 导入 Qt Vulkan `VkImage` 供 Qt 场景图采样”**，与 README `:23` 描述的“mpv 直接渲染成 VkImage 再导入成 EGLImage 给 Qt 采样”**方向相反**（README 描述把导出导入方向和渲染 API 写拧了）。这对排查驱动兼容性至关重要：它需要 **NVIDIA/AMD/Intel 驱动的 OpenGL/EGL 与 Vulkan 在同一进程内通过 Linux dma-buf/opaque-fd 互认**。

| 路径 / 配置 | Qt Quick 场景图 API（`main.cpp`） | libmpv 内部视频输出与渲染 API | 帧交接机制 | 硬解策略（`HwDecRouter` + `applyHwDecRouting`） | Linux 各生态兼容性观察与实测状态 |
|---|---|---|---|---|---|
| **内嵌默认（未设环境变量）** | **强制 Vulkan QRhi**（`QSGRendererInterface::Vulkan`；`setGraphicsConfiguration` 请求 `VK_KHR_external_memory_fd`、`VK_EXT_external_memory_dma_buf`、`VK_EXT_image_drm_format_modifier`；不支持扩展由 Qt `QRhiVulkan` 忽略并打 warning，Qt 源码已核实） | `vo=libmpv` + **`MPV_RENDER_API_TYPE_OPENGL`**（通过独立 EGL video context `m_vkVideo`） | OpenGL `RGBA16F` FBO 经 EGL/GL → Vulkan 外部内存导入 Qt `VkImage`（EGLImage/dmabuf 互操作） | N 卡：`nvdec,nvdec-copy,auto-safe`；非 N 卡：`vaapi,auto-safe`（OpenGL libmpv 上下文下用 `vulkan` hwdec 不被 mpv 官方支持——`vulkan` hwdec 手册要求 `--vo=gpu-next`，但 `auto-safe` 在 mpv 0.39–0.41 中可能尝试它，见 `LNX-12`） | - 无 Vulkan 物理设备：**SIGABRT `rc=-6`**（首轮 `P0-02` 与本轮 `M1/M7` 实测；且覆盖用户的 `QSG_RHI_BACKEND=software`，见 `LNX-05`）。<br>- 有 Vulkan 设备但**不支持 `VK_EXT_external_memory_dma_buf` / modifier 或 EGL 外部内存导出**（部分老 Intel `intel_hasvk` 驱动、部分软件 Vulkan ICD 如 `lavapipe`、严格限制 dma-buf 的内核配置）：外部内存导入可能失败——本轮无物理 GPU，**具体驱动回退成功率 `[环境受限未实测]`**。<br>- NVIDIA 闭源驱动 Wayland/GBM 下 `dmabuf` 导出到自家 Vulkan 一般较成熟；混合双显卡下 Qt 选择的 VkDevice 与 `VulkanTelemetry` 选的不同源（`LNX-14`）风险存在。 |
| **内嵌 OpenGL 回退（`LUMA_RHI_BACKEND=opengl` 或 `QSG_RHI_BACKEND=opengl`/`gl`）** | OpenGL QRhi；`QSurfaceFormat` 设 `OpenGL` `4.5` `CompatibilityProfile`（`main.cpp:125–129`） | `vo=libmpv` + `MPV_RENDER_API_TYPE_OPENGL`（Qt 当前 GL 上下文） | `QOpenGLFramebufferObject`（`RGBA16F`）直接渲染采样 | **`hwdec` 被 `applyHwDecRouting` 强制改为 `"no"`**（连 VA-API 一起关，`MpvPlayerController.cpp:642–650`；UI 开关 `hwdecEnabled` 仍 true，`LNX-14`） | - 本机 Xvfb + llvmpipe 下 **M2、M8、M8b 与 `gl_matrix` 全部正常出帧播放**（`pos≈3.17–3.67`、`hasVideoFrame=true`、`dur=15`）。<br>- `MESA_GL_VERSION_OVERRIDE` 设为 `4.3`、`3.3`、`3.0` 四组实测**都能启动并出图**（Qt 内部上下文版本回退 + qsb 多版本 shader 生效）——但 llvmpipe 覆盖版本号不等同于真实硬件只支持 GL 3.0/3.3 的老卡（如老旧 Intel HD、AMD Terascale 或纯 ES 设备），真机老 GPU 标 **`[环境受限未实测]`**。<br>- 开启时桌面毛玻璃窗口透明度在 Wayland 上有 Qt 提示 `This plugin does not support setting window opacity`（M2 实测日志：指窗口整体 `opacity` 接口，非控件透明度；Qt Wayland 对顶层窗口整体透明度的标准限制，非 Luma 特有 bug）。 |
| **软件 Qt Quick 场景图**（`QT_QUICK_BACKEND=software` + OpenGL 回退） | Software adaptation（无 QRhi） | libmpv 内嵌初始化被 `!m_renderContextReady` 无限期延后 | 不工作（Qt 官方明确 `QQuickRhiItem` 在 software scenegraph 下不可用） | `hasMedia=true` 时 `hwdec` 报 `"software"` | **永久“假播放”死锁**（`pos=0/dur=0/hasVideoFrame=false/lastError=""`，`M10` 实测，`LNX-05`）。若只设 `QSG_RHI_BACKEND=software` 则被忽略走 Vulkan `rc=-6` 崩溃（`M3/M9` 实测）。 |
| **Direct HDR（CinemaDirectWaylandVk）外部进程** | 独立外部 `mpv` 窗口（绕过 Qt 场景图） | 外部 `mpvBin`（优先 `/usr/bin/mpv`）显式传 `--vo=gpu-next --gpu-api=vulkan --gpu-context=waylandvk`（Wayland 平台）或 `x11vk`（非 Wayland 平台），`--target-colorspace-hint` + `--target-colorspace-hint-mode=source-dynamic` 等 | mpv 自身 `gpu-next` + libplacebo Vulkan swapchain 直接呈现到合成器（支持 HDR metadata/色彩空间标注与潜在 direct scanout） | `HwDecRouter` CinemaDirect 分支：N 卡 H.264 `nvdec,nvdec-copy,auto-safe`；N 卡现代 codec 且按 codec `supportsVulkanVideoCodec` 为真时 `vulkan,nvdec,auto-safe`；非 N 卡 `vulkan,vaapi,auto-safe` 或 `vaapi,auto-safe`；开 VapourSynth 补帧时改 `nvdec-copy,vaapi-copy,auto-copy` | - **命令行参数要求 mpv ≥0.42**，mpv ≤0.41 直接 `rc=1` Fatal error 退出且不回退（`LNX-03`，最普遍阻断）。<br>- `--gpu-api=vulkan` 硬编码，即便当前桌面是纯 OpenGL 机器/老驱动不支持 Vulkan 交换链，也没有 OpenGL 回退参数（Direct HDR 设计目标就是 Vulkan HDR 直出，本身合理，但 UI 按钮对所有视频恒可见 `PlayerView.qml:420` 且无环境可用性提示——与 `P3-05` 交叉引用）。<br>- **`x11vk` 上下文下 mpv 0.41 官方手册明确 `target-colorspace-hint` 仅支持 `Wayland, D3D11 and winvk contexts`，不支持 `x11vk`**：因此在 X11 原生会话或 XWayland（`QT_QPA_PLATFORM=xcb`）下，即便 mpv 版本够新能启动，HDR 色彩空间直通标注也不生效，UI 却仍显示 Direct HDR 激活（`[代码确认]` 手册限制 + 代码未区分分支）。<br>- Vulkan Video 解码实际启用还取决于 GPU 驱动：NVIDIA 闭源驱动的 Vulkan Video 支持虽存在但 mpv 在 `vd_lavc.c` 对 `vulkan` 的 `WHITELIST` 待遇在 0.41（在）与 0.42（移除）间摇摆，NVIDIA 驱动自身 Vulkan Video 质量与 `vulkan` hwdec 在 libplacebo 中的组合按官方建议在快速演进，Luma 对 N 卡 H.264 绕开 Vulkan Video 走 NVDEC 的注释（`HwDecRouter.cpp:20`）是有意识的避险设计。 |
| **CUDA 在系统中的位置** | 不用于 Qt 场景图本身 | 由 libmpv 内部按需 `dlopen` 加载 `libcuda.so.1`（NVDEC 解码 / CUDA OpenGL 互操作）或外部 VapourSynth 插件调用 | mpv 内部 CUDA→OpenGL/EGL 帧映射 | N 卡 `nvdec`/`nvdec-copy` 依赖 CUDA 驱动（`libcuda`）；RIFE `vs-mlrt`（`libvstrt.so` TensorRT 或 `libvsort.so` ORT）推理也依赖 CUDA/TensorRT 运行库 | - `readelf -d` 实测 `luma-cinema` 直接 `NEEDED` 依赖**不含 `libcudart` 或 `libcuda`**（只有 Qt6、libmpv、libpipewire、libvulkan、libEGL/GL、libwayland-client 等 22 个库）——Luma 本体不直接链 CUDA Runtime，CUDA 版本兼容性压力全部落在宿主 `libmpv`/FFmpeg/VapourSynth 插件的 CUDA/驱动 ABI 匹配上。<br>- 本机无物理 NVIDIA GPU 时实测 libmpv 日志出现 `[mpv/libmpv_render/cuda/v] cu->cuInit(0) failed -> CUDA_ERROR_NO_DEVICE`（尽管机器上残留 `libcuda.so.620.85.02` 文件但无可用硬件），mpv 正常忽略并继续，**非 bug**。<br>- 用户若在 `/usr/local` 或 `LD_LIBRARY_PATH` 混装了与当前内核驱动版本不匹配的 `libcuda` stub（CUDA Toolkit 的 `stubs/libcuda.so` 常被误加进 `LD_LIBRARY_PATH`），会让 `cuInit` 或 NVDEC 初始化返回错误——Luma 未做这类环境自检提示。 |
| **离线图片/封面生成的外部 FFmpeg（Hub 侧，非播放器渲染）** | 无 GUI | `hub` spawn 外部 `ffmpeg`（`scanner/mod.rs`） | 输出文件到缓存目录（jpg 缩略图、波形等） | 部分路径 `use_hwaccel` 加 `-hwaccel auto`（`scanner/mod.rs:2046–2048`） | 已接入 Landlock 沙箱（`LNX-16`）；在 `io_uring` 或沙箱 seccomp 受限环境另见首轮 `P2-09`。缩略图用 `-hwaccel auto` 在无 `/dev/dri/renderD128` 权限或容器内失败时 mpv/ffmpeg 自身会回退软解，行为相对稳健。 |

---

### 12.4 NVIDIA / AMD / Intel GPU 代际与特性引用核查矩阵

> 用户特别要求核查“NVIDIA / Intel / AMD 全系列 GPU 及各版本特性引用”。以下矩阵严格区分**官方厂商/Khronos 一手规格**与 **Luma 代码实际探测逻辑**之间的差距。Luma 对 GPU 硬件能力的感知主要来自两处：
> 1. `VulkanTelemetry.cpp:185–302`：枚举所有 `VkPhysicalDevice`，只按 `deviceType`（DISCRETE +1000 / INTEGRATED +500）打分选最高者作为主卡，并用 `vkEnumerateDeviceExtensionProperties` **纯字符串 `strcmp` 扩展名**记录 `VK_KHR_video_decode_queue`、`VK_KHR_video_decode_h264` / `h265` / `av1` / `vp9`、`VK_NV_optical_flow`、`VK_EXT_present_timing`、`DP4a`（`:213–223`）——**从未调用 `vkGetPhysicalDeviceVideoCapabilitiesKHR` 查询具体解码 profile（8-bit/10-bit、Main/Main10、分辨率上限、DPB 槽位限制）**（`supportsVulkanVideoCodec` `:397–405` 只是返回这几个布尔变量）。
> 2. 按文件名探测 VapourSynth 插件与模型（`MpvPlayerController.cpp:1993–2092`，缺陷见 `LNX-10`、`LNX-11`）。

#### 12.4.1 NVIDIA GPU 代际矩阵（一手来源：NVIDIA Video Codec SDK 官方页与 Support Matrix、NVIDIA 官方 AV1 博客、NVIDIA Optical Flow SDK 5.0 官方文档）

| GPU 架构代际（代表消费卡） | NVDEC 硬件解码关键代际事实（NVIDIA 官方 NVDEC 表核实） | NVENC 硬件编码代际事实（补充区分编/解防混淆） | `VK_NV_optical_flow`（NVOF 插件依赖）官方规格边界 | Luma 代码引用核对结果 |
|---|---|---|---|---|
| **Maxwell（1st/2nd Gen，GTX 900 系）/ Pascal（GTX 10 系）** | 支持 H.264 与 HEVC（Pascal 部分 SKU 支持 HEVC 10-bit 与 VP9 8/10-bit 部分解码；官方表注明 VP9 10/12-bit 仅限部分 Pascal 芯片）；**不支持 AV1 硬件解码** | NVENC 支持 H.264/HEVC（无 AV1 NVENC） | 不支持（无 NVOFA 硬件/驱动扩展） | Luma 的 `HwDecRouter` 对 N 卡统一优先给 `nvdec...`，靠 mpv 逐 codec 尝试失败后回退软解——在 Pascal 播 AV1 时 `nvdec` 不支持会自动回落软解（有 CPU 高占用但基本不会卡死，除非走了有问题的 `auto` 非白名单回退）。 |
| **Turing（RTX 20 系 GTX 16 系）** | **支持 H.264/HEVC/VP9（最高部分 12-bit 色深解码规格），但 NVDEC AV1 列官方表为 `N/A`——Turing 没有 AV1 硬件解码！**（NVIDIA Video Codec SDK 官方 NVDEC 表与官方博客双重核实） | NVENC **不支持 AV1 编码**（官方 NVENC 表 Turing AV1 列 `N/A`） | **代际引用最易错点**：Turing 芯片虽有 NVOFA 硬件加速器，但 NVIDIA《NVOFA Application Note》明确：**Vulkan Optical Flow 接口不支持 Turing 架构的 Optical Flow mode**；且 Turing 硬件只支持 `4x4` grid（不支持 `2x2`/`1x1` grid）、不支持硬件 cost、不支持 ROI，最大分辨率 4096×4096 | **Luma 插件底层实现正确排除了 Turing**：`NvOpticalFlow.cpp:115` 强制要求 `ofp.supportedOutputGridSizes & VK_OPTICAL_FLOW_GRID_SIZE_1X1_BIT_NV`（Turing 无 1x1 grid），`:105` 检查 `features.opticalFlow`——所以 Turing 即使跑了插件也会被 `NvOpticalFlow` 初始化拒绝并安全 bypass（`[代码确认]` 底层安全，不夸大崩溃）。<br>**但 UI 层 `probeNvofAvailable()`（`MpvPlayerController.cpp:2072–2091`）只看 `libluma_nvof.so` 文件存在，不看 GPU 代际/厂商**：在 Turing 机器（甚至 AMD/Intel 机器）上只要装了插件文件，设置页 `:1100` 照样显示 **`NVOF 就绪`**（`LNX-10` 已计入）。 |
| **Ampere（RTX 30 系，非 A100 等计算特供 SKU）** | **NVIDIA 官方博客原文：“NVIDIA Ampere 架构引入了硬件加速 AV1 解码”** —— AV1 NVDEC 硬解从这一代开始！但**同代计算卡有例外**：官方 NVDEC 表中 **A100 的 AV1 列也是 `N/A`**，Support Matrix 中 **A30 的 AV1 解码列为 `NO`**（而 `A10`、`A40` 为 `YES`） | NVENC **仍不支持 AV1 编码**（官方 NVENC 表 Ampere 非 A100 行 AV1 列 `N/A`；网络常见二手文章把“安培支持 AV1”笼统说成“NVENC 支持 AV1 编码”属于**事实混淆**） | 官方支持 `VK_NV_optical_flow`（NVIDIA 官方 Optical Flow 博客：“允许 Vulkan 应用程序在 NVIDIA **Ampere 架构和新一代 GPU** 上运行”）；支持 1x1/2x2/4x4 grid、ROI、硬件 cost，最大 8192×8192 | - 对 AV1 解码 NVDEC 路由没问题（有 AV1 硬件的 SKU 可用，A30/A100 无 AV1 则由 mpv 回退）。<br>- NVOF 底层插件在 Ampere 上满足 1x1 grid 门控；但 UI 探测仍只看 `.so` 文件存在，不确认当前活跃主卡是否为 Ampere N 卡。 |
| **Ada Lovelace（RTX 40 系 / RTX 6000 Ada 等）** | 支持 AV1 硬解（8/10-bit）与 HEVC/H.264/VP9 等（Support Matrix 实测表格 Ada AV1 8/10-bit 列 `YES YES`） | **AV1 NVENC 硬编从 Ada Lovelace 引入**（官方博客：“NVIDIA Ada Lovelace 架构支持 AV1 编码和解码”；NVENC 表 Ada AV1 列 `10-bit`） | 完整支持 `VK_NV_optical_flow`（支持 1x1/2x2 grid、ROI 等，Ada 光流吞吐最高） | Luma 代码未直接调用 NVENC（Luma 不做硬件编码导出，硬编参数无涉），硬解与 NVOF 路径与 Ada 匹配；UI NVOF 文件探测假阳性隐患同上（在非 Ada 机器上误报）。 |
| **Blackwell（RTX 50 系等，2025+ 代际）** | 官方资料：进一步提升 NVDEC 吞吐并增加 H.264/HEVC 422 解码等（NVIDIA Video Codec SDK 页核实）；支持 AV1 解码 | 第 9 代 NVENC，支持 AV1 编码与增强 UHQ 模式 | 支持（Ampere 之后各代官方延续支持） | 代码中按 Vulkan 扩展名与 `nvdec` 路由探测，不锁死具体型号字符串，对 Blackwell 无写死兼容障碍；同样受 `hwdec` 跨 mpv 版本 `auto-safe` 差异影响（`LNX-12`）。 |

- **Vulkan Video 在 NVIDIA 上的补充核查**（Khronos 一手时间线核实）：
  - `VK_KHR_video_queue` / `VK_KHR_video_decode_queue` / H.264 / H.265 解码扩展于 **2022 年 12 月** 作为 Vulkan Video 1.0 解码核心正式发布（Khronos Vulkanised 2025 NVIDIA 幻灯片层级图核实）；H.264/H.265 编码扩展于 **2023 年 12 月**（随 Vulkan 1.3.274 定稿）发布；`VK_KHR_video_encode_av1` 于 **2024 年 11 月** 发布（Khronos 同一幻灯片核实）；`VK_KHR_video_decode_vp9` 在该 2025 年官方材料中仍标注 `WIP`、列入“2025 计划定稿”路线。
  - `HwDecRouter.cpp:12–14` 把 `vp9` 列为 `isModernVkCodec`，且传参使用按 codec 判断后的 `supportsVulkanVideoCodec(codec)`（对 VP9 即查 `VK_KHR_video_decode_vp9` 扩展名是否存在，`VulkanTelemetry.cpp:219`）——**驱动未实现/未暴露该扩展时自动为 false**，所以 Luma 这里不会凭空开启不存在的 VP9 Vulkan 扩展；但扩展字符串存在本身也不代表驱动已完成 Khronos 一致性测试或覆盖所有 profile（10-bit profile 等未做 `vkGetPhysicalDeviceVideoCapabilitiesKHR` 校验）。
  - mpv 侧 `vulkan` hwdec 随 mpv 版本变化大（`LNX-12`：0.35/0.37/0.38 不在 autoprobe 表；0.39/0.40 在表 index 8；0.41 跳到 index 1 带 `WHITELIST`；0.42 保留但去 `WHITELIST`），因此在 NVIDIA 驱动上选 Vulkan Video 解 HEVC/AV1 的实际稳定性在 mpv 0.41 与 0.42 间并不等价。

#### 12.4.2 AMD GPU 代际矩阵（来源：AMD 官方新闻稿、ArchWiki 图形驱动对照表、Mesa/VA-API 驱动常识边界核实）

| GPU 架构代际（代表产品） | DRM 内核驱动与 VA-API 用户态 | Vulkan ICD（Mesa `RADV`）与 Luma 相关点 | 硬件解码代际边界（与 Luma 路由交叉核对） |
|---|---|---|---|
| **GCN 1 / GCN 2（老 Radeon HD 7000/200/300 系）** | ArchWiki 表：`amdgpu`（取决于内核参数/内核版本，Linux ≥6.19 起新内核默认策略有调整）或旧 `radeon`；VA-API 走 Mesa `radeonsi`（`amdgpu` 下）或 `r600` VA 驱动 | 老 `radeon` DRM 驱动下 Mesa Vulkan `RADV` 官方支持范围有限（主要针对 GCN 3 及更新，GCN 1/2 在 Vulkan 驱动支持上历来非一线支持对象） | 无 HEVC 或仅部分后期 UVD/VCE 支持，无 AV1；Luma 默认强制 Vulkan RHI（`P0-02` 风险）在缺乏 Vulkan 设备的老卡上直接启动崩溃；即便强制 OpenGL 回退也强制 `hwdec=no` 关 VA-API（`LNX-14`），老卡硬解 H.264 也用不上。 |
| **GCN 3 / Polaris（RX 400/500、RX 470/480/580）/ Vega** | 内核 `amdgpu`；Mesa `radeonsi` VA-API 驱动 | `RADV`（`vulkan-radeon` 包）是 AMD 开源 Vulkan 主力驱动，社区与发行版支持最完善 | Polaris 支持 H.264/HEVC（部分 10-bit）但**无 AV1 硬解**；Vega 支持 VP9 硬解但**无 AV1 硬解**（AV1 解码从 RDNA2 才有，见下）。Luma `HwDecRouter` 对非 N 卡默认 `vaapi,auto-safe`——Polaris/Vega 的 VA-API 是 Linux 下最成熟稳定的硬解路径之一，但 **OpenGL RHI 回退下被强制 `hwdec=no` 关闭**，Vulkan 路径依赖外部内存导入（`[环境受限未实测]`）。 |
| **RDNA 1（Radeon RX 5000 系，如 RX 5700 XT）** | `amdgpu` + Mesa `radeonsi` VA-API；`RADV` | 支持现代 Vulkan（含 1.3 核心支持），外部内存扩展完整 | **无 AV1 硬件解码**（AV1 硬解在 RDNA2 RX 6000 才引入；AMD 官方 2021-04 新闻稿脚注明确写“AV1 解碼支援僅限 Radeon 6000 系列獨立顯示卡”）。`HwDecRouter` 路由 `vaapi` 时 AV1 自动由 mpv 回退软解（合理），UI 没有提示“本代 AMD 卡不支持 AV1 硬解”。 |
| **RDNA 2（Radeon RX 6000 系、Radeon 680M 核显等）** | `amdgpu` + `radeonsi` VA-API | `RADV` 支持 Vulkan Video 解码扩展（H.264/HEVC 起步，AV1 等支持随 Mesa 版本推进） | **AMD 官方确认 AV1 硬解自 RX 6000 系列起提供**（AMD 官方新闻稿核实）。Luma 按 `vaapi` / `supportsVulkanVideoCodec` 路由在原理上能利用 AV1 硬解；但 Vulkan Video AV1 是否就绪取决于发行版 Mesa 版本（12.1 表可见 Ubuntu 22.04 Mesa 仅 `22.0.1` 老版本，其 RADV Vulkan Video 支持远落后于本机 Mesa `26.3.3`——**Luma 未做 Mesa/驱动版本检查，只看扩展字符串**）。 |
| **RDNA 3 / RDNA 4（RX 7000 / RX 9000 系、Radeon 780M/890M 核显）** | `amdgpu` + `radeonsi` | 较新 `RADV` 支持更多 Vulkan Video 解码能力 | 支持 AV1 解码（RX 7000 系起；硬件编码亦支持 AV1 但 Luma 不用硬编）。Luma 对 VA-API/Vulkan 路由与这些卡兼容方向正确；风险仍在 OpenGL 回退强关硬解、`auto-safe` 跨 mpv 版本差异（`LNX-12`）与双显卡选择不同源（`LNX-14`）。 |

- **AMD 专有 Vulkan 驱动（AMDVLK）注意事项**：部分用户在 Linux 安装 AMD 官方闭源 `amdvlk` 替代开源 `RADV`（`VK_ICD_FILENAMES` 指向 `amd_icd64.json`）。AMDVLK 的 Vulkan Video 扩展暴露与 `RADV` 不同步，且外部内存扩展支持细节有差异。Luma 只用 `vkEnumerateDeviceExtensionProperties` 对当前 loader 暴露的 ICD 做字符串匹配——这一方式本身能自适应 ICD（比按设备名硬编码强，见 §13.2），但在 AMDVLK 不支持 Vulkan Video 时 `supportsVulkanVideo` 会返回 false 并回退 `vaapi`（合理降级）。

#### 12.4.3 Intel GPU 代际矩阵（来源：ArchWiki 图形与硬件加速官方包对照表、Intel `media-driver` 官方说明与 issue #1921）

| Intel GPU 代际（注意 Intel “Gen N” 指 GPU 代数而非酷睿 CPU 代数，ArchWiki 专门提示） | 内核 DRM / VA-API 驱动包（发行版包名差异） | Vulkan 驱动（ICD）代际差异 | 硬件解码代际边界与 Luma 交叉核查 |
|---|---|---|---|
| **Gen 5 / 6（Core i 一代/二代集显）** | ArchWiki VA-API 包表：**Gen 5 & 6 无 VA-API 驱动支持（无）** | Mesa 现代 Vulkan 不覆盖（需极老的废弃驱动或软渲染） | 无现代 VA-API 硬解；Luma 默认强制 Vulkan 在无 Vulkan ICD 环境直接 SIGABRT（`P0-02`）；OpenGL 回退又关软解以外的硬解（本来就无 VA-API）。属超老硬件极限边界，建议安装/启动自检直接给出明确“不支持当前硬件图形栈”说明。 |
| **Gen 7 / 7.5（Ivy Bridge / Haswell，HD 4000/4600 系）** | VA-API 用 **`libva-intel-driver`**（`i965` 驱动），ArchWiki 明确 Gen 7 & 7.5 用 `libva-intel-driver` | 现代 ANV 对老架构支持有限，部分发行版提供基于老 Mesa 分支的 **`intel_hasvk` ICD**（本机 `/usr/share/vulkan/icd.d/intel_hasvk_icd.json` 实测就存在该 ICD 文件） | 支持 H.264 硬解（部分 HEVC 混合/纯软解视具体型号），无 AV1 硬解。`intel_hasvk` 属于维护老 Vulkan 特性的分支驱动，**不支持 Vulkan Video 解码扩展**，且外部内存扩展（`VK_EXT_image_drm_format_modifier`、`VK_EXT_external_memory_dma_buf`）支持受限（`[代码确认]` 扩展集与 ANV 差异大；在 `hasvk` 上 Luma 内嵌 Vulkan EGL/外部内存互操作是否可用 **`[环境受限未实测]`**，若不可用且无自动回退 OpenGL 逻辑，用户会黑屏或崩溃）。 |
| **Gen 8 – Gen 11（Broadwell 至 Comet Lake/Ice Lake 等核显）** | VA-API 走 **`intel-media-driver`（`iHD`）**，部分场景可用旧 `i965`（ArchWiki 表列 `intel-media-driver` 或旧驱动）；Ubuntu/Debian 包名 `intel-media-va-driver`（free）/ `intel-media-va-driver-non-free` | Mesa `ANV`（`vulkan-intel` 包 / Debian `mesa-vulkan-drivers` 包） | 支持 H.264/HEVC/VP9（视具体子代 VP9/HEVC 10-bit 能力不同）；无固定功能 AV1 硬解（Ice Lake Gen11 亦以 VP9/HEVC 为主，不要误以为 Ice Lake 有 AV1 固定硬件解码——Intel AV1 硬解从 Xe-LP 起，见下行）。Luma `HwDecRouter` 非 N 卡分支统一写 `vaapi,auto-safe`，依赖 mpv 按 codec profile 自动跳过不支持的 VA profile 回落软解（合理，有 mpv 兜底）。 |
| **Xe-LP / Gen 12 核显（Tiger Lake Iris Xe、部分 Alder Lake UHD/Iris Xe）与 DG1 / Arc A 系列（Alchemist）/ Arc B 系列（Battlemage）** | `intel-media-driver`（`iHD`）。**关键发行版打包陷阱**：Ubuntu/Debian 默认仓库的 **`intel-media-va-driver`（free 版）缺 AV1 解码闭源 media kernels**（Intel 官方 GitHub `media-driver` README 及 issue #1921 核实：free 构建缺 AV1 所需闭源组件，需装 **`intel-media-va-driver-non-free`** 才能开启 N100/Alder Lake 等平台的完整 AV1 硬解，部分 HEVC 增强特性同理） | `ANV`（`vulkan-intel` / `mesa-vulkan-drivers`）支持现代 Vulkan 与部分 Vulkan Video 解码扩展（随 Mesa 版本变化） | - 对 AV1 硬件本身支持的机器（如 N100/Alder Lake-N、Tiger Lake、Arc A/B），在 Ubuntu/Debian 默认只装 free 驱动包时 AV1 硬解缺失、回退 CPU 软解且 CPU 占用飙升——**Luma 完全没有检测 `libva` 驱动名/包变体或 AV1 profile，也不给“请安装 `intel-media-va-driver-non-free`”提示**，用户只看到 `1920×1080 · no` 或 `硬件解码 (no)`（叠加 `P2-08`）（`LNX-14`）。<br>- Arc 系列同时存在核显+独显或多 Arc 卡时，`/sys/class/drm/renderD*` 编号与 `/dev/dri/card*` 顺序不固定，Luma 用 EDID/名字匹配尚可，但 VA-API 由 mpv/libva 内部默认设备选择，未见显式 `LIBVA_DRIVER_NAME`/`--hwdec-device` 绑定逻辑。 |

> **关于 QSV（Quick Sync Video）的补充核查**：用户要求核查 Intel 全系列特性引用——Luma `HwDecRouter.cpp` 中**完全没有 `qsv` 路由字符串**（只路由 `nvdec`、`vaapi`、`vulkan`）。在 Linux 桌面播放器里这**是合理设计而非缺陷**：mpv 的桌面解码 API 对 Intel 核显推荐走 VA-API（`qsv` 在 mpv 桌面 OpenGL 渲染下主要用于特殊编码/转码管线，mpv 手册 `hwdec` 活跃支持列表里桌面硬解主力就是 `vaapi`/`nvdec`/`vulkan`/`drm`），所以**不将“未使用 QSV”列为 bug**，在此明确记录已核查排除。

---

### 12.5 内核版本与内核接口依赖矩阵（io_uring、Landlock LSM、dma-buf/DRM、D-Bus/inotify/文件锁等）

| 内核接口 / 机制 | Linux 内核引入版本与关键版本演进（官方 man7 / UAPI 核实） | Luma 代码使用位置与方式 | 跨内核版本 / 发行版实际表现与风险等级 |
|---|---|---|---|
| **Landlock LSM**（系统调用 `444`/`445`/`446`） | **ABI v1 = Linux 5.13** 首次引入；**ABI v2 = Linux 5.19** 增加 `LANDLOCK_ACCESS_FS_REFER`；**ABI v3 = Linux 6.2** 增加 `LANDLOCK_ACCESS_FS_TRUNCATE`（man7 版本表核实：v2→5.19、v3→6.2）；**ABI v4 = Linux 6.7** 增加 TCP 网络规则 `handled_access_net`；**ABI v6 = Linux 6.12** 增加 `LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET` 与 `LANDLOCK_SCOPE_SIGNAL`（man7 表行核实）。Landlock 还需内核编译开启且在启动参数 `lsm=` 中启用（部分发行版默认开启、容器/自定义裁剪内核可能未启用）。 | `hub/src/sandbox.rs:85–190, 200–380`：直接裸 `libc::syscall(444/445/446)` 调用（**不依赖 liblandlock 库**，任何发行版编译无额外 C 库依赖）；ABI 探测通过 `landlock_create_ruleset(NULL, 0, 1)`；`TRUNCATE` 位仅在 `abi >= 3` 时加入（正确！）。<br>ABI 1/2 老内核（如 **Ubuntu 22.04 GA 内核 5.15** 对应 Landlock **ABI 1**、**RHEL 9 / Rocky 9 内核 5.14** 对应 Landlock ABI 1）上 `TRUNCATE` 位被跳过，文件截断 `truncate(2)`/`O_TRUNC` 不受 Landlock 细粒度约束（内核 ABI 代际边界，非代码漏写）。 | - 所有现代桌面主流内核（Ubuntu 22.04 5.15 起均 ≥5.13）若开启 Landlock 均可用基础文件系统隔离；老于 5.13 或内核启动参数未启 Landlock 的系统 `abi<1` 静默退回不沙箱（有设计意图，但启动日志仍可能误导，见 `LNX-16`）。<br>- `REFER` 默认拒绝跨目录 reparent（实测与 man7 核实一致，不是漏洞）。<br>- 网络不受限、`pre_exec` 错误静默放行未沙箱子进程（`LNX-16`）。<br>- 本机内核 Landlock ABI 实测为 **v12**（内核 7.4 滚动内核），Luma 只用了 v1–v3 子集，功能兼容但没用上 v4+ 网络与 v6 作用域保护。 |
| **`io_uring`**（`uring` 扫描优化） | Linux **5.1** 引入；`IORING_OP_STATX` 等后续操作码在 5.6+ 逐步加入；内核 **5.12+** 增加部分 `statx` 相关增强；现代 LTS 内核（5.15、6.1、6.6、6.8、6.12 等）均较成熟；容器与 CI 沙箱常见通过 **seccomp 直接拦截 `io_uring_setup` 返回 `EPERM`**（Docker/systemd 加固策略）。 | `hub/src/scanner/uring.rs`、`uring_shim.c`：编译期探测 `liburing`（CMake/pkg-config 或 build.rs，见首轮 `P2-09` 分析），运行期调用 io_uring 做批量 `statx`。<br>首轮 `P2-09` 已详述：`statx_batch_matches_std_metadata_when_available` 单测在 seccomp 拦截 `io_uring_setup`（`errno=1 EPERM`）时因编译期 `has_liburing` 为真而运行期 `available()` 回退 false 导致 `cargo test` 失败；CI 不装 `liburing-dev` 零覆盖。 | - 内核 5.15/6.1/6.6 等 LTS 内核本身均支持 io_uring 与 `statx`（内核版本不是瓶颈），**真正的跨环境阻断因素是容器/seccomp 策略（EPERM）与 `liburing` 开发包是否安装**。`uring_shim.c` 由 C 编译链接 `-luring`（本机 `liburing 2.15`），若运行环境的 `liburing.so` 比构建时旧需注意 soname/符号兼容（动态链接库版本随发行版打包走，静态/随包分发可规避）。 |
| **dma-buf / DRM format modifier / Vulkan 外部内存** | `dma-buf` 在内核早期（3.x）即有；跨驱动 `dma-buf`  heaps（`DMA_HEAP_IOCTL_ALLOC`）Linux **5.6+** 标准化；`DRM_FORMAT_MOD_*` 与 KMS `IN_FORMATS` 属性内核 4.18–5.4 逐步完善；sync_file / timeline syncobj 内核 4.9/5.x 起。 | 内嵌 Vulkan 路径依赖 `VK_KHR_external_memory_fd`、`VK_EXT_external_memory_dma_buf`、`VK_EXT_image_drm_format_modifier`（`main.cpp:319–326` 请求开启，Qt 对不支持扩展只 warning 忽略）；libmpv 通过 EGL/GL 导出 FBO 外部内存，导入 Qt Vulkan。 | - 依赖的是 **Mesa/厂商驱动用户态 + 内核 DRM 驱动共同支持**：Intel `i915`/`xe`、AMD `amdgpu` 与新版 Mesa 组合支持成熟；NVIDIA 闭源驱动需要 GSP/较新驱动分支配合 Wayland GBM 与 dma-buf 导入导出；老 Intel `intel_hasvk` 或 VMware virtual GPU（`vmwgfx`）/ VNC 虚拟显示驱动上外部内存能力残缺，容易导致互操作失败（本轮无 GPU 未实测真机回退路径）。 |
| **V4L2 / DVB / 硬件编解码设备节点**（`/dev/dri/renderD128`、`/dev/video*`） | `renderD*` 渲染节点自 DRM 3.12+ 引入（无需 `drm_master` 权限即可 GPU 渲染与 VA-API 解码，只需要用户在 `render`/`video` 用户组或 udev ACL 授权）。 | Luma 播放器内嵌通过 mpv/libva 内部打开 `/dev/dri/renderD*`；Hub 的 FFmpeg 缩略图 `use_hwaccel` 加 `-hwaccel auto`（`scanner/mod.rs:2047`），沙箱 `ro_dirs`/`dev_dirs` 授予整个 `/dev` 的读/写/`TRUNCATE` 权限（`sandbox.rs:231–236, 322–329, 366–368`）。 | - **权限组常见坑**：Linux 桌面用户若通过 `logind` 活动会话登录本地物理机，udev 自动给活动用户 `renderD128` ACL；但 **SSH 远程登录、tmux 里手动起服务、`systemd` 用户服务环境异常或未加入 `render` 组的用户**，打开 `/dev/dri/renderD128` 会 `EACCES` → VA-API 初始化失败静默回退软解。<br>- **`/dev` 整目录写入权限**：Landlock `dev_dirs` 给了 `/dev` 读写（为了 `/dev/dri`、`/dev/null` 等），颗粒度较粗（允许子进程读写 `/dev` 下任意字符设备节点，虽然宿主 DAC 权限与 cgroup device 限制仍兜一层底，但可收紧到只开放 `/dev/null`、`/dev/urandom`、`/dev/dri` 实际渲染节点）。 |
| **D-Bus 会话总线与系统服务** | Linux D-Bus 独立于内核版本（依赖 `dbus`/`dbus-broker` 与 `/run/user/$UID/bus` socket；`DBUS_SESSION_BUS_ADDRESS` 环境变量）。 | ① MPRIS（`MprisService.cpp`）：硬编码 `org.mpris.MediaPlayer2.lumacinema`（`LNX-17`）；② 休眠抑制 `org.freedesktop.ScreenSaver` @ `/ScreenSaver`（`LNX-08`）；③ Keyring 环境判断只看 `DBUS_SESSION_BUS_ADDRESS` 或 `$XDG_RUNTIME_DIR/bus`（`keyring.rs:50–53`），实际用 `secret-tool` CLI（`LNX-07`）。 | - 在 `systemd --user` 标准会话下 `DBUS_SESSION_BUS_ADDRESS` 通常已注入；在 `su - user` 切换用户但环境残留 root 的 `DBUS_SESSION_BUS_ADDRESS`（常见运维操作！）时：路径指向 root 的 bus socket → `keyring.rs` 的 `is_environment_eligible` 检查 `$XDG_RUNTIME_DIR/bus` 若指向 root 的 `/run/user/0/bus`（存在）误判为可用，`secret-tool` 连接失败超时 1.8 秒后明文落库（`LNX-07`）；D-Bus 屏幕抑制调用也超时/失败静默吞掉（`LNX-08`）。 |
| **本地进程间 Unix Domain Socket（Hub RPC）** | Linux AF_UNIX 路径 socket 与抽象 socket；路径长度上限 `sun_path` **108 字节**（Linux `UNIX_PATH_MAX = 108`，含结尾 `\0` 即可用 107 字符）。 | Hub `hub/src/api/mod.rs:80–91` 绑定 Unix socket（先 `UnixStream::connect` 探测，活则报 `AddrInUse`，死则 `remove_file` 后 `bind`）；GUI 的 `SingleInstanceGuard` 用 `QLocalServer` 放在 `UrlSanitizer::privateRuntimeDir()` 下。 | - 若用户 `XDG_RUNTIME_DIR` 很长（如嵌套容器/自定义运行时目录）或 socket 全路径超过 **107 字节**，`bind` 返回 `EINVAL`/`ENAMETOOLONG`；本机隔离测试 socket 都在 `/tmp/luma-audit/...` 短路径下正常。<br>- Hub 的 `connect → remove_file → bind` 非原子窗口理论上可被两进程并发启动竞争（本轮**顺序启动保护已实测正常**：第二实例 `rc=1` 输出 `luma-hub is already running`；**16 轮自然并发启动测试未复现双活**，故不作为已复现 bug，仅列为 P3 加固建议，见 §13.1 排除表）。 |
| **`flock` 文件锁与文件系统类型** | Linux `flock(2)` 自早期内核支持；注意 NFS 等网络文件系统上 `flock` 语义依赖本地锁管理器/挂载选项（`local_lock`）。 | `SingleInstanceGuard.cpp:115–128` 对 `.lock` 文件加 `flock`（`LOCK_EX` 与 `LOCK_NB` 按位或） 防并发启动竞态（GUI 单实例）；Hub socket 路径与 SQLite `library.db` 默认在 `$HOME/.local/share`（本地文件系统）。 | 本地 ext4/btrfs/xfs/tmpfs 上 `flock` 可靠；若用户把 `XDG_RUNTIME_DIR` 或数据目录指向特殊网络挂载/NFS（罕见配置）`flock` 可能不支持返回 `ENOSYS` → `SingleInstanceGuard::startPrimary` 静默返回 false（调用处 `main.cpp:234` **忽略 `startPrimary()` 返回值**，单实例保护静默失效但仍可启动——P3 细节，与 Hub socket 并发小窗口同类，归入加固建议而非主列表问题，避免过度凑数）。 |

## 13. Linux 专项误报排除、自我纠偏记录、已验证优点与分阶段修复门禁

### 13.1 误报排除与自我纠偏记录（本轮严格审计纪律：凡被自己证伪或属测试脚本缺陷的结论一律撤回，不写入问题清单）

本轮 Linux 全生态审计范围大、跨版本信源多，过程中出现过若干初始假设与后续实测/一手源码冲突的情况，以及数次测试脚本自身的笔误。**为确保报告不给开发团队制造虚假工作项，以下所有已被证伪的猜测均明确排除并记录证伪依据**：

| 序号 | 曾被怀疑 / 初始假设的问题（或早期无效测试结果） | 证伪依据（如何排除的） | 最终处理 |
|---|---|---|---|
| 1 | “`/ScreenSaver` 对象路径在 KDE Plasma 上根本不存在，Luma 休眠抑制在 KDE 上 100% 失败” | 在本机真实 KDE Plasma 6.8.4 Wayland 会话执行只读 `gdbus introspect`（绝不调用 `Inhibit`）：`/ScreenSaver` 与 `/org/freedesktop/ScreenSaver` 均返回 **`rc=0`**，且接口与 `Inhibit`/`UnInhibit` 方法完全一致 | **排除该说法**。现代 KDE 同时保留兼容别名；真实问题是跨非 KDE 的路径不兼容与失败静默（`LNX-08`） |
| 2 | “wayland-protocols **1.45** 虽然有 `ext-background-effect-v1.xml` 文件，但 `CAPABILITY_BLUR` 枚举缺失或为 0，导致 `WaylandNativeBridge.cpp:67` 在 Ubuntu 24.04-updates / 25.10 上编译失败” | 从 Ubuntu 官方源下载 `wayland-protocols_1.45-1~ubuntu0.24.04.2_all.deb`、`1.45-1` 与 `1.47-1` 解包，运行 `wayland-scanner client-header` 生成头文件，再用 `gcc -c` 编译使用 `EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR` 和 `ext_background_effect_surface_v1_set_blur_region` 的测试 C 文件：**全部 `rc=0` 通过**，宏值=1 确实存在（之前误判源于 Python 正则 `<enum name="capability">` 漏写了 XML 中的 `bitfield="true"` 属性，以及一次把 GitLab HTML 页面当 XML 下载的无效探测） | **排除该编译失败猜测**。真实问题仅为 XML 文件存在性的 `AND` 门控与硬编码路径（`LNX-09`） |
| 3 | “mpv 0.35/0.37 完全不认识 `--hwdec=vulkan` 这个字符串（会报 Unsupported hwdec）” | 读取官方 `video/decode/vd_lavc.c` v0.37.0 源码：`hwdec_autoprobe_info` 表虽然没有 `"vulkan"` 条目（导致 `auto_pos=INT_MAX, flags=0`），但显式指定 `--hwdec=vulkan` 走的是 `bstr_equals0(opt, hwdec->method_name)` 名称匹配（`:506`），而 `hwdecs` 列表是通过 `avcodec_get_hw_config` 从 FFmpeg 所有 hwaccel 动态构建的——只要链接的 FFmpeg 支持 Vulkan hwaccel（6.1+）就能显式匹配 | **排除“字符串完全不受支持”说法**。精确表述为“不在 autoprobe 表导致 `auto-safe` 不会自动选它、`auto` 的尝试位置与 flags 不同”，详见 `LNX-12` |
| 4 | “Landlock `handled_fs` 没把 `REFER`（`0x2000`）加进去，所以沙箱内可以跨目录 rename/hardlink 逃逸到授权目录外” | man7 `landlock.7` 官方原文核实：在 Landlock 规则集中不处理 `REFER` 时，跨目录的目录重挂载/reparent（linking/renaming between different directories）**默认被禁止**（ABI v1 起即如此），`REFER` 权限位的作用是为了**显式受控地允许**特定目录间重挂载，而非不加就放开 | **排除漏洞假设（方向恰好相反）**：不加 `REFER` 反而更严格（禁跨目录改名/硬链接），Luma 此处正确 |
| 5 | “`LandlockPathBeneathAttr` 用了 `#[repr(C, packed)]`（12 字节）而非内核 16 字节对齐结构体，导致所有 `landlock_add_rule` 失败、文件沙箱形同虚设” | 内核 `landlock_add_rule` 读取固定大小结构体，`u64 allowed_access` 偏移 0 与 `s32 parent_fd` 偏移 8 在两种排布下位置完全一致，末尾多读的 4 字节属于匿名尾部填充（非命名字段，内核不校验）。且首轮基线 `cargo test` **54 个测试 53 通过**（唯一失败的是 `uring` 测试 `P2-09`），`sandbox.rs:429` 的 Landlock 沙箱拦截单测确实通过；本机直接测 Landlock 子进程也确认未授权文件 `EACCES` | **排除“沙箱文件规则失效”**。仅保留“建议去掉 `packed` 改用标准 `#[repr(C)]` 对齐”的代码整洁建议（附在 `LNX-16`） |
| 6 | “有 3 处 `Command::new(\"ffmpeg\")` 没接 Landlock 沙箱，属于生产解析链沙箱漏挂” | 对 `hub/src/scanner/mod.rs` 与 `imgdecode.rs` 写脚本按大括号配对深度追踪 `#[cfg(test)] mod tests` 范围：`mod.rs:3192`、`mod.rs:3456`、`imgdecode.rs:578` 三处**全部位于 `#[cfg(test)]` 单元测试函数内部**；生产代码中的 11 处 `TokioCommand` `ffmpeg`/`ffprobe` 启动点全部紧跟 `configure_ffmpeg_landlock` | **排除生产漏挂**（把单测生成测试视频的普通调用误判成了生产解析） |
| 7 | “Hub 并发启动无单实例保护，第一轮测试观测到‘12/12 双进程同时存活运行’的脑裂现象” | 追查第一次测试脚本发现**脚本自身 bug**：父进程把 `'X'` 写进了管道 `pw`，但子进程 `preexec_fn` 里写的是 `os.read(0, 1)`（从子进程的 `stdin` 管道读阻塞），两个子进程全都卡在 `execv` 之前，从未变成 `luma-hub`！修正脚本后干净重测：**顺序启动**第 2 个进程立即 `rc=1` 退出并打印 `luma-hub is already running on .../h.sock`，第 1 个进程继续正常响应 `hub.ping`；**16 轮自然并发启动 0 次复现双活** | **撤回“并发双活已复现”的错误结论**。仅把 `api/mod.rs` 非原子的 `connect → remove_file → bind` 小窗口与退出时清理列为理论加固建议，不占缺陷编号 |
| 8 | “代理绕过测试里设置 `NO_PROXY` 后代理仍收到 1 次请求，说明 `NO_PROXY` 不生效” | 检查脚本发现 `NO_PROXY` 里写的 IP 尾号是 `.123.45`，而请求 URL 的 IP 尾号是 `.123.46`（两个不同 IP，`NO_PROXY` 当然不会匹配 `.46`）——**测试输入笔误** | **作废该轮控制组数据**。修正 IP 后干净重跑：无 `NO_PROXY` 时代理命中 1 次（Basic Auth 完整匹配），加匹配 `NO_PROXY` 后命中 **0 次**（`LNX-06`） |
| 9 | “D-Bus MPRIS `gdbus introspect` 全部返回 `rc=1`，说明两个实例都没注册 MPRIS 对象” | 脚本给 `gdbus introspect` 传了 **`gdbus introspect` 不支持的 `--timeout 2` 命令行参数**，导致 `gdbus` 本身因用法错误退出（`rc=1`），根本没执行 D-Bus 调用 | **作废该轮 introspect 结果**。改用合法参数重跑后拿到干净的正反对照（实例 1 有对象，实例 2 `UnknownObject`，杀实例 1 后名字消失，见 `LNX-17`） |
| 10 | “`luma-cinema` 跑起来 stderr 是 0 字节，所以 Qt 日志打印次数是 0 / 没有刷屏问题” | 排查发现 Luma 安装了自定义 Qt 消息处理器，把 Qt 日志写进应用自己的日志文件/内部通道而非直接写 stderr，故普通 `subprocess stderr=PIPE` 收不到。改用 **`LD_PRELOAD` 消息捕获库（`msg_capture.so`）** 钩住 Qt 消息函数后，在真实播放 24fps 视频时抓到精确刷屏量 | **修正观测手段后确认问题真实存在**（10 秒 240 行，240/240 同一行，`LNX-18`） |
| 11 | 早期 SoXR 测试在 libmpv 中用 Python `ctypes` 手写 `MpVEvent` 结构体读事件：一次 `rc=1` 未捕获、一次子进程崩溃零输出；另一次把只有 **1 秒** 时长的 `sine.wav` 播 4 秒后去查 `audio-codec`，拿到 `null` 误以为“根本没播放” | ① 手写 `MpVEvent` 把字段类型/对齐写错（`int` 写成 8 字节导致结构体偏移错位段错误）且 Python ctypes 字符串类型少了 `ctypes.` 前缀抛 `NameError`；② 1 秒音频在睡 4 秒时早已播完进入 `idle`（`core-idle=yes`），`audio-codec` 自然清空为 null；③ libmpv 默认把日志发进事件队列而不写 stderr | **全部作废这几轮失败脚本**。改为用系统 `mpv/client.h` 编写 **`gcc -lmpv` 原生 C 程序**、播放 12 秒 MP4 并监听 `mpv_wait_event` 日志事件重测，得到 `LNX-04`/`LNX-15` 的确定性结论 |
| 12 | “Debian / Ubuntu 官方源没有启用 SoXR（`libsoxr`），所以 SoXR 在这些发行版上无论如何都不能用” | 解析官方 `Packages.xz` 发现 `libswresample4`（Debian 12 / Ubuntu 24.04）、`libswresample5`（Debian 13）、`libswresample6`（Ubuntu 26.04）的 `Depends:` **均明确包含 `libsoxr0 (>= 0.1.0)`**（此前误查了 `libmpv` 的直接 `Depends`，而 SoXR 是 FFmpeg `libswresample` 链接的，不在 libmpv 直接依赖里） | **排除缺 `libsoxr` 假设**。SoXR 引擎在各官方发行版均存在，问题根因 100% 是 Luma 自己的冒号分隔符（`LNX-04`） |
| 13 | “`sofalizer` 在所有 Linux 发行版都不可用” 或反向的 “`sofalizer` 到处都有” | 用 `avfilter_get_by_name` 对本机 `libavfilter.so.12`（FFmpeg 9.1）实测返回 false（`No such filter: 'sofalizer'`），证明**本机 CachyOS FFmpeg 9.1 确实没编 `--enable-libmysofa`**；同时解析 Debian 12/13 与 Ubuntu 22.04/24.04 官方 `libavfilter*` `Depends:` 均含 `libmysofa` 与 `libbs2b`——即 Debian/Ubuntu 官方 FFmpeg 有 `sofalizer` | **双向纠偏**：不报“全发行版不可用”，只报真实成立的机制问题——Luma 对可选 FFmpeg 滤镜不做存在性检查，一旦遇到未编译该滤镜的构建（如本机 CachyOS 包）即触发 `af` 初始化失败静默摘除音轨（`LNX-15`） |
| 14 | 第一轮把 MP4 字节直接写进扩展名为 `.iso` 的文件当“蓝光 ISO”测试，报告播放失败 | 运行 `file` 命令识别该样本得到 `ISO Media, MP4 Base Media v1`（MP4 视频容器，根本不是 ISO9660 光盘镜像；因本机缺 `xorriso`，脚本回退逻辑直接写了 MP4） | **样本作废**。重新用 Python 按 ISO9660 ECMA-119 规范构造了经 `file` 验证为合法 `ISO 9660 CD-ROM filesystem data` 的真实镜像测试（`LNX-20` 仅据此说明“普通数据 ISO 与 `application/x-cd-image` 关联不符”，**不据此声称蓝光 UDF ISO 不能播**） |
| 15 | “`main.cpp:319–326` 无条件往 `QQuickGraphicsConfiguration` 里塞 `VK_EXT_external_memory_dma_buf` 等扩展名，若物理设备不支持会导致 `vkCreateDevice` 崩溃” | 拉取 Qt 官方 `qtbase` `src/gui/rhi/qrhivulkan.cpp`（`v6.8.2` tag）源码核查 `requestedDeviceExtensions` 循环：Qt 先 `if (devExts.contains(ext))` 检查设备支持列表，不支持则只 `qWarning("Device extension %s ... is not supported")` 并跳过；Qt 头注释亦写明 `Unsupported extensions are ignored gracefully` | **排除“不支持的扩展会导致 `vkCreateDevice` 失败”**。`setGraphicsConfiguration` 相关的真实问题仅保留“调用时机晚于 `loadFromModule` 中 `show()`”的契约时序脆弱点（`LNX-19`，P3） |
| 16 | “`buildH273ColorUserData` 返回的 `user-data` 字符串含逗号，会被 mpv `--vf` 解析器当成多个滤镜拆分” | 直接读取 `MpvPlayerController.cpp:2117` 附近实现：返回值拼接格式为 `m/p/t/r`（**正斜杠 `/` 分隔**数字），不含逗号；实测 mpv 接受该参数串 | **排除逗号拆分假设** |
| 17 | “开启默认的‘保留 ASS 特效原样’（`sub-ass-override=no`）后，Luma 的字幕颜色/描边/底色不作用于 ASS 字幕，属于功能失效” | 查看 `TrackDrawer.qml:233–243` UI 文案，第 243 行明确向用户写着：**`"开启时保留 ASS 彩色特效，以下样式仅对 SRT / 纯文本字幕生效"`**；用 `--vo=image` 渲染 ASS PNG 也证实 ASS 脚本原样式完整保留（对照图 `v2_luma_ass_preserve_default`） | **排除为“有意设计且文案如实说明”**。ASS 默认保留原样式不是 bug；真正成立的字幕问题只有 SRT 的“背景框透明度”未配 `sub-border-style=background-box`（已单独编为 P3 问题 **`LNX-21`**，不与本排除项混淆） |
| 18 | “`buildMpvSpdifOption()` 返回 `ac3,eac3,dts,dts-hd,truehd,dsd` 含有不在手册列表中的 `dsd`，传给 mpv 会直接报错退出” | mpv 官方 `options.rst` v0.41 中 `--audio-spdif` 合法说明列表为 `ac3, dts, dts-hd, eac3, truehd`（无 `dsd`），但实测 libmpv `mpv_set_property_string("audio-spdif", "ac3,...,dsd")` **返回 `0`（成功保存字符串）**，并非设置期拒绝 | **不作为已证实崩溃上报**。注明手册范围差异，待有真实 DSD 透传接收设备环境验证开流行为再定级 |
| 19 | “`WaylandNativeBridge` 析构调用 `org_kde_kwin_blur_manager_destroy` 会发送未定义的协议请求导致 Wayland 错误” | 读取 Debian/Ubuntu 官方 `blur.xml`：`org_kde_kwin_blur_manager` 确实没有 `destroy` request；但 `wayland-scanner` 对没有 destructor request 的接口生成的 `_destroy()` 函数内部只调用 `wl_proxy_destroy()`（纯客户端本地释放代理对象），不会向服务端 marshal 请求 | **排除**。同时核实 `org_kde_kwin_blur_release` 对应 XML `<request name="release" type="destructor">`，使用也正确 |
| 20 | “`HwDecRouter` 把 VP9 也归入 `isModernVkCodec`，所以只要 GPU 支持任意一种 Vulkan Video 就会把不支持的 VP9 塞进 `vulkan` 解码” | 追踪 `MpvPlayerController.cpp:638`、`:1142`、`:1817` 三个调用点：传给 `HwDecRouter` 的参数 `supportsVulkanVideo` / `vkVideo` **在传入之前就已经是 `m_vulkan->supportsVulkanVideoCodec(codec)`（按当前视频编码格式查对应的 `m_supportsVkH265`/`m_supportsVkAv1`/`m_supportsVkVp9` 布尔值）**，并非笼统的全局 `supportsVulkanVideo` | **排除“不分 codec 盲传全局布尔值”**。剩余可改进点仅为未用 `vkGetPhysicalDeviceVideoCapabilitiesKHR` 查具体 bit-depth/profile（记入 §12.4 说明） |
| 21 | “`MESA_GL_VERSION_OVERRIDE=3.0` 下 Luma 能正常出图，所以 Luma 兼容所有只有 OpenGL 3.0 的老显卡” 或反向的 “Direct HDR 在 offscreen `M4` 探针连上了，说明无 GPU 也能跑 Direct HDR” | ① `MESA_GL_VERSION_OVERRIDE` 只是让 llvmpipe 上报较低的版本字符串，llvmpipe 内部仍是支持 GL 4.5 的软件实现，不能等同于真实硬件只有 GL 3.0 功能集；② `M4` 使用 `QT_QPA_PLATFORM=offscreen`，不创建真实交换链呈现目标，且探针只测到了 `loadMedia` 状态，未证明物理 Direct HDR 可呈现 | **双向不作过度外推**：所有真机老 GPU 与物理 HDR 呈现结论均如实列入 §13.3 `[环境受限未实测]` 清单 |

### 13.2 已验证的 Linux / 跨平台工程优点（修复上述问题时请勿误伤）

1. **外部 mpv 启动的隔离与凭据安全设计出色**（`DirectHdrLauncher.cpp`）：
   - 强制 `--no-config`（`:220`）隔离用户的 `~/.config/mpv/mpv.conf` 与外部脚本。这不是多余的洁癖——本机用户 `~/.config/mpv/mpv.conf` 第 9 行恰好残留了旧 GPU 的 `vulkan-device='NVIDIA GeForce RTX 4060 Laptop GPU'`，不带 `--no-config` 跑本机 mpv 实测立即报 `setting option vulkan-device=... failed` 和 `Failed to enumerate Vulkan devices`，`--no-config` 完全挡住了这类用户本地配置污染。
   - `findWorkingMpvBinary()`（`:148–153`）**优先探测绝对路径 `/usr/bin/mpv`、`/bin/mpv`** 而非盲目依赖 `PATH` 第一个 `mpv`。本机 `/usr/local/bin/mpv` 是一个无包管理归属（`pacman -Qo` 确认无包拥有）的历史自编译残留二进制，`ldd` 实测缺失 `libplacebo.so.360`、`libsndio.so.7`、`libdisplay-info.so.3`、`libjxl.so.0.12`、`libjxl_threads.so.0.12`、`libx265.so.217` 共 6 类动态库（放到 shell 里敲 `mpv` 若 `/usr/local/bin` 在前会直接 ELF 加载失败），Luma 优先走 `/usr/bin/mpv` 恰好避开了它。
   - HTTP 认证头通过原子写入 **`0600` 私有临时 include 配置文件**（`writePrivateFile0600` `:117–135`、`:324–337`）传递，避免放在命令行 `argv` 里被 `ps` 看到；同时对 URL 中的 `user:pass@` 做主动剥离（`:410–418`）。
2. **Wayland 协议同步与资源生命周期基本功扎实**（`WaylandNativeBridge.cpp`）：
   - 绑定了 `ext_background_effect_manager_v1` 后**主动执行第二次 `wl_display_roundtrip`（`:130–133`）等待异步 `capabilities` 事件到达**后再读取 `bgEffectSupportsBlur` 决定 `m_nativeBlurAvailable`——很多自写 Wayland 客户端程序漏掉第二次 roundtrip 导致首启误判模糊不支持，这里做对了。
   - `setVideoPlaybackActive`（`:158–195`）对 `idleInhibitor` 的创建/销毁判断幂等（`playing && !m_impl->idleInhibitor` 才创建、`!playing && m_impl->idleInhibitor` 才销毁并置空），停止时把 `content_type` 重置回 `WP_CONTENT_TYPE_V1_TYPE_NONE`；`setBlurRegions` 正确管理 `wl_region` 临时对象与 NULL 清除语义；支持标准 `ext-background-effect` 与 KWin 旧协议双路径。
   - `MprisService` 的 D-Bus `Inhibit`/`UnInhibit` 状态机有 in-flight 去重与“飞行途中收到暂停立即释放 cookie”逻辑（`MprisService.cpp:279–307`），不泄漏抑制计数（且 D-Bus 连接断开时服务端自动释放调用方的 inhibit 也是 freedesktop 规范保障的安全兜底）。
3. **Landlock 文件沙箱的核心边界与调用覆盖真实有效**（`hub/src/sandbox.rs`）：
   - 生产全部 11 处 `ffmpeg`/`ffprobe` 启动点均接入沙箱（无一遗漏）；`PR_SET_NO_NEW_PRIVS` 已设置；只给特定媒体文件与必要输出目录授权，并对 `write_dirs` 做 `canonicalize` 软链接解析、`is_broad_home_or_root` 拒绝整目录 `$HOME` 写入；`TRUNCATE` 权限位严格按 ABI≥3 条件添加（老内核不会因此 `EINVAL`）。
   - 实测沙箱内子进程读取授权媒体正常（读出 57 字节），读取未授权 `$HOME` 文件及沙箱外其他进程 `environ` **均被 `EACCES (errno=13)` 拦截**。
4. **Keyring 传输通道与超时纪律好**（`hub/src/keyring.rs`）：
   - 密码**通过 stdin 写入 `secret-tool` 而非命令行参数 argv**（避免 `ps` 泄露，`:83–102`）；使用有界轮询等待 `try_wait` + 超时 `kill()` 并 `wait()` 回收僵尸进程（`:56–75`），不卡死 Tokio worker；内存缓存有锁保护；数据库文件权限为 `0600`；`sources.list` 对外只暴露 `hasSecret` 布尔值而不把密码读出来发给前端（防凭据外泄到 UI/IPC 抓包，值得肯定）。
5. **GUI 单实例锁比 Hub 的处理更严谨**（`SingleInstanceGuard.cpp`）：
   - 先获取 `flock(LOCK_EX | LOCK_NB)` 排他锁，拿到锁之后才清理陈旧 socket 文件（`:115–134` 注释明确写出“消除 TOCTOU 竞态”），socket 权限设为 `UserAccessOption`（0600）；转发给主实例时等待 ACK（`"ok":true`）才退出，若 ACK 超时说明主实例卡死/已死则返回 `false` 走本地启动而不是把文件打开请求静默吞掉（`:95` 注释清晰）。修复 Hub 的 socket 竞争时可以直接照搬 `SingleInstanceGuard` 这套 `flock` 范式。
6. **libmpv 渲染线程模型与 `ADVANCED_CONTROL` 的克制非常专业**：
   - `MpvVideoItem.cpp:343–347` 明确保持 `MPV_RENDER_PARAM_ADVANCED_CONTROL = 0` 并注释说明原因（开启 `ADVANCED_CONTROL=1` 会禁止在主线程同步调用 `mpv_get_property`/`mpv_set_property`，否则与渲染调度形成三线程死锁，注释记录曾 100% 在 MJPEG AVI 上复现）——与 libmpv `render.h` 官方 `ADVANCED_CONTROL` 警告逐字对应，团队显然真踩过并吃透了 libmpv 线程契约。
   - `synchronize()` 中连接 `QQuickWindow::frameSwapped` 并使用原子标志 `m_pendingSwapReport` 只在有新帧待报告时调用 `mpv_render_context_report_swap`（`:167–171`），没有无脑每帧 report；OpenGL RHI 路径在 llvmpipe 下实测稳定出帧（`M8`、`gl_matrix`）。
   - `VulkanTelemetry` 对 `DP4a` 没有只看扩展字符串，而是用 `VkPhysicalDeviceShaderIntegerDotProductFeatures` 实际查询 `shaderIntegerDotProduct` feature 位（`VulkanTelemetry.cpp:226–236`），这种“查 feature 位而非只看扩展名”的做法正是其他 Vulkan Video 探测应该效仿的模板。
7. **`.vpy` 补帧脚本具备自我保护与安全降级意识**：
   - `luma_rife_interp.vpy` 默认对 `>1080p`、高帧率（`>=48fps` 等）、PQ/HLG HDR（默认需显式环境变量开启才允许）、Dolby Vision IPTPQc2 / HDR10+ 动态元数据场景执行自动 `bypass`（`.vpy:8, 211–228`），防止在不支持的片源上补帧引入伪影或色彩断层；`user-data` 传色彩元数据用 `/` 分隔避开 mpv 逗号分隔冲突；所有 `LoadPlugin` 与推理调用均包裹 `try/except` 并在失败时降级原片直出而不是直接让播放器崩溃。缺的只是 UI 层把这些 `bypass` 状态如实展示出来（见 `LNX-10` 修复建议）。

### 13.3 受硬件 / 权限 / 环境限制未实测的项（诚实声明：以下均未纳入“已动态复现”证据，不伪造结论）

本审计沙箱所在物理/虚拟宿主当前**无可用物理 GPU 设备**（无 `/dev/dri` 渲染节点、无可用 `/dev/nvidia*` 设备；`/usr/share/vulkan/icd.d/` 虽安装了 `intel_icd.json`、`intel_hasvk_icd.json`、`nvidia_icd.json`，但运行时无法创建物理 Vulkan GPU；系统残留 `libcuda.so.620.85.02` 与 NVIDIA 配置文件属历史环境遗留），因此以下事项只做源码与官方规格推演，**必须在对应真机上实测验收**：

| 未实测领域 | 为什么本环境不能测 | 源码推演结论与置信度 | 建议真机验证方法 |
|---|---|---|---|
| **物理 GPU 上内嵌 Vulkan RHI 的 EGL/GL → Vulkan 外部内存互操作**（NVIDIA 闭源、AMD `RADV`、Intel `ANV` / `intel_hasvk`） | 无物理 GPU 与 `/dev/dri` 节点；`M1/M7` 默认 Vulkan 在无物理设备时按 `P0-02` SIGABRT；`M4` offscreen 平台不代表真实 Vulkan 呈现 | 内嵌 Vulkan 模式实际上是用独立 EGL/GL 上下文渲染 `RGBA16F` FBO 再导入 Qt `VkImage`（`MpvVideoItem.cpp:329–390`）。依赖驱动支持 `dma-buf`/`opaque-fd` 跨 API 导出导入与 DRM modifier 协商；老驱动（`intel_hasvk` 等）或跨双显卡设备失败概率存在（`LNX-14`、`LNX-19`），但具体回退是否丝滑未知 | 在 NVIDIA（RTX 3060/4060/4090 等不同驱动分支）、AMD（RDNA2/RDNA3 RADV 与 AMDVLK 对照）、Intel（Tiger Lake / Arc `ANV` 及 Haswell `hasvk` 对照）真机上启动默认配置，观察 `MpvVideoItem` 是否进入 `m_isVulkan`、抓 `VK_EXT_external_memory_dma_buf` 导入返回值与画面帧率/撕裂情况 |
| **NVDEC / VA-API / Vulkan Video 实际硬解画质与性能** | 无硬件解码单元与视频输出管线；当前 OpenGL 回退又被代码强制 `hwdec=no` | `HwDecRouter` 按 `isNvidia` 与 `supportsVulkanVideoCodec` 生成字符串逻辑已核实（代码层面无语法错误）；实际硬解是否开启取决于 mpv/libva/驱动 profile | 在各 GPU 真机上播放 4K H.264 / HEVC Main10 / AV1 10-bit 片源，查看 mpv `hwdec-current`（非 `"no"`）与 `video-format`/`hwdec` 日志，测 GPU Video Engine 占用（NVIDIA `nvidia-smi dmon` 的 `dec` 列、Intel `intel_gpu_top`、AMD `radeontop`/amdgpu fdinfo） |
| **NVIDIA Vulkan Video（`hwdec=vulkan`）在 mpv 0.41 与 0.42 的差异表现** | 无 NVIDIA GPU | 已从 `vd_lavc.c` 源码证实 `auto-safe` 白名单与顺序在 0.41/0.42 不同（`LNX-12`），但不同显卡驱动下 `vulkan` 实际解码成功率与画质伪影需真机测 | 在 mpv 0.41 与 0.42 两个容器/系统下分别用 NVIDIA 卡测 `--hwdec=vulkan` 与 Luma 的 `"vaapi,auto-safe"`/`"nvdec,auto-safe"` 回退耗时与 `hwdec-current` |
| **HDR 显示器真实直通亮度 / 色域 / `target-colorspace-hint` 效果、X11/XWayland HDR** | 无支持 HDR10/杜比视界的物理显示器与实验室亮度计/校色仪 | 源码证实 `target-colorspace-hint` 在 `x11vk` 下按 mpv 手册不受支持（`LNX` §12.2/12.3 已记录）；KWin 色彩管理配置读取逻辑已闭环（`LNX-13`） | 在 KWin 6.8（Wayland HDR 开启 + ICC 配置文件）与 GNOME 50（开启 HDR）下分别测内嵌和 Direct HDR 的 EOTF/色域映射（截图色值 + 仪表读数），并在 X11 下确认 UI 是否应禁用或提示 Direct HDR 色彩限制 |
| **真实蓝光 UDF+BDMV ISO（含非加密结构与商业 AACS 加密）播放** | 未构造含完整 `BDMV/PLAYLIST`/`STREAM` 与 UDF 2.50/2.60 文件系统的镜像，也没有商业加密碟片与合法解密密钥文件 | 已证实 Debian/Ubuntu 官方 `libmpv` 依赖 `libbluray2/3`（后者依赖 `libudfread`），mpv 打开 `.iso` 时也会尝试 `udfread` 探测；普通 ISO9660 失败属预期。商业 AACS 还需 `libaacs` 与 `KEYDB.cfg` | 用 `mkisofs`/`genisoimage -udf -udf-version 2.50`（或 `xorriso -as mkisofs -udf`）将真实非加密蓝光测试 `BDMV` 目录打包成 `.iso`，在 Arch 与 Ubuntu 24.04 上测试直接 `loadMedia` 是否走 `bdmv` demuxer 识别正片播放列表 |
| **HDMI eARC/光纤音频直通 `audio-spdif`（含 `dsd` 值）与多声道音响重锁现象** | 测试沙箱无物理声卡输出到功放/音响设备，测试全程静音 | `audio-swresample-o` 冒号 bug 与 `loudnorm` 192kHz 已由 libmpv 事件日志铁证确认（不依赖扬声器）；`dsd` 值在设置期返回 `rc=0`，真实开流效果未知 | 在 HDMI 接 AV 功放环境开 `passthroughEnabled` 播放 TrueHD / DTS-HD MA / DSD 音轨，用 `mpv` 日志 `AO: [pipewire]` 格式（IEC958/spdif 封装或 pcm）与功放面板指示灯核对 |
| **GNOME 51（未正式发布稳定版或刚发布）/ 其他 Wayland 合成器（Sway、Hyprland、river、labwc）实机协议广播与窗口模糊效果** | 本机桌面会话为 KWin 6.8.4，未在 Sway/Hyprland/GNOME 51 下启动嵌套会话测试模糊渲染 | 协议绑定与全局存在性判断代码已核实安全（`wl_display_roundtrip` 探测，不在则显示不可用） | 在各合成器实机运行 `wayland-info` 对照 Luma 设置页显示的“休眠抑制 / 视频内容标记 / 合成器背景模糊”三项是否与广播全局及 `capabilities` 完全一致 |
| **AACS/老旧显卡（老 Intel HD、AMD GCN、NVIDIA Maxwell）真机 GL/OpenGL 回退能力** | 无对应年代实体 GPU；`MESA_GL_VERSION_OVERRIDE` 仅改 llvmpipe 报告版本号 | OpenGL RHI 管线在现代 Mesa llvmpipe 正常（M8、`gl_matrix` 已证）；真实老硬件受 GL 扩展集与驱动 Bug 限制未知 | 在实体老显卡机器上用 `LUMA_RHI_BACKEND=opengl` 启动，跑 `glxinfo -B` 对照渲染器与 GL 版本并测试 10 分钟连续播放 |

### 13.4 分阶段 Linux 兼容性修复路线图与量化验收门禁

将本轮 21 项 `LNX` 问题与首轮 32 项通用问题放在同一张工程排期图上，按“投入小止血大 → 跨桌面构建基线 → 深水区图形与沙箱架构”推进（详细首轮项编号含义见第 2–5 节）：

#### 第一阶段（第 1 周，纯代码小改动、高收益止血：优先消灭“完全不能播 / 无声 / 凭据泄露 / 黑屏”）

| 优先级顺序 | 覆盖问题 | 关键改动要点 | 必须通过的量化门禁（CI 自动化） |
|---|---|---|---|
| 1 | **`LNX-04`**（SoXR 冒号）+ **`LNX-15`**（`loudnorm` 192k / `af` 链脆弱） | `audio-swresample-o` 改逗号分隔 `"resampler=soxr,precision=28"`；`loudnorm` 后串 `aresample` 降回目标采样率；`af` 链加入可选滤镜存在性检查与失败自动清空 `af` 恢复声音兜底 | C/集成测试：开启 SoXR 强制 48kHz 输出与多声道混音时 `aid != "no"`、`audio-params` 非空且日志零 `swresample failed`；开启 `loudnorm` 后输出 AO 采样率为目标值（如 48000 而非 192000）；模拟 `sofalizer` 缺失时仍保持 `aid != "no"` |
| 2 | **`LNX-03`**（Direct HDR mpv 版本断点） | ① 短期止血：把不支持的 CLI 参数改为版本门控裁剪（或移入启动后 IPC `set_property` 非致命设置）；`--target-colorspace-hint` 不传非法 `auto` 给 0.35–0.39；0.42 以下 `sub-hdr-peak` 不用 `auto`。<br>② 失败闭环：外部 mpv 异常退出且未成功建立播放时自动 `loadMedia` 回退内嵌；未确认 IPC 连接前不提前向外广播 `activeChanged(true)` 成功态 | 在含 mpv **0.35.1 / 0.37.0 / 0.40.0 / 0.41.0 / 0.42.0** 五种真实二进制的容器矩阵中跑 Direct HDR 启动冒烟：成功率 **≥4/5 直接外部播放成功，剩余 1 种也必须 100% 自动回退内嵌正常出帧**（绝不允许 `pos=0` 或无画面卡死）；`processError` 后内嵌回退触发率 100% |
| 3 | **`LNX-06`**（代理截获内网凭据）+ **`LNX-07`**（Keyring 静默明文落库） | WebDAV/私网 VFS 客户端对 RFC1918/loopback/link-local/`.local` 强制 `.no_proxy()`（或自动注入私网绕过策略）；keyring `store()` 失败默认拒绝明文落盘并返回明确错误码，改为直接 D-Bus `org.freedesktop.secrets`（或至少先检 `secret-tool` 可用性并在 UI 暴露 `secretStorage` 类型） | 抓包代理测试中私网 WebDAV 目标代理命中次数 **= 0**；在 PATH 无 `secret-tool` 环境下 `sources.add` 带密码后，SQLite 中明文密码出现次数 **= 0**（`SELECT secret FROM remote_sources` 不含输入原文） |
| 4 | **`LNX-08`**（休眠抑制非 KDE 失效）+ **`LNX-05`**（软件场景图假播放死锁） | D-Bus 优先标准 `/org/freedesktop/ScreenSaver`，按桌面/回退探测兼容旧 KDE `/ScreenSaver` 与 XFCE `org.xfce.ScreenSaver`（失败打印 warning）；CMake 把 `idle-inhibit` 从 `AND` 连坐中拆出独立编译；`main.cpp` 识别 `software` 后端请求，自动切到兼容 `QQuickRhiItem` 的 llvmpipe OpenGL（清掉冲突的 `QT_QUICK_BACKEND=software`）或明确报错；`m_renderContextReady` 延迟加载加 5s 超时错误上报 | 私有 D-Bus 模拟 GNOME（仅标准路径）与 XFCE（仅 `/org/xfce/ScreenSaver`）测试中，播放均能取得非 0 inhibit cookie、暂停后释放；`QSG_RHI_BACKEND=software` 在 `P0-02` 修复配合下无 SIGABRT（`rc != -6`）；`QT_QUICK_BACKEND=software` 下 10s 内不出现 `hasMedia=true && pos==0 && lastError==""` 悬挂 |

#### 第二阶段（第 2–3 周，跨发行版构建/分发基线与补帧/沙箱真相）

| 覆盖问题 | 关键改动要点 | 量化门禁 |
|---|---|---|
| **`LNX-01` / `LNX-02`**（Qt/GLIBC/mpv 基线、VapourSynth 强绑）+ **`LNX-20`**（README 与打包依赖） | 解除 `VapourSynth4.h REQUIRED` 与 `luma_nvof` 强绑为可选特性并改 `pkg_check_modules`；官方发布二进制改为在声明的最低支持发行版容器内构建（或按发行版分别出原生包 Flatpak/deb/rpm/AUR）；README 写明按发行版的完整依赖包清单与最低 mpv/Qt 版本 | 在没有 `vapoursynth` 头的 Debian 13 / Ubuntu 26.04 容器中（Qt/mpv 其余依赖齐备）`cmake` 配置与主程序编译 **100% 成功**；在 Ubuntu 24.04（或声明的最低基线）容器中官方二进制 `ldd` 零缺失、零 `version ... not found` 且正常启动 |
| **`LNX-09`**（模糊 0 调用与 `AND` 门控、硬编码路径）+ **`LNX-10` / `LNX-11`**（补帧探测真假与 NVOF 路径断链） | `idle-inhibit`、`content-type`、模糊各自独立 CMake 宏并用 `pkg-config wayland-protocols` 找 datadir；生产接入真实的毛玻璃模糊区域调用（或将状态文案改为诚实的“协议支持但未启用”）；补帧可用性改为子进程 `vspipe` 真实探测命名空间与 mpv 的 `vapoursynth` 滤镜支持；NVOF 库路径由 C++ 统一解析并通过 `LUMA_NVOF_PLUGIN` 环境变量显式传给 `.vpy` | CachyOS 实测 `mvtoolsAvailable` 由 false 变为 **true**（因 `mv` 插件确实可用）；无 mpv `vapoursynth` 滤镜环境下补帧项全部显示不可用；分别在 `~/.local` 模拟前缀与 Debian multiarch 模拟目录 `cmake --install` 后，C++ 探测与 `.vpy` 找到**同一个 `.so` 绝对路径**（即便 `/usr/local` 放干扰旧库也不串）；KWin 开启模糊与设置页状态一致 |
| **`LNX-07` 沙箱部分 / `LNX-16`**（Landlock 网络与静默放行）+ **`LNX-12`**（`mpv.pc` 门控与 `hwdec` 状态机） | 统一 `computeEffectiveHwdec` 单一函数合成硬解字符串（补帧开启强制 `-copy` 并兼容 `auto-copy-safe`）；Hub 本地媒体任务在 ABI≥4/6 内核加上网络/abstract socket scope 限制；`pre_exec` syscall 失败返回 `Err` 或显式记录未生效告警（严禁静默裸跑仍报 `enabled`） | `(硬解开关 × 补帧开关 × 后端 × 厂商)` 64 种切换顺序最终 `hwdec` 字符串 100% 一致；人为注入 `landlock_restrict_self` EPERM 时自检状态明确显示未生效并记录 warning，日志不再无条件报纯绿 `enabled` |
| **`LNX-13` / `LNX-14` / `LNX-17` / `LNX-18` / `LNX-21`（字幕背景框）** | `compositorManagesColor` 去除 `WAYLAND_DISPLAY` 误判与跨桌面 KWin 文件串台，补 colord 查询；OpenGL 回退不强关 VA-API 或如实显示原因、UI 对 AMD/Intel 去 `NVDEC` 硬编码；MPRIS 每实例先 `registerObject` 再注册带实例后缀的总线名；`initialize()` 中日志与 `post` 按 `backendKind` 去重；字幕背景框选项按需配 `--sub-border-style=background-box`（并说明对 ASS 的边界） | 桌面菜单 `--new-instance` 开 2 窗后总线上有 2 个可控 MPRIS 名字，杀 1 后另 1 个 `PlaybackStatus` 调用成功率 100%；60fps 播放 60s RHI backend 日志 **≤3 行**（原来 3600 行）；背景框 35% 档渲染 PNG 中字幕外侧背景矩形像素覆盖率 **>0**（与现版本纯阴影形态区分） |

#### 第三阶段（第 4 周起，深水区架构与长期防线：物理 GPU 全矩阵与自动化防线）

- 对齐 Qt 场景图真实 `VkPhysicalDevice`（`QSGRendererInterface::getResource(win, "vk_physical_device")`）与硬解/`VulkanTelemetry` 探测设备（消除 Optimus 双显卡错配）；用 `vkGetPhysicalDeviceVideoCapabilitiesKHR` 查询真实支持的 codec profile/bit-depth 完善 `supportsVulkanVideoCodec`；解决首轮 `P0-02`（默认强制 Vulkan 无硬件崩溃），把默认策略改为“优先尝试 Vulkan，创建失败或无外部内存能力时**自动无崩溃回退 OpenGL RHI（并保留 VA-API/合适硬解）**”，而不是靠用户手设环境变量。
- 建立**持续集成的 Linux 生态矩阵流水线**（GitHub Actions / 自建 runner 容器矩阵）：
  - 构建矩阵：至少覆盖 **Ubuntu 24.04、Ubuntu 26.04、Debian 12、Debian 13、Fedora 43/最新版、Arch（滚动）** 的官方源构建配置（验证 CMake 门控可配置、文档依赖清单与包名一一对应）；
  - 运行时冒烟矩阵：基于 Xvfb + llvmpipe OpenGL 回退跑 E2E 播放冒烟（摆脱默认 Vulkan 崩溃对 CI 的阻塞，见首轮 `P2-10`），并把本轮 C libmpv 音频链探针（SoXR/loudnorm/滤镜缺失容错）、D-Bus MPRIS 多实例测试、私有 D-Bus ScreenSaver 模拟测试纳入 `ctest` / CI 必过项；
  - 物理 GPU 实机周测（self-hosted runner）：至少一台 NVIDIA（NVDEC/Vulkan Video 对照）、一台 AMD（VA-API RADV）、一台 Intel（`iHD` VA-API，含 AV1 non-free 驱动检查），定期跑 `hwdec-current` 与 HDR 直出冒烟。

---

## 14. 本轮 Linux 专项可复现测试脚本与证据资产索引

> 与第 10 节相同，所有测试脚本与中间结果均位于 `/tmp/luma-audit/` 下，**未进入仓库**，也不包含任何业务源码改动。运行脚本时请使用系统 Python `/usr/bin/python3`（避免当前 WorkBuddy 运行时自带 Python 3.13 找不到系统 `vapoursynth` / GI 等绑定——这也是本轮踩过并规避的环境坑）。

### 14.1 动态验证脚本与 C 程序（均位于 `/tmp/luma-audit/`）

| 脚本 / 程序绝对路径 | 验证内容与对应 LNX 编号 | 重跑方式 |
|---|---|---|
| `/tmp/luma-audit/platform_matrix_clean.py` | M1–M11 平台与 RHI 后端矩阵（Wayland/Xvfb xcb、`opengl`/`software` 环境变量组合、`offscreen`/`minimal`、播放探针与 `blur` 手动调用验证）→ `LNX-05`、`LNX-09` | `/usr/bin/python3 /tmp/luma-audit/platform_matrix_clean.py`（自建 Xvfb 与独立 `XDG_RUNTIME_DIR`，自动清理进程组） |
| `/tmp/luma-audit/batch5_clean_fix.py` | 干净修正后的综合动态批：NVOF 前缀矩阵、MPRIS 双实例（合法 `gdbus` 参数）完整时间线、OpenGL `MESA_GL_VERSION_OVERRIDE` 4.3/3.3/3.0 矩阵、Hub 顺序/并发启动干净测试、代理无 `NO_PROXY` 与有 `NO_PROXY` 对照、字幕 `--vo=image` PNG 渲染 → `LNX-05`、`LNX-06`、`LNX-11`、`LNX-17` | `/usr/bin/python3 -u /tmp/luma-audit/batch5_clean_fix.py` |
| `/tmp/luma-audit/mpv_c_probe.c`（及已编译二进制 `/tmp/luma-audit/mpv_c_probe`） | **用系统 `libmpv.so.2` 头文件 `gcc -lmpv` 编译的原生 C 客户端**：`mpv_initialize` 后 `mpv_request_log_messages("v")` 并监听 `mpv_wait_event` 日志事件与 `FILE_LOADED`/`END_FILE` 事件，读回 `aid`/`audio-codec`/`audio-params`/`audio-out-params`/`time-pos`，实测 SoXR 冒号 vs 逗号、loudnorm 192kHz、sofalizer 缺失对音轨的影响 → `LNX-04`、`LNX-15` | 编译：`gcc -O2 -Wall /tmp/luma-audit/mpv_c_probe.c -o /tmp/mpv_c_probe -lmpv`；直接运行：`/tmp/luma-audit/mpv_c_probe pipewire "resampler=soxr:precision=28" 48000 none /tmp/luma-audit/dyn5_fix/soxr_test.mp4 no null`（也可由 `run_c_probe.py` 批量驱动） |
| `/tmp/luma-audit/run_c_probe.py` | 批量驱动 `/tmp/mpv_c_probe` 执行 7 组 SoXR / loudnorm / `sofalizer` 对照用例并保存 JSON | `python3 /tmp/luma-audit/run_c_probe.py` |
| `/tmp/luma-audit/last_verification.py` | 纯 Python ECMA-119 合法 ISO9660 镜像构造与 `file`/mpv 0.42 实测、`mpv.pc` client API 版本宏提取、真实 Luma GUI 开关 SoXR 播放对照、字幕 PNG 区域亮度均值统计 → `LNX-04`、`LNX-20` 及误报排除第 14 条 | `python3 /tmp/luma-audit/last_verification.py` |
| `/tmp/luma-audit/keyring_plaintext_poc2.py` | 隔离 Hub 下 `sources.add` WebDAV 凭据后读取 `library.db` 验证 keyring 失败时明文落库与 `sources.list` `hasSecret` 表现 → `LNX-07` | `/usr/bin/python3 /tmp/luma-audit/keyring_plaintext_poc2.py` |
| `/tmp/luma-audit/landlock_net_poc.py` | 在隔离子进程内按 Luma 相同规则安装 Landlock 沙箱后测试 TCP `connect` 外传数据是否被拦截（结果：未被拦截）→ `LNX-16` | `/usr/bin/python3 /tmp/luma-audit/landlock_net_poc.py` |
| `/tmp/luma-audit/proc_leak_clean.py` | 对照测试沙箱前后读取未授权 `$HOME` 秘密文件与其他进程 `/proc/<pid>/environ`（证明文件系统沙箱真实有效拦截）→ §13.2 优点验证 | `/usr/bin/python3 /tmp/luma-audit/proc_leak_clean.py` |
| `/tmp/luma-audit/verify_cap_blur.py` | 下载发行版官方 `wayland-protocols` `.deb`（1.45、1.47 等）解包 XML，`wayland-scanner` 生成头文件并 `gcc` 编译测试 `CAPABILITY_BLUR` 与 `set_blur_region`（证伪“1.45 缺 blur 宏”）→ 误报排除第 2 条、`LNX-09` | `python3 /tmp/luma-audit/verify_cap_blur.py` |
| `/tmp/luma-audit/wp_pool_truth2.py` | 从 Debian/Ubuntu `Packages.xz` 精确解析 `Filename` 下载 `wayland-protocols` 与 `plasma-wayland-protocols` `.deb`，解包核查 `ext-bg`/`content-type`/`idle-inhibit`/`blur.xml` 存在性与接口成员 | `python3 /tmp/luma-audit/wp_pool_truth2.py` |
| `/tmp/luma-audit/fetch_repology.py` | 抓取 Repology API 多项目跨发行版版本快照（`mpv`、`libplacebo`、`qt6-base`、`pipewire`、`wayland-protocols`、`plasma-wayland-protocols`、`mesa`） | `python3 /tmp/luma-audit/fetch_repology.py` |
| `/tmp/luma-audit/elf_syms.py` | 用 `nm -D --with-symbol-versions -u` 精确提取快照 ELF 中所有 Qt 符号次版本集合与 `GLIBC_2.39+` 导入符号（`Qt_6.12` 仅 `qt_version_tag`、glibc≥2.39 仅 `log10f@GLIBC_2.43`）→ `LNX-01` | `python3 /tmp/luma-audit/elf_syms.py` |
| `/tmp/luma-audit/poc_egl_crash.py` | EGL `eglQueryDevicesEXT` + `eglBindAPI` 循环独立测试（验证未发生猜测的 EGL 枚举崩溃，证伪相关疑点） | `/usr/bin/python3 /tmp/luma-audit/poc_egl_crash.py` |

### 14.2 机器可读结果 JSON 与关键日志

| 文件绝对路径 | 关键内容摘要 |
|---|---|
| `/tmp/luma-audit/platform_matrix_results.json` | M1–M11 各用例环境变量、平台、存活/退出码、`video_probe`（M8/M8b 正常出帧，M10 `hasMedia:true/pos:0/dur:0/lastError:""`）、Wayland wire `ext_background_effect_manager_v1` 报文与手动 `blur_calls` 返回值 |
| `/tmp/luma-audit/dyn5_fix/results.json` | `nvof_prefix_matrix_clean`（`~/.local` 前缀 `cpp_probe_hit:true` 但 `vpy_return:""`；multiarch 双 false）、`mpris`（`:1.0` 有对象、`:1.1` `UnknownObject`、杀 PID 8 后 `org.mpris.MediaPlayer2.lumacinema` `NameHasNoOwner` 且 PID 37 仍无对象）、`hub_sequential_control`（第二实例 `rc=1` 报 `already running`，首实例 ping 正常）、`proxy_clean`（无 `NO_PROXY` 时 `exact_basic_auth_decoded_matches:1`，有匹配 `NO_PROXY` 时 `proxy_hit_count:0`）、`gl_matrix`（4 组 OpenGL 覆盖均正常出帧且 `hwdec:"no"`） |
| `/tmp/luma-audit/c_libmpv_probe_results.json` | 7 组 libmpv C 程序测试完整日志行与属性快照：`luma_soxr_colon_48k_pw` 出现 `Could not set AVOption resampler='soxr:precision=28'` → `libswresample failed to initialize` 后 `aid=no`、时间继续走；`fixed_soxr_comma_48k_pw` `aid=1` 正常；`loudnorm_test` 输出 `192000Hz ... double`；`sofalizer` 测试 `r_af=0` 后 `Audio filter initialized failed!` 且 `aid=no` |
| `/tmp/luma-audit/keyring_plaintext_poc2_results.json` | `db_rows_after_add` 中 `secret_raw = "PlaintextPass!234-XyZ"`、`plaintext_match: true`，RPC `ok: true`，`sources.list` 返回 `hasSecret: true` |
| `/tmp/luma-audit/landlock_net_poc_result.json` / `proc_leak_clean_result.json` | `kernel_landlock_abi: 12`；`landlock_net` 显示沙箱 `restrict_rc:0` 下 `tcp_connect_succeeded_inside_sandbox:true` 且监听端完整收到 57 字节；`proc_leak` 显示沙箱前 `environ` 可读、沙箱内 `EACCES` 拒绝 |
| `/tmp/luma-audit/last_verification.json` | 真实 ISO9660 检测串与 mpv 播放 `rc:2`（`Failed to recognize file format` / `udfread ERROR`）、`mpv_client_api` 各 tag 宏值、SoXR 在真实 Luma GUI 原生采样率下的对照结果（`pos` 前进、`lastError:""`） |
| `/tmp/luma-audit/final_dynamic_proofs.json` | `log_rate_measurement`：无媒体片库基线 5s 日志 `0` 行，播放 24fps 视频 10s 捕获 `240` 行且 `top_messages_in_10s` 首项计数 `240`（全为 `MpvVideoItem RHI backend: OpenGL (QQuickRhiItem RGBA16F present pipeline)`），片尾探针 `pos:12.667`、`route:"player"`（`LNX-18`）；`subtitle_pngs` 记录各组字幕 PNG 渲染 `rc:0` |
| `/tmp/luma-audit/repology_raw.json` / `/tmp/luma-audit/final_small_checks.json` | Repology 原始版本数组与按发行版清洗汇总表（`repology_clean_table`） |
| `/tmp/luma-audit/final_precise_checks.json` | `loudnorm` 格式日志快照、本地 `libavfilter` 各滤镜存在性、`client.h` 事件常量解析等交叉核对数据 |

### 14.3 字幕像素级视觉铁证 PNG（`--vo=image` 实际渲染输出）

| PNG 绝对路径（均已目检复核） | 对应参数与证明的现象 |
|---|---|
| `/tmp/luma-audit/dyn5_fix/subtitle/v2_luma_srt_default/00000001.png` | 按 Luma 当前 SRT 逻辑传参（`--sub-back-color=#A6000000`（`0xA6`=166，即 `subBgOpacity≈0.65` 档对应的 alpha 值）、`--sub-border-size=2.2`、`--sub-shadow-offset=1.5`，**不设 `--sub-border-style`**）：渲染结果只有文字描边与字下阴影，**没有矩形背景框** |
| `/tmp/luma-audit/dyn5_fix/subtitle/v2_fixed_srt_bgbox/00000001.png` | 与上面完全相同的 `--sub-back-color=#A6000000` 等参数，仅额外补 `--sub-border-style=background-box`：字幕整条背后立即出现清晰的半透明深色矩形背景框——直接证明“背景框透明度”缺少 `sub-border-style` 参数（`LNX-21`） |
| `/tmp/luma-audit/dyn5_fix/subtitle/v2_luma_ass_preserve_default/00000001.png` | 默认 `sub-ass-override=no`（“保留 ASS 特效原样”）下渲染 ASS：完整保留 ASS 脚本自带样式，验证 `TrackDrawer.qml:243` 文案属实（误报排除第 17 条） |
| 同目录其余 3 组变体（`v2_fixed_srt_opaquebox`、`v2_luma_ass_override_force`、`v2_fixed_ass_bgbox_force` 下的 `00000001.png`） | 参数对照组（`opaque-box` 背景框模式、`sub-ass-override=force` 强制样式覆盖对照），可用于对比 ASS 在 `force` 下被样式覆盖与默认 `no` 的差异 |

---

**报告结语**：LumaCinema 并不缺设计野心和底层基本功——keyset 游标、读写分离、分词双索引、按需定时器、安全沙箱与丰富的单测证明团队具备做出一流软件的工程素养。当前最制约品质上限的，是**前后端契约在边界处的互相不信任与二次加工**（服务端排好序客户端又重排、服务端做了业务失败映射 UI 却提前弹成功、C++ 做了 5s 门控 `positionSynced` 又旁路 1Hz、服务端默认 500 客户端却宣称全量共 N 条）以及**自动化测试只覆盖了静态算法而漏掉了真实交互与生命周期状态机**。先把“单一事实源、状态机闭环、异步结果如实呈现”这三条纪律贯彻到上述 32 项修复与 CI 门禁中，LumaCinema 的流畅度、功耗和可靠性会有质的飞跃。

而在 Linux 全生态这一维度上，专章审计（第 11–14 节）揭示的核心命题则是一句更朴素的话：**“在滚动发行版本机（mpv 0.42 / Qt 6.12 / wayland-protocols 1.50）上能跑，不等于在用户的发行版上能用。”** Direct HDR 在一个版本才引入的命令行选项上全军覆没、SoXR 一个分隔符之差就让音轨静默消失、桌面路径写死历史别名、构建依赖在官方源里根本不存在——这些都不是架构能力不足，而是把“宿主环境默认值”误当成了“跨平台契约”。把**按能力探测（capability probe）、按版本门控（version gate）、失败显式回退（explicit fallback）**贯彻到每一个外部进程参数、每一道图形 API 初始化与每一条 D-Bus 调用中，并在多发行版容器矩阵里持续验证，LumaCinema 的“Linux-first”才能真正覆盖 Linux 全生态。






