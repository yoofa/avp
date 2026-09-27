# AVP 生命周期重构交付说明

## 范围与调查结论

本次保留 Player Looper、Message、ContentSource、Decoder、Renderer 和 AVSync 架构。
生命周期定义集中在 `core/player_state_machine.h`；实际媒体操作仍由 AvPlayer 执行。

调查覆盖公开 Player/Listener、AvPlayer、Message/Handler/ReplyToken/Looper、GenericSource、
RTSP/HLS Source、Decoder Configure/Start/Pause/Resume/Flush/Shutdown、Render、媒体时钟、
原 Deferred Actions、构建和测试。确认的相关问题包括：

- Message::dup 未复制消息载荷，导致异步回调身份和数据丢失。
- Handler 注册 ID 未递增；同一 Looper 上注册多个 Handler 的注销行为不可靠。
- Looper 空队列等待缺少停止条件谓词，Stop 可能丢失唤醒。
- 原 Stop 同步等待 Decoder，阻塞 Player 消息处理；Shutdown 消息提交不能代替清理完成。
- 原 EOS 条件等待不存在的轨道；FFmpeg 输出 EOF 没有转为最终 EOS 通知。
- GenericSource Seek 保留旧 PacketSource 数据；视频独立播放缺少有效系统时钟起点。
- 底层 Codec Flush 契约不一致，无法假定一次 Flush 能安全恢复所有后端。

`StopSync` 的生产调用在 avplay、GTK 窗口关闭和 Android JNI Release 中，目的均为退出前
等待资源停止。本次保留兼容入口，让它等待正常异步 Stop；调用方原有 StopSync + Release
仍有效。没有引入新的公开同步播放控制接口。

## 公开接口、线程和所有权

SetDataSource（URL/FD/DataSource/ContentSource）、Prepare、Start、Pause、Resume、Stop、Reset、
SeekTo 只提交命令。返回 OK 表示提交成功；可同步确认的参数错误返回 BAD_VALUE；关闭后返回
INVALID_OPERATION；状态是否合法由 Player Looper 判断。Resume 复用 Start。
SetDataSource 的安装结果由 Listener::OnDataSourceSet 通知，不创建播放管线，不改变 Idle。
同一个 Idle 已安装 Source 时再次安装会报告 INVALID_OPERATION；更换数据源先 Reset。

GetState 读取 atomic 快照，不等待队列，也不访问 SML。Looper 内判断使用 SML Current。
SML 处理完成后先发布快照，再运行选定的内部 Action；后续生命周期事件重新入队。
Listener 回调在 Player Looper 执行，未持有覆盖媒体操作的 Player 大锁。

Player Looper 从 Init 到 Release 一直运行，空队列条件等待。串行 Source worker 执行可能阻塞
的 Prepare、SeekTo、FeedMoreESData 和清理屏障；worker 只投递完成消息，不访问 SML。

回调在创建时捕获 session；每次 Prepare 创建新 session，清理后使旧 session 失效。
Seek 另有 operation generation，Decoder 输出另有 stream/codec generation。
Source proxy 和 Codec proxy 的消息只持有弱 Handler/Looper 引用；不能在回调到达时补填当前身份。

## SML 事件和转换表

事件枚举：kSetSource、kPrepare、kPrepared、kFailure、kStart、kPause、kSeek、kComplete、
kStop、kStopped、kReset、kResetDone。类型化事件是 `Input<Event::...>`。
Guard `has_source` 检查已安装 Source。下面名称省略 k 前缀。

