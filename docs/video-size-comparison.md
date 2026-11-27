# 如何获取当前播放视频的宽高

本文梳理 AndroidCodec 的 **Video Decode Demo** 和本地 **debugly-ijk**（提交 `2a5114f6`）在 Android 上的宽高来源、回调时机和业务接口。两个工程都能在准备阶段从 FFmpeg 选中的视频轨拿到宽高。排查 TV 硬解时，还需要看 MediaCodec 的输出格式和裁剪范围。

## Video Decode Demo

```text
avformat_find_stream_info()
  → SelectHlsVideoStream() 选出视频轨
  → session.track->codecpar->width / height
  → JNI 构造 HlsVideoTrack
  → HlsVideoPlayback.onVideoSize(width, height)
  → VideoDecodeActivity 保存尺寸并调整 SurfaceView 布局
```

1. **打开媒体、探测并选轨。** `nativeOpen()` 调用 `avformat_find_stream_info()` 后，遍历宽高有效的视频流，选出 `width × height` 最接近目标像素数的一路。距离相同时选像素数较小的一路。目标像素数为 `0` 时，选中有有效宽高的最小分辨率。如果没有宽高有效的候选，才回退到 `av_find_best_stream()`。 [选轨算法](../media-native/src/main/cpp/AVEngine.cpp#L513) · [探测并绑定轨道](../media-native/src/main/cpp/AVEngine.cpp#L2301)
2. **把选中轨道的参数交给 Kotlin。** JNI 从 `session.track->codecpar` 读取 `width`、`height`、编码格式和解码配置等字段，构造 `HlsVideoTrack`。同一播放会话后续按 `session.track->index` 过滤视频包，因此这组宽高对应实际送入解码器的视频轨。 [JNI 构造轨道对象](../media-native/src/main/cpp/AVEngine.cpp#L2343) · [视频包过滤](../media-native/src/main/cpp/AVEngine.cpp#L2377) · [Kotlin 轨道定义](../media-native/src/main/java/com/lovelymaple/codec/video/HlsVideoDemuxer.kt#L6)
3. **解码线程回调业务层。** 读取线程将轨道对象放入队列，解码线程取出并确认轨道为带 VPS、SPS 和 PPS 的 HEVC 后，调用 `onVideoSize(track.width, track.height)`，随后才用同一组宽高创建 `MediaFormat` 并配置解码器。业务在收到回调时已经知道选中轨道的分辨率，解码器仍可能在接下来的配置阶段失败。 [读取轨道](../app/src/main/java/com/lovelymaple/codec/video/HlsVideoPlayback.kt#L90) · [宽高回调和解码配置](../app/src/main/java/com/lovelymaple/codec/video/HlsVideoPlayback.kt#L123)
4. **页面在主线程应用宽高。** `VideoDecodeActivity` 在 `runOnUiThread` 内检查回调是否来自当前播放实例，以及宽高是否都大于零。通过后保存为 `Size`，按视口宽度乘以 `height / width` 计算视频区域的高度。`SurfaceHolder.surfaceChanged()` 收到的是 Surface 尺寸，当前页面的该方法为空实现。 [业务回调](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L248) · [布局计算](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L163) · [Surface 回调](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L82)

目前 Demo 的业务入口是 `onVideoSize(width, height)`，低层调用者也可以从 `HlsVideoDemuxer.open()` 的返回值读取 `HlsVideoTrack.width/height`。同一会话的解码循环只处理有效输出缓冲区，未处理 `INFO_OUTPUT_FORMAT_CHANGED`，因此即使 MediaCodec 更新输出格式，页面也继续使用已收到的轨道宽高。 [解封装接口](../media-native/src/main/java/com/lovelymaple/codec/video/HlsVideoDemuxer.kt#L76) · [视频解码输出](../app/src/main/java/com/lovelymaple/codec/video/HlsVideoPlayback.kt#L289)

## debugly-ijk

```text
选中的 AVStream（is->video_st）
  → FFP_MSG_VIDEO_SIZE_CHANGED + FFP_MSG_SAR_CHANGED
  → JNI 转发 MEDIA_SET_VIDEO_SIZE / MEDIA_SET_VIDEO_SAR
  → IjkMediaPlayer.EventHandler 更新缓存
  → OnVideoSizeChangedListener / getVideoWidth() / getVideoHeight()
```

1. **准备阶段发布宽高和 SAR。** `read_thread()` 从 `is->video_st->codecpar` 取宽高与像素宽高比（SAR），分别发尺寸和 SAR 消息，再发 `FFP_MSG_PREPARED`。JNI 将 Native 消息转发给 Java。播放器优先用创建时线程的 Looper 派发事件，没有时用主线程 Looper。 [Native 准备阶段](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:3319) · [JNI 转发](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/android/ijkplayer_jni.c:926) · [事件线程](/D:/study/Open_Player/debugly-ijk/ijkplayer/android/ijkplayer/ijkplayer-cmake/src/main/java/tv/danmaku/ijk/media/player/IjkMediaPlayer.java:233)
2. **业务可监听，也可读缓存。** `MEDIA_SET_VIDEO_SIZE` 更新 `mVideoWidth/mVideoHeight` 后通知监听器。业务可以注册 `setOnVideoSizeChangedListener()`，回调带 `width`、`height`、`sarNum`、`sarDen`，也可通过 `getVideoWidth()/getVideoHeight()` 查询已缓存的值。SAR 消息独立处理，即使宽高相同也会再次通知监听器。示例 `IjkVideoView` 接到通知后更新渲染控件的尺寸和 SAR。 [尺寸事件](/D:/study/Open_Player/debugly-ijk/ijkplayer/android/ijkplayer/ijkplayer-cmake/src/main/java/tv/danmaku/ijk/media/player/IjkMediaPlayer.java:1009) · [SAR 事件](/D:/study/Open_Player/debugly-ijk/ijkplayer/android/ijkplayer/ijkplayer-cmake/src/main/java/tv/danmaku/ijk/media/player/IjkMediaPlayer.java:1044) · [宽高查询](/D:/study/Open_Player/debugly-ijk/ijkplayer/android/ijkplayer/ijkplayer-cmake/src/main/java/tv/danmaku/ijk/media/player/IjkMediaPlayer.java:650) · [示例 UI](/D:/study/Open_Player/debugly-ijk/ijkplayer/android/ijkplayer/ijkplayer-example/src/main/java/tv/danmaku/ijk/media/example/widget/media/IjkVideoView.java:398)
3. **查询轨道身份和轨道宽高。** `getSelectedTrack(MEDIA_TRACK_TYPE_VIDEO)` 返回当前 Native 视频流索引 `video_stream`。`getTrackInfo()` 从媒体元数据构建轨道列表，视频项的宽高来自各轨 `codecpar`。这组 API 用于查询轨道，尺寸监听和 getter 则反映播放器最近上报的尺寸。 [轨道 API](/D:/study/Open_Player/debugly-ijk/ijkplayer/android/ijkplayer/ijkplayer-cmake/src/main/java/tv/danmaku/ijk/media/player/IjkMediaPlayer.java:596) · [选中流索引](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:4924) · [轨道宽高来源](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ijkmeta.c:236)
4. **播放中也可能收到帧尺寸通知。** `queue_picture()` 发现入队帧的宽高与队列槽记录的宽高不同时会发尺寸消息。Android MediaCodec 路径给帧填入的是 `frame_width/frame_height`，这些值由 `codecpar` 初始化，内部应用 90° 或 270° 旋转时会交换宽高。两个硬解输出处理分支都读了 MediaCodec 输出宽高和 crop 并打印日志，其中直接用输出宽高更新帧尺寸和发业务通知的代码被注释。 [帧入队通知](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/ff_ffplay.c:1613) · [硬解尺寸初始化](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/android/pipeline/ffpipenode_android_mediacodec_vdec.c:382) · [填入帧结构](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/android/pipeline/ffpipenode_android_mediacodec_vdec.c:438) · [输出处理分支一](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/android/pipeline/ffpipenode_android_mediacodec_vdec.c:1099) · [输出处理分支二](/D:/study/Open_Player/debugly-ijk/ijkplayer/ijkmedia/ijkplayer/android/pipeline/ffpipenode_android_mediacodec_vdec.c:1272)

## 两个工程的业务接口对比

| 业务问题 | Video Decode Demo | debugly-ijk |
| --- | --- | --- |
| 打开媒体后怎样拿到选中轨宽高 | `onVideoSize(width, height)`，数据来自 `HlsVideoTrack` | `OnVideoSizeChangedListener` 的准备阶段通知，数据来自选中轨的 `codecpar` |
| 怎样主动查询 | 解封装调用方读取 `HlsVideoDemuxer.open()` 的返回值，页面使用已缓存的 `Size` | `getVideoWidth()/getVideoHeight()` 读播放器缓存。用 `getSelectedTrack()`、`getTrackInfo()` 查询选中流与轨道元数据 |
| 播放中何时更新 | 当前会话只在配置解码器前通知一次 | 入队帧的宽高与槽位记录不同时可以再次通知，SAR 消息也会触发通知 |
| 业务能否直接收到 Android 硬解输出宽高和 crop | 视频解码循环未接入输出格式变化 | 硬解分支读出并打印这些字段，直接更新尺寸和通知的代码处于注释状态 |

## 排查 TV 时怎样读取实际输出尺寸

- **轨道分辨率**取选中的 `codecpar->width/height`，用来确认 HLS 主清单最终选中了哪一路，也可用于起播前布局。
- **解码输出帧尺寸**在同步解码的 `dequeueOutputBuffer()` 返回 `INFO_OUTPUT_FORMAT_CHANGED` 时，从 `codec.outputFormat` 读取 `KEY_WIDTH`、`KEY_HEIGHT`。这是解码阶段才能取得的数据。 [Android MediaCodec 输出格式事件](https://developer.android.com/reference/android/media/MediaCodec#INFO_OUTPUT_FORMAT_CHANGED)
- **裁剪后的画面尺寸**按输出格式中的 crop 计算。当左右边界都存在时，宽度为 `crop-right - crop-left + 1`。上下边界都存在时，高度为 `crop-bottom - crop-top + 1`。缺少对应的一对边界时，取该轴的输出帧尺寸。裁剪尺寸以旋转前的坐标计算，页面显示比例还可能受旋转和 SAR 影响。 [Android MediaCodec 输出帧和裁剪说明](https://developer.android.com/reference/android/media/MediaCodec#accessing-raw-video-bytebuffers-on-older-devices)

例如，TV 日志中出现 `4096 × 2176` 时，应同时核对该次会话的 FFmpeg 选中轨宽高、配置进 MediaCodec 的宽高，以及 `onChanged` 同条输出格式里的 crop。单条输出宽高日志无法确定可见画面的尺寸，也无法单独确认花屏原因。
