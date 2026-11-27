# HLS 默认分辨率选流

Video Decode Demo 接收 HLS 主播放列表时，可能探测到多路视频。本例的主列表声明了 960×470、1280×626 和 1920×940 三档。原先视频选流调用 `av_find_best_stream()` 并传入 `-1`，由 FFmpeg 自动选择。这条资源实测选中了 960×470。现在应用按设定的目标像素数选流，探测、解封装和播放共用同一规则。

## 设置目标像素数

在 `HlsDemoConfig.kt` 中修改 `DEFAULT_VIDEO_PIXEL_COUNT`。首页的 **HLS Diagnostics** 和 **Video Decode Demo** 共用这份配置。以下以之前验证过的横屏主列表为例。[配置位置](../app/src/main/java/com/lovelymaple/codec/video/HlsDemoConfig.kt#L3)

```kotlin
const val DEFAULT_VIDEO_PIXEL_COUNT = 1280L * 626
```

示例目标为 801,280 像素。`L` 让乘法从一开始就使用 `Long`，JNI 则通过 `jlong` 把目标传给 C++。比较使用 `width × height`，因此横竖方向互换的两路流会得到相同的像素数。相同像素数的流按遍历顺序保留先遇到的一路。

设为 `0L` 时，和零的差就是流自身的像素数，因此会选像素数最小的一路。示例主列表会选 960×470。负值同样按 `0` 处理。

## FFmpeg 中的选流过程

1. `avformat_open_input()` 打开 HLS 主列表，`avformat_find_stream_info()` 探测流信息。选流发生在探测之后，此时从 `AVStream::codecpar` 读取视频宽高。
2. `SelectHlsVideoStream()` 遍历 `AVFormatContext::streams`，遍历上限为 `nb_streams`。只比较类型为视频且宽高均大于零的流。
3. 用 64 位整数计算每路的 `pixels = width × height`，比较 `abs(pixels - target)`。差值最小的流胜出。差值相同时，选像素数较小的一路。
4. 找不到任何宽高有效的视频流时，回退到 `av_find_best_stream()`。成功时返回的是 FFmpeg 的 `stream_index`，供后续取包和关联音频使用。

同一个 `SelectHlsVideoStream()` 同时用于 `ProbeHlsVideo()` 和原生解封装入口。探测只统计选中视频流的样本。播放通过解封装入口打开流，优先查找与选中视频关联的音频，再把其余流设为 `AVDISCARD_ALL`。这里的选择在每次打开输入时执行，播放期间没有按网速切换清晰度的逻辑。[选流函数](../media-native/src/main/cpp/AVEngine.cpp#L513) · [解封装入口](../media-native/src/main/cpp/AVEngine.cpp#L2264)

## 用示例主列表计算

| 视频档位 | 像素数 | 与目标 801,280 的差 | 与目标 0 的差 |
| --- | ---: | ---: | ---: |
| LD 960×470 | 451,200 | 350,080 | **451,200** |
| SD 1280×626 | 801,280 | **0** | 801,280 |
| HD 1920×940 | 1,804,800 | 1,003,520 | 1,804,800 |

## 验证记录

- **目标为 `1280L * 626`**。Debug 构建通过。手机上用这条主列表探测到 `Video stream #2 / 6 streams`，读出 12 个样本。解封装跨过了第一个 MPEG-TS 分片。实际播放日志显示 `HEVC 1280x626`，确认硬解有帧输出且音频时间戳推进。
- **目标为 `0`**。在手机上单独运行选流函数，用模拟流把 HD 放在第一路，结果仍选中像素数最小的 LD。同一测试也验证了精确匹配和差值相同时选较小一路。上表的零目标结果是按示例主列表的分辨率计算得出。