| 当前状态 | 事件 | 目标状态 / Action |
|---|---|---|
| Idle | SetSource | Idle / 安装 Source |
| Idle、Stopped | Prepare 且有 Source | Preparing / BeginPrepare |
| Preparing | Prepared | Prepared / 排队待启动请求 |
| Preparing | Start | Preparing / 记录一次启动意图 |
| Preparing、Prepared | Pause | 原状态 / 取消待启动意图 |
| Prepared | Start | Playing / 首次启动管线 |
| Paused | Start | Playing / 恢复管线 |
| PlaybackCompleted | Start | Playing / Seek 到 0，恢复 Decoder 和时钟 |
| Playing | Pause | Paused / 暂停输出与 Source |
| Playing、Paused | Complete | PlaybackCompleted / 单次 Completion |
| Prepared、Playing、Paused、PlaybackCompleted | Seek | 原状态 / 协调 Flush 与 Seek |
| Preparing、Prepared、Playing、Paused、PlaybackCompleted | Failure | Error / 清理并通知错误 |
| Idle、Preparing、Prepared、Playing、Paused、PlaybackCompleted、Error | Stop | Stopping / BeginCleanup |
| Stopping | Stopped | Stopped / 清理完成 |
| 除 Stopping、Resetting 外各状态 | Reset | Resetting / BeginCleanup |
| Stopping | Reset | Resetting / 升级已有清理目标 |
| Resetting | ResetDone | Idle / 清除 Source |
| Playing + Start、Paused + Pause、Stopped/Stopping/Resetting + Stop、Resetting + Reset | 重复命令 | 无操作 |

其他普通非法控制命令记录/忽略，不进入 Error。无 Source 的 Prepare 被 Guard 拒绝。
过期事件先按 session/generation 过滤；清理时仅接受所需清理完成事件。
Error 可 Reset 恢复，或 Stop 完成后重新 Prepare。Stopped 不可直接 Start。
Preparing 的 Prepare→Start→Pause 明确定义为取消待启动请求。多个 Start 合并为一次。

## 异步操作

### Stop、Reset、Error 清理

共用 BeginCleanup。取消启动意图和 Seek，失效扫描任务，停止 Renderer 接收帧以解除 Decoder
阻塞；向实际存在的 Decoder 各发一次 Shutdown。ShutdownComplete 在 OnShutdown 返回后发出。
等待所有存在的 Decoder 完成，再由 Source worker Join Decoder、Shutdown Renderer，
并在先前提交的 Source Stop 已执行后回 Player Looper 提交清理完成事件。
Source 内部的异步停止仍可能继续执行；Source Notify 使用弱引用，旧会话通知由
Session ID 过滤。Reset 后的 Source 最终析构安排在 Source worker 上。

Stop 保留 Source 配置进入 Stopped；Reset 清除 Source 进入 Idle。Stop 中 Reset 只升级目标，
不重复 Shutdown。Error 使用同一清理但保留 Error 状态。Preparing/Seeking 中的旧回调不能
跳过资源屏障让新会话开始。不存在的音频或视频 Decoder 不参与等待。

### Seek、Buffering、EOS

保留一个 active Seek 和最新 pending Seek。先停止输出、Flush 现有 Decoder，等待双方完成，
再在 Source worker 执行 SeekTo；之后重置 Renderer 缓冲和时钟，按 SML 状态恢复输出。
被后续目标覆盖的请求不发 SeekComplete，最终有效请求完成后发一次。Source 的裸
OnSeekComplete 不单独认定整个 Seek 完成。Stop/Reset 使 operation 失效，旧完成不会恢复输出。
Prepared/Paused Seek 保留状态，视频可输出一帧预览；预览完成再次暂停 Source。

用户暂停、buffering、有效输出暂停分开记录。Buffering 不暂停 Source 拉取；BufferingEnd
仅在 SML 为 Playing 且没有其他阻塞操作时恢复。重复 Pause/Resume 不重复操作输出组件。
EOS 只等待实际创建的轨道，SML 防止重复 Completion。Completed Start 从 0 Seek 重播。

Decoder Flush 保守地重建底层 Codec，以满足现有后端释放旧输入/输出的实际约束；Decoder、
Renderer 对象仍复用。Codec 回调身份随重建更新。普通 Pause/Start 不重建 Codec。
这是为修复已确认的 Flush 生命周期问题，代价是 Seek 延迟可能增加。

### Release

Release 是对象终止，不属于播放状态机。外部线程关闭提交入口，通过 Reset 消息等待同一清理
屏障，之后停止并 Join Player Looper、注销 Handler、销毁 Source worker。StopSync 也等待同一
清理流程。两者的外部并发调用串行化。

