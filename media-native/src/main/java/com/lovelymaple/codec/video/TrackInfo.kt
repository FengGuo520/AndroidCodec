package com.lovelymaple.codec.video

import androidx.annotation.Keep

/** One demuxed track or a subtitle rendition declared by an HLS playlist. */
@Keep
data class TrackInfo(
    val streamIndex: Int,
    val type: Type,
    val codecName: String? = null,
    val language: String? = null,
    val title: String? = null,
    val selected: Boolean = false,
    val width: Int = 0,
    val height: Int = 0,
    val sampleRate: Int = 0,
    val channelCount: Int = 0,
    val audioSampleFormat: String? = null,
    val bitrate: Long = 0,
    val frameRate: Double = 0.0,
    val isDefault: Boolean = false,
    val isForced: Boolean = false,
    val groupId: String? = null,
    val playlistUrl: String? = null
) {
    enum class Type { VIDEO, AUDIO, SUBTITLE }

    companion object {
        const val NO_STREAM_INDEX = -1
    }

    private constructor(
        streamIndex: Int,
        nativeType: String,
        codecName: String?,
        languageUtf8: ByteArray?,
        titleUtf8: ByteArray?,
        selected: Boolean,
        width: Int,
        height: Int,
        sampleRate: Int,
        channelCount: Int,
        audioSampleFormat: String?,
        bitrate: Long,
        frameRate: Double,
        isDefault: Boolean,
        isForced: Boolean
    ) : this(
        streamIndex = streamIndex,
        type = when (nativeType) {
            "video" -> Type.VIDEO
            "audio" -> Type.AUDIO
            "subtitle" -> Type.SUBTITLE
            else -> error("Unsupported track type: $nativeType")
        },
        codecName = codecName,
        language = languageUtf8?.decodeToString(),
        title = titleUtf8?.decodeToString(),
        selected = selected,
        width = width,
        height = height,
        sampleRate = sampleRate,
        channelCount = channelCount,
        audioSampleFormat = audioSampleFormat,
        bitrate = bitrate,
        frameRate = frameRate,
        isDefault = isDefault,
        isForced = isForced
    )
}
