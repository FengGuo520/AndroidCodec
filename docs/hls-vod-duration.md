# HLS 点播总时长获取报告

**当前 Video Decode Demo 的点播总时长为 212.125 秒。** 实测当前主 m3u8 的三路媒体子列表，每路都包含 43 个分片，`#EXTINF` 的总和均为 `42 × 5.000000 + 2.125000 = 212.125000` 秒。用桌面 FFprobe 打开同一主列表，返回的容器时长也是 `212.125000` 秒。页面按整秒显示为 **`03:32`**。

## 当前主 m3u8

播放地址定义在 `HlsDemoConfig.kt`。以下为 2026-11-27 读取到的主播放列表。每条 `#EXT-X-STREAM-INF` 后面的相对 URI 指向一份媒体子列表。 [工程配置](../app/src/main/java/com/lovelymaple/codec/video/HlsDemoConfig.kt#L4) · [当前主 m3u8](https://v-mps.crazymaplestudios.com/c0063277de3b71f1812ef7e7c57a0102/639ebf70030e45d3bf4a452aa5a5edec.m3u8)

```m3u8
#EXTM3U
#EXT-X-STREAM-INF:PROGRAM-ID=1,BANDWIDTH=1500000,CODECS="mp4a.40.05,hvc1.1.6.L93.90",RESOLUTION=720x1280
video/639ebf70030e45d3bf4a452aa5a5edec-38632476b0de7c8d75bff1df3712145a-video-sd.m3u8
#EXT-X-STREAM-INF:PROGRAM-ID=1,BANDWIDTH=900000,CODECS="mp4a.40.05,hvc1.1.6.L90.90",RESOLUTION=540x960
video/639ebf70030e45d3bf4a452aa5a5edec-9a61785c0923e3105f74fa8f3f248e17-video-ld.m3u8
#EXT-X-STREAM-INF:PROGRAM-ID=1,BANDWIDTH=3000000,CODECS="mp4a.40.05,hvc1.1.6.L120.90",RESOLUTION=1080x1920
video/639ebf70030e45d3bf4a452aa5a5edec-c51816f29d441b890b2aa4ec00f2e33c-video-hd.m3u8
```

这份主列表提供清晰度、编码和带宽，用于找到各路媒体子列表。分片时长位于子列表里。相对 URI 以主列表所在目录为基准解析，例如第一条 `video/...-video-sd.m3u8` 对应下面表格中的 SD 子列表。 [HLS 播放列表规范](https://www.rfc-editor.org/rfc/rfc8216.html#section-4.3.4.2)

## 媒体子列表里怎么算时长

第一路 SD 子列表的尾部如下。`#EXTINF` 指定紧随其后的媒体分片的时长，单位是秒。`#EXT-X-ENDLIST` 表示列表不会再添加分片。 [SD 子列表](https://v-mps.crazymaplestudios.com/c0063277de3b71f1812ef7e7c57a0102/video/639ebf70030e45d3bf4a452aa5a5edec-38632476b0de7c8d75bff1df3712145a-video-sd.m3u8) · [EXTINF 定义](https://www.rfc-editor.org/rfc/rfc8216.html#section-4.3.2.1) · [ENDLIST 定义](https://www.rfc-editor.org/rfc/rfc8216.html#section-4.3.3.4)

```m3u8
#EXTINF:5.000000,
639ebf70030e45d3bf4a452aa5a5edec-38632476b0de7c8d75bff1df3712145a-video-sd-00042.ts
#EXTINF:2.125000,
639ebf70030e45d3bf4a452aa5a5edec-38632476b0de7c8d75bff1df3712145a-video-sd-00043.ts
#EXT-X-ENDLIST
```

| 主列表顺序 | 媒体子列表 | 分辨率 | `EXTINF` 分布 | 总时长 | `ENDLIST` |
| --- | --- | --- | --- | ---: | --- |
| 1 | SD | 720×1280 | 42 个 5 秒，1 个 2.125 秒 | 212.125 秒 | 有 |
| 2 | LD | 540×960 | 42 个 5 秒，1 个 2.125 秒 | 212.125 秒 | 有 |
| 3 | HD | 1080×1920 | 42 个 5 秒，1 个 2.125 秒 | 212.125 秒 | 有 |

这三路分别对应同一集的不同清晰度，每路都独立描述完整时间线。因此总时长取一份媒体子列表的分片时长之和。`#EXT-X-TARGETDURATION:5` 是分片的目标时长，末尾仍应使用实际声明的 `2.125` 秒。按 `43 × 5` 算会得到 `215` 秒，比实际列表多 `2.875` 秒。 [LD 子列表](https://v-mps.crazymaplestudios.com/c0063277de3b71f1812ef7e7c57a0102/video/639ebf70030e45d3bf4a452aa5a5edec-9a61785c0923e3105f74fa8f3f248e17-video-ld.m3u8) · [HD 子列表](https://v-mps.crazymaplestudios.com/c0063277de3b71f1812ef7e7c57a0102/video/639ebf70030e45d3bf4a452aa5a5edec-c51816f29d441b890b2aa4ec00f2e33c-video-hd.m3u8) · [TARGETDURATION 定义](https://www.rfc-editor.org/rfc/rfc8216.html#section-4.3.3.1)

## FFmpeg 在什么时候填入 `duration`

本工程的 FFmpeg 头文件标记为 `n7.1.3-32-g9915eb6`。以 FFmpeg 7.1 上游的 HLS 解封装实现说明这条路径。 [工程版本信息](../media-native/src/main/cpp/lib/ffmpeg/include/libavutil/ffversion.h#L4)

1. `avformat_open_input()` 打开 HLS 输入，HLS 解封装器解析播放列表。解析 `#EXTINF` 时会把秒转换为 `AV_TIME_BASE` 单位并保存到对应分片。解析 `#EXT-X-ENDLIST` 时会把当前子列表标记为 `finished`。 [FFmpeg 播放列表解析](https://ffmpeg.org/doxygen/7.1/hls_8c_source.html#l00965)
2. HLS 读头逻辑检查 `variants[0]->playlists[0]->finished`。条件成立时，将该列表所有 `segments[i]->duration` 相加，写入外层 `AVFormatContext.duration`。时长使用微秒。计算来自列表声明，因而在打开输入阶段就能得到全片时长。FFmpeg 探测流参数时还可能读取部分媒体数据。 [FFmpeg 点播时长计算](https://ffmpeg.org/doxygen/7.1/hls_8c_source.html#l02035) · [AVFormatContext.duration](https://ffmpeg.org/doxygen/7.1/structAVFormatContext.html)
3. 当前主列表第一路是 **SD 720×1280**。随后 Demo 才按 `DEFAULT_VIDEO_PIXEL_COUNT = 960L * 540L` 选择视频流，选中的是第二路 **LD 540×960**。当前三路时长一致，所以播放 LD 时显示的容器总时长也是 `212.125` 秒。若日后某个资源的子列表时长不同，可以逐路核对 `EXTINF` 的合计，判断是否出现了第一路容器时长与实际选中流时间线的差异。 [工程选流入口](../media-native/src/main/cpp/AVEngine.cpp#L2301) · [默认分辨率选流记录](hls-video-stream-selection.md)

## 总时长从 Native 传到页面的过程

```text
HLS 子列表中的 EXTINF（秒）
  → FFmpeg AVFormatContext.duration（微秒）
  → JNI 构造 HlsVideoTrack.durationUs（Long，微秒）
  → HlsVideoPlayback.onTimeline(durationUs, seekable)
  → VideoDecodeActivity.durationMs（毫秒）
  → SeekBar.max 和右侧的总时长文字
```

| 层级 | 当前处理 | 本例的值 |
| --- | --- | ---: |
| FFmpeg | 将第一路已结束子列表的分片时长相加 | `212125000 µs` |
| JNI | `std::max<int64_t>(0, session.input->duration)`，放入 `HlsVideoTrack` | `212125000 µs` |
| 播放回调 | 解封装得到轨道后调用 `onTimeline(track.durationUs, track.seekable)` | `212125000 µs` |
| 页面内部 | 除以 `1000` 转成毫秒，并限制在 `Int` 可表示的范围 | `212125 ms` |
| 进度条 | 用毫秒时长设置 `SeekBar.max` | `212125` |
| 时间文字 | 将毫秒值用整数除法转成秒，再用 `DateUtils.formatElapsedTime()` 格式化 | `03:32` |

进入页面时还没有打开播放源，`durationMs` 初始为 `0`，右侧显示 `--:--`。点 Play HLS、收到有效时长后才显示总时长。`03:32` 是显示精度，进度条仍保留到毫秒。 [Native 取值和可 Seek 标记](../media-native/src/main/cpp/AVEngine.cpp#L2355) · [播放回调](../app/src/main/java/com/lovelymaple/codec/video/HlsVideoPlayback.kt#L131) · [页面接收时长](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L238) · [时间显示](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L153)

总时长、媒体起点和当前位置分别表示不同的值。本次 FFprobe 报告的 `start_time = 1.400000` 秒表示媒体时间线的起点。播放器计算**当前位置**时用当前播放 PTS 减去媒体起点。**总时长**直接使用 FFmpeg 提供的 `duration`，仍为 `212.125` 秒。 [媒体起点来源](../media-native/src/main/cpp/AVEngine.cpp#L2311) · [实时播放进度对比报告](playback-position-comparison.md)

## 未知时长和进度拖动

- 对仍在更新的直播或事件列表，当前列表中的 `EXTINF` 合计只能说明这份列表覆盖的时长。FFmpeg 上述点播计算依赖 `finished`，完整节目时长未知时，Demo 显示 `--:--`。
- Native 要求 `durationUs > 0`，且输入没有 `AVFMTCTX_UNSEEKABLE` 标记，才把 `seekable` 置为真。UI 还会检查播放会话是否存在、是否正在停止和总时长是否有效，然后决定能否拖动。 [Native 条件](../media-native/src/main/cpp/AVEngine.cpp#L2355) · [页面条件](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L119)
- Demo 把用户的 Seek 目标限制在 `0` 到 `durationMs - 250` 毫秒之间。这是进度拖动的边界处理，页面总时长仍使用原值。 [Seek 边界](../app/src/main/java/com/lovelymaple/codec/video/VideoDecodeActivity.kt#L210)

## 如何复查

在工程根目录用 PowerShell 读取当前主列表，解析第一路媒体子列表，按十进制累计 `EXTINF`。这一步只读取两个 m3u8 文本。

```powershell
$config = Get-Content 'app/src/main/java/com/lovelymaple/codec/video/HlsDemoConfig.kt' -Raw
[uri]$masterUrl = [regex]::Match($config, '(?m)^internal const val HLS_URL = "([^"]+)"').Groups[1].Value
$master = @(curl.exe -fsSL --max-time 15 $masterUrl.AbsoluteUri)
if ($LASTEXITCODE -ne 0) { throw '读取主列表失败' }
$variantTag = $master | Select-String '^#EXT-X-STREAM-INF:' | Select-Object -First 1
if (!$variantTag -or $variantTag.LineNumber -ge $master.Count) { throw '未找到媒体子列表' }
$childUrl = [uri]::new($masterUrl, $master[$variantTag.LineNumber].Trim())
$child = @(curl.exe -fsSL --max-time 15 $childUrl.AbsoluteUri)
if ($LASTEXITCODE -ne 0) { throw '读取媒体子列表失败' }
$segmentDurations = @($child | ForEach-Object {
    if ($_ -match '^#EXTINF:([^,]+)') {
        [decimal]::Parse($Matches[1], [Globalization.CultureInfo]::InvariantCulture)
    }
})
[decimal]$totalSeconds = 0
foreach ($segmentDuration in $segmentDurations) { $totalSeconds += $segmentDuration }
"Segments: $($segmentDurations.Count), duration: $totalSeconds seconds"
```

再用 `ffprobe` 打开同一主列表，独立核对容器时长。实测使用的是桌面 FFprobe 6.0。

```powershell
ffprobe -v error -rw_timeout 8000000 `
    -show_entries format=format_name,start_time,duration -of json $masterUrl.AbsoluteUri
```

本次实测输出为 `format_name=hls`、`start_time=1.400000`、`duration=212.125000`。同一个地址后续若调整片源或重新切片，可以直接用以上步骤复查。
