package com.lovelymaple.codec.video

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTimestamp
import android.media.AudioTrack
import android.media.MediaCodec
import android.media.MediaFormat
import java.io.IOException
import java.nio.ByteBuffer
import java.util.ArrayDeque
import java.util.concurrent.BlockingQueue
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread
import kotlin.math.abs

internal class HlsAudioPlayback(
    private val track: HlsAudioTrack,
    private val samples: BlockingQueue<HlsSample>,
    private val playbackTime: PlaybackTime,
    private val targetPtsUs: Long,
    private val sourceEnded: () -> Boolean
) {
    private val clock = AudioClock(playbackTime)
    private val worker = thread(start = false, name = "HlsAudioDecode") { play() }

    @Volatile private var cancelled = false
    @Volatile private var failure: Exception? = null
    @Volatile var outputDescription: String? = null
        private set

    fun start() = worker.start()

    fun positionUs(): Long? = clock.positionUs()

    fun checkFailure() {
        failure?.let { throw IOException("Audio playback: ${it.message ?: it.javaClass.simpleName}", it) }
    }

    fun awaitEnd() {
        worker.join()
        checkFailure()
    }

    fun close() {
        cancelled = true
        worker.interrupt()
        while (worker.isAlive) {
            try {
                worker.join()
            } catch (_: InterruptedException) {
                // Finish releasing AudioTrack after a concurrent Stop.
            }
        }
    }

    private fun play() {
        try {
            if (track.codec != "aac") throw IOException("Unsupported audio codec ${track.codec}.")
            var first: HlsSample? = null
            while (first == null && !cancelled) {
                first = samples.poll(20, TimeUnit.MILLISECONDS)
                if (first == null && sourceEnded() && samples.isEmpty()) {
                    if (targetPtsUs != Long.MIN_VALUE) {
                        clock.finish(targetPtsUs)
                        return
                    }
                    throw IOException("AAC track has no samples.")
                }
            }
            if (first == null) return

            val adtsConfig = readAdtsConfig(first.data)
            val config = track.codecConfig.takeIf { it.isNotEmpty() } ?: adtsConfig
                ?: throw IOException("AAC decoder configuration is missing.")
            val format = MediaFormat.createAudioFormat(
                MediaFormat.MIMETYPE_AUDIO_AAC, track.sampleRate, track.channelCount
            )
            format.setByteBuffer("csd-0", ByteBuffer.wrap(config))
            if (adtsConfig != null) format.setInteger(MediaFormat.KEY_IS_ADTS, 1)

            val codec = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_AUDIO_AAC)
            try {
                codec.configure(format, null, null, 0)
                codec.start()
                decode(codec, first)
            } finally {
                codec.release()
            }
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        } catch (error: Exception) {
            if (!cancelled) failure = error
        }
    }

    private fun decode(codec: MediaCodec, first: HlsSample) {
        var pendingSample: HlsSample? = first
        var sentEnd = false
        val info = MediaCodec.BufferInfo()
        var output: AudioTrack? = null
        var bytesPerFrame = 0
        var lastOutputNs = playbackTime.nowNs()
        try {
            while (!cancelled) {
                awaitPlaying(output)
                if (cancelled) break
                if (!sentEnd) {
                    if (pendingSample == null) pendingSample = samples.poll()
                    val sample = pendingSample
                    if (sample != null) {
                        val index = codec.dequeueInputBuffer(0)
                        if (index >= 0) {
                            if (sample.ptsUs == Long.MIN_VALUE) throw IOException("AAC sample has no PTS.")
                            val buffer = checkNotNull(codec.getInputBuffer(index))
                            if (sample.data.size > buffer.remaining()) throw IOException("AAC sample is too large.")
                            buffer.put(sample.data)
                            codec.queueInputBuffer(index, 0, sample.data.size, sample.ptsUs, 0)
                            pendingSample = null
                        }
                    } else if (sourceEnded() && samples.isEmpty()) {
                        val index = codec.dequeueInputBuffer(0)
                        if (index >= 0) {
                            codec.queueInputBuffer(index, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            sentEnd = true
                        }
                    }
                }

                val index = codec.dequeueOutputBuffer(info, 8_000)
                if (index >= 0) {
                    if (info.size > 0 && info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0) {
                        if (output == null) {
                            val format = codec.outputFormat
                            val rate = format.getInteger(MediaFormat.KEY_SAMPLE_RATE)
                            val channels = format.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
                            val encoding = if (format.containsKey(MediaFormat.KEY_PCM_ENCODING)) {
                                format.getInteger(MediaFormat.KEY_PCM_ENCODING)
                            } else AudioFormat.ENCODING_PCM_16BIT
                            val bytesPerSample = when (encoding) {
                                AudioFormat.ENCODING_PCM_16BIT -> 2
                                AudioFormat.ENCODING_PCM_FLOAT -> 4
                                else -> throw IOException("Unsupported PCM encoding $encoding.")
                            }
                            bytesPerFrame = channels * bytesPerSample
                            output = createOutput(rate, channels, encoding)
                            clock.attach(output, rate)
                            outputDescription = "AAC → AudioTrack ($rate Hz, $channels ch)"
                        }
                        val pcm = checkNotNull(codec.getOutputBuffer(index))
                        val trimFrames = if (info.presentationTimeUs < targetPtsUs) {
                            val differenceUs = targetPtsUs - info.presentationTimeUs
                            ((differenceUs * output.sampleRate + 999_999L) / 1_000_000L)
                                .coerceAtMost((info.size / bytesPerFrame).toLong()).toInt()
                        } else 0
                        pcm.position(info.offset + trimFrames * bytesPerFrame)
                        pcm.limit(info.offset + info.size)
                        writePcm(output, pcm, bytesPerFrame, info.presentationTimeUs, trimFrames)
                        lastOutputNs = playbackTime.nowNs()
                    }
                    codec.releaseOutputBuffer(index, false)
                    if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) {
                        if (output == null) throw IOException("AAC decoder produced no PCM.")
                        val drainDeadlineNs = playbackTime.nowNs() + 5_000_000_000L
                        while (!cancelled && clock.hasPendingFrames()) {
                            awaitPlaying(output)
                            if (playbackTime.nowNs() >= drainDeadlineNs) throw IOException("AudioTrack did not drain.")
                            Thread.sleep(5)
                        }
                        if (!cancelled) clock.finish(targetPtsUs)
                        return
                    }
                } else if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED && output != null) {
                    throw IOException("Audio output format changed during playback.")
                }
                if (playbackTime.nowNs() - lastOutputNs > 20_000_000_000L) {
                    throw IOException("Timed out waiting for AAC decoder output.")
                }
            }
        } finally {
            clock.detach()
            output?.release()
        }
    }

    private fun writePcm(output: AudioTrack, pcm: ByteBuffer, bytesPerFrame: Int, ptsUs: Long, trimFrames: Int) {
        var frames = trimFrames
        var writeDeadlineNs = playbackTime.nowNs() + 5_000_000_000L
        while (pcm.hasRemaining() && !cancelled) {
            awaitPlaying(output)
            if (cancelled) break
            val written = output.write(pcm, pcm.remaining(), AudioTrack.WRITE_NON_BLOCKING)
            if (written < 0 || written % bytesPerFrame != 0) throw IOException("AudioTrack write failed ($written).")
            if (written == 0) {
                if (playbackTime.nowNs() >= writeDeadlineNs) throw IOException("Timed out writing PCM to AudioTrack.")
                Thread.sleep(5)
                continue
            }
            clock.onWritten(ptsUs, frames, written / bytesPerFrame)
            frames += written / bytesPerFrame
            writeDeadlineNs = playbackTime.nowNs() + 5_000_000_000L
            if (output.playState != AudioTrack.PLAYSTATE_PLAYING) output.play()
        }
    }

    private fun awaitPlaying(output: AudioTrack?) {
        if (!playbackTime.isPaused || cancelled) return
        val resumeAudio = output?.playState == AudioTrack.PLAYSTATE_PLAYING
        if (resumeAudio) checkNotNull(output).pause()
        while (playbackTime.isPaused && !cancelled) Thread.sleep(10)
        if (resumeAudio && !cancelled) {
            clock.onResume()
            checkNotNull(output).play()
        }
    }

    private fun createOutput(rate: Int, channels: Int, encoding: Int): AudioTrack {
        val channelMask = when (channels) {
            1 -> AudioFormat.CHANNEL_OUT_MONO
            2 -> AudioFormat.CHANNEL_OUT_STEREO
            else -> throw IOException("Unsupported AAC output channel count $channels.")
        }
        val minBytes = AudioTrack.getMinBufferSize(rate, channelMask, encoding)
        if (minBytes <= 0) throw IOException("Unsupported AudioTrack format.")
        return AudioTrack.Builder()
            .setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build())
            .setAudioFormat(AudioFormat.Builder().setSampleRate(rate).setChannelMask(channelMask)
                .setEncoding(encoding).build())
            .setTransferMode(AudioTrack.MODE_STREAM)
            .setBufferSizeInBytes(minBytes * 2)
            .build()
    }

    private fun readAdtsConfig(data: ByteArray): ByteArray? {
        if (data.size < 7 || data[0] != 0xff.toByte() || data[1].toInt() and 0xf6 != 0xf0) return null
        val frameLength = ((data[3].toInt() and 3) shl 11) or ((data[4].toInt() and 0xff) shl 3) or
            ((data[5].toInt() and 0xff) shr 5)
        if (frameLength != data.size) return null
        val profile = ((data[2].toInt() and 0xc0) shr 6) + 1
        val frequency = (data[2].toInt() and 0x3c) shr 2
        val channels = ((data[2].toInt() and 1) shl 2) or ((data[3].toInt() and 0xc0) shr 6)
        return byteArrayOf(((profile shl 3) or (frequency shr 1)).toByte(),
            (((frequency and 1) shl 7) or (channels shl 3)).toByte())
    }
}

