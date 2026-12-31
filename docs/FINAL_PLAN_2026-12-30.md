# LumaCinema 最终完整体路线与仓库审计（2026-12-31 同步）

## 2026-12-31 18:05 CST 主线晋升里程碑（`main @ 78cfe8d` 4/4 CI 29/29 全绿）

- `buguj23/LumaCinema` 已确认为 **`public`** 公开仓库；Stitch 设计项目 [`projects/2479353728526915907`](https://stitch.withgoogle.com/projects/2479353728526915907) 已设为 **`PUBLIC`**。
- `refactor/bottom-layer-v2`（115 个提交）已无冲突 fast-forward 合入 `main`（`78cfe8d482d08fb4fb28e4fc25ac43eea7b0998b`），原分支保留未删。
- `78cfe8d` 四条 GitHub Actions 全绿（29/29 job）：[CI Fast 52896785161](https://github.com/buguj23/LumaCinema/actions/runs/52896785161)（8/8，含真·无开发包 Native-OFF）、[Cross-Distro 52896785225](https://github.com/buguj23/LumaCinema/actions/runs/52896785225)（4/4）、[Headless 52896785247](https://github.com/buguj23/LumaCinema/actions/runs/52896785247)（9/9）、[Packaging 52896785138](https://github.com/buguj23/LumaCinema/actions/runs/52896785138)（8/8，含 AppImage Qt 6.7.3 + ICU 73.2 与并存发行版 ICU 校验）。
- 已完成 `stitch-loop` 公开展示站点 4 大核心页面闭环（`.stitch/` + `site/public/{index,downloads,architecture,compliance}.html`，全部经人工事实与许可口径审计修正），下一棒接力页为 `roadmap`。
- `main @ 78cfe8d` 首轮云端验证：`CI Fast` 8/8、`Cross-Distro` 4/4、`Headless` 9/9、`GHCR Images` 全部通过；`Packaging` 6/8 通过（`Flatpak` 与 `openSUSE` 依赖/构建步骤失败，待新 `main` run 复核）。

## 2026-12-31 11:50 CST 审计检查点（`8078cc4` + 两处 CI 回归修复 + 真机 `--check-native-hdr` 通过）

继 `110284a`（4/4 CI 全绿）之后，云端 `0df1ab6..8078cc4` 推进了 **HDR10/HLG 实时色彩像素回归、Dolby Vision 帧级回退、彻底无 native 开发包的 Native-OFF CI、AppImage 媒体库溯源/动态覆盖/源码包归档、以及私有 Qt 6.7.3 + ICU 73.2 许可记录**。本轮修复了 `8078cc4` 上的两处云端回归（Native-OFF `NativeFrameColor::diagnostics()` 链接守卫与 AppImage `qt-sdk-source.py` 共享 `usr/lib` 发行版 ICU 共存），并在真机 RTX 4060 上实测通过 `--check-native-hdr`（`51` 呈现帧、`shared_vulkan_queue`、`HDR10` 10-bit 流/帧一致）。

| 审计项 | 最新落地与实测证据 | 仍待验收 / 明确非目标 |
| --- | --- | --- |
| P1-01 回退可靠性 | `110284a` 4 阶段回退竞态全绿；`04d259c` 新增 Dolby Vision 帧级 RPU/元数据回退检测。 | 实际 Dolby Vision 片源回归与旧 `libmpv` ArtCNN 复现。 |
| P1-02、P2-01 色彩与设置 | `0df1ab6`..`b9609cf` 新增 `luma_native_color_controls`（PQ + HLG 实时像素、场景图设置版本同步、流/帧级色彩标签、`videoDecoder`、`sceneGraphEngine`），跨 4 发行版 Cross-Distro (`52865876417`) 全绿且本机实跑通过；`SettingsView.qml` 区分 HDR 片源与 SDR 输出；真机 RTX 4060 `--check-native-hdr` 通过（51 帧、`ef48281f...`）。 | 物理 HDR 显示器/色度计验收与本地实片 HDR10 复测。 |
| P2-02、P2-03 组合 E2E 与真机资源 | 认证双音轨代理回退、QML 鼠标切换在 Fast 双 Qt E2E 持续全绿；真机 RTX 4060 HIL 6/6 + `--check-native-hdr` 全绿。 | 4K 数小时长时 soak 与 AMD/Intel/ARM64 真机 HIL。 |
| P2-04、P2-07 无依赖 Native-OFF CI | `1934a66` 引入 `.github/scripts/stage-ubuntu-libmpv.sh`，已实证无 `libplacebo-dev`/`libav*-dev`/`libass-dev` 下的完整构建、CTest、ELF 零依赖与 `--self-test`；本轮已修复 `5b2cabc` 的 `NativeFrameColor::diagnostics()` 链接守卫并在本机验证 Native-OFF 链接与 `readelf -d` 零依赖通过。 | 待本提交推送后的实时云端 4/4 CI 确认。 |
| P2-05 逐包合规与对应源码 | `docs/LICENSING_AND_COMPLIANCE.md` 同步完成；AppImage 落地 `media-provenance.py`、`check-mpv-override.sh`、`archive-media-source.py`（源码包随 tag 发布）；Ubuntu 24.04 `.deb` 与 AppImage 落地 `qt-sdk-source.py` 与 `ICU-73.2-LICENSE.txt`（本轮修复共享 `usr/lib` 发行版 ICU 共存，已在真机 Qt 6.7.3 + 宿主 ICU ELF 上通过双向校验）。 | Qt SDK 构建输入材料、其余传递库、CamillaDSP 对应源与 `PKGBUILD` SHA256 钉定（P3-03）仍为正式打 tag 前审阅项。 |
| P2-06、P2-08 输出契约与 UI | UI 明确区分 PQ/HLG 片源与 Rec.709/BT.1886/100 nits SDR 合成输出；`cliOverride` 与鼠标持久化全绿。 | 物理 HDR 扫描输出、硬件零拷贝解码、阶段 8 生态与阶段 9 音频深水区保持单列非目标。 |

## P2-04 无 native 开发包的 CI 构建

Fast 的 native OFF 任务使用 Ubuntu 的 libmpv2 运行库，并从同版本 libmpv-dev 发行包提取真实公开头文件。任务在配置前检查系统包与 pkg-config，确认 FFmpeg、libplacebo、libass 的相关开发依赖不可用。工作流保留完整构建、CTest、ELF 依赖断言和播放器自检，并归档系统包清单。Ubuntu 24.04 / Qt 6.12.1 上，提交 1934a66 的 native OFF 任务已完成依赖隔离检查、全量构建、全部注册的 CTest、ELF 依赖检查及播放器自检，系统包清单已归档。[Fast CI 任务 163595457235](https://github.com/buguj23/LumaCinema/actions/runs/52847153774/job/163595457235)

## P2-05 AppImage 媒体库来源记录

打包时按 ELF SONAME 和 build ID 将入包的 mpv、FFmpeg、libplacebo 和 libass 库匹配到构建机上的 Ubuntu 软件包。成品中的 `usr/share/doc/lumacinema/appimage-media/` 保存精确二进制包和源码包版本、库文件 SHA-256、发行版版权文件及其引用的通用许可证。Packaging CI 在现有发行版启动检查之前，提取成品并逐项校验清单、库文件和版权文本。

来源记录提交 a2924ab 已通过 Packaging。成品来源校验和 Debian 13、Fedora 42 启动检查均通过。[GitHub Actions 52812046181](https://github.com/buguj23/LumaCinema/actions/runs/52812046181)

成品校验现增加 libmpv 加载路径检查。解包后先用默认设置启动 AppRun，再通过 LD_LIBRARY_PATH 指定装有同一真实 ELF 副本的目录。两次启动分别要求动态加载器初始化包内副本和指定目录副本。提交 c7fd29c 的 AppImage 任务已通过，成品的来源清单、libmpv 加载顺序和 Debian 13、Fedora 42 启动均通过检查。[GitHub Actions 52828526851](https://github.com/buguj23/LumaCinema/actions/runs/52828526851)

Packaging 从校验过的成品清单读取 mpv、FFmpeg、libplacebo 和 libass 的精确 Ubuntu 源码包版本。任务从签名的 Ubuntu 源索引下载对应 `.dsc` 和源码文件，核对版本、大小与 SHA-256，任一版本或文件缺失即失败。提交 `4c34951` 已通过源码归档、Debian 13 和 Fedora 42 启动及产物上传检查。源码和成品清单随 AppImage 保留在 `pkg-appimage-x86_64` 中，CI 产物保留 14 天。[AppImage 任务 163637261991](https://github.com/buguj23/LumaCinema/actions/runs/52859435479/job/163637261991)

现有的 tag 发布任务会先上传 Ubuntu 媒体源码归档和覆盖两份成品的 SHA-256 清单，再上传 AppImage。工作分支不触发发布，本轮没有创建 tag。Qt、ICU、其他传递库和 CamillaDSP 的完整对应源码交付，以及不同构建的兼容性实测仍待审阅。

Ubuntu 24.04 `.deb` 和 AppImage 现附带 `usr/share/doc/lumacinema/qt-sdk/SOURCE.txt`。记录包含 Qt 6.7.3 官方源码下载地址及其公布的 SHA-256，以及随包 QtCore 的 SHA-256。CI 从已安装的 `.deb` 和解包的 AppImage 重新核对 QtCore 版本、文件摘要及 LGPL 文本是否存在。

这两个成品还附带 ICU 73.2 的上游许可原文和 `qt-sdk/ICU-SOURCE.txt`。CI 核对 QtCore 所需的三个 ICU 库、入包 ICU 库的 SONAME 与 SHA-256，以及随包许可文本。记录包含 ICU 上游发布源码地址及其公布的 SHA-512。Qt SDK 的发行构建材料和其他捆绑依赖仍待追溯。新模块的成品 CI 待验收。

## 2026-12-30 收尾检查点（阶段性暂停，`110284a` 4/4 CI 全绿）

在 `3148a13` 四条云端 workflow 全绿的基础上，本轮收尾修复已汇入业务提交 `110284a`（`110284a54e7208cd0b54c0073a681bfabff8c3a2`），补齐了 `P1-01`、`P1-02`、`P2-01`、`P2-02`、`P2-04`、`P2-05`、`P2-08` 的关键工程与测试闭环，并在真机 NVIDIA RTX 4060 Laptop + KWin Wayland + PipeWire 1.6.12 上完成 HIL 与原生 `libplacebo_vulkan` 实播验收。`110284a` 的四条云端 GitHub Actions 已全部实测通过（29/29 job 全绿）：[CI Fast 52784091128](https://github.com/buguj23/LumaCinema/actions/runs/52784091128)、[Cross-Distro 52784091044](https://github.com/buguj23/LumaCinema/actions/runs/52784091044)、[Headless 52784090965](https://github.com/buguj23/LumaCinema/actions/runs/52784090965)、[Packaging 52784091206](https://github.com/buguj23/LumaCinema/actions/runs/52784091206)。当前按指令阶段性暂停。下方保留原始审计基线以作对照。

| 审计项 | 本轮收尾已验证证据 | 保留的明确边界 |
| --- | --- | --- |
| P1-01 回退可靠性 | 精确 `activeFallbackEntry` 条目作用域事件抑制替代 250 ms 定时盲压；新增 4 阶段控制器回退测试（暂停 3s seek、运行期 DSP Night Mode 回退、1.5s 短片真实 `eofReached=true`、回退中快速 reload 竞态），本机 CTest `15/15` 全通过。 | 历史旧版 `libmpv` ArtCNN `copy_image` 断言继续保留记录，待上游/目标发行版单独复现。 |
| P1-02、P2-01 设置生效 | 修复 `setShaderPreset`、`setToneMode("detail")`、`toggleCustomShader`/`applyCustomShaders` 与 `applyPipeWireAudioConfig` 在 native/transition 期的校验与 `deferNativeUnsupported` 回退；`NativeAudioOutput` 新增 300 ms PipeWire 瞬态重连防抖并在真机实播验证通过。 | 物理 HDR 像素色彩仪测量仍待专业硬件认证。 |
| P2-02、P2-03 组合 E2E 与真机资源 | `native_proxy_fallback.py` 升级为 440 Hz + 880 Hz 可听双音轨认证 WebDAV Range 夹具，验证 native 实时切 2 号音轨 → 1.25× 回退保轨保租约 → stop 归零；真机 RTX 4060 HIL `6/6` + 5 轮泄漏复测通过，真机 `libplacebo_vulkan` 实播 `80/80` 帧零丢帧、零 underrun。 | 4K 数小时长时 soak 与 VRAM 细粒度采集留作后续专项。 |
| P2-04、P2-07 CI | `ci-fast.yml` 的 `cpp-native-off` 新增 `readelf -d` 零 native 依赖检查与 `--self-test` 断言；`3148a13` 四条云端 workflow 全绿，本收尾提交推送后即时核验新 SHA 四条云端结果。 | `libmpv-dev` 宿主机仍可能传递安装部分媒体头文件，故采用 ELF `DT_NEEDED` 机械验证兜底。 |
| P2-05 许可与安装 | 新增 `docs/LICENSING_AND_COMPLIANCE.md` 逐包审阅 7 类发行产物的许可、notices、LGPL 替换/重链接路径及发版前对应源码清单。 | 正式打 tag 公开分发前需完成对应源码链接归档与 Arch `PKGBUILD` SHA256 钉定（P3-03）。 |
| P2-06、P2-08 输出说明与设置 | 修复 CLI `--native-video-engine`（`cliOverride`）不被 Hub `"0"` 覆盖；`verify_e2e.py` 新增真实鼠标点击 `nativeEngineToggle` 与 Hub `"1"`/`"0"` 往返持久化验证（`9/9` E2E 全绿）；`qmllint` 0 警告。 | native 输出保持 Rec.709/BT.1886/100 nits SDR 契约，不宣称物理 HDR 扫描输出；`aarch64` 与音频深水区继续单列。 |

## 2026-12-30 暂停检查点

本轮修复已汇入 `6b7376f`，当时本地与 `origin/refactor/bottom-layer-v2` 一致，工作树干净。下方保留原始审计基线。恢复时以本节、交接文档和对应提交的 CI 为准。

| 审计项 | 已提交与已验证 | 仍待验收 |
| --- | --- | --- |
| P1-01 回退可靠性 | `49b7dbf` 修复生产控制器和 viewport 接线。Qt 6.7.3 本机 native ON 15/15、OFF 7/7 CTest 通过。生产回退用例在暂停 seek 到 3 秒后恢复 mpv 画面、暂停状态和位置。H.264 与 VP9 夹具均有本地通过记录。 | `6b7376f` 的跨发行版复跑，以及 EOF、失败重载和快速换片竞态矩阵。 |
| P1-02、P2-01 设置生效 | `49b7dbf` 接入 native tone/gamut 实时更新，mpv 专属字幕样式变更走回退。生产用例覆盖 tone/gamut 调整后保持 native，以及回退后应用排队的字幕字体和画面比例。 | 各控制项的行为矩阵，HDR 像素与字幕可视结果。 |
| P2-02、P2-03 组合 E2E 与资源 | `6b7376f` 将认证 WebDAV HTTP Range 播放、native → mpv 回退期间单活动租约和停止后释放接入 Fast E2E。 | 新用例的实际联调结果，生产控制器 PCM、轨道、失败清理和长时资源回收。 |
| P2-04、P2-07 CI | `73c856d` 增加 native OFF 构建和 CTest。Fast 已在 `71b9eeb` 验证该开关路径。 | 环境仍通过 `libmpv-dev` 安装 native 开发依赖。无这些开发包时的构建和新 SHA 矩阵结果待验证。 |
| P2-05 许可与安装 | `73c856d` 拆出版本化 LGPL helper 并安装许可证。`613207a` 增加 Flatpak 上游许可与构建版本记录，`7c14ec6` 补充 AppImage helper 依赖收集。`71b9eeb` 的 Packaging 全部构建任务通过，包括 Flatpak 沙箱检查、AppImage 跨发行版 smoke 和 Fedora/openSUSE RPM。 | 各产物的完整对应源码交付与 LGPL 替换或重链接审阅。 |
| P2-06、P2-08 输出说明与设置 | `71b9eeb` 增加默认关闭、可独立 revert 的实验设置页，区分 native SDR 输出与显示器 HDR。本机 Qt 6.7.3 的 QML 编译和 QML 测试通过。 | 鼠标操作、跨进程设置恢复及 CLI 参数矩阵。物理 HDR 仍待硬件认证。 |

`71b9eeb` 的 Fast、Headless 和 Packaging 已通过，Cross-Distro 在 Fedora 42 与 openSUSE Tumbleweed 的播放器测试步骤失败。对应提交的工作流记录为 [Fast](https://github.com/buguj23/LumaCinema/actions/runs/52765881510)、[Headless](https://github.com/buguj23/LumaCinema/actions/runs/52765881606)、[Packaging](https://github.com/buguj23/LumaCinema/actions/runs/52765881738) 和 [Cross-Distro](https://github.com/buguj23/LumaCinema/actions/runs/52765881530)。

`6b7376f` 已提交 VP9 备用夹具、认证代理 E2E 和 native 帧呈现身份修复。收尾核对时四条工作流均进行中，恢复时优先核对 [Fast](https://github.com/buguj23/LumaCinema/actions/runs/52772414435)、[Cross-Distro](https://github.com/buguj23/LumaCinema/actions/runs/52772414496)、[Headless](https://github.com/buguj23/LumaCinema/actions/runs/52772414430) 和 [Packaging](https://github.com/buguj23/LumaCinema/actions/runs/52772414480)。

## 范围、基线与判定口径

本文件按当前工作树做只读审计和后续路线规划。审阅范围包括应用与 hub 源码、QML、测试、`docs/HANDOFF_2026-12-30.md`、`docs/AUDIT_RECONCILIATION_2026-12-30.md`、`docs/NATIVE_PLACEBO_ENGINE.md`、CMake/Cargo、GitHub Actions 和发行包配置。结论以源码和可复核测试证据为准，历史审计表只作索引。

审计基线是分支 `refactor/bottom-layer-v2`，HEAD `687108a3815f772410aceb6f3a461b9ff89778ac`。开始时有两处未提交 controller 改动。本轮过程中工作树又出现两处 QML 改动及进一步的 native fallback 改动。审计和复测均未改写这些业务文件。最终工作树有四个未提交源码/QML 文件，外加本规划文档，见本文件末尾的检查记录。

本机验证须按工作树快照区分。早先 controller/QML 工作树曾通过 native ON CTest 14/14、OFF CTest 7/7 和一次 fallback GUI smoke。随后又出现 `MpvPlayerNative.hpp`、`VideoViewportItem.cpp/.hpp` 的改动。对这组最新可见源码重建时，链接失败，报 `VideoViewportItem::mpvContextReady(bool)` multiple definition。源码声明位于 `VideoViewportItem.hpp:166`，Qt moc 已生成 signal 定义 `build/native-dev/player/luma-cinema_autogen/JM76JVVYLW/moc_VideoViewportItem.cpp:357-361`，而 `.cpp:1541-1543` 又定义了同名成员方法。故最新整体工作树没有通过构建，针对该快照没有可引用的 CTest 结果或新的 fallback GUI 结果。`gh run list` 因本机 gh 未认证无法查询，HEAD `687108a` 的 CI 最终状态未知。

状态标签含义如下。

- **已验证** 指有本次本机测试或指定源码路径直接证明。
- **已验证（HEAD）** 指已提交 HEAD 上可观察到的问题。
- **候选修复已验证** 指未提交工作树有一次可复现修复通过，仍需进入受控提交和 CI。
- **推测/待验证** 指合理风险或覆盖缺口，当前没有证明发生了故障或违规。

本路线不安排 Folia-major 的集成、吸收或相关模块。HDR-01 的目标是完整的原生 FFmpeg/libplacebo **试验播放功能**，默认关闭，保持 mpv 路径可用且能回退。前端工作必须有独立开关、兼容旧配置和易于撤销的变更边界。

## 产品目标与最终完成定义

LumaCinema 的完整体应在保留 Cinema Atelier 视觉体验和当前媒体库能力的基础上，提供可诊断、分级降级的 Linux 视频/音乐播放、色彩处理、字幕/轨道、媒体库与本地 hub。它应能在列明的 Qt、发行版、桌面、GPU/驱动和音频环境中稳定运行，明确说明哪些功能由 mpv 或 native engine 承担。

“最终完整”应分轨验收，避免把接口、软件 GPU 测试或一次成功播放当成所有环境认证。

1. **主播放路径** 保持默认 mpv，既有播放、库、Direct HDR、PipeWire/CamillaDSP、认证流与桌面接线回归通过。native 试验路径显式开启。失败时保留位置、暂停态、音量/静音、已选轨道和当前会话目标，回退后真实画面及音频恢复。
2. **HDR-01 原生试验功能** 真实完成 FFmpeg demux/decode、字幕、帧/PCM 有界传递、libplacebo GL/Vulkan 呈现、音视频时钟、会话控制、诊断、运行时不兼容处理和 mpv 回退。应用开关默认关闭。Native 当前 Rec.709 / BT.1886 / 100 nits SDR 输出；最终完成此实验功能仍不等于物理 HDR 扫描输出认证。
3. **可靠性/资源** 对会话竞争、关闭/重载/seek、代理 lease、PipeWire target loss、设备丢失、慢读/取消、FD/RSS/VRAM、长时播放定义可测上限与清理行为。明确 decoded-frame 预算与进程总内存预算的区别。
4. **跨环境发布** 对 Qt 6.7 与 6.12、支持发行版和各打包形态建立实际构建、测试、依赖和许可清单。标注未构建架构。Native 缺依赖时保留 mpv，并呈现准确的 unavailable 原因。
5. **前端和生态** 后端契约稳定后，再以独立可撤销块改善配置、诊断、字幕/曲库/歌词、无障碍与缩放。网络 provider、扩展执行安全、专业音频验证按各自里程碑推进。Folia-major 不进入路线。

## 当前状态证据

| 范围 | 当前可确认状态 | 边界与证据 |
| --- | --- | --- |
| 旧 mpv 主路径 | 保留为默认路径，H.264 默认 mpv self-test 与旧表面/像素/暂停/resize 测试曾通过 | handoff §0 L25–39, `player/CMakeLists.txt:322-361`, `docs/NATIVE_PLACEBO_ENGINE.md:11-23`。最新 HEAD 的 Actions 未能独立查验 |
| HDR-01 native 组件 | 独立 decoder、预算、普通 PCM、调度、libplacebo renderer、Qt GL/Vulkan surface、能力 probe、控制器入口均有源码和单测 | `docs/NATIVE_PLACEBO_ENGINE.md:25-55,85-127,140-236,238-276`。不是完整 controller/lease/跨设备认证 |
| native 输出声明 | SDR Rec.709 / BT.1886 / 100 nits。CPU decode。无 DV RPU/FEL、硬解或 decode-to-display zero-copy 保证 | `docs/NATIVE_PLACEBO_ENGINE.md:94-118,184-201`；handoff L30–31 |
| native on/off 构建 | 本次重跑通过。on 配置 14 个 CTest，全绿。off 配置 7 个 CTest，全绿 | ignored dirs `build/native-dev` 和 `build/audit-native-off`。Off CMake 开关为 `ENABLE_NATIVE_PLACEBO_ENGINE=OFF` |
| native→mpv 回退 | HEAD 曾在 native 播放/暂停 seek 后速度 1.25× 复现 session error 且无画面恢复。未提交两处修复改动的本地真实 GUI 复测通过 | handoff §0 L25–39。HEAD failure record 在 `build/resume-evidence/paused-controller-fallback-last-state.json`。工作树修复在 `MpvPlayerNative.cpp:296-353`、`MpvPlayerController.cpp:3964-3966`。本次复测日志在 ignored `build/native-fallback-retest/` |
| 工作树新增 UI | `SettingsView.qml` 已有默认读取 native enabled、诊断文本和开关。`Main.qml` 读取设置 `nativeVideoEngine` | 当前未提交 diff：`Main.qml:308-309`、`SettingsView.qml:736-773`。有 UI 源码但没有真实鼠标、重启持久化和 CLI/早期媒体组合 E2E |
| 最新构建阻断 | `VideoViewportItem::mpvContextReady(bool)` 重复定义 | signal 声明见 `VideoViewportItem.hpp:166`，moc 定义见生成 moc 文件 L357–361，手写定义见 `VideoViewportItem.cpp:1541-1543`。最终观察源码的 native ON build 链接失败，未完成本轮 CTest |
| 运行时设置契约 | 启动 native 时检查一批设置；部分 UI/控制器 setter 在播放期间仍走 mpv 属性或只更新 controller 状态，没有统一 native apply/回退 | `MpvPlayerNative.cpp:130-156`；`MpvPlayerController.cpp:3125-3151,3222-3250,1877-1968,2019-2044,2064-2118` |
| Hub/代理 | HTTP Range proxy、lease、缓存和来源认证框架已有。Native 入口要求 confined proxy，但 handoff 尚未认证 native engine 与 hub lease 的整体生命周期组合 | `MpvPlayerNative.cpp:133-148,212-243`；handoff L27–31, 272–275, 428–430 |
| CI | Fast、Cross-Distro、Headless、Packaging workflow 存在并覆盖多条路径。较早 7dd0a56 全绿不能继承到 950b2df 或 687108a | handoff §0 L41–65。当前 gh 未认证，最新 SHA 结果未知。`ci-distro-matrix.yml:139-162` 强制 native ON；无独立 native OFF CI 配置 |
| 配置/扩展 | 版本化设置和 declarative shader manifest 有实际边界。manifest 不执行任意插件代码 | `docs/CONFIGURATION_EXTENSIONS.md:3-73`。签名、隔离和 executable/provider plugins 尚无实现 |
| 许可 | 自有 MIT、shader MIT/LGPL notices、CamillaDSP notices 已进入包构建治理。Native 依赖组合的每包 notices、对应源和替换/重链接义务仍需审查 | `docs/NATIVE_PLACEBO_ENGINE.md:57-70`；`player/CMakeLists.txt:568-572`；Flatpak libplacebo `packaging/flatpak/io.github.buguj23.LumaCinema.yml:42-57` |

`docs/AUDIT_RECONCILIATION_2026-12-30.md` §1–7 是以 `b108697` 为基准的历史对账表，包含已被 Wave 3A 和后续提交关闭的项目。它自己已指出旧问题快照，不应直接将表中旧 Open/P1 行当成当前缺陷。新的路线以 handoff §0 当前记录和本次源码为准。

## 最终路线与验收门槛

### 阶段 0：保全当前证据并归档 CI 状态

目标是对恢复后的工程分支建立不会混淆的基准。

- 先确认 HEAD、工作树、两个 controller 改动的 diff 和 Actions 对应 SHA。不得把较旧 SHA 的绿灯当作当前 SHA 结果。
- 为 fallback 的复测固定媒体、启动参数、环境变量、控制器命令序列、最终 JSON 和应用日志。保留真实像素/会话态断言，记录软件 GPU 限制。
- 对当前四个 controller/QML 文件以及三个 surface/backend 相关新增文件做独立评审。最终添加的 `VideoViewportItem` callback plumbing 当前阻断 native ON link；前一快照的 on/off CTest 与 GUI smoke 不得沿用为最新状态。QML 开关的真实操作、重启持久化、默认值回退和并发会话也未完成 E2E。本审计不修复业务文件；本计划文档独立提交推送。

验收是 HEAD、工作树和 CI run SHA 一一对应，所有结果有状态。此次无法用 gh 认证核对 Actions，所以在线 CI 结论保持未知。

### 阶段 1：关闭 HDR-01 controller 回退故障

这一步优先级最高，因为失败会把已开始的 native session 置于错误状态。

- 复核 `filterNativeMpvEvent()`、`nativeFallbackFileLoaded()`、`drainMpvEvents()` 对 `START_FILE`、`FILE_LOADED`、`END_FILE`、`COMMAND_REPLY` 的 generation/playlist-entry 归属。
- 覆盖失败 native startup、render context 延迟、用户 stop/reload、native seek、pause 后 fallback、播放中 fallback、多次速率操作、fallback 期间再次打开新媒体。
- 每个 case 检查 native inactive、transition clear、没有过期事件破坏 session、mpv 真实新帧可见、正确 pause/speed/position，stop 后租约和帧引用回收。
- 现有工作树补丁的 suppression 在定时器释放之前需证明不会压掉新 mpv session 的真实 EOF/错误事件。当前成功复测覆盖了从 native→paused seek→倍速触发 mpv、呈现帧继续，但没有覆盖 EOF 和快速 reload 竞态。

机械验收是 Qt 6.7/6.12 上生产 QML/GL host 完整回退矩阵连续通过，像素非黑，状态、帧计数、错误和租约均被断言。另在 Vulkan shared-queue 路径复测选定场景。回归应保留此前失败测试输入。

### 阶段 2：收口 native 运行时控制契约

将每个对外控制分为三类，清晰实施。Native 支持并实时生效；native 不支持就拒绝/禁用并解释；native 不支持但用户选择继续时触发有序 mpv fallback。不得静默更改 Q_PROPERTY 状态却不改变实际输出。

对所有属性做表格测试，至少覆盖速度、tone/gamut、display color/ICC、source primaries、subtitle style/delay/scale/position、aspect/zoom/rotate、brightness/contrast/saturation/hue/gamma、deinterlace、shader preset/custom chain、interpolation、HDR overrides、audio delay/replay gain/device/DSP、截图和队列。

验收标准是同一 controller API 的行为与 UI/诊断一致。任何触发 fallback 的控制需将所需值带到 mpv 并验证真实行为。现有普通 PCM、字幕和色彩能力限制作清晰标注。

### 阶段 3：认证 hub proxy lease 和组合控制器路径

- 以受认证 HTTP Range media 和失效源分别验证从 resolve 到 native decode、seek、fallback、stop/reload 的单 lease 生命周期。
- 断言 target 仍为 hub-confined proxy；不把上游带凭据 URL 送入 native decoder、诊断或 mpv header field。检查旧 generation 的异步 resolver 完成时会释放过期 token。
- Native PCM 组合测试覆盖真实格式协商、静音/音量、pause/seek/track、EOF drain、服务/target 丢失到 fallback。
- 音轨、字幕轨、章节、自动下一首、循环、Progress 记录、错误恢复要检查 public ID 映射和 deferred actions。

通过条件是 controller 级 E2E 不依赖仅单元测试的 surface ACK fixture，lease acquire/release 计数归零，真实音频 capture 和呈现日志均能证明结果。

### 阶段 4：可靠性、内存和性能边界

现有 native decoded ownership budget 是 192 MiB/10-frame，帧分配前有 reservation，PCM 队列和 ring 有上限。文档明确 codec DPB、格式 probe、驱动内存、总进程 RSS 不在该契约中。验收需分项报告，不把帧 lease budget 当进程上限。

- 在 H.264/HEVC/AV1、4K/HDR、高帧率、较长 GOP、字幕密集、音频多轨媒体下测 decode/seek/pause/reload。
- 注入慢代理、断流、取消、lease 延迟释放、PipeWire 丢 target/server、Qt window resize/close、Vulkan device loss。
- 进行长时播放/seek/暂停/切换 soak，测 RSS、PSS、VRAM、FD、线程、frame ownership 和队列上限。分别记录暖缓存与冷启动。
- 跑 native decoder/buffer/engine/audio/render/surface ASan/UBSan，保留已有 LSan gate。对 renderer/Qt allocator 因环境限制而关闭 LSan 的路径，增加独立资源计数/硬件 soak。
- CPU 解码和 llvmpipe 只用于功能或基本负载测试。硬件性能目标必须列出 GPU/驱动/媒体/输出分辨率/色深和容差。

通过条件是错误注入后回到 mpv 或明确错误，资源回落到约定范围，没有未解释的随循环增长。对性能只发布已测目标，不声称未测电影级功耗或硬件 decode。

### 阶段 5：CI 和发行包完整矩阵

- 先确认当前分支所有四个主要 workflow 对确切 SHA 的最终结论。失败时保留 artifacts，按根因修复，不能继承旧结果。
- 将 native OFF build + CTest 纳入一个持续 CI job，以检查没有 FFmpeg/libplacebo/libass 的可用环境仍能构建主 mpv 产品。
- Native ON 继续强制依赖存在的 Fast 与 distro jobs。覆盖 Qt 6.7/6.12、Debian 13、Ubuntu 24.04、Fedora 42、Arch、openSUSE 的 compile/test/stage install。Headless compositor 只认证它实际运行的路径。
- 打包 smoke 至少验证安装、启动、ELF 依赖、native compiled/available diagnostics、mpv default 和 opt-in probe。Native playback E2E 选择具备 Mesa/Qt GPU runner 的测试目标。
- 对 Flatpak/AppImage 与 DEB/RPM/Arch 分别审 Native 依赖是否打入包、动态依赖来源、SONAME、架构和 notices。未构建 aarch64 时明确标未认证。

验收为每类产物有匹配 SHA 的 job、日志和版本矩阵，无宽泛 lint bypass。CI 当前未知，不计为通过。

### 阶段 6：许可与发布合规核验

生成最终直接和传递依赖清单，分清系统动态链接、Flatpak/AppImage 私有打包、自带 shader 和 CamillaDSP companion。为 FFmpeg 各发行构建、libplacebo、libass、upstream shaders、CamillaDSP、Qt 与 mpv 写清 license、notice、source 和替换机制要求。

Native docs 已识别 libplacebo LGPL-2.1-or-later、libass ISC 和 FFmpeg 构建许可变化，但仓库分发 license 文件安装列表当前是 MIT、自有 LGPL-3 和 shader notice。逐包确认适用义务、元数据 SPDX、完整许可文本、对应源获取方式以及允许用户替换 LGPL 库/重新链接的路径。

验收是所有启用 native 的每种分发形式有可审计清单和通过责任人审阅的 notices/source/relink 说明。此项目前是合规核验风险，不代表已确认侵权或违规。未审完前不宣传组合二进制 MIT-only。

### 阶段 7：可回退前端配置与诊断

在 controller 契约和 CI 稳定以后，才暴露 native 选择和诊断 UI。采用 feature gate 或独立设置块，默认沿用 mpv；保留命令行/环境变量 opt-in 和 legacy 配置。每块独立测试和可逆，不捆绑后端修复。

UI 至少显示 compiled / probed / available / selected / active 的差异、fallback 原因、native SDR 输出限定、CPU decode、lease/error 状态和切回 mpv 行为。不要把 probe-only 当播放。

验收包括 QML tests、鼠标/快捷键真实 E2E、键盘与读屏测试、1.0/1.25/1.5 fractional scaling、reducedMotion 和旧配置迁移。任一 UI 块可在单独变更中撤销而不影响稳定主路径。

### 阶段 8：框架 backlog 和产品生态

按用户价值独立立项：受限扩展的审阅/签名/隔离模型、SMB/NFS/SFTP、Navidrome/OpenSubsonic/Plex、Jellyfin/Emby 进度与远程字幕、HLS/live confinement，以及歌词舞台。不得把预留接口呈现为已工作的 provider/plugin。Folia-major 不在本路线。

验收逐项定义 provider 协议夹具、凭据/SSRF 边界、超时/并发/缓存预算、诊断与回滚。扩展签名不等于任意 shader 的 GPU 资源沙箱。

### 阶段 9：音频深水区后置

保留已有 PipeWire、CamillaDSP、路由、失败清理和普通 native PCM 成果。之后分别处理完整 player DSP E2E、真实 DAC、声道布局/长 FIR 群延迟、设备重连、exclusive/bit-perfect/DSD/DoP/HBR 和物理时钟校准。

验收以已知 WAV 测信号路径/峰值/采样率/旁路/故障切换，再用明确硬件做 HIL。软件 PipeWire 捕获不证明 DAC 精度或物理延迟。

## 问题清单（P0–P3）

本次未找到有证据支撑的当前 P0 数据丢失、可远程利用或完全不可启动问题。以下保留有明确行号的缺陷和风险。P1/P2 描述 severity 与实验引擎的默认关闭范围；其中未验证项标明“推测/待验证”。

### P1：应先于 native 试验发布入口完成

| ID | 判定 | 问题和证据 | 影响 / 建议 |
| --- | --- | --- | --- |
| P1-01 | **已验证（HEAD 失败）**；**前一工作树快照候选修复已验证**；**当前整树被构建阻断** | HEAD 在真实 H.264 native playback + paused seek 后通过 `set_speed=1.25` 触发 fallback，详见 handoff §0 L29–39 与 ignored failure JSON。前一工作树的 fallback 调整在 `MpvPlayerNative.cpp:274-372`、`MpvPlayerController.cpp:3964-3966`，一次 GUI smoke 通过。最新改动又增加 `MpvPlayerNative.hpp` 的 context flag 和 `VideoViewportItem.*` callback，导致 native ON 构建在链接阶段失败，重复定义证据见状态表。 | 首先在产品分支修正 duplicate signal/method 设计并重跑 ON/OFF 构建。之后仍需评审事件 suppression、EOF/错误、快速 reload、Qt 6.7/6.12 CI。fallback 加载用 `preciseResume=false` 路径，seek 位置精度需另测。 |
| P1-02 | **已验证（静态契约缺口）** | native eligibility 在 `MpvPlayerNative.cpp:130-156` 读取启动时设置并拒绝若干不支持功能。播放中 `setToneMode`、`setToneMapping`、`setGamutMode` 只调用 `applyCinemaToneCurve()`，该函数处理 mpv、没有 native 更新，见 `MpvPlayerController.cpp:2613-2633,3125-3151`。`applySubtitleStyle()` 也只写 mpv，见 `2635-2687`。当前 HUD/native 选择仍能保持 native active。 | Opt-in native 中，部分用户设置可能只更新 controller 属性，不更新可见原生输出。建立 setter→engine map，明确 live apply 或 fallback，并加入 controller property→像素/声音的断言。影响限于 native opt-in，不影响默认 mpv 路径。 |

### P2：正式扩大使用前应验证/治理

| ID | 判定 | 问题和证据 | 影响 / 建议 |
| --- | --- | --- | --- |
| P2-01 | **推测/待验证** | `nativeCompatibilityReason()` 只在 native 启动/重新选择时评估，见 `MpvPlayerNative.cpp:130-156`。运行中 subtitle scale/position、aspect/zoom/rotate、画面调节、HDR/profile override 等 setters 直接调 mpv 或只更改状态，例 `MpvPlayerController.cpp:1877-1968,1985-2044,2064-2118,3297-3327`。有些外层调用会经过 native 路由，但该完整矩阵尚未集成验收。 | 除 P1-02 具体 tone/subtitle path 外，需逐项确认其是实际不生效、触发有序 fallback，还是会改变后端却未同步另一路。不要将代码存在等于行为已验证。补矩阵测试。 |
| P2-02 | **已验证（覆盖缺口）** | handoff §0 L27–31、L272–275 说明 authenticated hub lease + NativeVideoEngine PCM controller 组合、完整轨道/会话/lease cleanup 仍未认证。已有 native tests 覆盖独立 engine/surface，不代表组合控制器。 | 远程 native media 和真实 PCM session 的安全/恢复性质还没形成 release evidence。补阶段 3 E2E，记录每个 token 和 frame lease 的释放。 |
| P2-03 | **已验证（边界）；推测/待验证（整体资源表现）** | `docs/NATIVE_PLACEBO_ENGINE.md:184-192` 明确 192 MiB/10 frame 不包括 codec DPB、format probe、driver memory、进程 RSS。Hand off §7 L454–456 留有 long soak/RSS/VRAM/FD。 | 不是已发现泄漏。增加 4K/长时/seek/持帧/设备 loss soak，拆分 decoded leases、RSS、PSS、VRAM 与 FD 指标。 |
| P2-04 | **已验证（CI 覆盖缺口）** | `ci-distro-matrix.yml:139-149` 配置时要求 native ON；Fast `ci-fast.yml:95-100,162-169` 也以 native engine 构建。CMake 提供 OFF 开关 `player/CMakeLists.txt:40-48,100-106`。较早工作树的 OFF build/CTest 7/7 通过，但最终新增 surface 代码后 OFF 配置仍在增量重建，尚无该最新快照的结果。 | 没有无 native deps 的常规 CI compile/test 保护。增加 OFF workflow/job 防止依赖缺席时主 mpv 路径回归。最新 SHA 线上状态未知。 |
| P2-05 | **推测/待合规审阅** | Native dependency license 边界记于 `docs/NATIVE_PLACEBO_ENGINE.md:57-70`。安装的项目许可文件列表 `player/CMakeLists.txt:568-572` 包含自有 LICENSE、LGPL-3 和 shader notice，未含 LGPL-2.1 全文。Flatpak manifest 构建 libplacebo v7.387.0，见 `packaging/flatpak/io.github.buguj23.LumaCinema.yml:42-57`。 | 这证明存在逐包审阅需求，不单独证明违反 license。审对应源码、notice、LGPL replace/relink、动态依赖与元数据。 |
| P2-06 | **已验证（声明边界）** | Native renderer 设置 Rec.709/BT.1886/100 nits，`docs/NATIVE_PLACEBO_ENGINE.md:94-98,129-138`；Native 当前 `map_dovi=false` 于 `NativePlaceboRenderer.cpp:150-155`。 | 产品说明和 UI 需持续将“实验性 SDR tone-map”与显示器物理 HDR 分开。完整 HDR-01 试验功能不应被包装为物理 HDR 认证。 |
| P2-07 | **已验证（状态未知）** | handoff §0 L41–65 记载 950b2df workflow 当时 in progress，687108a 是随后的 docs-only commit。当前无法 gh auth，故没有拿到 HEAD 对应 run conclusion。CI YAML 中 workflow 触发和 job 定义可见于 `.github/workflows/ci-fast.yml:3-20`、`ci-distro-matrix.yml:3-20`、`ci-headless-matrix.yml:3-25`、`ci-packaging.yml:3-24`。 | 不把 950b2df 或 7dd0a56 成绩继承给 687108a，更不把本地结果当 cloud green。阶段 0 后续需查看确切 SHA 和所有失败日志。 |
| P2-08 | **推测/待验证** | 工作树 `Main.qml:308-309` 读取 nativeVideoEngine 偏好，`SettingsView.qml:736-773` 提供运行期开关和诊断。此前 QML cache 编译曾通过，最新整体 link 因独立的 C++ symbol collision 失败。 | QML 源码构建不证明鼠标操作、重启恢复、关闭后 mpv 恢复或与 CLI 早期媒体参数组合通过 E2E。先恢复链接，再测空值/0/1 × CLI flag × CLI media 矩阵；无旧设置时须保持 native 默认关闭。 |

### P3：低风险维护和产品边界

| ID | 判定 | 问题和证据 | 影响 / 建议 |
| --- | --- | --- | --- |
| P3-01 | **已验证（维护性债务）** | handoff §7 L466 指出 `MpvPlayerController.cpp`、`hub/src/db/mod.rs`、scanner/API/HubClient、主要 QML 仍较大。当前控制器 backend 单文件已有 native/legacy/direct responsibilities，范围 `MpvPlayerController.cpp:1230-1622,2613-2687,3930-3998`。 | 未发现由文件长度直接导致的功能故障。未来按有测试的职责小步抽取，不做整体重写或只以 LOC 下降作为完成条件。 |
| P3-02 | **已验证（有意未实现）** | `hub/src/providers/mod.rs:124-135` 当前注册 WebDAV、Jellyfin、Emby 和 HTTP provider。handoff §7 L459–461 与 `docs/CONFIGURATION_EXTENSIONS.md:68-81` 标记 SMB/NFS/SFTP、更多服务同步、歌词和扩展执行边界。 | 产品 backlog，不是现有实现中的 bug。按用户价值分开立项。Native/前端/音频完成不应暗示这些 provider 或歌词功能已可用。 |
| P3-03 | **推测/待验证** | `packaging/arch/PKGBUILD:2-4,58-60` 归档源用 tag URL 且 checksum 为 `SKIP`。 | 对用户本地 AUR/手工构建来源完整性弱于固定 SHA/checksum。Actions release provenance 也需另审。只影响该源码包分发路径，建议未来 pinned source+校验和，不作为当前运行漏洞定性。 |

## 范围排除与不应作出的声明

- Folia-major 集成/吸收已搁置，路线不包含相关开发。
- 不声称所有 GPU/桌面/发行版均通过，不声称物理 HDR、Dolby Vision RPU/FEL、硬解、无拷贝、zero-copy scanout、物理 DAC、bit-perfect 或整机零唤醒/零功耗。
- Native surface capability probe 的 `available` 不等于 session `active`；首帧只有真实 Qt surface presentation ACK 才能成立。
- HDR-01 要求 native 播放功能完整可试验、可回退；不要求移除 mpv 或更改其默认路径。
- 当前未提交业务工作树改动和本次 generated build artifacts 均不属于本计划提交。本计划只归档审计路线，独立提交并推送至 `refactor/bottom-layer-v2`。

## 本次交付检查记录

- 文档 diff check 通过。
- 较早的 controller/QML 工作树快照：native ON build/CTest 14/14、native OFF build/CTest 7/7 和 GUI fallback smoke 通过。这些结果不代表最终新增 surface callback 的最新源码。
- 最新观察到的源码：native ON build 失败，`MpvPlayerNative.*`、`VideoViewportItem.*` 改动使 `VideoViewportItem::mpvContextReady(bool)` 被 moc 与 `.cpp` 双重定义。此快照没有 CTest 结果。
- fallback GUI smoke 在前一快照检查了 pause/seek/倍速后 mpv engine 和 renderedFrames 增长、session 保持 paused、native active/selected/transitionPending false。控制器 JSON 没有顶层 `hasVideoFrame`/`position`，脚本未独立断言这两个量。
- 审计观察时，业务源码/QML 改动未暂存；本次发布只包含本计划文档，不包含这些在途文件。build dirs 与 fallback test outputs 均被 `.gitignore` 忽略。

## 本路线完成后的退出条件

最终关闭项目需同时满足：阶段 1–5 的必需门禁对确切 SHA 通过；阶段 3 的代理/PCM/轨道 E2E 通过；native on/off 路径有持续 CI；长时资源和真实硬件结果按矩阵记录；阶段 6 的逐包 licensing review 完成；用户面向的设置/诊断能清楚表达限制；前端变更可独立回退。音频深水区和生态功能可分别标为有版本/环境限定的独立路线，不因 HDR-01 通过而假装完成。
