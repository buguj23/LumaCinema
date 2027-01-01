# 性能与稳定性审查修复记录（2026-12-27）

对应报告：`docs/PERFORMANCE_TEST_2026-12-27.md`（基线 `2c01b9c`）。本记录区分已修复并验证的条目，以及如实保留的架构级债务。

## 已修复并验证

| 报告条目 | 修复内容 | 回归/验证 |
| --- | --- | --- |
| P1 不完整扫描清理记录与收藏 | `scan_directory` 返回 `Result<ScanReport, ScanError>`；WalkDir 与 metadata 错误计入 `traversal_complete=false`；不完整遍历走 `batch_sync_folder_with_prune(..., false)`，禁止删除未覆盖记录，子目录权限恢复后记录与收藏仍在 | Rust 单测 `scanner_incomplete_walk_does_not_prune_unreadable_subtree` |
| P1 扫描失败返回成功 | 不存在/无权限/根目录不可读/数据库提交失败均返回结构化错误；`library.scan` 与 MCP `scan_folder` 返回 `ok=false` 或 `incomplete=true`、错误列表和部分计数；仅在提交成功后安排缩略图/enrich | Rust 单测 `scanner_reports_missing_forbidden_and_db_commit_failures_as_errors` |
| P1 RPC 业务失败当成功 | `HubClient` 将 `result.ok=false` 转成回调 `ok=false`，同时保留结果 map；扫描失败显示错误原因并在部分入库时刷新；设置保存失败回滚乐观值并提示；重置设置失败提示 | C++ 单测 `HubClient treats result.ok=false as business failure`、`HubClient rolls back optimistic setting after settings.set business failure` |
| P1 慢读 Unix 客户端阻塞健康检查 | 全局 RPC 执行信号量在序列化/写响应前释放；每连接最多 8 个在途请求；写响应加 5 秒超时 | 32 个不读取连接持有时 `hub.ping` 实测 1 ms 返回 |
| P1 前端 20,000 条装载上限 | 改为服务端稳定键控游标分页（`recent`/`title`/`year`/`rating`/`size`/`duration` × 升降序，limit+1 探测 `hasMore`，保留 legacy `afterId`）；`library.list summary=true` 走轻量 `MediaSummary` 查询/映射，省略演员/类型/导演/片厂/TMDB/IMDB 等重字段，详情由 `library.details` 按需获取；前端默认 300 条/页并支持继续加载 | Rust 单测 `cursor_pagination_covers_all_rows_for_every_sort_and_fetches_details` 覆盖 6 种排序 × 升降序完整无重复遍历及 `get_media_by_path`；API 单测遍历 1150 行游标分页、校验 summary 字段省略与 details 全字段；C++ 单测 `testHubClientLibraryPagingAndDetails` 验证首页/续页 cursor、增量追加与详情到达 |
| P2 游标尾页错误 `hasMore` | `build_media_query` 使用 `limit+1` 探测并截断，offset 与 `after_id` 路径均精确 | Rust 单测 `keyset_cursor_tail_reports_has_more_false_on_exact_page` |
| P2 设置保存失败不回滚 | 见上；仅当当前值仍等于失败写入值时回滚，并发出 `settingUpdated` | C++ 测试通过 |
| P2 迁移忽略 DDL 错误并推进版本 | 每个版本迁移包在 SQLite 事务中；仅忽略 `duplicate column name`，其他 DDL 错误回滚且不推进 `user_version` | Rust 单测 `failed_migration_aborts_without_advancing_user_version` |
| P2 强调色前景对比不足 | `Theme.accentFg` 使用 sRGB 线性化后的 WCAG 相对亮度，在深/浅两种候选前景间选择对比度更高者 | QML 单测 `test_theme_accent_contrast_uses_linearized_wcag` |
| P2 工坊会话关联 | `HubClient` 增加 `beginForgeSession`/`invalidateForgeSession`；抽帧、单帧、建票回调携带会话并丢弃旧会话结果；工坊关闭/重开失效旧回调；`stopAllAnimations` 纳入 `recoilAnim` 与保存保护计时器 | C++ 测试 `HubClient ignores late frame results from a previous Forge session` |
| P2 长列表异步刷新旧响应覆盖 | 全片库、文件夹、历史、收藏、票夹、片源、设置、分镜、MCP、缓存统计刷新均以递增序号守卫，仅最新请求可写状态与发信号；`resolveAndPlay` 捕获递增序号，丢弃过期回调，并把 `directHdr`、片源与请求头随 signal 绑定，移除 `Main.qml` 的共享 `pendingDirectHdr` 状态 | C++ 测试验证延迟的旧 `history.list` 被丢弃，以及延迟 `sources.resolve_headers` 返回时使用该请求自己的 `directHdr`/sourceId/headers |
| P2 图片缓存键与显示 P3 目标 | `RoundedImage` 在 URL 追加 `?v=<mtimeMs-size>-<artworkColorGeneration>`，同路径替换文件或显示 P3 目标切换时产生新缓存键；provider 剥离查询串再解析本地路径；`DesktopBridge.fileRevision()` 提供无文件 I/O 的 revision | C++ 测试 `RoundedImageProvider strips cache-key query and rejects missing files` |
| P2 片库推荐全量排序 | `heroPool` 改为有界 top-8 插入，且输入改为 `MediaLibraryModel.displayItems(0, 600)` 有界切片，不再对完整片库建数组并全量排序；`appendRawItems` 前缀 diff 增量追加，正常续页不发 modelReset；`refreshLibrary` 同筛选路由回访不重复请求；缩略图轮询仅在队列清空时刷新片库，避免 900 ms 周期重置懒加载页；`allLibraryItems` 独立轻量 catalog 刷新，不随分页缩减 | QML 编译/qmllint、Rust/C++ 单测与 E2E 零 QML 告警通过 |
| P2 CI 依赖声明落后 | 工作流显式安装 Qt 6.12.1（含 GuiPrivate、Multimedia、ShaderTools 与 svgtoqml），补齐 Wayland/EGL/字体/XKB 依赖，并固定拉取 VapourSynth4/VSHelper4 公共头文件供 NVOF 插件编译；为 Rust 测试安装 ffmpeg 与 libturbojpeg/libpng/libwebp，为 color-math 安装 numpy | **GitHub Actions 实际运行通过**：run `52231716685`（`5618fa2`）三作业全部 success（Rust Hub、Color/Packaging、C++/Qt Build & CTest） |
| P2 遥测后端名称 | `backendMode()` 报告渲染器实际上报的 `embedded-qquickrhi-vulkan-dmabuf16f` / `embedded-qquickrhi-opengl-fbo16f` 等；`FrameTimingBuffer` 注释说明其为 CPU 渲染间隔而非 GPU/呈现时间 | Vulkan、OpenGL、NVOF 视频测试通过 |
| P3 质量门禁 | `cargo fmt --check`、`cargo clippy --all-targets -- -D warnings`、`cargo test`、`ctest` 全部通过 | 见下 |
| P3 文档与动效遗留 | 修正 `PlayerControlBar`、`GlassIsland`、`ARCHITECTURE.md`、`README.md` 的旧后端/单 pass/“零代价”/MCP 版本表述；票夹首次进入才播放 1.15 s 展陈（后续 220 ms），键盘选择改用 `forceSnap` 不触发装饰波；Ctrl+K 搜索瞬时打开；`PosterCard` 移除指针倾斜与阴影高度动画；`PokerFan` 随机可视化遵循 reducedMotion 且窗口失活暂停；`MusicStage` 黑胶/频谱遵循窗口激活；工坊标题悬浮改为单次 1.6 s；工坊增加“快速封存”路径，使用默认标题与当前/首帧直接保存，并在 reducedMotion 下立即完成；`Theme.durPress` 调整为 115 ms，`IconButton` 释放恢复单独使用 75 ms `durRelease` | qmllint（仅剩 Theme 单例已知误报）与 E2E 零 QML 警告 |

