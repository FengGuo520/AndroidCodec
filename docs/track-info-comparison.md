# TrackInfo 获取方式对比

本文以 AndroidCodec 的 **Video Decode Demo** 和本地 **debugly-ijk**（提交 `2a5114f6`）的 Android 实现为准。两边都从 FFmpeg 的 `AVFormatContext.streams` 获取轨道。Demo 在打开播放会话时把轨道与选中状态一起交给业务层，debugly-ijk 缓存 Native 轨道元数据，并通过单独的接口查询当前选中索引。

## Video Decode Demo

```text
HlsVideoDemuxer.open()
  → avformat_find_stream_info() → 选中视频与音频
  → CopyHlsTrackInfo() → JNI 直接构造 TrackInfo[]
  → CopyHlsMediaInfo() → HlsVideoTrack.mediaInfo
  → HlsVideoPlayback 缓存 MediaInfo 并通知 onMediaInfoChanged
  → VideoDecodeActivity 的 Tracks 面板
```

1. **先选轨，再生成轨道列表。** `nativeOpen()` 探测流后，视频选择最接近目标像素数的一路，距离相同时优先像素数较小的一路。音频用 `av_find_best_stream()`，传入选中的视频流索引作为关联条件。Native 将其他流标记为 `AVDISCARD_ALL`。`CopyHlsTrackInfo()` 仍遍历全部已探测流，所以列表也包含未选中的视频、音频和 FFmpeg 能识别到的字幕。 [视频选轨逻辑](../media-native/src/main/cpp/AVEngine.cpp#L590) · [探测和选轨](../media-native/src/main/cpp/AVEngine.cpp#L2378) · [轨道枚举](../media-native/src/main/cpp/AVEngine.cpp#L521)
2. **JNI 直接构造 Kotlin 对象。** 每个 `TrackInfo` 带原始 `AVStream.index`、轨道类型、编码名、语言、标题、码率和选中状态。视频还带宽高与平均帧率，音频带采样率、声道数与采样格式。 `selected` 通过比较流指针与 `session.track`、`session.audioTrack` 得出。字幕没有被选中，`isDefault` 和 `isForced` 记录的是源数据标记。最后把列表放进 `MediaInfo.trackInfos`，同时返回时长、Seek 能力、总码率等媒体属性。 [JNI 字段映射](../media-native/src/main/cpp/AVEngine.cpp#L541) · [MediaInfo 装配](../media-native/src/main/cpp/AVEngine.cpp#L571) · [TrackInfo 模型](../media-native/src/main/java/com/lovelymaple/codec/video/TrackInfo.kt#L7)
3. **业务查询直接读缓存。** 播放线程拿到 `HlsVideoTrack` 后发布 `MediaInfo`，在配置 MediaCodec 前即可收到第一份数据。 `currentMediaInfo()` 返回缓存，`currentTrackInfo()` 读取其中的轨道列表。Activity 通过 `onMediaInfoChanged` 收到更新，切回 UI 线程后刷新进度控件和 Tracks 弹窗。 [播放线程发布时机](../app/src/main/java/com/lovelymaple/codec/video/HlsVideoPlayback.kt#L142) · [缓存和通知](../app/src/main/java/com/lovelymaple/codec/video/HlsVideoPlayback.kt#L94) · [Activity 接收](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L299)

### HLS 字幕的补充来源

当 FFmpeg 的列表里没有字幕轨时，Demo 在单独线程读取原始 HLS 入口清单，解析 `EXT-X-MEDIA` 中的 `SUBTITLES` 和 `CLOSED-CAPTIONS`。这类条目记录清单声明的语言、名称、分组和 URI 等属性，以 `streamIndex = -1`、`selected = false` 加到列表，再发布一份 `MediaInfo`。Tracks 面板将其标为 `Playlist entry`。这一步读取入口清单，未下载字幕分片，也未按当前视频变体的字幕分组过滤。因此面板里出现某条字幕，只能说明清单声明了该选项。 [补充读取条件与更新](../app/src/main/java/com/lovelymaple/codec/video/HlsVideoPlayback.kt#L55) · [字幕清单解析](../app/src/main/java/com/lovelymaple/codec/video/HlsSubtitleRenditions.kt#L36) · [页面标签](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L153)

## debugly-ijk

```text
FFmpeg AVFormatContext.streams
  → ijkmeta_set_avformat_context_l() 建立 Native IjkMediaMeta
  → getTrackInfo() 调用 getMediaMeta() → JNI 生成 Bundle
  → IjkMediaMeta.parse() → IjkTrackInfo[]

getSelectedTrack(type)
  → JNI 属性查询 → VideoState 的 video_stream / audio_stream / subtitle_stream
```

1. **Native 缓存元数据。** `read_thread()` 选轨并打开组件后，通常调用 `ijkmeta_set_avformat_context_l()` 遍历 `ic->streams` 并写入 `IjkMediaMeta`，同时写入初始选中索引。若启用 `ijkmeta-delay-init`，构建轨道元数据会延后到所需音视频首帧已渲染后由读循环执行。Native 分别记录视频宽高、帧率、SAR，音频采样率和声道布局，以及编码和语言等通用属性。字幕映射为 `timedtext`。 [元数据初始化](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:3286) · [延迟初始化](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:3596) · [轨道字段写入](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ijkmeta.c:195)
2. **Java 查询时通过 Bundle 转换。** 每次调用 `getTrackInfo()`，Java 调用 `getMediaMeta()`，JNI 把当前 Native 媒体元数据和子轨道列表组装成 `Bundle`。Java 解析后构造 `IjkTrackInfo[]`，调用方可通过 `getTrackType()`、`getLanguage()`、`getFormat()` 读取字段。该接口读取已建立的 Native 元数据，无需为这次查询再打开媒体。 [JNI 打包](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/android/ijkplayer_jni.c:644) · [Java 查询入口](/D:/study/Open_Player/debugly-ijk/ijkplayer/android/ijkplayer/ijkplayer-cmake/src/main/java/tv/danmaku/ijk/media/player/IjkMediaPlayer.java:596) · [Bundle 解析](/D:/study/Open_Player/debugly-ijk/ijkplayer/android/ijkplayer/ijkplayer-cmake/src/main/java/tv/danmaku/ijk/media/player/IjkMediaMeta.java:205)
3. **实际选中轨走独立查询。** `getSelectedTrack(type)` 通过属性接口读取 `VideoState` 当前的流索引，默认返回 `-1`。本地版本还提供实验性的 `selectTrack()` 和 `deselectTrack()`，Native 调用流组件的打开或关闭操作。要核对切换后的选中项，应读 `getSelectedTrack()`。Demo 当前只从打开时的轨道对象读取 `selected`，没有运行中切轨入口。 [Java 查询与切轨](/D:/study/Open_Player/debugly-ijk/ijkplayer/android/ijkplayer/ijkplayer-cmake/src/main/java/tv/danmaku/ijk/media/player/IjkMediaPlayer.java:622) · [Native 当前索引](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:4924) · [Native 切换流组件](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:4842)

## 业务接入差异

| 要获取什么 | Video Decode Demo | debugly-ijk |
| --- | --- | --- |
| 当前媒体的轨道列表 | `currentMediaInfo()?.trackInfos` 或 `currentTrackInfo()`，读播放层已有对象 | `getTrackInfo()`，将 Native 缓存转换为 `Bundle` 再生成 Java 对象 |
| 当前实际选中的轨道 | 列表内读取 `selected` 与对应的 `streamIndex`，反映本次会话打开时选中的视频、音频 | `getSelectedTrack(type)`，读取当前 Native 流索引 |
| 列表项身份 | 显式携带 FFmpeg 流索引。清单补充项用 `-1`，多条声明可共用这个值 | Native 选中索引来自 `AVStream`。数组由解析出的轨道元数据生成，构造过程中允许跳过无效条目，查选中轨时要留意数组位置与流索引的区别 |
| HLS 外挂字幕 | FFmpeg 没暴露字幕时补读入口清单，展示声明项 | 本文追踪的 `getTrackInfo()` 从 FFmpeg 暴露的流生成列表，没有额外的入口清单补充步骤 |
| 更新轨道列表 | 首次探测后通知，补到清单字幕后再通知 | 等 Native 元数据就绪后主动调用 `getTrackInfo()` |

例如，HLS 主清单声明了三种语言的外挂字幕，但 FFmpeg 只暴露视频和音频。Demo 可在补读清单后显示三个 `Playlist entry`，这三项都未选中。相同条件下，debugly-ijk 的 `getTrackInfo()` 只返回其 FFmpeg 已暴露的流，`getSelectedTrack(MEDIA_TRACK_TYPE_TIMEDTEXT)` 在没有选中字幕时返回 `-1`。