必须保留一个拥有者并在外部线程调用 Release，然后释放最后一个 Player 引用。
Listener 所在 Player Looper 不能同步等待自身：StopSync 返回 INVALID_OPERATION，Release
记录错误并返回，不进行最终终止。Listener 可以提交异步控制命令，应把最终 Release 转交外部
拥有者线程。未建立“任意线程直接丢最后一个引用即可安全析构”的新 RAII 契约。

## 状态变量迁移

| 变量/机制 | 处理与职责 |
|---|---|
| 原可写 state_ | 删除，SML 是唯一生命周期来源 |
| public_state_ | 新增 atomic，只作只读公开快照 |
| paused_by_client_、resetting_ | 删除，分别使用 SML Paused、Resetting |
| 原未使用的 Deferred Actions、resume_pending 等 | 删除，改为明确的 Flush/Seek/清理完成协调 |
| pending_start_with_prepare_async_ | 保留，播放意图而非生命周期 |
| paused_for_buffering_ | 保留，与用户暂停独立 |
| output_paused_ | 新增，避免重复操作有效输出状态 |
| source_started_、audio_eos_、video_eos_、flushing_audio_/video_ | 保留，各表示独立资源/流进度 |
| session_、stream_generation_、seek_generation_ | 新增，识别会话与异步操作 |
| cleanup_active_/finishing_、active_seek_/pending_seek_ | 新增，协调完成屏障而非顶层状态 |
| closed_、initialized_、released_ | 对象生命周期，独立于播放状态 |
| configured_audio_only_、audio_only_ | 用户配置与当前会话降级策略；Prepare 恢复配置 |

兼容 State::kStarted 作为 kPlaying 别名；没有 SourceSet、Seeking、Releasing、Released 状态。

## 验证与限制

测试命令从工作区根目录运行，实际结果见下表；不是仅通过编译推断行为。

| 检查 | 实际结果 |
|---|---|
| ninja -C out/Default | 通过 |
| player_unittests | 106/106 通过（含 2026-10-08 查询快照优化） |
| 30 个 PlayerLifecycleTest 重复 20 轮 | 600 次通过（查询快照优化前） |
| aac_offload_unittests | 20/20 通过 |
| media_unittests | 83 项，78 通过，5 失败 |
| MessageTest.*:LooperLifecycleTest.* | 19/19 通过 |
| 真实 H.264 Player 集成测试 | 1/1 通过：完成、重播、Stop/Prepare、暂停 Seek 预览、Reset 换源、Release |
| Android APK / native 完整链接 | 未通过，见下述阻塞 |

可控 Source/Decoder 测试覆盖验收 1–29、31–38 的主要时序，包括 Configure/Flush/Shutdown
延迟、双 Decoder 屏障、Stop 升级 Reset、旧 Prepare/Error/EOS、连续 Seek、Seek 中断、
buffering 与暂停叠加、并发快照和 Release。第 30 项以视频 Sink 替换/移除和 Render 终止测试
覆盖。它们不等于在所有真实网络源和硬件上完整验证全部组合。

media 未通过的均在未修改的 SimplePassthroughCodecTest：DequeueInputBufferAfterStart、
PassthroughDataIntegrity、MultipleFramePassthrough、FlushDuringOperation、
EmptyBufferPassthrough。测试中同步 Dequeue 与 SimpleCodec Start 的输入 buffer 占用行为冲突；
本次没有修改这个后端/测试，也没有单独检出基线运行，因此不宣称已证明属于基线失败。

Android 构建被 base/android 的 MdnsManager.java:61 unused nativeDiscoveries（ErrorProne）
和 native 缺少 CreateAndroidMdnsManagerFromJava 符号阻塞。相关 C++ 对象可以编译；
完整 APK、Android 设备、硬件 Codec、真实 Audio Passthrough 未完成验证。

其他限制和兼容性风险：

