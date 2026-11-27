package com.lovelymaple.codec.video

import androidx.annotation.Keep

@Keep
class HlsVideoTrack(
    val codec: String,
    val width: Int,
    val height: Int,
    val codecConfig: ByteArray,
    val audio: HlsAudioTrack?,
    val startUs: Long,
    val mediaInfo: MediaInfo
) {
    val segmentFormat: String
        get() = mediaInfo.segmentFormat
    val durationUs: Long
        get() = mediaInfo.durationUs
    val seekable: Boolean
        get() = mediaInfo.seekable

    fun hevcParameterSets(): Set<String> {
        if (codec != "hevc") return emptySet()

        val types = mutableSetOf<String>()
        for (index in 2 until codecConfig.lastIndex) {
            if (codecConfig[index - 2] != 0.toByte() || codecConfig[index - 1] != 0.toByte() ||
                codecConfig[index] != 1.toByte()
            ) continue

            when ((codecConfig[index + 1].toInt() shr 1) and 0x3f) {
                32 -> types.add("VPS")
                33 -> types.add("SPS")
                34 -> types.add("PPS")
            }
        }
        return types
    }
}

@Keep
class HlsAudioTrack(
    val codec: String,
    val sampleRate: Int,
    val channelCount: Int,
    val codecConfig: ByteArray
)

@Keep
class HlsSample(
    val data: ByteArray,
    val ptsUs: Long,
    val dtsUs: Long,
    val isKeyFrame: Boolean,
    val sourcePosition: Long,
    val segmentsOpened: Int,
    val firstSegmentEnd: Long,
    val isAudio: Boolean
) {
    val crossedFirstSegment: Boolean
        get() = segmentsOpened >= 2 && firstSegmentEnd > 0 && sourcePosition >= firstSegmentEnd
}

@Keep
class HlsVideoDemuxer : AutoCloseable {
    private companion object {
        init {
            System.loadLibrary("codec")
        }
    }

    private var handle = nativeCreate()
    private var openAttempted = false
    private var opened = false

    @Volatile
    var isCancelled = false
        private set

    // The reading thread owns open, read and close. Cancel may also run on the UI thread.
    fun open(
        url: String,
        targetPixelCount: Long,
        observeSegments: Boolean = true,
        includeAudio: Boolean = false
    ): HlsVideoTrack {
        check(handle != 0L && !openAttempted)
        openAttempted = true
        val track = nativeOpen(handle, url, targetPixelCount, observeSegments, includeAudio)
        opened = true
        return track
    }

    fun readSample(): HlsSample? {
        check(handle != 0L && opened)
        return nativeReadSample(handle)
    }

    fun seekTo(positionUs: Long) {
        check(handle != 0L && opened)
        nativeSeek(handle, positionUs)
    }

    @Synchronized
    fun cancel() {
        if (handle != 0L) {
            isCancelled = true
            nativeCancel(handle)
        }
    }

    @Synchronized
    override fun close() {
        if (handle != 0L) {
            nativeClose(handle)
            handle = 0
        }
    }

    private external fun nativeCreate(): Long
    private external fun nativeOpen(
        handle: Long,
        url: String,
        targetPixelCount: Long,
        observeSegments: Boolean,
        includeAudio: Boolean
    ): HlsVideoTrack
    private external fun nativeReadSample(handle: Long): HlsSample?
    private external fun nativeSeek(handle: Long, positionUs: Long)
    private external fun nativeCancel(handle: Long)
    private external fun nativeClose(handle: Long)
}