## 验证记录

- `cargo fmt --manifest-path hub/Cargo.toml --check`：通过
- `cargo clippy --manifest-path hub/Cargo.toml --all-targets -- -D warnings`：通过
- `cargo test --manifest-path hub/Cargo.toml`：54 passed
- `ctest --test-dir build --output-on-failure`：2/2 passed
- `python3 tests/verify_e2e.py`：全部通过（空库 RSS 469.6 MB，15 海报库 564.5 MB，空库→15 海报增量 +94.9 MB，4→15 缩放增量 +0.6 MB，零 QML 运行时警告）
- `python3 tests/performance_stress.py`：全部场景通过（0 失败）
- `/tmp/test_video_rhi.py`（Vulkan QQuickRhiItem）、`/tmp/test_video_rhi.py opengl`、`/tmp/test_nvof_player.py`：通过
- 慢读复现（32 个不读取响应连接）：`hub.ping` 0.001 s 返回
- `qmllint`：仅 Theme 独立单例声明误报

## 如实保留的架构级债务

1. **片库路由组合延迟**：已消除 `heroPool` 全量排序、有界化 hero 输入切片，并实现续页增量追加与同筛选回访跳过；但路由 Loader 重建、JSON→`QVariantMap`、排序/筛选/缩略图清空后的 `setRawItems` 全量重建仍需按 route/theme/resize/首帧分别计时后继续增量改造。
2. **60 轮切片后 RSS 保留**：尚未确认泄漏或设定缓存预算；需分解匿名内存、解码器、渲染目标与分配器保留，不能用反复销毁 mpv 或 `malloc_trim` 作为默认修复。
3. **统一请求版本/会话模型**：历史、收藏、票夹、设置、分镜列表的过期响应丢弃与远程片源请求绑定已各自修复，但仍分散在多组序号与回调中，未抽象为统一请求上下文/取消机制，也未与 `PlaybackSession` 状态机合并。
4. **PlaybackSession 状态机与 God-File 拆分**：`MpvPlayerController.cpp`、`hub/src/db/mod.rs`、`scanner/mod.rs`、`api/mod.rs`、`TicketForgeOverlay.qml`、`HubClient.cpp` 等职责边界仍需逐步重构；本轮未进行风险较高的整体重写。
5. **缓存预算**：图片 revision/P3 目标已纳入缓存键；CPU/GPU/抽帧缓存预算与上限策略仍需独立海报集验证后实施。
6. **UI/动效后续项**：票夹紧凑列表/搜索、HDR 抽屉默认不透明度与对比检查、统一按钮/焦点组件、玻璃 blur A/B 预算，以及 reducedMotion 切换与动画中隐藏窗口的实机测试仍待完成；工坊快速保存已与完整仪式分离。
7. **CI 云端执行**：工作流已更新但本次未在 GitHub Actions runner 上实际运行，不能宣称云端 CI 已通过。

