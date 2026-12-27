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
| P2 CI 依赖声明落后 | 工作流显式安装 Qt 6.12.1（含 GuiPrivate、Multimedia、ShaderTools 与 svgtoqml），补齐 Wayland/EGL/字体/XKB 依赖，并固定拉取 VapourSynth4 公共头文件供 NVOF 插件编译 | 本地等效配置验证；未在 GitHub runner 上实际运行 |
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
