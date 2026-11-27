# 实时播放进度报告

本文记录 AndroidCodec 的 **Video Decode Demo** 和本地 `debugly-ijk`（提交 `2a5114f6`）怎样取得实时播放位置、更新进度条，以及在暂停和 Seek 期间怎样处理进度。两者默认以音频为主时钟，核心差异在于如何把音频输出进度换算到媒体时间线上。

## Video Decode Demo 的进度链路

```text
FFmpeg 提供包 PTS、媒体起点和总时长
  → AAC 解码成 PCM，写入 AudioTrack 时记录帧号与 PTS 的对应关系
  → AudioTrack 提供输出帧位置，AudioClock 将帧号换算为当前音频 PTS
  → HlsVideoPlayback.currentPositionUs() 换算为从片头算起的进度
  → VideoDecodeActivity 每 200 ms 读取一次，更新进度条和时间文字
```

1. **建立时间线。** `:media-native` 解封装时把 `AVPacket` 的 PTS 从各流的 `time_base` 转为微秒。媒体起点优先用 `AVFormatContext.start_time`，缺失时用所选视频流的 `start_time`，再缺失时保留 `0`。总时长来自 `AVFormatContext.duration`，通过 `onTimeline` 交给页面。 [媒体起点](../media-native/src/main/cpp/AVEngine.cpp#L2311) · [总时长](../media-native/src/main/cpp/AVEngine.cpp#L2355) · [包时间戳](../media-native/src/main/cpp/AVEngine.cpp#L2389)
2. **记录音频帧和媒体 PTS 的映射。** PCM 写入成功后，`AudioClock.onWritten()` 根据该块的 PTS、块内偏移和累计写入帧数记录锚点。计算当前媒体 PTS 时，取当前帧对应的锚点，再按采样率累加帧间时长。 [PCM 写入](../app/src/main/java/com/lovelymaple/codec/video/HlsAudioPlayback.kt#L186) · [锚点和换算](../app/src/main/java/com/lovelymaple/codec/video/HlsAudioPlayback.kt#L268)
3. **读取音频输出进度。** `AudioTrack.getTimestamp()` 提供输出帧号及对应的单调时钟时间。代码检查时间戳是否来自本次恢复播放之后，以及距当前时间是否在 500 ms 内。有效时按采样率推算当前帧号，否则用 `playbackHeadPosition`。结果受上次位置和已写入帧数约束，防止帧号倒退或越过写入边界。 [输出帧位置](../app/src/main/java/com/lovelymaple/codec/video/HlsAudioPlayback.kt#L285) · [Android AudioTrack API](https://developer.android.com/reference/android/media/AudioTrack#getTimestamp(android.media.AudioTimestamp))
4. **换算进度并更新 UI。** `currentPositionUs()` 计算 `max(本次会话起播位置, 当前音频 PTS - 媒体起点)`。没有可用音频时钟时，取 `MediaCodec.OnFrameRenderedListener` 记录的最近已显示视频 PTS，同样扣除起点。主线程每 200 ms 读取一次并转为毫秒。暂停、拖动和停止中暂停自动更新进度。拖动时先显示目标时间，触摸松开后重开播放会话并从目标位置 Seek。 [进度读取](../app/src/main/java/com/lovelymaple/codec/video/HlsVideoPlayback.kt#L73) · [视频渲染回调](../app/src/main/java/com/lovelymaple/codec/video/HlsVideoPlayback.kt#L221) · [UI 刷新](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L38) · [拖动处理](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L64)

## debugly-ijk 的进度链路

```text
Android MediaController
  → IjkVideoView.getCurrentPosition()
  → IjkMediaPlayer.getCurrentPosition() → JNI
  → ijkmp_get_current_position() → ffp_get_current_position_l()
  → get_master_clock() → audclk / vidclk / extclk
```

1. **音频回调建立主时钟。** `audio_clock` 先取当前解码音频帧的结束 PTS。音频输出回调再扣除应用侧尚未交给输出端的 PCM 时长和 `SDL_AoutGetLatencySeconds()` 提供的输出延迟。结果作为该回调时刻的 `audclk`。输出延迟可以由后端提供，公共层的默认估算是两个音频输出缓冲区的时长。 [音频帧结束 PTS](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:2599) · [音频回调](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:2685) · [延迟默认值](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:2793)
2. **两次回调之间推算时间。** `get_clock()` 用单调时钟和时钟速率，把锚点推进到当前时刻。暂停期间返回保存的 PTS。队列序列号发生变化时，旧时钟失效。默认使用 `audclk`，纯视频在打开流时切到 `vidclk`，视频刷新逻辑用待显示帧的 PTS 更新该时钟。 [时钟读取](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:1063) · [视频时钟更新](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:1290) · [纯视频切换](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:3266)
3. **返回片头相对进度。** `ffp_get_current_position_l()` 将主时钟从秒转为毫秒，并减去有效且为正的媒体起点，默认最小为 `0`。主时钟无效时用 `seek_pos`。启用 `no-time-adjust` 时直接返回换算后的流时间。Seek 请求等待期间，`ijkmp_get_current_position()` 直接给出目标 `seek_msec`，完成事件处理后再走主时钟。 [进度换算](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:4422) · [Seek 期间的进度](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ijkplayer.c:609)
4. **示例 UI 负责轮询。** `IjkVideoView.getCurrentPosition()` 转调播放器。Android 系统的 `MediaController` 在控制栏可见、播放中且未拖动时安排下一次刷新，把位置换算为进度条的 `0–1000`，并尽量在下一整秒附近刷新。 [示例页入口](/D:/study/Open_Player/debugly-ijk/ijkplayer/android/ijkplayer/ijkplayer-example/src/main/java/tv/danmaku/ijk/media/example/widget/media/IjkVideoView.java:844) · [AOSP MediaController](https://raw.githubusercontent.com/aosp-mirror/platform_frameworks_base/master/core/java/android/widget/MediaController.java)

## 对比

| 项目 | Video Decode Demo | debugly-ijk |
| --- | --- | --- |
| 音频主时钟 | 从 `AudioTrack` 取得输出帧位置，按 PCM 锚点换算媒体 PTS | 从音频帧结束 PTS 扣除待输出 PCM 时长和输出延迟，回调间用单调时钟推算 |
| 视频位置 | 音频时钟不可用时，用最近一帧已渲染的视频 PTS | 纯视频时用 `vidclk`，视频刷新时更新 PTS，两帧之间可按时钟推算 |
| 媒体起点 | 减去 `mediaStartUs`，本次会话位置至少为 Seek 目标 | 默认减去正的 `AVFormatContext.start_time`，结果至少为零，可配置返回原始流时间 |
| Seek 期间 | 拖动时预览时间，松手后立即显示目标，旧播放会话结束后从目标位置开启新会话 | Native 已收到 Seek 请求但尚未完成时，`getCurrentPosition()` 返回目标 `seek_msec` |
| UI 刷新 | 主线程每 200 ms 读取位置，进度条单位为毫秒 | Android 示例在整秒附近读取位置，将毫秒位置按总时长映射到 `0–1000` |
| 总时长 | FFmpeg `AVFormatContext.duration`，经 JNI 传微秒，再转为毫秒 | 同一 FFmpeg 字段，Native 转为毫秒后返回 |

例如媒体起点为 `1.5 s`，主时钟为 `31.5 s`，两者默认都显示 `00:30`。差别发生在取得 `31.5 s` 的过程，UI 刷新间隔只决定进度显示多久更新一次。下载了多少数据由缓存统计负责，播放进度则表示已经播放到媒体时间线的哪个位置。
