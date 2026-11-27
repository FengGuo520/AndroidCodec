package com.lovelymaple.codec.video

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.view.Surface
import java.io.IOException
import java.nio.ByteBuffer
import java.util.ArrayDeque
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.concurrent.thread

internal class HlsVideoPlayback(
    private val url: String,
    private val targetPixelCount: Long,
    private val surface: Surface,
    private val startPositionUs: Long,
    startPaused: Boolean,
    private val onVideoSize: (Int, Int) -> Unit,
    private val onMediaInfoChanged: (MediaInfo) -> Unit,
    private val onReport: (String) -> Unit,
    private val onFinished: (String) -> Unit
) {
    private companion object {
        const val CODEC_WAIT_US = 8_000L
        const val RENDER_AHEAD_NS = 20_000_000L
        const val MAX_LATE_NS = 250_000_000L
        const val OUTPUT_TIMEOUT_NS = 20_000_000_000L
        const val MAX_VIDEO_LAG_US = 80_000L
    }

    private sealed interface Input {
        class Track(val track: HlsVideoTrack) : Input
        class Sample(val sample: HlsSample) : Input
        class Failure(val error: Exception) : Input
        data object End : Input
    }

    private val input = ArrayBlockingQueue<Input>(64)
    private val audioSamples = ArrayBlockingQueue<HlsSample>(128)
    private val demuxer = HlsVideoDemuxer()
    private val playbackTime = PlaybackTime(startPaused)
    private val frameRates = VideoFrameRateWindow()
    private val stopped = AtomicBoolean(false)
    private val readerThread = thread(start = false, name = "HlsVideoRead") { readInput() }
    private val decoderThread = thread(start = false, name = "HlsVideoDecode") { play() }
    @Volatile
    private var mediaInfo: MediaInfo? = null
    private val subtitleThread = thread(start = false, name = "HlsSubtitleRenditions") {
        val info = checkNotNull(mediaInfo)
        if (!stopped.get()) {
            val subtitles = runCatching { HlsSubtitleRenditions.load(info.sourceUrl) }.getOrDefault(emptyList())
            if (!stopped.get() && !Thread.currentThread().isInterrupted && subtitles.isNotEmpty()) {
                publishMediaInfo(info.copy(trackInfos = info.trackInfos + subtitles))
            }
        }
    }
    private var details = ""
    private var submittedFrames = 0L
    private var droppedFrames = 0L
    @Volatile private var readerEnded = false
    @Volatile private var readerFailure: Exception? = null
    @Volatile private var audioPlayback: HlsAudioPlayback? = null
    @Volatile private var positionUs = startPositionUs
    @Volatile private var mediaStartUs = 0L

    val isPaused: Boolean
        get() = playbackTime.isPaused

    fun setPaused(paused: Boolean) {
        playbackTime.setPaused(paused)
        frameRates.reset()
    }

    fun currentFrameRates(): VideoFrameRates =
        if (isPaused || stopped.get()) VideoFrameRates(0, 0) else frameRates.snapshot()

    fun currentPositionUs(): Long {
        val audioPosition = audioPlayback?.positionUs() ?: return positionUs
        return maxOf(startPositionUs, audioPosition - mediaStartUs)
    }

    fun start() {
        readerThread.start()
        decoderThread.start()
    }

    fun currentMediaInfo(): MediaInfo? = mediaInfo

    fun currentTrackInfo(): List<TrackInfo> = currentMediaInfo()?.trackInfos.orEmpty()

    private fun publishMediaInfo(info: MediaInfo) {
        mediaInfo = info
        onMediaInfoChanged(info)
    }

    fun stop() {
        if (!stopped.compareAndSet(false, true)) return
        demuxer.cancel()
        readerThread.interrupt()
        decoderThread.interrupt()
        subtitleThread.interrupt()
    }

    private fun readInput() {
        try {
            demuxer.use { source ->
                val track = source.open(url, targetPixelCount, observeSegments = false, includeAudio = true)
                if (startPositionUs > 0L) source.seekTo(startPositionUs)
                input.put(Input.Track(track))
                while (!stopped.get()) {
                    val sample = source.readSample() ?: break
                    if (sample.isAudio) audioSamples.put(sample) else input.put(Input.Sample(sample))
                }
            }
            readerEnded = true
            if (!stopped.get()) input.put(Input.End)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        } catch (error: Exception) {
            if (!stopped.get()) {
                readerFailure = error
                try {
                    input.put(Input.Failure(error))
                } catch (_: InterruptedException) {
                    Thread.currentThread().interrupt()
                }
            }
        } finally {
            readerEnded = true
        }
    }

    private fun play() {
        var result = "Playback ended."
        var audio: HlsAudioPlayback? = null
        try {
            val track = when (val event = input.poll(35, TimeUnit.SECONDS)) {
                is Input.Track -> event.track
                is Input.Failure -> throw event.error
                else -> throw IOException("Timed out waiting for video track information.")
            }
            details = "${track.codec.uppercase()} ${track.width}x${track.height}"
            mediaStartUs = track.startUs
            val targetPtsUs = if (startPositionUs > 0L) track.startUs + startPositionUs else Long.MIN_VALUE
            publishMediaInfo(track.mediaInfo)
            if (track.mediaInfo.trackInfos.none { it.type == TrackInfo.Type.SUBTITLE }) subtitleThread.start()
            if (track.codec != "hevc" || !track.hevcParameterSets().containsAll(listOf("VPS", "SPS", "PPS"))) {
                throw IOException("Playback requires an HEVC track with VPS, SPS and PPS.")
            }
            onVideoSize(track.width, track.height)
            val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_HEVC, track.width, track.height)
            format.setByteBuffer("csd-0", ByteBuffer.wrap(track.codecConfig))
            val codec = startHardwareDecoder(format)
            try {
                audio = track.audio?.let {
                    HlsAudioPlayback(it, audioSamples, playbackTime, targetPtsUs) { readerEnded }
                }
                audioPlayback = audio
                audio?.start()
                decode(codec, audio, targetPtsUs)
                if (!stopped.get() && submittedFrames == 0L) throw IOException("Decoder produced no video frames.")
                if (!stopped.get()) audio?.awaitEnd()
            } finally {
                codec.release()
            }
        } catch (_: InterruptedException) {
            result = "Playback stopped."
        } catch (error: Exception) {
            result = "Playback error: ${error.message ?: error.javaClass.simpleName}"
        } finally {
            subtitleThread.interrupt()
            demuxer.cancel()
            readerThread.interrupt()
            audio?.close()
            while (readerThread.isAlive) {
                try {
                    readerThread.join()
                } catch (_: InterruptedException) {
                    // Stop may interrupt the codec thread while it is waiting for FFmpeg to close.
                }
            }
            if (stopped.get()) result = "Playback stopped."
            positionUs = currentPositionUs()
            audioPlayback = null
            val audioReport = audio?.outputDescription?.let { "\n$it" }.orEmpty()
            onFinished("$result\n$details$audioReport\nFrames submitted to Surface: $submittedFrames" +
                "\nLate video frames dropped: $droppedFrames")
        }
    }

    private fun startHardwareDecoder(format: MediaFormat): MediaCodec {
        val mime = MediaFormat.MIMETYPE_VIDEO_HEVC
        val candidates = MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos
            .filter { !it.isEncoder && it.supportedTypes.any { type -> type.equals(mime, ignoreCase = true) } }
            .filterNot { Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && it.isAlias }
            .filter(::isHardwareDecoder)
            .map { it to it.getCapabilitiesForType(mime).isFormatSupported(format) }
            .sortedByDescending { it.second }
        if (candidates.isEmpty()) throw IOException("This device exposes no hardware HEVC decoder.")

        val failures = mutableListOf<String>()
        for ((info, supported) in candidates) {
            if (stopped.get() || !surface.isValid) throw InterruptedException()
            val capabilityNote = if (supported) "" else " (format outside reported capabilities)"
            onReport("Configuring ${info.name}$capabilityNote…\n$details")
            var codec: MediaCodec? = null
            try {
                codec = MediaCodec.createByCodecName(info.name)
                codec.configure(format, surface, null, 0)
                codec.setVideoScalingMode(MediaCodec.VIDEO_SCALING_MODE_SCALE_TO_FIT)
                codec.start()
                details += "\nHardware decoder: ${info.name}$capabilityNote"
                return codec
            } catch (error: Exception) {
                codec?.release()
                val reason = when (error) {
                    is MediaCodec.CodecException -> error.diagnosticInfo
                    else -> error.message?.takeIf { it.isNotBlank() } ?: error.javaClass.simpleName
                }
                failures += "${info.name}$capabilityNote: $reason"
            }
        }
        throw IOException("Unable to configure a hardware HEVC decoder.\n${failures.joinToString("\n")}")
    }

    private fun isHardwareDecoder(info: MediaCodecInfo): Boolean {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) return info.isHardwareAccelerated
        val name = info.name.lowercase()
        return listOf("omx.qcom.", "omx.exynos.", "omx.mtk.", "omx.hisi.", "omx.intel.")
            .any { name.startsWith(it) }
    }

    private fun decode(codec: MediaCodec, audio: HlsAudioPlayback?, targetPtsUs: Long) {
        val bufferInfo = MediaCodec.BufferInfo()
        val renderHandler = Handler(Looper.getMainLooper())
        var renderedCallbacks = 0L
        codec.setOnFrameRenderedListener({ _, ptsUs, renderedAtNs ->
            if (!isPaused && !stopped.get()) frameRates.recordDisplayed(renderedAtNs)
            renderedCallbacks++
            positionUs = maxOf(startPositionUs, ptsUs - mediaStartUs)
            if (!stopped.get() && (renderedCallbacks == 1L || renderedCallbacks % 24L == 0L)) {
                val audioReport = audio?.positionUs()?.let { audioPtsUs ->
                    "\n${audio.outputDescription}\nAudio PTS: $audioPtsUs us" +
                        "\nVideo − audio: ${(ptsUs - audioPtsUs) / 1_000L} ms"
                }.orEmpty()
                onReport("$details\nSurface frames reported: $renderedCallbacks\nRendered PTS: $ptsUs us$audioReport")
            }
        }, renderHandler)
        onReport("$details\nWaiting for decoded video…")

        var pendingInput: Input? = null
        var inputStarted = false
        var inputEnded = false
        var anchorPtsUs = 0L
        var anchorNs = 0L
        var lastPtsUs = Long.MIN_VALUE
        var lastRenderNs = 0L
        var lastOutputNs = playbackTime.nowNs()

        while (!stopped.get() && surface.isValid) {
            awaitPlaying()
            if (stopped.get() || !surface.isValid) break
            readerFailure?.let { throw it }
            audio?.checkFailure()
            if (!inputEnded) {
                if (pendingInput == null) pendingInput = input.poll()
                when (val event = pendingInput) {
                    is Input.Failure -> throw event.error

                    is Input.Sample -> {
                        val sample = event.sample
                        if (!inputStarted && !sample.isKeyFrame) {
                            pendingInput = null
                        } else {
                            val index = codec.dequeueInputBuffer(0)
                            if (index >= 0) {
                                if (!inputStarted && !hasAnnexBStartCode(sample.data)) {
                                    throw IOException("Expected Annex B HEVC video samples.")
                                }
                                if (sample.ptsUs == Long.MIN_VALUE) throw IOException("Video sample has no PTS.")
                                val buffer = checkNotNull(codec.getInputBuffer(index))
                                if (sample.data.size > buffer.remaining()) {
                                    throw IOException("Video sample exceeds the decoder input buffer.")
                                }
                                buffer.put(sample.data)
                                codec.queueInputBuffer(index, 0, sample.data.size, sample.ptsUs, 0)
                                inputStarted = true
                                pendingInput = null
                            }
                        }
                    }

                    Input.End -> {
                        val index = codec.dequeueInputBuffer(0)
                        if (index >= 0) {
                            codec.queueInputBuffer(index, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            inputEnded = true
                        }
                    }

                    else -> Unit
                }
            }

            val index = codec.dequeueOutputBuffer(bufferInfo, CODEC_WAIT_US)
            if (index >= 0) {
                val hasFrame = bufferInfo.size > 0 && bufferInfo.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0
                if (hasFrame) frameRates.recordDecoded()
                if (hasFrame && bufferInfo.presentationTimeUs >= targetPtsUs) {
                    val ptsUs = bufferInfo.presentationTimeUs
                    val nowNs = playbackTime.nowNs()
                    val targetNs = if (audio != null) {
                        scheduleAgainstAudio(ptsUs, audio)
                    } else {
                        var target = anchorNs + (ptsUs - anchorPtsUs) * 1_000L
                        // Video-only streams use the monotonic clock.
                        if (submittedFrames == 0L || ptsUs < lastPtsUs || nowNs - target > MAX_LATE_NS) {
                            anchorPtsUs = ptsUs
                            anchorNs = nowNs + RENDER_AHEAD_NS
                            target = anchorNs
                        }
                        waitForVideoTime(target - RENDER_AHEAD_NS)
                        System.nanoTime() + maxOf(0L, target - playbackTime.nowNs())
                    }
                    if (stopped.get() || !surface.isValid) break
                    if (targetNs == null) {
                        codec.releaseOutputBuffer(index, false)
                        droppedFrames++
                    } else {
                        codec.releaseOutputBuffer(index, targetNs)
                        lastRenderNs = targetNs
                        submittedFrames++
                    }
                    lastPtsUs = ptsUs
                } else {
                    codec.releaseOutputBuffer(index, false)
                }
                if (hasFrame) lastOutputNs = playbackTime.nowNs()
                if (bufferInfo.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) {
                    waitUntil(lastRenderNs + RENDER_AHEAD_NS)
                    return
                }
            }
            if (playbackTime.nowNs() - lastOutputNs > OUTPUT_TIMEOUT_NS) {
                throw IOException("Timed out waiting for decoder output.")
            }
        }
    }

    private fun scheduleAgainstAudio(ptsUs: Long, audio: HlsAudioPlayback): Long? {
        val deadlineNs = playbackTime.nowNs() + OUTPUT_TIMEOUT_NS
        while (!stopped.get() && surface.isValid) {
            awaitPlaying()
            if (stopped.get() || !surface.isValid) break
            readerFailure?.let { throw it }
            audio.checkFailure()
            val audioPtsUs = audio.positionUs()
            val nowNs = System.nanoTime()
            if (audioPtsUs != null) {
                val differenceUs = ptsUs - audioPtsUs
                if (differenceUs < -MAX_VIDEO_LAG_US) return null
                if (differenceUs <= RENDER_AHEAD_NS / 1_000L) {
                    return nowNs + maxOf(0L, differenceUs) * 1_000L
                }
            }
            if (playbackTime.nowNs() >= deadlineNs) throw IOException("Timed out waiting for the audio playback clock.")
            Thread.sleep(5)
        }
        return null
    }

    private fun awaitPlaying() {
        while (isPaused && !stopped.get() && surface.isValid) Thread.sleep(10)
    }

    private fun waitForVideoTime(deadlineNs: Long) {
        while (!stopped.get() && surface.isValid) {
            awaitPlaying()
            val remainingNs = deadlineNs - playbackTime.nowNs()
            if (remainingNs <= 0) return
            TimeUnit.NANOSECONDS.sleep(minOf(remainingNs, RENDER_AHEAD_NS))
        }
    }

    private fun waitUntil(deadlineNs: Long) {
        var remainingNs = deadlineNs - System.nanoTime()
        while (remainingNs > 0 && !stopped.get()) {
            TimeUnit.NANOSECONDS.sleep(minOf(remainingNs, RENDER_AHEAD_NS))
            remainingNs = deadlineNs - System.nanoTime()
        }
    }

    private fun hasAnnexBStartCode(bytes: ByteArray): Boolean = bytes.size >= 4 &&
        bytes[0] == 0.toByte() && bytes[1] == 0.toByte() &&
        (bytes[2] == 1.toByte() || (bytes[2] == 0.toByte() && bytes[3] == 1.toByte()))
}