private class AudioClock(private val playbackTime: PlaybackTime) {
    private data class Anchor(val frame: Long, val ptsUs: Long)

    private val anchors = ArrayDeque<Anchor>()
    private val timestamp = AudioTimestamp()
    private var track: AudioTrack? = null
    private var rate = 0
    private var written = 0L
    private var lastHead = 0L
    private var headWraps = 0L
    private var lastPosition = 0L
    private var endPtsUs: Long? = null
    private var endNs = 0L
    private var resumedAtNs = 0L

    @Synchronized fun attach(track: AudioTrack, sampleRate: Int) {
        this.track = track
        rate = sampleRate
    }

    @Synchronized fun onWritten(ptsUs: Long, offsetFrames: Int, frames: Int) {
        val startUs = ptsUs + toUs(offsetFrames.toLong())
        val anchor = anchors.peekLast()
        if (anchor == null || abs(startUs - (anchor.ptsUs + toUs(written - anchor.frame))) > 20_000L) {
            anchors.addLast(Anchor(written, startUs))
        }
        written += frames
    }

    @Synchronized fun positionUs(): Long? {
        endPtsUs?.let { return it + (playbackTime.nowNs() - endNs) / 1_000L }
        val output = track ?: return null
        if (anchors.isEmpty()) return null
        val frame = if (playbackTime.isPaused) lastPosition else presentedFrames(output)
        return if (frame == 0L) null else mediaTime(frame)
    }

