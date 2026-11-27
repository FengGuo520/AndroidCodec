package com.lovelymaple.codec.video

import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.text.format.DateUtils
import android.util.Log
import android.util.Size
import android.view.SurfaceHolder
import android.widget.FrameLayout
import android.widget.SeekBar
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import com.lovelymaple.codec.R
import com.lovelymaple.codec.databinding.ActivityVideoDecodeBinding
import com.lovelymaple.codec.ui.setupNavigationBarSpace
import kotlin.math.roundToInt

class VideoDecodeActivity : AppCompatActivity() {

    private companion object {
        const val TAG = "VideoDecodeDemo"
        const val LANDSCAPE_CONTROLS_SPACE_DP = 66
        const val LANDSCAPE_VIDEO_UPWARD_OFFSET_DP = 16
    }

    private var activePlayback: HlsVideoPlayback? = null
    private var isStopping = false
    private lateinit var binding: ActivityVideoDecodeBinding
    private var durationMs = 0
    private var positionMs = 0
    private var isSeekable = false
    private var isScrubbing = false
    private var pendingSeek: SeekRequest? = null
    private var videoSize: Size? = null
    private var trackInfoDialog: AlertDialog? = null
    private val progressHandler = Handler(Looper.getMainLooper())
    private val progressTick = object : Runnable {
        override fun run() {
            val playback = activePlayback
            if (playback != null && !playback.isPaused && !isStopping && !isScrubbing) {
                positionMs = (playback.currentPositionUs() / 1_000).toInt()
                showPosition(positionMs)
            }
            showFrameRates()
            progressHandler.postDelayed(this, 200)
        }
    }

    private data class SeekRequest(val positionMs: Int, val paused: Boolean)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        supportActionBar?.hide()
        WindowCompat.setDecorFitsSystemWindows(window, false)
        WindowCompat.getInsetsController(window, window.decorView).hide(WindowInsetsCompat.Type.statusBars())

        binding = ActivityVideoDecodeBinding.inflate(layoutInflater)
        setContentView(binding.root)
        setupNavigationBarSpace(binding.navigationBarSpace)

