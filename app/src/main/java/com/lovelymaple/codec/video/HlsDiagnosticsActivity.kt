package com.lovelymaple.codec.video

import android.os.Bundle
import android.os.SystemClock
import android.util.Log
import androidx.appcompat.app.AppCompatActivity
import com.lovelymaple.codec.R
import com.lovelymaple.codec.databinding.ActivityHlsDiagnosticsBinding
import com.lovelymaple.codec.ui.setupNavigationBarSpace
import com.lovelymaple.codec.ui.setupStatusBarSpace
import io.ffmpegtutotial.player.internal.NativeInstance
import java.io.IOException
import kotlin.concurrent.thread

class HlsDiagnosticsActivity : AppCompatActivity() {

    private companion object {
        const val TAG = "HlsDiagnostics"
        const val DEMUX_LIMIT_MS = 90_000L
    }

    private lateinit var binding: ActivityHlsDiagnosticsBinding
    private var activeDemuxer: HlsVideoDemuxer? = null
    private var isProbing = false
    private var isStopping = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityHlsDiagnosticsBinding.inflate(layoutInflater)
        setContentView(binding.root)
        supportActionBar?.hide()

        setupStatusBarSpace(this, binding.statusBarSpace, lightStatusBarIcons = false)
        setupNavigationBarSpace(binding.navigationBarSpace)

        binding.backButton.setOnClickListener { finish() }
        binding.probeButton.setOnClickListener { probeHls() }
        binding.demuxButton.setOnClickListener { demuxHls() }
        binding.stopButton.setOnClickListener {
            isStopping = true
            activeDemuxer?.cancel()
            updateControls()
        }
        updateControls()
    }

    override fun onStop() {
        activeDemuxer?.cancel()
        super.onStop()
    }

    private fun updateControls() {
        val canStart = !isProbing && activeDemuxer == null
        binding.probeButton.isEnabled = canStart
        binding.demuxButton.isEnabled = canStart
        binding.stopButton.isEnabled = !isStopping && activeDemuxer != null
    }

    private fun probeHls() {
        isProbing = true
        updateControls()
        binding.diagnosticsResult.setText(R.string.hls_diagnostics_probe_running)
        Log.i(TAG, "Opening HLS input")

        thread(name = "HlsVideoProbe") {
            val report = NativeInstance.probeHlsVideo(HLS_URL, DEFAULT_VIDEO_PIXEL_COUNT)
            Log.i(TAG, report)
            runOnUiThread {
                isProbing = false
                if (!isFinishing && !isDestroyed) {
                    binding.diagnosticsResult.text = report
                    updateControls()
                }
            }
        }
    }

    private fun demuxHls() {
        val demuxer = HlsVideoDemuxer()
        activeDemuxer = demuxer
        updateControls()
        binding.diagnosticsResult.setText(R.string.hls_diagnostics_demux_opening)

        thread(name = "HlsVideoDemux") {
            val started = SystemClock.elapsedRealtime()
            var trackInfo = ""
            var samples = 0
            var bytes = 0L
            var keyFrames = 0
            var firstSample = ""
            var boundary = ""
            var segmentCount = 0
            var error: String? = null

            fun report(status: String): String = buildString {
                if (trackInfo.isNotEmpty()) appendLine(trackInfo)
                appendLine("Samples: $samples | Bytes: $bytes | Key frames: $keyFrames")
                appendLine("MPEG-TS segments opened: $segmentCount")
                if (firstSample.isNotEmpty()) appendLine(firstSample)
                if (boundary.isNotEmpty()) appendLine(boundary)
                append(status)
            }

            try {
                demuxer.use {
                    val track = it.open(HLS_URL, DEFAULT_VIDEO_PIXEL_COUNT)
                    val parameterSets = track.hevcParameterSets().joinToString(" / ")
                    trackInfo = buildString {
                        appendLine("Segment container: ${track.segmentFormat}")
                        appendLine("Video: ${track.codec} ${track.width}x${track.height}")
                        append("Codec configuration: ${track.codecConfig.size} bytes")
                        if (parameterSets.isNotEmpty()) append(" ($parameterSets)")
                    }
                    showDemuxProgress(it, report("Reading video samples…"))

                    while (!it.isCancelled && SystemClock.elapsedRealtime() - started < DEMUX_LIMIT_MS) {
                        val sample = it.readSample() ?: break
                        samples++
                        bytes += sample.data.size
                        if (sample.isKeyFrame) keyFrames++
                        segmentCount = sample.segmentsOpened
                        if (samples == 1) {
                            firstSample = "First sample: ${sample.data.size} bytes | " +
                                "PTS ${formatTimestamp(sample.ptsUs)} | DTS ${formatTimestamp(sample.dtsUs)}"
                        }
                        if (sample.crossedFirstSegment) {
                            boundary = "Segment boundary verified at sample #$samples " +
                                "(byte ${sample.sourcePosition}, first segment ends at ${sample.firstSegmentEnd})."
                            break
                        }
                        if (samples == 1 || samples % 24 == 0) {
                            showDemuxProgress(it, report("Reading video samples…"))
                        }
                    }
                }
            } catch (exception: IOException) {
                error = exception.message ?: exception.javaClass.simpleName
            }

            val status = when {
                demuxer.isCancelled -> "Stopped. FFmpeg input closed."
                error != null -> "Error: $error"
                boundary.isNotEmpty() -> "OK: Read video samples across the first segment."
                SystemClock.elapsedRealtime() - started >= DEMUX_LIMIT_MS ->
                    "Demo time limit reached before the segment boundary was verified."
                else -> "End of input before the segment boundary was verified."
            }
            val result = report(status)
            Log.i(TAG, result)
            runOnUiThread {
                if (activeDemuxer === demuxer) {
                    activeDemuxer = null
                    isStopping = false
                    if (!isFinishing && !isDestroyed) {
                        binding.diagnosticsResult.text = result
                        updateControls()
                    }
                }
            }
        }
    }

    private fun showDemuxProgress(
        demuxer: HlsVideoDemuxer,
        report: String
    ) {
        runOnUiThread {
            if (activeDemuxer === demuxer && !isFinishing && !isDestroyed) {
                binding.diagnosticsResult.text = report
            }
        }
    }

    private fun formatTimestamp(timeUs: Long): String =
        if (timeUs == Long.MIN_VALUE) "N/A" else "$timeUs us"
}