- 自定义异步 ContentSource 必须通过基类的 `notify()` 临时提权后发通知，不能缓存
  回调原始指针；同一个 Source 的 Stop 后重新 Prepare 需要自行保证内部操作顺序。
  SeekTo 返回的仍须是实际 Seek 结果。
- Source Notify 代理由 Player 持有到会话清理完成，Source 只持有弱引用；已提权的
  回调可以稍后投递消息，Player 通过 Session ID 过滤。
- 网络阻塞 I/O 没有新增超时/中断机制；Player Looper 保持响应，但同步 Release 必须等待
  Source worker 返回。RTSP/HLS 的真实网络取消压力场景未实测。
- Listener 的同步 Release 调用上下文受到上述明确限制；原显式 Release 所有权约定保留。
- 新增虚函数/状态接口需要下游 C++ 实现重新编译，第三方 Player 子类需实现 GetState。
- GetDuration/GetTrackCount/GetTrackInfo 读取已发布的元数据，不直接访问 Source。
  动态时长通过 Source 元数据通知更新，不保证每次查询即时刷新。SetVolume 仍为原有保存值行为。
- 未运行 ASan/TSan，不能据现有测试宣称不存在所有数据竞争。
- 环境没有 clang-format 18，使用现有 clang-format 21；未修改媒体算法和与状态机无关的功能。

## 依赖及改动文件

Boost.SML 复用工作区预先存在的 `core/boost/sml.hpp`，版本标识 1.2.0，没有新增大型 Boost
依赖。来源和许可证见 `core/boost/README.md`。该 header 在任务开始时已是未跟踪文件；
本次未修改它。构建依赖为私有头文件。

下面文件列表包含本次实现/测试/文档；media/AGENTS.md 是原先未跟踪文件，未改动。

### avp

- `avp/api/content_source/content_source.h`
- `avp/api/player.h`
- `avp/api/player_interface.h`
- `avp/content_source/generic_source.cc`
- `avp/content_source/generic_source.h`
- `avp/content_source/rtsp/rtsp_source.cc`
- `avp/content_source/rtsp/rtsp_source.h`
- `avp/core/BUILD.gn`
- `avp/core/avp_decoder.cc`
- `avp/core/avp_decoder.h`
- `avp/core/avp_decoder_base.cc`
- `avp/core/avp_decoder_base.h`
- `avp/core/avp_passthrough_decoder.cc`
- `avp/core/avp_render.cc`
- `avp/core/avp_render.h`
- `avp/core/avp_render_unittest.cc`
- `avp/core/avp_video_render.h`
- `avp/core/avp_video_render_unittest.cc`
- `avp/core/avplayer.cc`
- `avp/core/avplayer.h`
- `avp/core/avplayer_integration_unittest.cc`
- `avp/core/avplayer_lifecycle_unittest.cc`
- `avp/core/avsync_controller.cc`
- `avp/core/avsync_controller_unittest.cc`
- `avp/core/boost/LICENSE_1_0.txt`
- `avp/core/boost/README.md`
- `avp/core/player_state_machine.h`
- `avp/docs/player_lifecycle.md`

### media

- `media/codec/ffmpeg/ffmpeg_codec.cc`
- `media/codec/ffmpeg/ffmpeg_codec.h`
- `media/foundation/handler_roster.cc`
- `media/foundation/looper.cc`
- `media/foundation/looper.h`
- `media/foundation/message.cc`
- `media/foundation/test/message_unittest.cc`

## 复现命令

```sh
ninja -C out/Default
ninja -C out/Default player_unittests player_integration_unittests aac_offload_unittests media_unittests
out/Default/player_unittests
out/Default/player_unittests --gtest_filter='PlayerLifecycleTest.*' --gtest_repeat=20
out/Default/aac_offload_unittests
out/Default/media_unittests
out/Default/media_unittests --gtest_filter='MessageTest.*:LooperLifecycleTest.*'
ffmpeg -hide_banner -loglevel error -f lavfi -i testsrc2=size=160x90:rate=15 -t 1 -an -c:v libx264 -pix_fmt yuv420p -y /tmp/avp-lifecycle-h264.mp4
AVP_TEST_VIDEO=/tmp/avp-lifecycle-h264.mp4 out/Default/player_integration_unittests
ninja -C out/Debug_arm64 obj/avp/core/avplayer/avplayer.o
```