        binding.playButton.setOnClickListener { togglePlayback() }
        binding.stopButton.setOnClickListener { stopPlayback(binding) }
        binding.trackInfoButton.setOnClickListener { showTrackInfo() }
        binding.playbackSeek.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar, progress: Int, fromUser: Boolean) {
                if (!fromUser) return
                showPosition(progress)
                if (!isScrubbing) seekTo(progress)
            }

            override fun onStartTrackingTouch(seekBar: SeekBar) {
                isScrubbing = true
            }

            override fun onStopTrackingTouch(seekBar: SeekBar) {
                isScrubbing = false
                seekTo(seekBar.progress)
            }
        })
        binding.videoSurface.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) = updateControls(binding)
            override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) = Unit

            override fun surfaceDestroyed(holder: SurfaceHolder) {
                if (activePlayback != null) stopPlayback(binding)
                binding.playButton.isEnabled = false
            }
        })
        binding.playbackScroll.addOnLayoutChangeListener { view, left, top, right, bottom, oldLeft, oldTop, oldRight, oldBottom ->
            if (right - left != oldRight - oldLeft || bottom - top != oldBottom - oldTop) {
                view.post { resizeVideoArea() }
            }
        }
        updateControls(binding)
        showPosition(positionMs)
    }

    override fun onStart() {
        super.onStart()
        progressHandler.post(progressTick)
    }

    override fun onStop() {
        progressHandler.removeCallbacks(progressTick)
        trackInfoDialog?.dismiss()
        pendingSeek = null
        activePlayback?.stop()
        super.onStop()
    }

    private fun updateControls(binding: ActivityVideoDecodeBinding) {
        val playback = activePlayback
        binding.playButton.isEnabled = !isStopping &&
            binding.videoSurface.holder.surface.isValid
        binding.playButton.setText(when {
            playback == null -> R.string.video_decode_play_button
            playback.isPaused -> R.string.video_decode_resume_button
            else -> R.string.video_decode_pause_button
        })
        binding.playbackSeek.isEnabled = playback != null && !isStopping && isSeekable && durationMs > 0
        binding.stopButton.isEnabled = !isStopping && playback != null
        binding.trackInfoButton.isEnabled = !isStopping && playback?.currentTrackInfo().orEmpty().isNotEmpty()
        showFrameRates()
    }

    private fun showTrackInfo() {
        val tracks = activePlayback?.currentTrackInfo().orEmpty()
        if (tracks.isEmpty()) return
        trackInfoDialog = AlertDialog.Builder(this)
            .setTitle(R.string.video_decode_track_info)
            .setMessage(formatTracks(tracks))
            .setPositiveButton(android.R.string.ok, null)
            .setOnDismissListener { trackInfoDialog = null }
            .show()
    }

    private fun formatTracks(tracks: List<TrackInfo>): String {
        val sections = listOf(
            TrackInfo.Type.VIDEO to R.string.video_decode_video_tracks,
            TrackInfo.Type.AUDIO to R.string.video_decode_audio_tracks,
            TrackInfo.Type.SUBTITLE to R.string.video_decode_subtitle_tracks
        )
        val byType = tracks.groupBy(TrackInfo::type)
        return sections.joinToString("\n\n") { (type, heading) ->
            val rows = byType[type].orEmpty().joinToString("\n", transform = ::formatTrack)
            getString(heading) + "\n" + rows.ifEmpty { getString(R.string.video_decode_no_tracks) }
        }
    }

    private fun formatTrack(track: TrackInfo): String = buildList {
        if (track.streamIndex >= 0) {
            add(getString(R.string.video_decode_track_index, track.streamIndex))
        } else {
            add(getString(R.string.video_decode_track_declared))
        }
        if (track.selected) add(getString(R.string.video_decode_track_selected))
        track.title?.takeIf(String::isNotBlank)?.let(::add)
        track.language?.takeIf(String::isNotBlank)?.let(::add)
        track.codecName?.let(::add)
        if (track.width > 0 && track.height > 0) {
            add(getString(R.string.video_decode_track_resolution, track.width, track.height))
        }
        if (track.frameRate > 0) add(getString(R.string.video_decode_track_frame_rate, track.frameRate))
        if (track.sampleRate > 0) add(getString(R.string.video_decode_track_sample_rate, track.sampleRate))
        if (track.channelCount > 0) add(getString(R.string.video_decode_track_channels, track.channelCount))
        track.audioSampleFormat?.let(::add)
        if (track.bitrate >= 1_000L) add(getString(R.string.video_decode_track_bitrate, track.bitrate / 1_000L))
        track.groupId?.let { add(getString(R.string.video_decode_track_group, it)) }
        if (track.isDefault) add(getString(R.string.video_decode_track_default))
        if (track.isForced) add(getString(R.string.video_decode_track_forced))
    }.joinToString(" · ")

    private fun showFrameRates() {
        val rates = if (isStopping) null else activePlayback?.currentFrameRates()
        val text = getString(R.string.video_decode_frame_rates, rates?.decoded ?: 0, rates?.displayed ?: 0)
        if (!text.contentEquals(binding.playbackFrameRates.text)) binding.playbackFrameRates.text = text
    }

    private fun stopPlayback(binding: ActivityVideoDecodeBinding) {
        trackInfoDialog?.dismiss()
        pendingSeek = null
        isStopping = true
        activePlayback?.stop()
        updateControls(binding)
    }

    private fun togglePlayback() {
        val playback = activePlayback
        if (playback == null) {
            durationMs = 0
            isSeekable = false
            playHls(binding)
            return
        }
        if (!playback.isPaused) {
            positionMs = (playback.currentPositionUs() / 1_000).toInt()
            showPosition(positionMs)
        }
        playback.setPaused(!playback.isPaused)
        updateControls(binding)
    }

    private fun showPosition(position: Int) {
        val boundedPosition = if (durationMs > 0) position.coerceIn(0, durationMs) else position.coerceAtLeast(0)
        binding.playbackSeek.max = durationMs.coerceAtLeast(1)
        if (!isScrubbing) binding.playbackSeek.progress = boundedPosition
        val elapsed = DateUtils.formatElapsedTime(boundedPosition / 1_000L)
        val total = if (durationMs > 0) DateUtils.formatElapsedTime(durationMs / 1_000L) else "--:--"
        binding.playbackTime.text = getString(R.string.video_decode_playback_time, elapsed, total)
    }

    private fun resizeVideoArea() {
        val viewport = binding.playbackScroll
        val frame = binding.videoFrame
        if (viewport.width <= 0 || viewport.height <= 0) return

        val size = videoSize
        val aspectHeight = if (size == null) 9.0 / 16 else size.height.toDouble() / size.width
        val surfaceHeight = (viewport.width * aspectHeight).roundToInt().coerceAtLeast(1)
        val centerLandscapeVideo = size != null && size.width > size.height && viewport.height > viewport.width
        val density = resources.displayMetrics.density
        val videoAreaHeight = if (centerLandscapeVideo) {
            val controlsSpace = (LANDSCAPE_CONTROLS_SPACE_DP * density).roundToInt()
            maxOf(surfaceHeight, viewport.height - controlsSpace)
        } else {
            surfaceHeight
        }
        val surfaceTop = if (centerLandscapeVideo) {
            val upwardOffset = (LANDSCAPE_VIDEO_UPWARD_OFFSET_DP * density).roundToInt()
            ((videoAreaHeight - surfaceHeight) / 2 - upwardOffset).coerceAtLeast(0)
        } else {
            0
        }

        val progressRow = binding.playbackProgressRow
        val progressParams = progressRow.layoutParams as FrameLayout.LayoutParams
        val progressTop = surfaceTop + surfaceHeight
        if (progressParams.topMargin != progressTop) {
            progressParams.topMargin = progressTop
            progressRow.layoutParams = progressParams
        }

        val frameHeight = maxOf(videoAreaHeight, progressTop + progressParams.height)
        frame.layoutParams.let { params ->
            if (params.height != frameHeight) {
                params.height = frameHeight
                frame.layoutParams = params
            }
        }
        binding.videoSurface.layoutParams.let { params ->
            val surfaceParams = params as FrameLayout.LayoutParams
            if (surfaceParams.height != surfaceHeight || surfaceParams.topMargin != surfaceTop) {
                surfaceParams.height = surfaceHeight
                surfaceParams.topMargin = surfaceTop
                binding.videoSurface.layoutParams = surfaceParams
            }
        }
    }

    private fun seekTo(position: Int) {
        val playback = activePlayback ?: return
        if (!isSeekable || isStopping) return
        val targetMs = position.coerceIn(0, (durationMs - 250).coerceAtLeast(0))
        pendingSeek = SeekRequest(targetMs, playback.isPaused)
        positionMs = targetMs
        showPosition(targetMs)
        isStopping = true
        updateControls(binding)
        binding.playbackReport.setText(R.string.video_decode_seeking)
        playback.stop()
    }

    private fun playHls(
        binding: ActivityVideoDecodeBinding,
        startMs: Int = 0,
        paused: Boolean = false
    ) {
        val surface = binding.videoSurface.holder.surface
        if (!surface.isValid) return

        lateinit var playback: HlsVideoPlayback
        playback = HlsVideoPlayback(
            url = HLS_URL,
            targetPixelCount = DEFAULT_VIDEO_PIXEL_COUNT,
            surface = surface,
            startPositionUs = startMs * 1_000L,
            startPaused = paused,
            onVideoSize = { width, height ->
                runOnUiThread {
                    if (activePlayback === playback && width > 0 && height > 0) {
                        videoSize = Size(width, height)
                        resizeVideoArea()
                    }
                }
            },
            onMediaInfoChanged = { info ->
                runOnUiThread {
                    if (activePlayback === playback && !isStopping && !isFinishing && !isDestroyed) {
                        val mediaDurationMs = info.durationMs.coerceAtMost(Int.MAX_VALUE.toLong()).toInt()
                        if (durationMs != mediaDurationMs) {
                            durationMs = mediaDurationMs
                            if (!isScrubbing) showPosition(positionMs)
                        }
                        isSeekable = info.seekable
                        updateControls(binding)
                        trackInfoDialog?.setMessage(formatTracks(info.trackInfos))
                    }
                }
            },
            onReport = { report ->
                runOnUiThread {
                    if (activePlayback === playback && !isStopping && !isFinishing && !isDestroyed) {
                        binding.playbackReport.text = report
                        Log.i(TAG, report)
                    }
                }
            },
            onFinished = { report ->
                Log.i(TAG, report)
                runOnUiThread {
                    if (activePlayback === playback) {
                        trackInfoDialog?.dismiss()
                        activePlayback = null
                        isStopping = false
                        val seek = pendingSeek
                        pendingSeek = null
                        if (!isFinishing && !isDestroyed) {
                            if (seek != null && binding.videoSurface.holder.surface.isValid) {
                                playHls(binding, seek.positionMs, seek.paused)
                                return@runOnUiThread
                            }
                            if (report.startsWith("Playback ended.") && durationMs > 0) positionMs = durationMs
                            showPosition(positionMs)
                            binding.playbackReport.text = report
                            updateControls(binding)
                        }
                    }
                }
            }
        )
        activePlayback = playback
        positionMs = startMs
        showPosition(startMs)
        binding.playbackReport.setText(if (startMs > 0) R.string.video_decode_seeking else R.string.video_decode_play_opening)
        updateControls(binding)
        playback.start()
    }
}