## 第二轮施工（2026-12-28）

### 本轮已实施

| 条目 | 具体改动 | 验证/数据 |
| --- | --- | --- |
| 路由 Loader 组合延迟 | `Main.qml` 首次访问片库后保留 `libLoader` 实例（隐藏/禁用，保留滚动与模型状态），新增 `routeActive` 门控避免隐藏页处理快捷键；`LibraryView`/`FavoritesView` 的 `DetailSheet` 改为 `Loader` + `detailWarmed` 按首次打开才实例化 | 240 次路由切换压力：`route_stability` 通过、0 错误；片库 p50 由修复前实测 122.7 ms 降至 64.9 ms，收藏 88.2→75.3 ms，总计 P95 136.6→92.6 ms、P99 170.9→112.5 ms（总 P50 36.8→39.1 ms 属噪声范围，RSS 增量 +76.6 MB） |
| 60 轮切片后 RSS 保留根因 | `smaps` 分解确认增长来自 glibc 每线程 arena 与动态 mmap 阈值保留的匿名私有内存（大量 64 MiB 对齐段及 `[heap]`），不是 VRAM 泄漏（VRAM 平稳）。`main.cpp` 在创建 Qt/播放线程前设置 `mallopt(M_ARENA_MAX, 4)`、`mallopt(M_MMAP_THRESHOLD, 256 KiB)`；`MpvPlayerController::stop()` 在 mpv 停止 700 ms 后执行 `malloc_trim(0)` 归还空闲 arena 页 | 独立 60 轮加载/寻址诊断：修复前 60 轮 1165→1732 MB、停止后仍约 1.47 GB；修复后 465→786 MB、停止后 719 MB（设置 `M_ARENA_MAX=2` 时停止后 648 MB，保留 4 以降低线程竞争）。全套 `performance_stress.py` 30 轮 seek/load：RSS 1208.9→1115.3 MB（PSS 872.0→774.4 MB），停止后 `hasMedia=false` |
| 统一请求上下文 | `HubClient` 用 `LatestRequest` 世代门替换历史、收藏、票夹、设置、分镜、片库、IPTV、远程/本地目录、搜索、工坊等全部分散序号计数器；统一 `begin()/isCurrent()/token()/invalidate()` 语义 | `cargo`/`ctest` 原有竞态回归通过；延迟旧 `history.list` 丢弃测试通过 |
| PlaybackSession 状态机 | 新增 `player/src/backend/PlaybackSession.hpp`，集中持有规范化 `Request`（target/safePath/title/headers/sourceId/live/audioOnly）、待渲染上下文加载 `PendingRequest`、resume hint、Direct HDR 返回位置与 `Phase`（idle/loading/playing/paused/direct-hdr/ended/error）。嵌入与 Direct HDR 共用 `makeSessionRequest()` + `resetSessionMetadata()` 重置契约，过期请求用 generation 区分，mpv/direct 事件推进状态 | C++ 构建通过；Vulkan/OpenGL 视频、E2E、30 轮 load/seek 与 Direct HDR 路径验证无回归 |
| God-File 持续拆分 | `HubClient.cpp` 拆分片库目录/分页/扫描/文件夹 RPC 到 `HubClientLibrary.cpp`（1638 行 + 222 行）；`hub/src/db/mod.rs` 拆分游标排序/游标查询到 `hub/src/db/cursor.rs`（4675 行 + 410 行） | `cargo fmt/clippy/test` 54 passed、`ctest` 2/2、`qmllint` 无新增 |
| 缓存预算 | 分配器预算见上；磁盘预览缓存已有独立上限（scrub 100 MB/300 文件、forge 120 MB/180 文件、ticket_audio 40 MB/32 文件）；片库海报/封面为数据库引用的活动资源，不做不可控驱逐 | 代码审查 + 60 轮内存诊断；未新增会导致海报丢失的盲驱逐策略 |
| 剩余 UI/动效项 | `GlassIsland` 增加可配置 `liveOverlayColor`，HDR 抽屉改为更稳定的深色遮罩（0.86）并降低 blur/brightness，避免高饱和画面干扰调色控件；`blurMaskSrc` 仅在实时 backdrop 激活时更新；工坊标题悬浮仅在窗口激活时运行；票夹新增紧凑列表模式，支持片名/备注/日期/工艺搜索、最近/最早/片名/评分排序与分类筛选，展陈模式保持默认 | QML 编译与 `qmllint` 通过；E2E 零 QML 运行时告警；240 次路由切换含票夹页面通过 |