真实集成测试未配置 AVP_TEST_VIDEO 时会跳过，本次配置了上述实际生成的媒体并执行通过。
最新 AvPlayer Android 对象编译通过，不代表完整 APK 构建通过。
测试日志保存在 /tmp/avp-player-tests.log、/tmp/avp-stress.log、/tmp/avp-media-tests.log、
/tmp/avp-aac-tests.log、/tmp/avp-integration-tests.log 和 /tmp/avp-android-*-build.log。

## 2026-10-08：查询快照与轨道选择优化

删除 SourceSnapshot/query_source_；公开查询不再获取 Source 强引用或调用 Source 方法。
Player Looper 在 Prepare 成功、Source flags/video-size 通知、Seek 完成和轨道选择请求成功时
采集时长与轨道信息，短锁发布 QueryMetadata。开始 Prepare 或资源清理时清空缓存。
准备前、Stop/Reset/Error 清理开始后，GetDuration 返回 INVALID_OPERATION，轨道列表为空。
动态源需通过元数据通知触发更新，不新增定时轮询。

GetTrackInfo 返回独立 MediaMeta 副本，包含 Codec private_data 深拷贝；修改返回值不会影响
缓存或 Source。Source 内部异步更新仍须遵守其元数据读取与通知契约，但应用查询不再与
Source 的 Prepare/Seek/Stop 并发调用。

SelectTrack 保留同步返回 Source 结果的原有接口，内部通过 Player Looper 消息和 ReplyToken
串行执行。Prepared/Playing/Paused/PlaybackCompleted 接受请求；Preparing、Seek 和清理
期间返回 INVALID_OPERATION。越界 index 返回 BAD_VALUE；普通拒绝不触发 Player Error。
Player Looper 回调线程不能同步等待自身，此线程调用 SelectTrack 返回 INVALID_OPERATION。
OK 表示 Source 接受请求，不表示第一帧已经渲染。

同时修复 GenericSource 取消选择时的反向空指针判断，成功取消后立即返回，避免继续重新选择。

本轮新增 5 个单测，覆盖独立元数据与 private_data 副本、清理期间查询、异步选择及结果、
旧会话元数据通知、Seek/清理期间拒绝选择；播放器单测实际执行 106/106 通过。
真实 H.264 集成测试增加时长/轨道缓存查询和取消选择视频轨道的拒绝结果验证，1/1 通过。
Linux 默认构建和 git diff --check 通过。日志：/tmp/avp-query-tests.log、
/tmp/avp-query-integration-tests.log、/tmp/avp-query-default-build.log。

## 2026-10-10：ContentSource 接口收缩

移除 SetSessionNotify：它只是 SetNotify 的重复入口。AvPlayer 持有会话 Notify 代理到
清理完成，再清除该引用；旧回调由 session ID 过滤。

移除 SeekAndWait：仓库内 GenericSource 的 SeekTo 本身等待 Source Looper 应答，
HttpLiveSource 的 SeekTo 同步完成，RTSP 未实现 Seek。Player Source worker 直接调用
SeekTo，并明确其返回值必须是最终结果。异步第三方 Source 需要在 SeekTo 内等待自身工作。

后续将 SetNotify 的参数改为 shared_ptr，ContentSource 基类统一保存 weak_ptr，并提供
受保护的 notify() 提权入口；派生类不再保存或操作 Notify 成员。移除 StopAndWait；
GenericSource::Stop 将清理排入自身 Looper，RTSPSource::Stop 将关闭排入网络线程。
Source worker 仍保证 Player 提交的 Prepare/Seek/Stop 调用顺序，但 Stop 返回不等于
Source 内部工作线程完全退出。Reset/Release 的通知安全依赖弱引用及 Session ID，
Source 自身的最终线程回收由析构负责。