internal data class VideoFrameRates(val decoded: Int, val displayed: Int)

private class VideoFrameRateWindow {
    private companion object {
        const val WINDOW_NS = 1_000_000_000L
    }

    private val decoded = ArrayDeque<Long>()
    private val displayed = ArrayDeque<Long>()
    private var resetAtNs = System.nanoTime()

    @Synchronized
    fun recordDecoded() {
        val now = System.nanoTime()
        while (decoded.isNotEmpty() && decoded.first <= now - WINDOW_NS) decoded.removeFirst()
        decoded.addLast(now)
    }

    @Synchronized
    fun recordDisplayed(renderedAtNs: Long) {
        // Use the frame's render time because the platform can deliver callbacks in batches.
        val now = System.nanoTime()
        if (renderedAtNs >= resetAtNs && renderedAtNs > now - WINDOW_NS) displayed.addLast(renderedAtNs)
    }

    @Synchronized
    fun snapshot(): VideoFrameRates {
        val cutoff = System.nanoTime() - WINDOW_NS
        while (decoded.isNotEmpty() && decoded.first <= cutoff) decoded.removeFirst()
        displayed.removeIf { it <= cutoff }
        return VideoFrameRates(decoded.size, displayed.size)
    }

    @Synchronized
    fun reset() {
        resetAtNs = System.nanoTime()
        decoded.clear()
        displayed.clear()
    }
}

internal class PlaybackTime(startPaused: Boolean) {
    @Volatile var isPaused = startPaused
        private set

    private var pausedAtNs = if (startPaused) System.nanoTime() else 0L
    private var pausedDurationNs = 0L

    @Synchronized fun setPaused(paused: Boolean) {
        if (isPaused == paused) return
        val now = System.nanoTime()
        if (paused) pausedAtNs = now else pausedDurationNs += now - pausedAtNs
        isPaused = paused
    }

    @Synchronized fun nowNs(): Long =
        (if (isPaused) pausedAtNs else System.nanoTime()) - pausedDurationNs
}