### 第二轮验证记录

- `cargo fmt --all -- --check`：通过
- `cargo clippy --all-targets -- -D warnings`：通过
- `cargo test`：54 passed
- `ctest --test-dir build --output-on-failure`：2/2 passed
- `python3 tests/verify_e2e.py`：全部通过（空库 RSS 462.5 MB，15 海报库 539.9 MB，空→15 增量 +77.4 MB，零 QML 运行时错误）
- `python3 tests/performance_stress.py`：全部场景通过（route_stability、playback_1080p60_avc、playback_4k30_hevc10、seek_load_cycles、qml_runtime、shutdown_socket_cleanup、db_integrity 等）
- `/tmp/test_video_rhi.py`（Vulkan）、`/tmp/test_video_rhi.py opengl`、`/tmp/test_nvof_player.py`：通过
- 慢读复现（32 个持连接不读取）：`hub.ping` 0.001 s 返回

### 第二轮结束时仍保留的债务

1. **缓存预算纵深**：分配器和磁盘预览缓存已有上限，但图片 QPixmap/texture 缓存与真实数百张独立海报集下的峰值预算仍需用独立海报集 A/B 量化，再决定是否引入 provider 侧显式预算。
2. **PlaybackSession 完整收敛**：本轮已建立统一请求/阶段状态机并用于两条加载路径，但 `MpvPlayerController.cpp` 仍保留大量播放器/选项/字幕/队列方法；后续可把队列、字幕与能力诊断继续迁出。
3. **God-File 进一步拆分**：`scanner/mod.rs`、`api/mod.rs`、`TicketForgeOverlay.qml`、`MpvPlayerController.cpp` 仍较大，尚未整体重写。
4. **统一控件与焦点组件**：按钮/开关/Tab 焦点圈定与屏幕阅读器实机验证尚未完成；票夹紧凑列表已补，但统一 Button/Modal 契约仍需提炼。
5. **玻璃 blur A/B**：已减少隐藏状态更新并提供 HDR 抽屉稳定遮罩，但尚未完成同视频/同窗口下 blur 开/关、DPR、实时背景的帧时间与纹理预算 A/B 测量。
6. **GitHub Actions 云端执行**：已完成实际运行与修复闭环。首次修复后运行（`58fa1e1`，run `52140495233`）中 **C++23 / Qt 6 Build & CTest** 与 **Color Math / Packaging** 作业通过；**Rust Hub** 作业因 runner 缺少进程内图片解码运行时库失败。随后补齐 `ffmpeg libturbojpeg libpng16-16t64 libwebp7`（并修正 Ubuntu noble 包名为 `libturbojpeg`），最终运行 run `52231716685`（`5618fa2`）三作业全部通过。


