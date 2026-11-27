package com.lovelymaple.codec.video

import java.net.HttpURLConnection
import java.net.URL

internal object HlsSubtitleRenditions {
    private const val MAX_CHARS = 512 * 1024
    private const val TIMEOUT_MS = 4_000
    private val attribute = Regex("""(?:^|,)\s*([A-Z0-9-]+)=("[^"]*"|[^,]*)""")

    // Some HLS demuxers omit sidecar subtitles from AVFormatContext.streams.
    // Read only the entry playlist and keep these declarations unselected.
    fun load(url: String): List<TrackInfo> {
        val connection = URL(url).openConnection() as HttpURLConnection
        try {
            connection.connectTimeout = TIMEOUT_MS
            connection.readTimeout = TIMEOUT_MS
            val deadline = System.nanoTime() + TIMEOUT_MS * 1_000_000L
            connection.inputStream.bufferedReader(Charsets.UTF_8).use { reader ->
                val manifest = StringBuilder()
                val chunk = CharArray(4_096)
                while (manifest.length < MAX_CHARS && !Thread.currentThread().isInterrupted &&
                    System.nanoTime() < deadline
                ) {
                    val count = reader.read(chunk, 0, chunk.size)
                    if (count < 0) return parse(manifest.lineSequence(), connection.url)
                    manifest.append(chunk, 0, count)
                }
                return emptyList()
            }
        } finally {
            connection.disconnect()
        }
    }

    fun parse(lines: Sequence<String>, base: URL): List<TrackInfo> {
        val iterator = lines.iterator()
        if (!iterator.hasNext() || iterator.next().removePrefix("\uFEFF").trim() != "#EXTM3U") return emptyList()

        return iterator.asSequence()
            .map(String::trim)
            .filter { it.startsWith("#EXT-X-MEDIA:") }
            .mapNotNull { line ->
                val attributes = attribute.findAll(line.substringAfter(':')).associate {
                    it.groupValues[1] to it.groupValues[2].removeSurrounding("\"")
                }
                val type = attributes["TYPE"]
                if (type != "SUBTITLES" && type != "CLOSED-CAPTIONS") return@mapNotNull null
                val uri = attributes["URI"]?.let {
                    runCatching { URL(base, it) }.getOrNull()
                        ?.takeIf { address -> address.protocol == "http" || address.protocol == "https" }
                        ?.toExternalForm()
                }
                if (type == "SUBTITLES" && uri == null) return@mapNotNull null
                TrackInfo(
                    streamIndex = TrackInfo.NO_STREAM_INDEX,
                    type = TrackInfo.Type.SUBTITLE,
                    language = attributes["LANGUAGE"],
                    title = attributes["NAME"],
                    isDefault = attributes["DEFAULT"] == "YES",
                    isForced = attributes["FORCED"] == "YES",
                    groupId = attributes["GROUP-ID"],
                    playlistUrl = uri
                )
            }
            .distinct()
            .toList()
    }
}