    private fun presentedFrames(output: AudioTrack): Long {
        val head = playbackHead(output)
        if (head == 0L) return lastPosition
        val nowNs = System.nanoTime()
        val frame = if (output.getTimestamp(timestamp) && timestamp.nanoTime >= resumedAtNs &&
            nowNs - timestamp.nanoTime in 0..500_000_000L
        ) {
            timestamp.framePosition + (nowNs - timestamp.nanoTime) * rate / 1_000_000_000L
        } else head
        lastPosition = frame.coerceIn(lastPosition, written)
        return lastPosition
    }

    @Synchronized fun hasPendingFrames(): Boolean = track?.let { presentedFrames(it) < written } == true

    @Synchronized fun onResume() {
        resumedAtNs = System.nanoTime()
    }

    @Synchronized fun finish(targetPtsUs: Long) {
        endPtsUs = if (anchors.isNotEmpty()) mediaTime(written) else targetPtsUs.takeIf { it != Long.MIN_VALUE }
        endNs = playbackTime.nowNs()
    }

    @Synchronized fun detach() {
        track = null
    }

    private fun mediaTime(frame: Long): Long {
        while (anchors.size > 1) {
            val first = anchors.removeFirst()
            if (anchors.first.frame > frame) {
                anchors.addFirst(first)
                break
            }
        }
        val anchor = anchors.first
        return anchor.ptsUs + toUs(frame - anchor.frame)
    }

    private fun playbackHead(output: AudioTrack): Long {
        val head = output.playbackHeadPosition.toLong() and 0xffffffffL
        if (head < lastHead && lastHead - head > 0x80000000L) headWraps++
        lastHead = head
        return head + (headWraps shl 32)
    }

    private fun toUs(frames: Long): Long = frames * 1_000_000L / rate
}