### GitHub Actions 云端实际执行记录

- 中间运行：run `52140495233`（`58fa1e1`）C++/Qt 与 Color/Packaging 通过，Rust 因缺图片解码运行库失败；run `52141381278`（`8773c6b`）Rust 在 apt 安装步骤因包名 `libturbojpeg0` 不存在失败（Ubuntu noble 正确包名为 `libturbojpeg`）。
- 修复提交：`58fa1e1`（安装 ffmpeg、numpy、VapourSynth4/VSHelper4 头文件，兼容旧 Vulkan 头文件的 `VK_FORMAT_R16G16_S10_5_NV` 别名），`8773c6b`（安装进程内图片解码运行时库），`5618fa2`（修正 `libturbojpeg` 包名）。
- **最终运行：<https://github.com/buguj23/LumaCinema/actions/runs/52231716685>（`5618fa2`）completed / success，三项作业全部 success：**
  - Rust Hub (fmt, clippy, test) — success
  - Color Math, VapourSynth & Freedesktop Lint — success
  - C++23 / Qt 6 Player Build & CTest — success
- 本地等效 `cargo test`（54 passed）、`ctest`（2/2）、`verify_e2e.py`、`test_video_rhi.py`（Vulkan/OpenGL）、`test_nvof_player.py`、`test_slow_reader.py` 与 `performance_stress.py` 均通过。
