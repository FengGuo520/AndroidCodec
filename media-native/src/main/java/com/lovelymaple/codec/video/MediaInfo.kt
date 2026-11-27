package com.lovelymaple.codec.video

import androidx.annotation.Keep

/** Metadata reported for one opened media source. */
@Keep
data class MediaInfo(
    val sourceUrl: String,
    val title: String?,
    val durationUs: Long,
    val seekable: Boolean,
    val segmentFormat: String,
    val totalBitrate: Long,
    val trackInfos: List<TrackInfo>
) {
    val durationMs: Long
        get() = durationUs / 1_000L

    private constructor(
        sourceUrl: String,
        titleUtf8: ByteArray?,
        durationUs: Long,
        seekable: Boolean,
        segmentFormat: String,
        totalBitrate: Long,
        trackInfos: Array<TrackInfo>
    ) : this(
        sourceUrl, titleUtf8?.decodeToString(), durationUs, seekable,
        segmentFormat, totalBitrate, trackInfos.toList()
    )
}
