//
// Created by 18790 on 2026/6/10.
//

#include <jni.h>
#include <android/log.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <sstream>
#include <string>

extern "C" {
#include "libavcodec/avcodec.h"
#include "libavcodec/bsf.h"
#include "libavcodec/codec.h"
#include "libavformat/avformat.h"
#include "libavutil/audio_fifo.h"
#include "libavutil/avutil.h"
#include "libavutil/channel_layout.h"
#include "libavutil/dict.h"
#include "libavutil/error.h"
#include "libavutil/frame.h"
#include "libavutil/mathematics.h"
#include "libavutil/opt.h"
#include "libavutil/samplefmt.h"
#include "libavutil/time.h"
#include "libswresample/swresample.h"
}



extern "C" {
jclass NativeInstance;

struct LiveFlvMuxer {
    AVFormatContext *outputContext = nullptr;
    AVStream *videoStream = nullptr;
    AVStream *audioStream = nullptr;
    std::string outputPath;
    int frameRate = 30;
    int sampleRate = 44100;
    int videoPacketCount = 0;
    int audioPacketCount = 0;
    bool headerWritten = false;
};

struct SoftAacEncoder {
    AVFormatContext *outputContext = nullptr;
    AVStream *audioStream = nullptr;

    AVCodecContext *codecContext = nullptr;
    SwrContext *swrContext = nullptr;
    AVAudioFifo *audioFifo = nullptr;
    AVChannelLayout inputChannelLayout{};
    std::string outputPath;
    int inputSampleRate = 44100;
    int inputChannelCount = 2;
    int bitrate = 64000;
    int packetCount = 0;
    int64_t nextPts = 0;
    bool headerWritten = false;
};

struct SoftVideoEncoder {
    AVCodecContext *codecContext = nullptr;
    FILE *outputFile = nullptr;
    std::string outputPath;
    int width = 0;
    int height = 0;
    int frameRate = 30;
    int bitrate = 2000000;
    int iFrameInterval = 2;
    int maxBFrames = 2;
    int frameCount = 0;
    int packetCount = 0;
    int64_t lastFramePts = AV_NOPTS_VALUE;
    int64_t lastPacketPts = AV_NOPTS_VALUE;
};

struct InstanceHolder {
    int keepalive = 1;
    std::mutex liveMuxerMutex;
    std::unique_ptr<LiveFlvMuxer> liveMuxer;
    std::mutex softAacEncoderMutex;
    std::unique_ptr<SoftAacEncoder> softAacEncoder;
    std::mutex softVideoEncoderMutex;
    std::unique_ptr<SoftVideoEncoder> softVideoEncoder;
};

jlong getInstanceHolderId(JNIEnv *env, jobject obj) {
    return env->GetLongField(obj, env->GetFieldID(NativeInstance, "nativePtr", "J"));
}

InstanceHolder *getInstanceHolder(JNIEnv *env, jobject obj) {
    return reinterpret_cast<InstanceHolder *>(getInstanceHolderId(env, obj));
}


}

namespace {

    constexpr const char *kNativeLogTag = "AVEngine";

    std::string PacketFlagsToString(int flags) {
        if (flags == 0) {
            return "none";
        }
        std::vector<std::string> names;
        if (flags & AV_PKT_FLAG_KEY) {
            names.emplace_back("key");
        }
        if (flags & AV_PKT_FLAG_CORRUPT) {
            names.emplace_back("corrupt");
        }
        if (flags & AV_PKT_FLAG_DISCARD) {
            names.emplace_back("discard");
        }
        if (flags & AV_PKT_FLAG_TRUSTED) {
            names.emplace_back("trusted");
        }
        if (flags & AV_PKT_FLAG_DISPOSABLE) {
            names.emplace_back("disposable");
        }
        std::ostringstream oss;
        for (size_t i = 0; i < names.size(); ++i) {
            if (i > 0) {
                oss << '|';
            }
            oss << names[i];
        }
        return oss.str();
    }

    double PtsToSeconds(int64_t pts, AVRational timeBase) {
        if (pts == AV_NOPTS_VALUE) {
            return -1.0;
        }
        return pts * av_q2d(timeBase);
    }

    std::string VersionToString(unsigned version) {
        std::ostringstream oss;
        oss << ((version >> 16) & 0xFF)
            << '.'
            << ((version >> 8) & 0xFF)
            << '.'
            << (version & 0xFF);
        return oss.str();
    }

    const char *MediaTypeName(AVMediaType mediaType) {
        switch (mediaType) {
            case AVMEDIA_TYPE_VIDEO:
                return "video";
            case AVMEDIA_TYPE_AUDIO:
                return "audio";
            case AVMEDIA_TYPE_SUBTITLE:
                return "subtitle";
            case AVMEDIA_TYPE_DATA:
                return "data";
            case AVMEDIA_TYPE_ATTACHMENT:
                return "attachment";
            default:
                return "other";
        }
    }

    void AppendProtocols(std::ostringstream &oss, const char *title, int output) {
        void *opaque = nullptr;
        const char *name = nullptr;
        int count = 0;

        oss << title << ":\n";
        while ((name = avio_enum_protocols(&opaque, output)) != nullptr) {
            oss << "  " << name << '\n';
            ++count;
        }
        oss << "count=" << count << "\n\n";
    }

    void AppendFormats(std::ostringstream &oss, const char *title, bool output) {
        void *opaque = nullptr;
        int count = 0;

        oss << title << ":\n";
        if (output) {
            const AVOutputFormat *format = nullptr;
            while ((format = av_muxer_iterate(&opaque)) != nullptr) {
                oss << "  " << format->name;
                if (format->long_name != nullptr) {
                    oss << " - " << format->long_name;
                }
                oss << '\n';
                ++count;
            }
        } else {
            const AVInputFormat *format = nullptr;
            while ((format = av_demuxer_iterate(&opaque)) != nullptr) {
                oss << "  " << format->name;
                if (format->long_name != nullptr) {
                    oss << " - " << format->long_name;
                }
                oss << '\n';
                ++count;
            }
        }
        oss << "count=" << count << "\n\n";
    }

    void AppendCodecs(std::ostringstream &oss, const char *title, bool encoder, AVMediaType mediaType) {
        void *opaque = nullptr;
        const AVCodec *codec = nullptr;
        int count = 0;

        oss << title << " (" << MediaTypeName(mediaType) << "):\n";
        while ((codec = av_codec_iterate(&opaque)) != nullptr) {
            bool matchesRole = encoder ? av_codec_is_encoder(codec) != 0 : av_codec_is_decoder(codec) != 0;
            if (!matchesRole || codec->type != mediaType) {
                continue;
            }

            oss << "  " << codec->name;
            if (codec->long_name != nullptr) {
                oss << " - " << codec->long_name;
            }
            oss << '\n';
            ++count;
        }
        oss << "count=" << count << "\n\n";
    }

    std::string BuildFFmpegInfo() {
        std::ostringstream oss;

        oss << "FFmpeg Runtime Info\n"
            << "===================\n\n";

        oss << "libavutil\n"
            << "  version: " << av_version_info() << '\n'
            << "  version_int: " << VersionToString(avutil_version()) << '\n'
            << "  license: " << avutil_license() << "\n\n";

        oss << "libavcodec\n"
            << "  version_int: " << VersionToString(avcodec_version()) << '\n'
            << "  license: " << avcodec_license() << "\n\n";

        oss << "libavformat\n"
            << "  version_int: " << VersionToString(avformat_version()) << '\n'
            << "  license: " << avformat_license() << "\n\n";

        oss << "configuration\n"
            << "  avutil: " << avutil_configuration() << "\n"
            << "  avcodec: " << avcodec_configuration() << "\n"
            << "  avformat: " << avformat_configuration() << "\n\n";

        AppendProtocols(oss, "input protocols", 0);
        AppendProtocols(oss, "output protocols", 1);
        AppendFormats(oss, "demuxers", false);
        AppendFormats(oss, "muxers", true);
        AppendCodecs(oss, "decoders", false, AVMEDIA_TYPE_VIDEO);
        AppendCodecs(oss, "decoders", false, AVMEDIA_TYPE_AUDIO);
        AppendCodecs(oss, "decoders", false, AVMEDIA_TYPE_SUBTITLE);
        AppendCodecs(oss, "encoders", true, AVMEDIA_TYPE_VIDEO);
        AppendCodecs(oss, "encoders", true, AVMEDIA_TYPE_AUDIO);
        AppendCodecs(oss, "encoders", true, AVMEDIA_TYPE_SUBTITLE);

        return oss.str();
    }

    std::string AvErrorToString(int errorCode) {
        char buffer[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_make_error_string(buffer, sizeof(buffer), errorCode);
        return buffer;
    }

    AVRational NormalizeTimeBase(AVRational timeBase, AVRational fallback) {
        if (timeBase.num <= 0 || timeBase.den <= 0) {
            return fallback;
        }
        return timeBase;
    }

    int FindFirstStreamIndex(AVFormatContext *formatContext, AVMediaType mediaType) {
        for (unsigned int index = 0; index < formatContext->nb_streams; ++index) {
            if (formatContext->streams[index]->codecpar->codec_type == mediaType) {
                return static_cast<int>(index);
            }
        }
        return -1;
    }

    int64_t GuessVideoPacketDuration(AVStream *stream) {
        AVRational timeBase = NormalizeTimeBase(stream->time_base, AVRational{1, 90000});
        AVRational frameRate = stream->avg_frame_rate;
        if (frameRate.num > 0 && frameRate.den > 0) {
            int64_t duration = av_rescale_q(1, AVRational{frameRate.den, frameRate.num}, timeBase);
            if (duration > 0) {
                return duration;
            }
        }
        return 1;
    }

    int64_t GuessAudioPacketDuration(AVStream *stream) {
        int sampleRate = stream->codecpar->sample_rate > 0 ? stream->codecpar->sample_rate : 44100;
        AVRational timeBase = NormalizeTimeBase(stream->time_base, AVRational{1, sampleRate});
        int64_t duration = av_rescale_q(1024, AVRational{1, sampleRate}, timeBase);
        return duration > 0 ? duration : 1024;
    }

    int64_t PacketSortTimestamp(const AVPacket &packet, AVRational timeBase) {
        int64_t timestamp = packet.dts != AV_NOPTS_VALUE ? packet.dts : packet.pts;
        if (timestamp == AV_NOPTS_VALUE) {
            return INT64_MAX;
        }
        return av_rescale_q(timestamp, NormalizeTimeBase(timeBase, AVRational{1, 1000}), AV_TIME_BASE_Q);
    }

    const char *H264NalUnitTypeName(int nalUnitType) {
        switch (nalUnitType) {
            case 1:
                return "non_idr_slice";
            case 2:
                return "slice_data_a";
            case 3:
                return "slice_data_b";
            case 4:
                return "slice_data_c";
            case 5:
                return "idr_slice";
            case 6:
                return "sei";
            case 7:
                return "sps";
            case 8:
                return "pps";
            case 9:
                return "aud";
            case 10:
                return "end_of_sequence";
            case 11:
                return "end_of_stream";
            case 12:
                return "filler";
            case 13:
                return "sps_extension";
            case 14:
                return "prefix_nal";
            case 15:
                return "subset_sps";
            case 19:
                return "auxiliary_slice";
            default:
                return "other";
        }
    }

    std::string H264ProfileToString(int profile) {
        if (profile == FF_PROFILE_UNKNOWN) {
            return "unknown";
        }
        const char *profileName = avcodec_profile_name(AV_CODEC_ID_H264, profile);
        if (profileName != nullptr) {
            return profileName;
        }
        return std::to_string(profile);
    }

    std::string H264LevelToString(int level) {
        if (level <= 0) {
            return "unknown";
        }
        std::ostringstream oss;
        oss << (level / 10);
        if (level % 10 != 0) {
            oss << '.' << (level % 10);
        } else {
            oss << ".0";
        }
        return oss.str();
    }

    std::string RationalToString(AVRational rational) {
        if (rational.num <= 0 || rational.den <= 0) {
            return "unknown";
        }
        std::ostringstream oss;
        oss << rational.num << '/' << rational.den;
        return oss.str();
    }

    int InterruptHlsProbe(void *opaque) {
        return av_gettime_relative() >= *static_cast<const int64_t *>(opaque);
    }

    struct HlsVideoDemuxer {
        AVFormatContext *input = nullptr;
        AVPacket *packet = nullptr;
        AVStream *track = nullptr;
        AVStream *audioTrack = nullptr;
        int64_t startUs = 0;
        std::atomic<bool> cancelled{false};
        int64_t deadlineUs = 0;
        decltype(AVFormatContext::io_open) openIo = nullptr;
        decltype(AVFormatContext::io_close2) closeIo = nullptr;
        AVIOContext *firstSegment = nullptr;
        int64_t firstSegmentStart = 0;
        int64_t firstSegmentEnd = -1;
        int segmentsOpened = 0;
        std::string segmentFormat = "unknown";

        ~HlsVideoDemuxer() {
            av_packet_free(&packet);
            avformat_close_input(&input);
        }

        static int Interrupt(void *opaque) {
            const auto &session = *static_cast<HlsVideoDemuxer *>(opaque);
            return session.cancelled.load() || av_gettime_relative() >= session.deadlineUs;
        }

        static int OpenIo(AVFormatContext *context, AVIOContext **io, const char *url, int flags,
                          AVDictionary **options) {
            auto &session = *static_cast<HlsVideoDemuxer *>(context->opaque);
            const int result = session.openIo(context, io, url, flags, options);
            if (result < 0) return result;

            std::string path(url);
            path = path.substr(0, path.find_first_of("?#"));
            const auto dot = path.find_last_of('.');
            const std::string extension = dot == std::string::npos ? "" : path.substr(dot);
            if (extension != ".ts" && extension != ".m4s" && extension != ".mp4") return result;

            // Probe the bytes in AVIO's buffer, then restore its logical read position.
            const int64_t start = avio_tell(*io);
            unsigned char bytes[4096 + AVPROBE_PADDING_SIZE]{};
            const int size = avio_read_partial(*io, bytes, 4096);
            if (size > 0 && avio_seek(*io, start, SEEK_SET) != start) {
                session.closeIo(context, *io);
                *io = nullptr;
                return AVERROR(EIO);
            }
            if (size <= 0) return result;

            AVProbeData probe{"", bytes, size, nullptr};
            int score = 0;
            const AVInputFormat *format = av_probe_input_format3(&probe, 1, &score);
            if (format != nullptr && std::strcmp(format->name, "mpegts") == 0) {
                session.segmentFormat = "MPEG-TS";
                if (++session.segmentsOpened == 1) {
                    session.firstSegment = *io;
                    session.firstSegmentStart = start;
                }
            } else if (format != nullptr && std::strncmp(format->name, "mov,", 4) == 0) {
                session.segmentFormat = "fMP4";
            }
            return result;
        }

        static int CloseIo(AVFormatContext *context, AVIOContext *io) {
            auto &session = *static_cast<HlsVideoDemuxer *>(context->opaque);
            if (io == session.firstSegment) {
                session.firstSegmentEnd = avio_tell(io) - session.firstSegmentStart;
                session.firstSegment = nullptr;
            }
            return session.closeIo(context, io);
        }
    };

    void ThrowDemuxError(JNIEnv *env, const char *stage, int error) {
        const std::string message = std::string(stage) + ": " + AvErrorToString(error) +
            " (" + std::to_string(error) + ')';
        jclass exceptionClass = env->FindClass("java/io/IOException");
        if (exceptionClass != nullptr) env->ThrowNew(exceptionClass, message.c_str());
    }

    jbyteArray CopyToJava(JNIEnv *env, const uint8_t *data, int size) {
        jbyteArray bytes = env->NewByteArray(size);
        if (bytes != nullptr && size > 0) {
            env->SetByteArrayRegion(bytes, 0, size, reinterpret_cast<const jbyte *>(data));
        }
        return bytes;
    }

    jbyteArray CopyVideoConfig(JNIEnv *env, const AVCodecParameters *codec) {
        if (codec->codec_id != AV_CODEC_ID_HEVC || codec->extradata_size == 0) {
            return CopyToJava(env, codec->extradata, codec->extradata_size);
        }

        // The filter converts HEVC configuration records to Annex B and preserves Annex B input.
        AVBSFContext *filter = nullptr;
        const AVBitStreamFilter *hevcFilter = av_bsf_get_by_name("hevc_mp4toannexb");
        int result = hevcFilter == nullptr ? AVERROR_BSF_NOT_FOUND : av_bsf_alloc(hevcFilter, &filter);
        if (result >= 0) result = avcodec_parameters_copy(filter->par_in, codec);
        if (result >= 0) result = av_bsf_init(filter);
        jbyteArray config = result < 0 ? nullptr :
            CopyToJava(env, filter->par_out->extradata, filter->par_out->extradata_size);
        av_bsf_free(&filter);
        if (result < 0) ThrowDemuxError(env, "read HEVC configuration", result);
        return config;
    }

    jbyteArray CopyHlsMetadata(JNIEnv *env, const AVDictionary *metadata, const char *key) {
        const auto *entry = av_dict_get(metadata, key, nullptr, 0);
        if (entry == nullptr || env->ExceptionCheck()) return nullptr;
        return CopyToJava(env, reinterpret_cast<const uint8_t *>(entry->value),
                          static_cast<int>(std::strlen(entry->value)));
    }

    jobjectArray CopyHlsTrackInfo(JNIEnv *env, const HlsVideoDemuxer &session) {
        const auto *input = session.input;
        std::vector<const AVStream *> tracks;
        for (unsigned int index = 0; index < input->nb_streams; ++index) {
            const auto *stream = input->streams[index];
            const auto type = stream->codecpar->codec_type;
            if (type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO || type == AVMEDIA_TYPE_SUBTITLE) {
                tracks.push_back(stream);
            }
        }

        jclass trackClass = env->FindClass("com/lovelymaple/codec/video/TrackInfo");
        if (trackClass == nullptr) return nullptr;
        jmethodID constructor = env->GetMethodID(trackClass, "<init>",
            "(ILjava/lang/String;Ljava/lang/String;[B[BZIIIILjava/lang/String;JDZZ)V");
        if (constructor == nullptr) return nullptr;
        jobjectArray result = env->NewObjectArray(static_cast<jsize>(tracks.size()), trackClass, nullptr);
        if (result == nullptr) return nullptr;

        for (jsize index = 0; index < static_cast<jsize>(tracks.size()); ++index) {
            if (env->PushLocalFrame(8) < 0) return nullptr;
            const auto *stream = tracks[index];
            const auto *parameters = stream->codecpar;
            jstring type = env->NewStringUTF(av_get_media_type_string(parameters->codec_type));
            jstring codec = env->ExceptionCheck() ? nullptr : env->NewStringUTF(avcodec_get_name(parameters->codec_id));
            jbyteArray language = CopyHlsMetadata(env, stream->metadata, "language");
            jbyteArray title = CopyHlsMetadata(env, stream->metadata, "title");
            const char *sampleFormat = parameters->codec_type == AVMEDIA_TYPE_AUDIO
                ? av_get_sample_fmt_name(static_cast<AVSampleFormat>(parameters->format)) : nullptr;
            jstring audioSampleFormat = !env->ExceptionCheck() && sampleFormat
                ? env->NewStringUTF(sampleFormat) : nullptr;
            if (!env->ExceptionCheck()) {
                const auto rate = stream->avg_frame_rate;
                jobject info = env->NewObject(trackClass, constructor,
                    static_cast<jint>(stream->index), type, codec, language, title,
                    static_cast<jboolean>(stream == session.track || stream == session.audioTrack),
                    parameters->width, parameters->height, parameters->sample_rate,
                    parameters->ch_layout.nb_channels, audioSampleFormat,
                    static_cast<jlong>(std::max<int64_t>(0, parameters->bit_rate)),
                    static_cast<jdouble>(rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0),
                    static_cast<jboolean>((stream->disposition & AV_DISPOSITION_DEFAULT) != 0),
                    static_cast<jboolean>((stream->disposition & AV_DISPOSITION_FORCED) != 0));
                if (info != nullptr) env->SetObjectArrayElement(result, index, info);
            }
            env->PopLocalFrame(nullptr);
            if (env->ExceptionCheck()) return nullptr;
        }
        return result;
    }

    jobject CopyHlsMediaInfo(JNIEnv *env, const HlsVideoDemuxer &session, jstring url) {
        jclass infoClass = env->FindClass("com/lovelymaple/codec/video/MediaInfo");
        if (infoClass == nullptr) return nullptr;
        jmethodID constructor = env->GetMethodID(infoClass, "<init>",
            "(Ljava/lang/String;[BJZLjava/lang/String;J[Lcom/lovelymaple/codec/video/TrackInfo;)V");
        if (constructor == nullptr) return nullptr;
        jobjectArray tracks = CopyHlsTrackInfo(env, session);
        if (tracks == nullptr) return nullptr;
        jstring segmentFormat = env->NewStringUTF(session.segmentFormat.c_str());
        if (segmentFormat == nullptr) return nullptr;
        const auto *input = session.input;
        jbyteArray title = CopyHlsMetadata(env, input->metadata, "title");
        if (env->ExceptionCheck()) return nullptr;
        const jlong durationUs = std::max<int64_t>(0, input->duration);
        const jboolean seekable = durationUs > 0 && (input->ctx_flags & AVFMTCTX_UNSEEKABLE) == 0;
        return env->NewObject(infoClass, constructor, url, title, durationUs, seekable, segmentFormat,
                              static_cast<jlong>(std::max<int64_t>(0, input->bit_rate)), tracks);
    }

    int SelectHlsVideoStream(AVFormatContext *input, int64_t targetPixelCount) {
        const int64_t target = std::max<int64_t>(0, targetPixelCount);

        int selectedIndex = -1;
        int64_t selectedPixelCount = 0;
        int64_t selectedDistance = 0;
        for (unsigned int index = 0; index < input->nb_streams; ++index) {
            const AVCodecParameters *codec = input->streams[index]->codecpar;
            if (codec->codec_type != AVMEDIA_TYPE_VIDEO || codec->width <= 0 || codec->height <= 0) {
                continue;
            }

            const int64_t pixelCount = static_cast<int64_t>(codec->width) * codec->height;
            const int64_t distance = pixelCount >= target ? pixelCount - target : target - pixelCount;
            if (selectedIndex < 0 || distance < selectedDistance ||
                (distance == selectedDistance && pixelCount < selectedPixelCount)) {
                selectedIndex = static_cast<int>(index);
                selectedPixelCount = pixelCount;
                selectedDistance = distance;
            }
        }
        if (selectedIndex >= 0) return selectedIndex;
        return av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    }

    std::string ProbeHlsVideo(const char *url, int64_t targetPixelCount) {
        constexpr int kSampleCount = 12;
        constexpr int64_t kTimeoutUs = 30000000;
        int64_t deadlineUs = av_gettime_relative() + kTimeoutUs;
        auto *input = avformat_alloc_context();
        if (input == nullptr) {
            return "ERROR: could not allocate FFmpeg input context.";
        }
        input->interrupt_callback = {InterruptHlsProbe, &deadlineUs};

        AVDictionary *options = nullptr;
        av_dict_set(&options, "rw_timeout", "8000000", 0);
        int result = avformat_open_input(&input, url, nullptr, &options);
        av_dict_free(&options);

        std::ostringstream report;
        auto appendError = [&](const char *stage, int error) {
            report << "ERROR: " << stage << ": " << AvErrorToString(error) << " (" << error << ')';
            if (InterruptHlsProbe(&deadlineUs)) {
                report << " [probe timed out]";
            }
        };
        if (result < 0) {
            appendError("avformat_open_input", result);
            return report.str();
        }
        const auto closeInput = [](AVFormatContext *context) { avformat_close_input(&context); };
        const std::unique_ptr<AVFormatContext, decltype(closeInput)> inputOwner(input, closeInput);
        report << "Opened input: " << input->iformat->name << '\n';

        result = avformat_find_stream_info(input, nullptr);
        if (result < 0) {
            appendError("avformat_find_stream_info", result);
            return report.str();
        }
        const int videoIndex = SelectHlsVideoStream(input, targetPixelCount);
        if (videoIndex < 0) {
            appendError("find video stream", videoIndex);
            return report.str();
        }
        const AVStream *video = input->streams[videoIndex];
        const AVCodecParameters *codec = video->codecpar;
        report << "Video stream #" << videoIndex << " / " << input->nb_streams << " streams\n"
               << "Codec: " << avcodec_get_name(codec->codec_id) << '\n'
               << "Resolution: " << codec->width << 'x' << codec->height << '\n'
               << "Time base: " << RationalToString(video->time_base) << "\n\n";

        const auto freePacket = [](AVPacket *packet) { av_packet_free(&packet); };
        const std::unique_ptr<AVPacket, decltype(freePacket)> packet(av_packet_alloc(), freePacket);
        if (!packet) {
            return report.str() + "ERROR: could not allocate FFmpeg packet.";
        }

        int samplesRead = 0;
        while (samplesRead < kSampleCount && !InterruptHlsProbe(&deadlineUs)) {
            result = av_read_frame(input, packet.get());
            if (result < 0) {
                break;
            }
            if (packet->stream_index == videoIndex && packet->size > 0) {
                report << "#" << ++samplesRead << "  " << packet->size << " bytes  PTS=";
                if (packet->pts == AV_NOPTS_VALUE) {
                    report << "N/A";
                } else {
                    report << av_rescale_q(packet->pts, video->time_base, AV_TIME_BASE_Q) << " us";
                }
                if (packet->flags & AV_PKT_FLAG_KEY) {
                    report << "  [key]";
                }
                report << '\n';
            }
            av_packet_unref(packet.get());
        }

        report << "\nVideo samples read: " << samplesRead << " / " << kSampleCount << '\n';
        if (samplesRead == kSampleCount || (samplesRead > 0 && result == AVERROR_EOF)) {
            report << "OK: FFmpeg read video samples.";
        } else {
            appendError("av_read_frame", result < 0 ? result : AVERROR_EXIT);
        }
        return report.str();
    }

    bool FindNextStartCode(
        const std::vector<uint8_t> &data,
        size_t fromOffset,
        size_t &startOffset,
        size_t &startCodeLength
    ) {
        if (data.size() < 4 || fromOffset >= data.size()) {
            return false;
        }

        for (size_t i = fromOffset; i + 3 < data.size(); ++i) {
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    startOffset = i;
                    startCodeLength = 3;
                    return true;
                }
                if (i + 3 < data.size() && data[i + 2] == 0 && data[i + 3] == 1) {
                    startOffset = i;
                    startCodeLength = 4;
                    return true;
                }
            }
        }
        return false;
    }

    int CountH264AccessUnits(const std::vector<uint8_t> &fileBytes, std::string &errorMessage) {
        const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (codec == nullptr) {
            errorMessage = "H.264 decoder/parser is not available in this build.";
            return -1;
        }

        AVCodecParserContext *parser = av_parser_init(AV_CODEC_ID_H264);
        if (parser == nullptr) {
            errorMessage = "failed to create H.264 parser.";
            return -1;
        }

        AVCodecContext *codecContext = avcodec_alloc_context3(codec);
        if (codecContext == nullptr) {
            av_parser_close(parser);
            errorMessage = "failed to allocate H.264 parser context.";
            return -1;
        }

        int accessUnitCount = 0;
        size_t offset = 0;
        while (offset < fileBytes.size()) {
            uint8_t *parsedData = nullptr;
            int parsedSize = 0;
            const int chunkSize = static_cast<int>(std::min<size_t>(fileBytes.size() - offset, 4096));
            int consumed = av_parser_parse2(
                parser,
                codecContext,
                &parsedData,
                &parsedSize,
                fileBytes.data() + offset,
                chunkSize,
                AV_NOPTS_VALUE,
                AV_NOPTS_VALUE,
                0
            );
            if (consumed < 0) {
                errorMessage = "failed while parsing H.264 access units: " + AvErrorToString(consumed);
                avcodec_free_context(&codecContext);
                av_parser_close(parser);
                return -1;
            }
            if (parsedSize > 0) {
                accessUnitCount += 1;
            }
            if (consumed == 0) {
                break;
            }
            offset += static_cast<size_t>(consumed);
        }

        uint8_t *flushData = nullptr;
        int flushSize = 0;
        int flushResult = av_parser_parse2(
            parser,
            codecContext,
            &flushData,
            &flushSize,
            nullptr,
            0,
            AV_NOPTS_VALUE,
            AV_NOPTS_VALUE,
            0
        );
        if (flushResult < 0) {
            errorMessage = "failed while flushing H.264 parser: " + AvErrorToString(flushResult);
            avcodec_free_context(&codecContext);
            av_parser_close(parser);
            return -1;
        }
        if (flushSize > 0) {
            accessUnitCount += 1;
        }

        avcodec_free_context(&codecContext);
        av_parser_close(parser);
        return accessUnitCount;
    }

    std::string AnalyzeH264Stream(const std::string &filePath) {
        std::ifstream input(filePath, std::ios::binary);
        if (!input.is_open()) {
            return "ERROR: failed to open H.264 file: " + filePath;
        }

        std::vector<uint8_t> fileBytes(
            (std::istreambuf_iterator<char>(input)),
            std::istreambuf_iterator<char>()
        );
        input.close();

        if (fileBytes.empty()) {
            return "ERROR: selected H.264 file is empty.";
        }

        AVFormatContext *formatContext = nullptr;
        AVDictionary *formatOptions = nullptr;
        int result = 0;

        av_dict_set(&formatOptions, "framerate", "30", 0);
        result = avformat_open_input(
            &formatContext,
            filePath.c_str(),
            av_find_input_format("h264"),
            &formatOptions
        );
        av_dict_free(&formatOptions);
        if (result < 0 || formatContext == nullptr) {
            if (formatContext != nullptr) {
                avformat_close_input(&formatContext);
            }
            return "ERROR: failed to open H.264 stream with FFmpeg: " + AvErrorToString(result);
        }

        result = avformat_find_stream_info(formatContext, nullptr);
        if (result < 0) {
            avformat_close_input(&formatContext);
            return "ERROR: failed to read H.264 stream info: " + AvErrorToString(result);
        }

        int videoStreamIndex = FindFirstStreamIndex(formatContext, AVMEDIA_TYPE_VIDEO);
        if (videoStreamIndex < 0) {
            avformat_close_input(&formatContext);
            return "ERROR: no video stream found in H.264 file.";
        }

        AVStream *videoStream = formatContext->streams[videoStreamIndex];
        AVCodecParameters *codecParameters = videoStream->codecpar;

        std::map<int, int> nalTypeCounts;
        int nalUnitCount = 0;
        int spsCount = 0;
        int ppsCount = 0;
        int seiCount = 0;
        int audCount = 0;
        int idrCount = 0;
        int nonIdrCount = 0;

        constexpr int kMaxDetailedNalUnits = 300;
        std::vector<std::string> nalDetails;
        nalDetails.reserve(std::min<size_t>(kMaxDetailedNalUnits, fileBytes.size() / 32 + 1));

        size_t currentStart = 0;
        size_t currentStartCodeLength = 0;
        bool hasCurrent = FindNextStartCode(fileBytes, 0, currentStart, currentStartCodeLength);
        if (!hasCurrent) {
            avformat_close_input(&formatContext);
            return "ERROR: no Annex B start code was found in the selected H.264 file.";
        }

        while (hasCurrent) {
            size_t nextStart = 0;
            size_t nextStartCodeLength = 0;
            bool hasNext = FindNextStartCode(
                fileBytes,
                currentStart + currentStartCodeLength,
                nextStart,
                nextStartCodeLength
            );

            const size_t payloadOffset = currentStart + currentStartCodeLength;
            const size_t payloadEnd = hasNext ? nextStart : fileBytes.size();
            if (payloadOffset < payloadEnd) {
                const size_t payloadSize = payloadEnd - payloadOffset;
                const uint8_t nalHeader = fileBytes[payloadOffset];
                const int nalRefIdc = (nalHeader >> 5) & 0x03;
                const int nalUnitType = nalHeader & 0x1F;

                nalUnitCount += 1;
                nalTypeCounts[nalUnitType] += 1;

                if (nalUnitType == 7) {
                    spsCount += 1;
                } else if (nalUnitType == 8) {
                    ppsCount += 1;
                } else if (nalUnitType == 6) {
                    seiCount += 1;
                } else if (nalUnitType == 9) {
                    audCount += 1;
                } else if (nalUnitType == 5) {
                    idrCount += 1;
                } else if (nalUnitType == 1) {
                    nonIdrCount += 1;
                }

                if (static_cast<int>(nalDetails.size()) < kMaxDetailedNalUnits) {
                    std::ostringstream line;
                    line << "  #" << nalUnitCount
                         << " offset=" << payloadOffset
                         << " start_code_bytes=" << currentStartCodeLength
                         << " payload_bytes=" << payloadSize
                         << " type=" << nalUnitType
                         << " (" << H264NalUnitTypeName(nalUnitType) << ')'
                         << " nal_ref_idc=" << nalRefIdc;
                    nalDetails.push_back(line.str());
                }
            }

            currentStart = nextStart;
            currentStartCodeLength = nextStartCodeLength;
            hasCurrent = hasNext;
        }

        std::string accessUnitError;
        int accessUnitCount = CountH264AccessUnits(fileBytes, accessUnitError);

        std::ostringstream oss;
        oss << "H264 Stream Analysis\n"
            << "====================\n\n";

        oss << "summary:\n"
            << "  file_path: " << filePath << '\n'
            << "  file_size_bytes: " << fileBytes.size() << '\n'
            << "  codec_id: " << avcodec_get_name(codecParameters->codec_id) << '\n'
            << "  width: " << codecParameters->width << '\n'
            << "  height: " << codecParameters->height << '\n'
            << "  profile: " << H264ProfileToString(codecParameters->profile) << '\n'
            << "  level: " << H264LevelToString(codecParameters->level) << '\n'
            << "  nal_unit_count: " << nalUnitCount << '\n'
            << "  sps_count: " << spsCount << '\n'
            << "  pps_count: " << ppsCount << '\n'
            << "  sei_count: " << seiCount << '\n'
            << "  aud_count: " << audCount << '\n'
            << "  idr_count: " << idrCount << '\n'
            << "  non_idr_count: " << nonIdrCount << '\n';
        if (accessUnitCount >= 0) {
            oss << "  access_unit_count: " << accessUnitCount << '\n';
        } else {
            oss << "  access_unit_count: unknown\n";
        }

        oss << "\nstream_info:\n"
            << "  stream_index: " << videoStreamIndex << '\n'
            << "  time_base: " << RationalToString(videoStream->time_base) << '\n'
            << "  avg_frame_rate: " << RationalToString(videoStream->avg_frame_rate) << '\n'
            << "  r_frame_rate: " << RationalToString(videoStream->r_frame_rate) << '\n'
            << "  extradata_size: " << codecParameters->extradata_size << '\n'
            << "  bit_rate: " << codecParameters->bit_rate << '\n';

        if (!accessUnitError.empty()) {
            oss << "  parser_note: " << accessUnitError << '\n';
        }

        oss << "\nnal_type_counts:\n";
        for (const auto &entry : nalTypeCounts) {
            oss << "  type " << entry.first
                << " (" << H264NalUnitTypeName(entry.first) << "): "
                << entry.second << '\n';
        }

        oss << "\nnal_units:\n";
        for (const auto &detail : nalDetails) {
            oss << detail << '\n';
        }
        if (nalUnitCount > static_cast<int>(nalDetails.size())) {
            oss << "  ... truncated, showing first " << nalDetails.size()
                << " of " << nalUnitCount << " NAL units.\n";
        }

        avformat_close_input(&formatContext);
        return oss.str();
    }

    struct PacketSource {
        const char *label = nullptr;
        AVFormatContext *formatContext = nullptr;
        AVStream *inputStream = nullptr;
        AVStream *outputStream = nullptr;
        int streamIndex = -1;
        AVPacket packet{};
        bool hasPacket = false;
        bool finished = false;
        int64_t nextFallbackPts = 0;
        int64_t fallbackDuration = 1;
        int packetCount = 0;
    };

    int ReadNextPacket(PacketSource &source) {
        while (true) {
            int result = av_read_frame(source.formatContext, &source.packet);
            if (result == AVERROR_EOF) {
                source.finished = true;
                return 0;
            }
            if (result < 0) {
                return result;
            }
            if (source.packet.stream_index != source.streamIndex) {
                av_packet_unref(&source.packet);
                continue;
            }

            if (source.packet.duration <= 0) {
                source.packet.duration = source.fallbackDuration;
            }

            int64_t baseTimestamp =
                source.packet.pts != AV_NOPTS_VALUE ? source.packet.pts : source.packet.dts;
            if (baseTimestamp == AV_NOPTS_VALUE) {
                baseTimestamp = source.nextFallbackPts;
                source.packet.pts = baseTimestamp;
            }
            if (source.packet.dts == AV_NOPTS_VALUE) {
                source.packet.dts = baseTimestamp;
            }
            if (source.packet.pts == AV_NOPTS_VALUE) {
                source.packet.pts = source.packet.dts;
            }

            source.nextFallbackPts = std::max(source.packet.pts, source.packet.dts);
            source.nextFallbackPts += source.packet.duration > 0 ? source.packet.duration : source.fallbackDuration;
            source.hasPacket = true;
            return 0;
        }
    }

    int WritePacket(AVFormatContext *outputContext, PacketSource &source) {
        av_packet_rescale_ts(
            &source.packet,
            NormalizeTimeBase(source.inputStream->time_base, AVRational{1, 1000}),
            NormalizeTimeBase(source.outputStream->time_base, AVRational{1, 1000})
        );
        source.packet.stream_index = source.outputStream->index;
        source.packet.pos = -1;
        int result = av_interleaved_write_frame(outputContext, &source.packet);
        av_packet_unref(&source.packet);
        source.hasPacket = false;
        if (result >= 0) {
            source.packetCount += 1;
        }
        return result;
    }

    std::string MuxToFlv(
        const std::string &videoPath,
        const std::string &audioPath,
        const std::string &outputPath
    ) {
        AVFormatContext *videoContext = nullptr;
        AVFormatContext *audioContext = nullptr;
        AVFormatContext *outputContext = nullptr;
        AVDictionary *videoOptions = nullptr;
        bool headerWritten = false;
        int result = 0;

        PacketSource videoSource{};
        PacketSource audioSource{};

        auto cleanup = [&]() {
            if (videoSource.hasPacket) {
                av_packet_unref(&videoSource.packet);
                videoSource.hasPacket = false;
            }
            if (audioSource.hasPacket) {
                av_packet_unref(&audioSource.packet);
                audioSource.hasPacket = false;
            }
            av_dict_free(&videoOptions);
            if (videoContext != nullptr) {
                avformat_close_input(&videoContext);
            }
            if (audioContext != nullptr) {
                avformat_close_input(&audioContext);
            }
            if (outputContext != nullptr) {
                if (!(outputContext->oformat->flags & AVFMT_NOFILE) && outputContext->pb != nullptr) {
                    avio_closep(&outputContext->pb);
                }
                avformat_free_context(outputContext);
            }
            if (result < 0) {
                std::remove(outputPath.c_str());
            }
        };

        av_dict_set(&videoOptions, "framerate", "30", 0);
        result = avformat_open_input(
            &videoContext,
            videoPath.c_str(),
            av_find_input_format("h264"),
            &videoOptions
        );
        if (result < 0) {
            cleanup();
            return "ERROR: failed to open H.264 input: " + AvErrorToString(result);
        }

        result = avformat_find_stream_info(videoContext, nullptr);
        if (result < 0) {
            cleanup();
            return "ERROR: failed to read H.264 stream info: " + AvErrorToString(result);
        }

        result = avformat_open_input(
            &audioContext,
            audioPath.c_str(),
            av_find_input_format("aac"),
            nullptr
        );
        if (result < 0) {
            cleanup();
            return "ERROR: failed to open AAC input: " + AvErrorToString(result);
        }

        result = avformat_find_stream_info(audioContext, nullptr);
        if (result < 0) {
            cleanup();
            return "ERROR: failed to read AAC stream info: " + AvErrorToString(result);
        }

        videoSource.label = "video";
        videoSource.formatContext = videoContext;
        videoSource.streamIndex = FindFirstStreamIndex(videoContext, AVMEDIA_TYPE_VIDEO);
        if (videoSource.streamIndex < 0) {
            result = AVERROR_STREAM_NOT_FOUND;
            cleanup();
            return "ERROR: no video stream found in H.264 input.";
        }
        videoSource.inputStream = videoContext->streams[videoSource.streamIndex];
        videoSource.fallbackDuration = GuessVideoPacketDuration(videoSource.inputStream);

        audioSource.label = "audio";
        audioSource.formatContext = audioContext;
        audioSource.streamIndex = FindFirstStreamIndex(audioContext, AVMEDIA_TYPE_AUDIO);
        if (audioSource.streamIndex < 0) {
            result = AVERROR_STREAM_NOT_FOUND;
            cleanup();
            return "ERROR: no audio stream found in AAC input.";
        }
        audioSource.inputStream = audioContext->streams[audioSource.streamIndex];
        audioSource.fallbackDuration = GuessAudioPacketDuration(audioSource.inputStream);

        result = avformat_alloc_output_context2(&outputContext, nullptr, "flv", outputPath.c_str());
        if (result < 0 || outputContext == nullptr) {
            result = result < 0 ? result : AVERROR_UNKNOWN;
            cleanup();
            return "ERROR: failed to allocate FLV output context: " + AvErrorToString(result);
        }

        videoSource.outputStream = avformat_new_stream(outputContext, nullptr);
        audioSource.outputStream = avformat_new_stream(outputContext, nullptr);
        if (videoSource.outputStream == nullptr || audioSource.outputStream == nullptr) {
            result = AVERROR(ENOMEM);
            cleanup();
            return "ERROR: failed to create FLV output streams: " + AvErrorToString(result);
        }

        result = avcodec_parameters_copy(videoSource.outputStream->codecpar, videoSource.inputStream->codecpar);
        if (result < 0) {
            cleanup();
            return "ERROR: failed to copy video codec parameters: " + AvErrorToString(result);
        }
        result = avcodec_parameters_copy(audioSource.outputStream->codecpar, audioSource.inputStream->codecpar);
        if (result < 0) {
            cleanup();
            return "ERROR: failed to copy audio codec parameters: " + AvErrorToString(result);
        }

        videoSource.outputStream->codecpar->codec_tag = 0;
        audioSource.outputStream->codecpar->codec_tag = 0;
        videoSource.outputStream->time_base =
            NormalizeTimeBase(videoSource.inputStream->time_base, AVRational{1, 90000});
        audioSource.outputStream->time_base =
            NormalizeTimeBase(audioSource.inputStream->time_base, AVRational{1, 44100});

        if (!(outputContext->oformat->flags & AVFMT_NOFILE)) {
            result = avio_open(&outputContext->pb, outputPath.c_str(), AVIO_FLAG_WRITE);
            if (result < 0) {
                cleanup();
                return "ERROR: failed to open FLV output file: " + AvErrorToString(result);
            }
        }

        result = avformat_write_header(outputContext, nullptr);
        if (result < 0) {
            cleanup();
            return "ERROR: failed to write FLV header: " + AvErrorToString(result);
        }
        headerWritten = true;

        result = ReadNextPacket(videoSource);
        if (result < 0) {
            cleanup();
            return "ERROR: failed to read the first video packet: " + AvErrorToString(result);
        }

        result = ReadNextPacket(audioSource);
        if (result < 0) {
            cleanup();
            return "ERROR: failed to read the first audio packet: " + AvErrorToString(result);
        }

        while (videoSource.hasPacket || audioSource.hasPacket) {
            PacketSource *selectedSource = nullptr;
            if (!audioSource.hasPacket) {
                selectedSource = &videoSource;
            } else if (!videoSource.hasPacket) {
                selectedSource = &audioSource;
            } else if (
                PacketSortTimestamp(videoSource.packet, videoSource.inputStream->time_base) <=
                PacketSortTimestamp(audioSource.packet, audioSource.inputStream->time_base)
            ) {
                selectedSource = &videoSource;
            } else {
                selectedSource = &audioSource;
            }

            result = WritePacket(outputContext, *selectedSource);
            if (result < 0) {
                cleanup();
                return std::string("ERROR: failed while muxing ")
                    + selectedSource->label
                    + " packet: "
                    + AvErrorToString(result);
            }

            result = ReadNextPacket(*selectedSource);
            if (result < 0) {
                cleanup();
                return std::string("ERROR: failed while reading next ")
                    + selectedSource->label
                    + " packet: "
                    + AvErrorToString(result);
            }
        }

        result = av_write_trailer(outputContext);
        if (result < 0) {
            cleanup();
            return "ERROR: failed to finalize FLV file: " + AvErrorToString(result);
        }
        headerWritten = false;

        std::ostringstream oss;
        oss << "FLV mux completed.\n"
            << "video packets: " << videoSource.packetCount << '\n'
            << "audio packets: " << audioSource.packetCount << '\n'
            << "output: " << outputPath;

        result = 0;
        cleanup();
        return oss.str();
    }

    std::vector<uint8_t> JByteArrayToVector(JNIEnv *env, jbyteArray byteArray) {
        if (byteArray == nullptr) {
            return {};
        }
        jsize length = env->GetArrayLength(byteArray);
        if (length <= 0) {
            return {};
        }
        std::vector<uint8_t> data(static_cast<size_t>(length));
        env->GetByteArrayRegion(
            byteArray,
            0,
            length,
            reinterpret_cast<jbyte *>(data.data())
        );
        return data;
    }

    void SetCodecExtradata(AVCodecParameters *codecParameters, const std::vector<uint8_t> &data) {
        if (data.empty()) {
            return;
        }
        auto *buffer = static_cast<uint8_t *>(av_malloc(data.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        std::copy(data.begin(), data.end(), buffer);
        std::fill(
            buffer + data.size(),
            buffer + data.size() + AV_INPUT_BUFFER_PADDING_SIZE,
            0
        );
        codecParameters->extradata = buffer;
        codecParameters->extradata_size = static_cast<int>(data.size());
    }

    void ReleaseLiveFlvMuxerResources(LiveFlvMuxer *muxer, bool removeOutputFile) {
        if (muxer == nullptr || muxer->outputContext == nullptr) {
            return;
        }
        if (!(muxer->outputContext->oformat->flags & AVFMT_NOFILE) &&
            muxer->outputContext->pb != nullptr) {
            avio_closep(&muxer->outputContext->pb);
        }
        if (muxer->outputContext != nullptr) {
            avformat_free_context(muxer->outputContext);
            muxer->outputContext = nullptr;
        }
        if (removeOutputFile) {
            std::remove(muxer->outputPath.c_str());
        }
    }

    void ReleaseSoftAacEncoderResources(SoftAacEncoder *encoder, bool removeOutputFile) {
        if (encoder == nullptr) {
            return;
        }
        if (encoder->audioFifo != nullptr) {
            av_audio_fifo_free(encoder->audioFifo);
            encoder->audioFifo = nullptr;
        }
        if (encoder->swrContext != nullptr) {
            swr_free(&encoder->swrContext);
        }
        if (encoder->codecContext != nullptr) {
            avcodec_free_context(&encoder->codecContext);
        }
        if (encoder->outputContext != nullptr) {
            if (!(encoder->outputContext->oformat->flags & AVFMT_NOFILE) &&
                encoder->outputContext->pb != nullptr) {
                avio_closep(&encoder->outputContext->pb);
            }
            avformat_free_context(encoder->outputContext);
            encoder->outputContext = nullptr;
        }
        av_channel_layout_uninit(&encoder->inputChannelLayout);
        if (removeOutputFile && !encoder->outputPath.empty()) {
            std::remove(encoder->outputPath.c_str());
        }
    }

    void ReleaseSoftVideoEncoderResources(SoftVideoEncoder *encoder, bool removeOutputFile) {
        if (encoder == nullptr) {
            return;
        }
        if (encoder->outputFile != nullptr) {
            std::fclose(encoder->outputFile);
            encoder->outputFile = nullptr;
        }
        if (encoder->codecContext != nullptr) {
            avcodec_free_context(&encoder->codecContext);
        }
        if (removeOutputFile && !encoder->outputPath.empty()) {
            std::remove(encoder->outputPath.c_str());
        }
    }

    int ReceiveSoftVideoPackets(SoftVideoEncoder *encoder) {
        if (encoder == nullptr || encoder->codecContext == nullptr || encoder->outputFile == nullptr) {
            return AVERROR(EINVAL);
        }

        int emittedPackets = 0;
        AVPacket *packet = av_packet_alloc();
        if (packet == nullptr) {
            return AVERROR(ENOMEM);
        }

        while (true) {
            int result = avcodec_receive_packet(encoder->codecContext, packet);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
                av_packet_free(&packet);
                return emittedPackets;
            }
            if (result < 0) {
                av_packet_free(&packet);
                return result;
            }

            if (std::fwrite(packet->data, 1, static_cast<size_t>(packet->size), encoder->outputFile) !=
                static_cast<size_t>(packet->size)) {
                av_packet_unref(packet);
                av_packet_free(&packet);
                return AVERROR(EIO);
            }

            const int packetIndex = encoder->packetCount;
            const int64_t deltaPts =
                encoder->lastPacketPts == AV_NOPTS_VALUE || packet->pts == AV_NOPTS_VALUE
                    ? AV_NOPTS_VALUE
                    : packet->pts - encoder->lastPacketPts;
            __android_log_print(
                ANDROID_LOG_DEBUG,
                kNativeLogTag,
                "soft video packet raw index=%d codec=h264 pts=%lld dts=%lld duration=%lld deltaPts=%lld "
                "size=%d flags=%d(%s) keyFrame=%s codecTimeBase=%d/%d ptsSec=%.6f durationSec=%.6f",
                packetIndex,
                static_cast<long long>(packet->pts),
                static_cast<long long>(packet->dts),
                static_cast<long long>(packet->duration),
                static_cast<long long>(deltaPts),
                packet->size,
                packet->flags,
                PacketFlagsToString(packet->flags).c_str(),
                packet->flags & AV_PKT_FLAG_KEY ? "true" : "false",
                encoder->codecContext->time_base.num,
                encoder->codecContext->time_base.den,
                PtsToSeconds(packet->pts, encoder->codecContext->time_base),
                PtsToSeconds(packet->duration, encoder->codecContext->time_base)
            );

            if (packet->pts != AV_NOPTS_VALUE) {
                encoder->lastPacketPts = packet->pts;
            }
            av_packet_unref(packet);
            encoder->packetCount += 1;
            emittedPackets += 1;
        }
    }

    std::string NormalizeX264Profile(const std::string &profile) {
        std::string normalized = profile;
        std::transform(
            normalized.begin(),
            normalized.end(),
            normalized.begin(),
            [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); }
        );
        if (normalized == "baseline" || normalized == "main" || normalized == "high") {
            return normalized;
        }
        return "baseline";
    }

    std::string OpenSoftVideoEncoder(
        SoftVideoEncoder *encoder,
        const std::string &outputPath,
        int width,
        int height,
        int frameRate,
        int bitrate,
        const std::string &profile,
        int iFrameInterval
    ) {
        if (encoder == nullptr) {
            return "ERROR: soft video encoder session is null.";
        }

        const AVCodec *codec = avcodec_find_encoder_by_name("libx264");
        if (codec == nullptr) {
            return "ERROR: FFmpeg libx264 encoder is not available in this build.";
        }

        encoder->outputPath = outputPath;
        encoder->width = std::max(width, 1);
        encoder->height = std::max(height, 1);
        encoder->frameRate = std::max(frameRate, 1);
        encoder->bitrate = std::max(bitrate, 1);
        encoder->iFrameInterval = std::max(iFrameInterval, 1);
        encoder->maxBFrames = 2;

        encoder->codecContext = avcodec_alloc_context3(codec);
        if (encoder->codecContext == nullptr) {
            return "ERROR: failed to allocate libx264 codec context.";
        }

        encoder->codecContext->codec_type = AVMEDIA_TYPE_VIDEO;
        encoder->codecContext->codec_id = AV_CODEC_ID_H264;
        encoder->codecContext->width = encoder->width;
        encoder->codecContext->height = encoder->height;
        encoder->codecContext->pix_fmt = AV_PIX_FMT_YUV420P;
        encoder->codecContext->bit_rate = encoder->bitrate;
        encoder->codecContext->framerate = AVRational{encoder->frameRate, 1};
        encoder->codecContext->time_base = AVRational{1, encoder->frameRate};
        encoder->codecContext->gop_size = encoder->frameRate * encoder->iFrameInterval;
        encoder->codecContext->max_b_frames = encoder->maxBFrames;
        encoder->codecContext->thread_count = 1;

        av_opt_set(encoder->codecContext->priv_data, "preset", "veryfast", 0);
        av_opt_set(
            encoder->codecContext->priv_data,
            "x264-params",
            "repeat-headers=1:annexb=1:bframes=2:b-adapt=1:rc-lookahead=20",
            0
        );
        av_opt_set(
            encoder->codecContext->priv_data,
            "profile",
            NormalizeX264Profile(profile).c_str(),
            0
        );

        __android_log_print(
            ANDROID_LOG_DEBUG,
            kNativeLogTag,
            "open soft video encoder codec=libx264 output=%s size=%dx%d frameRate=%d "
            "bitrate=%d gop=%d iFrameInterval=%d maxBFrames=%d profile=%s "
            "pixFmt=%d timeBase=%d/%d x264Params=%s",
            encoder->outputPath.c_str(),
            encoder->width,
            encoder->height,
            encoder->frameRate,
            encoder->bitrate,
            encoder->codecContext->gop_size,
            encoder->iFrameInterval,
            encoder->codecContext->max_b_frames,
            NormalizeX264Profile(profile).c_str(),
            encoder->codecContext->pix_fmt,
            encoder->codecContext->time_base.num,
            encoder->codecContext->time_base.den,
            "repeat-headers=1:annexb=1:bframes=2:b-adapt=1:rc-lookahead=20"
        );

        int result = avcodec_open2(encoder->codecContext, codec, nullptr);
        if (result < 0) {
            ReleaseSoftVideoEncoderResources(encoder, true);
            return "ERROR: failed to open libx264 encoder: " + AvErrorToString(result);
        }

        encoder->outputFile = std::fopen(outputPath.c_str(), "wb");
        if (encoder->outputFile == nullptr) {
            ReleaseSoftVideoEncoderResources(encoder, true);
            return "ERROR: failed to open H.264 output file.";
        }

        encoder->frameCount = 0;
        encoder->packetCount = 0;
        encoder->lastFramePts = AV_NOPTS_VALUE;
        encoder->lastPacketPts = AV_NOPTS_VALUE;
        return "OK: FFmpeg libx264 soft video encoder started with B-frames=2.";
    }

    int WriteSoftVideoFrame(
        SoftVideoEncoder *encoder,
        const uint8_t *data,
        int size,
        int width,
        int height,
        int64_t ptsUs
    ) {
        if (encoder == nullptr || encoder->codecContext == nullptr || encoder->outputFile == nullptr ||
            data == nullptr || size <= 0) {
            return AVERROR(EINVAL);
        }
        if (width != encoder->width || height != encoder->height) {
            return AVERROR(EINVAL);
        }

        const int yPlaneSize = width * height;
        const int uvPlaneSize = yPlaneSize / 4;
        const int expectedSize = yPlaneSize + uvPlaneSize * 2;
        if (size < expectedSize) {
            return AVERROR(EINVAL);
        }

        AVFrame *frame = av_frame_alloc();
        if (frame == nullptr) {
            return AVERROR(ENOMEM);
        }

        frame->format = encoder->codecContext->pix_fmt;
        frame->width = encoder->width;
        frame->height = encoder->height;

        int result = av_frame_get_buffer(frame, 32);
        if (result < 0) {
            av_frame_free(&frame);
            return result;
        }

        result = av_frame_make_writable(frame);
        if (result < 0) {
            av_frame_free(&frame);
            return result;
        }

        const uint8_t *ySource = data;
        const uint8_t *uSource = data + yPlaneSize;
        const uint8_t *vSource = data + yPlaneSize + uvPlaneSize;

        for (int row = 0; row < height; ++row) {
            std::memcpy(
                frame->data[0] + row * frame->linesize[0],
                ySource + row * width,
                static_cast<size_t>(width)
            );
        }
        for (int row = 0; row < height / 2; ++row) {
            std::memcpy(
                frame->data[1] + row * frame->linesize[1],
                uSource + row * (width / 2),
                static_cast<size_t>(width / 2)
            );
            std::memcpy(
                frame->data[2] + row * frame->linesize[2],
                vSource + row * (width / 2),
                static_cast<size_t>(width / 2)
            );
        }

        const int64_t previousFramePts = encoder->lastFramePts;
        int64_t nextPts = ptsUs > 0
                ? av_rescale_q(ptsUs, AVRational{1, 1000000}, encoder->codecContext->time_base)
                : encoder->frameCount;
        if (encoder->lastFramePts != AV_NOPTS_VALUE && nextPts <= encoder->lastFramePts) {
            nextPts = encoder->lastFramePts + 1;
        }
        frame->pts = nextPts;
        encoder->lastFramePts = nextPts;

        __android_log_print(
            ANDROID_LOG_DEBUG,
            kNativeLogTag,
            "soft video frame submit index=%d inputPtsUs=%lld codecPts=%lld deltaPts=%lld "
            "timeBase=%d/%d size=%dx%d",
            encoder->frameCount,
            static_cast<long long>(ptsUs),
            static_cast<long long>(frame->pts),
            static_cast<long long>(
                previousFramePts == AV_NOPTS_VALUE ? AV_NOPTS_VALUE : frame->pts - previousFramePts
            ),
            encoder->codecContext->time_base.num,
            encoder->codecContext->time_base.den,
            encoder->width,
            encoder->height
        );

        result = avcodec_send_frame(encoder->codecContext, frame);
        av_frame_free(&frame);
        if (result < 0) {
            return result;
        }

        result = ReceiveSoftVideoPackets(encoder);
        if (result < 0) {
            return result;
        }

        encoder->frameCount += 1;
        return result;
    }

    std::string CloseSoftVideoEncoder(std::unique_ptr<SoftVideoEncoder> &encoder) {
        if (encoder == nullptr) {
            return "FFmpeg libx264 soft video encoder was not running.";
        }

        int result = 0;
        if (encoder->codecContext != nullptr) {
            result = avcodec_send_frame(encoder->codecContext, nullptr);
            if (result < 0) {
                std::string message =
                    "ERROR: failed to signal libx264 encoder end of stream: " + AvErrorToString(result);
                ReleaseSoftVideoEncoderResources(encoder.get(), true);
                encoder.reset();
                return message;
            }

            result = ReceiveSoftVideoPackets(encoder.get());
            if (result < 0) {
                std::string message =
                    "ERROR: failed to drain final libx264 packets: " + AvErrorToString(result);
                ReleaseSoftVideoEncoderResources(encoder.get(), true);
                encoder.reset();
                return message;
            }
        }

        if (encoder->outputFile != nullptr) {
            std::fflush(encoder->outputFile);
        }

        std::ostringstream oss;
        oss << "FFmpeg libx264 soft video encode completed.\n"
            << "frames: " << encoder->frameCount << '\n'
            << "packets: " << encoder->packetCount << '\n'
            << "output: " << encoder->outputPath;

        ReleaseSoftVideoEncoderResources(encoder.get(), false);
        encoder.reset();
        return oss.str();
    }

    int ReceiveSoftAacPackets(SoftAacEncoder *encoder) {
        if (encoder == nullptr || encoder->codecContext == nullptr || encoder->outputContext == nullptr) {
            return AVERROR(EINVAL);
        }

        int emittedPackets = 0;
        AVPacket *packet = av_packet_alloc();
        if (packet == nullptr) {
            return AVERROR(ENOMEM);
        }

        while (true) {
            int result = avcodec_receive_packet(encoder->codecContext, packet);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
                av_packet_free(&packet);
                return emittedPackets;
            }
            if (result < 0) {
                av_packet_free(&packet);
                return result;
            }

            __android_log_print(
                ANDROID_LOG_DEBUG,
                kNativeLogTag,
                "soft AAC packet raw index=%d pts=%lld dts=%lld duration=%lld size=%d flags=%d(%s) "
                "codecTimeBase=%d/%d ptsSec=%.6f durationSec=%.6f",
                encoder->packetCount + emittedPackets,
                static_cast<long long>(packet->pts),
                static_cast<long long>(packet->dts),
                static_cast<long long>(packet->duration),
                packet->size,
                packet->flags,
                PacketFlagsToString(packet->flags).c_str(),
                encoder->codecContext->time_base.num,
                encoder->codecContext->time_base.den,
                PtsToSeconds(packet->pts, encoder->codecContext->time_base),
                PtsToSeconds(packet->duration, encoder->codecContext->time_base)
            );

            av_packet_rescale_ts(packet, encoder->codecContext->time_base, encoder->audioStream->time_base);
            packet->stream_index = encoder->audioStream->index;
            packet->pos = -1;

            __android_log_print(
                ANDROID_LOG_DEBUG,
                kNativeLogTag,
                "soft AAC packet mux index=%d pts=%lld dts=%lld duration=%lld size=%d streamIndex=%d "
                "streamTimeBase=%d/%d ptsSec=%.6f durationSec=%.6f",
                encoder->packetCount + emittedPackets,
                static_cast<long long>(packet->pts),
                static_cast<long long>(packet->dts),
                static_cast<long long>(packet->duration),
                packet->size,
                packet->stream_index,
                encoder->audioStream->time_base.num,
                encoder->audioStream->time_base.den,
                PtsToSeconds(packet->pts, encoder->audioStream->time_base),
                PtsToSeconds(packet->duration, encoder->audioStream->time_base)
            );

            result = av_interleaved_write_frame(encoder->outputContext, packet);
            av_packet_unref(packet);
            if (result < 0) {
                av_packet_free(&packet);
                return result;
            }

            encoder->packetCount += 1;
            emittedPackets += 1;
        }
    }

    int SendSoftAacFrame(SoftAacEncoder *encoder, AVFrame *frame) {
        if (encoder == nullptr || encoder->codecContext == nullptr) {
            return AVERROR(EINVAL);
        }
        int result = avcodec_send_frame(encoder->codecContext, frame);
        if (result < 0) {
            return result;
        }
        return ReceiveSoftAacPackets(encoder);
    }

    int EncodeSoftAacFromFifo(SoftAacEncoder *encoder, bool flushPartialFrame) {
        if (encoder == nullptr || encoder->codecContext == nullptr || encoder->audioFifo == nullptr) {
            return AVERROR(EINVAL);
        }

        int emittedPackets = 0;
        const int frameSize = encoder->codecContext->frame_size;
        if (frameSize <= 0) {
            return AVERROR(EINVAL);
        }

        while (av_audio_fifo_size(encoder->audioFifo) >= frameSize ||
            (flushPartialFrame && av_audio_fifo_size(encoder->audioFifo) > 0)) {
            const int availableSamples = av_audio_fifo_size(encoder->audioFifo);
            const int samplesToRead = flushPartialFrame ? std::min(availableSamples, frameSize) : frameSize;

            AVFrame *frame = av_frame_alloc();
            if (frame == nullptr) {
                return AVERROR(ENOMEM);
            }
            frame->nb_samples = frameSize;
            frame->format = encoder->codecContext->sample_fmt;
            frame->sample_rate = encoder->codecContext->sample_rate;
            int result = av_channel_layout_copy(&frame->ch_layout, &encoder->codecContext->ch_layout);
            if (result < 0) {
                av_frame_free(&frame);
                return result;
            }

            result = av_frame_get_buffer(frame, 0);
            if (result < 0) {
                av_frame_free(&frame);
                return result;
            }

            result = av_frame_make_writable(frame);
            if (result < 0) {
                av_frame_free(&frame);
                return result;
            }

            if (samplesToRead < frameSize) {
                av_samples_set_silence(
                    frame->data,
                    0,
                    frameSize,
                    encoder->codecContext->ch_layout.nb_channels,
                    encoder->codecContext->sample_fmt
                );
            }

            result = av_audio_fifo_read(encoder->audioFifo, reinterpret_cast<void **>(frame->data), samplesToRead);
            if (result < samplesToRead) {
                av_frame_free(&frame);
                return AVERROR(EIO);
            }

            frame->pts = encoder->nextPts;
            encoder->nextPts += frameSize;

            result = SendSoftAacFrame(encoder, frame);
            av_frame_free(&frame);
            if (result < 0) {
                return result;
            }
            emittedPackets += result;

            if (!flushPartialFrame && av_audio_fifo_size(encoder->audioFifo) < frameSize) {
                break;
            }
        }

        return emittedPackets;
    }

    std::string OpenSoftAacEncoder(
        SoftAacEncoder *encoder,
        const std::string &outputPath,
        int sampleRate,
        int channelCount,
        int bitrate,
        int profile
    ) {
        if (encoder == nullptr) {
            return "ERROR: soft AAC encoder session is null.";
        }

        const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (codec == nullptr) {
            return "ERROR: FFmpeg AAC encoder is not available in this build.";
        }

        encoder->outputPath = outputPath;
        encoder->inputSampleRate = std::max(sampleRate, 1);
        encoder->inputChannelCount = std::max(channelCount, 1);
        encoder->bitrate = std::max(bitrate, 1);

        av_channel_layout_default(&encoder->inputChannelLayout, encoder->inputChannelCount);

        int result = avformat_alloc_output_context2(
            &encoder->outputContext,
            nullptr,
            "adts",
            outputPath.c_str()
        );
        if (result < 0 || encoder->outputContext == nullptr) {
            ReleaseSoftAacEncoderResources(encoder, true);
            return "ERROR: failed to allocate ADTS output context: " +
                AvErrorToString(result < 0 ? result : AVERROR_UNKNOWN);
        }

        encoder->audioStream = avformat_new_stream(encoder->outputContext, nullptr);
        if (encoder->audioStream == nullptr) {
            ReleaseSoftAacEncoderResources(encoder, true);
            return "ERROR: failed to create AAC output stream.";
        }

        encoder->codecContext = avcodec_alloc_context3(codec);
        if (encoder->codecContext == nullptr) {
            ReleaseSoftAacEncoderResources(encoder, true);
            return "ERROR: failed to allocate AAC codec context.";
        }

        encoder->codecContext->codec_type = AVMEDIA_TYPE_AUDIO;
        encoder->codecContext->codec_id = AV_CODEC_ID_AAC;
        encoder->codecContext->bit_rate = encoder->bitrate;
        encoder->codecContext->profile = profile;
        encoder->codecContext->sample_rate = encoder->inputSampleRate;
        encoder->codecContext->time_base = AVRational{1, encoder->inputSampleRate};
        result = av_channel_layout_copy(&encoder->codecContext->ch_layout, &encoder->inputChannelLayout);
        if (result < 0) {
            ReleaseSoftAacEncoderResources(encoder, true);
            return "ERROR: failed to copy AAC channel layout: " + AvErrorToString(result);
        }
        encoder->codecContext->sample_fmt =
            codec->sample_fmts != nullptr ? codec->sample_fmts[0] : AV_SAMPLE_FMT_FLTP;

        result = avcodec_open2(encoder->codecContext, codec, nullptr);
        if (result < 0) {
            ReleaseSoftAacEncoderResources(encoder, true);
            return "ERROR: failed to open AAC encoder: " + AvErrorToString(result);
        }

        encoder->audioStream->time_base = encoder->codecContext->time_base;
        result = avcodec_parameters_from_context(encoder->audioStream->codecpar, encoder->codecContext);
        if (result < 0) {
            ReleaseSoftAacEncoderResources(encoder, true);
            return "ERROR: failed to copy AAC codec parameters: " + AvErrorToString(result);
        }

        result = swr_alloc_set_opts2(
            &encoder->swrContext,
            &encoder->codecContext->ch_layout,
            encoder->codecContext->sample_fmt,
            encoder->codecContext->sample_rate,
            &encoder->inputChannelLayout,
            AV_SAMPLE_FMT_S16,
            encoder->inputSampleRate,
            0,
            nullptr
        );
        if (result < 0 || encoder->swrContext == nullptr) {
            ReleaseSoftAacEncoderResources(encoder, true);
            return "ERROR: failed to configure AAC resampler: " +
                AvErrorToString(result < 0 ? result : AVERROR_UNKNOWN);
        }

        result = swr_init(encoder->swrContext);
        if (result < 0) {
            ReleaseSoftAacEncoderResources(encoder, true);
            return "ERROR: failed to initialize AAC resampler: " + AvErrorToString(result);
        }

        encoder->audioFifo = av_audio_fifo_alloc(
            encoder->codecContext->sample_fmt,
            encoder->codecContext->ch_layout.nb_channels,
            std::max(encoder->codecContext->frame_size * 4, 4096)
        );
        if (encoder->audioFifo == nullptr) {
            ReleaseSoftAacEncoderResources(encoder, true);
            return "ERROR: failed to allocate AAC audio fifo.";
        }

        if (!(encoder->outputContext->oformat->flags & AVFMT_NOFILE)) {
            result = avio_open(&encoder->outputContext->pb, outputPath.c_str(), AVIO_FLAG_WRITE);
            if (result < 0) {
                ReleaseSoftAacEncoderResources(encoder, true);
                return "ERROR: failed to open AAC output file: " + AvErrorToString(result);
            }
        }

        result = avformat_write_header(encoder->outputContext, nullptr);
        if (result < 0) {
            ReleaseSoftAacEncoderResources(encoder, true);
            return "ERROR: failed to write AAC header: " + AvErrorToString(result);
        }

        encoder->headerWritten = true;
        encoder->packetCount = 0;
        encoder->nextPts = 0;
        return "OK: FFmpeg soft AAC encoder started.";
    }

    int WriteSoftAacPcm(
        SoftAacEncoder *encoder,
        const uint8_t *data,
        int size
    ) {
        if (encoder == nullptr || encoder->codecContext == nullptr || encoder->swrContext == nullptr ||
            encoder->audioFifo == nullptr || size <= 0 || data == nullptr) {
            return AVERROR(EINVAL);
        }

        const int inputBytesPerSample = av_get_bytes_per_sample(AV_SAMPLE_FMT_S16);
        const int inputFrameBytes = inputBytesPerSample * std::max(encoder->inputChannelCount, 1);
        if (inputFrameBytes <= 0) {
            return AVERROR(EINVAL);
        }

        const int alignedSize = size - (size % inputFrameBytes);
        if (alignedSize <= 0) {
            return 0;
        }

        const int inputSamples = alignedSize / inputFrameBytes;
        const uint8_t *inputData[1] = {data};
        const int maxOutputSamples = av_rescale_rnd(
            swr_get_delay(encoder->swrContext, encoder->inputSampleRate) + inputSamples,
            encoder->codecContext->sample_rate,
            encoder->inputSampleRate,
            AV_ROUND_UP
        );

        uint8_t **convertedData = nullptr;
        int result = av_samples_alloc_array_and_samples(
            &convertedData,
            nullptr,
            encoder->codecContext->ch_layout.nb_channels,
            maxOutputSamples,
            encoder->codecContext->sample_fmt,
            0
        );
        if (result < 0) {
            return result;
        }

        const int convertedSamples = swr_convert(
            encoder->swrContext,
            convertedData,
            maxOutputSamples,
            inputData,
            inputSamples
        );
        if (convertedSamples < 0) {
            if (convertedData != nullptr) {
                av_freep(&convertedData[0]);
            }
            av_freep(&convertedData);
            return convertedSamples;
        }

        result = av_audio_fifo_realloc(
            encoder->audioFifo,
            av_audio_fifo_size(encoder->audioFifo) + convertedSamples
        );
        if (result < 0) {
            if (convertedData != nullptr) {
                av_freep(&convertedData[0]);
            }
            av_freep(&convertedData);
            return result;
        }

        result = av_audio_fifo_write(
            encoder->audioFifo,
            reinterpret_cast<void **>(convertedData),
            convertedSamples
        );
        if (convertedData != nullptr) {
            av_freep(&convertedData[0]);
        }
        av_freep(&convertedData);
        if (result < convertedSamples) {
            return AVERROR(EIO);
        }

        return EncodeSoftAacFromFifo(encoder, false);
    }

    std::string CloseSoftAacEncoder(std::unique_ptr<SoftAacEncoder> &encoder) {
        if (encoder == nullptr) {
            return "FFmpeg soft AAC encoder was not running.";
        }

        int result = 0;
        if (encoder->codecContext != nullptr && encoder->audioFifo != nullptr) {
            result = EncodeSoftAacFromFifo(encoder.get(), true);
            if (result < 0) {
                std::string message = "ERROR: failed to flush remaining AAC samples: " + AvErrorToString(result);
                ReleaseSoftAacEncoderResources(encoder.get(), true);
                encoder.reset();
                return message;
            }

            result = avcodec_send_frame(encoder->codecContext, nullptr);
            if (result < 0) {
                std::string message = "ERROR: failed to signal AAC encoder end of stream: " + AvErrorToString(result);
                ReleaseSoftAacEncoderResources(encoder.get(), true);
                encoder.reset();
                return message;
            }

            result = ReceiveSoftAacPackets(encoder.get());
            if (result < 0) {
                std::string message = "ERROR: failed to drain final AAC packets: " + AvErrorToString(result);
                ReleaseSoftAacEncoderResources(encoder.get(), true);
                encoder.reset();
                return message;
            }
        }

        if (encoder->headerWritten && encoder->outputContext != nullptr) {
            result = av_write_trailer(encoder->outputContext);
            if (result < 0) {
                std::string message = "ERROR: failed to finalize AAC output file: " + AvErrorToString(result);
                ReleaseSoftAacEncoderResources(encoder.get(), true);
                encoder.reset();
                return message;
            }
        }

        std::ostringstream oss;
        oss << "FFmpeg soft AAC encode completed.\n"
            << "packets: " << encoder->packetCount << '\n'
            << "output: " << encoder->outputPath;

        ReleaseSoftAacEncoderResources(encoder.get(), false);
        encoder.reset();
        return oss.str();
    }

    std::string OpenLiveFlvMuxer(
        LiveFlvMuxer *muxer,
        const std::string &outputPath,
        int width,
        int height,
        int frameRate,
        int videoBitrate,
        const std::vector<uint8_t> &videoCsd0,
        const std::vector<uint8_t> &videoCsd1,
        int sampleRate,
        int channelCount,
        int audioBitrate,
        const std::vector<uint8_t> &audioSpecificConfig
    ) {
        if (videoCsd0.empty()) {
            return "ERROR: missing H.264 csd-0 (SPS) data.";
        }
        if (audioSpecificConfig.empty()) {
            return "ERROR: missing AAC audio specific config data.";
        }

        muxer->outputPath = outputPath;
        muxer->frameRate = std::max(frameRate, 1);
        muxer->sampleRate = std::max(sampleRate, 1);

        int result = avformat_alloc_output_context2(
            &muxer->outputContext,
            nullptr,
            "flv",
            outputPath.c_str()
        );
        if (result < 0 || muxer->outputContext == nullptr) {
            return "ERROR: failed to allocate live FLV output context: " +
                AvErrorToString(result < 0 ? result : AVERROR_UNKNOWN);
        }

        muxer->videoStream = avformat_new_stream(muxer->outputContext, nullptr);
        muxer->audioStream = avformat_new_stream(muxer->outputContext, nullptr);
        if (muxer->videoStream == nullptr || muxer->audioStream == nullptr) {
            ReleaseLiveFlvMuxerResources(muxer, true);
            return "ERROR: failed to create live FLV streams.";
        }

        muxer->videoStream->time_base = AVRational{1, AV_TIME_BASE};
        muxer->audioStream->time_base = AVRational{1, AV_TIME_BASE};

        AVCodecParameters *videoParams = muxer->videoStream->codecpar;
        videoParams->codec_type = AVMEDIA_TYPE_VIDEO;
        videoParams->codec_id = AV_CODEC_ID_H264;
        videoParams->width = width;
        videoParams->height = height;
        videoParams->bit_rate = videoBitrate;
        videoParams->codec_tag = 0;

        std::vector<uint8_t> videoExtradata;
        videoExtradata.reserve(videoCsd0.size() + videoCsd1.size());
        videoExtradata.insert(videoExtradata.end(), videoCsd0.begin(), videoCsd0.end());
        videoExtradata.insert(videoExtradata.end(), videoCsd1.begin(), videoCsd1.end());
        SetCodecExtradata(videoParams, videoExtradata);

        AVCodecParameters *audioParams = muxer->audioStream->codecpar;
        audioParams->codec_type = AVMEDIA_TYPE_AUDIO;
        audioParams->codec_id = AV_CODEC_ID_AAC;
        audioParams->sample_rate = sampleRate;
        audioParams->bit_rate = audioBitrate;
        audioParams->codec_tag = 0;
        av_channel_layout_default(&audioParams->ch_layout, channelCount);
        SetCodecExtradata(audioParams, audioSpecificConfig);

        if (!(muxer->outputContext->oformat->flags & AVFMT_NOFILE)) {
            result = avio_open(&muxer->outputContext->pb, outputPath.c_str(), AVIO_FLAG_WRITE);
            if (result < 0) {
                ReleaseLiveFlvMuxerResources(muxer, true);
                return "ERROR: failed to open live FLV output file: " + AvErrorToString(result);
            }
        }

        result = avformat_write_header(muxer->outputContext, nullptr);
        if (result < 0) {
            ReleaseLiveFlvMuxerResources(muxer, true);
            return "ERROR: failed to write live FLV header: " + AvErrorToString(result);
        }

        muxer->headerWritten = true;
        return "OK: live FLV muxer started.";
    }

    int WriteLivePacket(
        LiveFlvMuxer *muxer,
        const uint8_t *data,
        int size,
        int64_t ptsUs,
        int flags,
        bool isVideo
    ) {
        if (muxer == nullptr || muxer->outputContext == nullptr || size <= 0 || data == nullptr) {
            return AVERROR(EINVAL);
        }

        AVStream *stream = isVideo ? muxer->videoStream : muxer->audioStream;
        AVRational inputTimeBase{1, AV_TIME_BASE};
        int64_t durationUs =
            isVideo
                ? (AV_TIME_BASE / std::max(muxer->frameRate, 1))
                : av_rescale_q(1024, AVRational{1, muxer->sampleRate}, inputTimeBase);

        AVPacket packet;
        av_init_packet(&packet);
        int result = av_new_packet(&packet, size);
        if (result < 0) {
            return result;
        }

        std::memcpy(packet.data, data, static_cast<size_t>(size));
        packet.stream_index = stream->index;
        packet.pts = av_rescale_q(ptsUs, inputTimeBase, stream->time_base);
        packet.dts = packet.pts;
        packet.duration = av_rescale_q(durationUs, inputTimeBase, stream->time_base);
        packet.pos = -1;
        if (flags & 1) {
            packet.flags |= AV_PKT_FLAG_KEY;
        }

        result = av_interleaved_write_frame(muxer->outputContext, &packet);
        av_packet_unref(&packet);
        if (result >= 0) {
            if (isVideo) {
                muxer->videoPacketCount += 1;
            } else {
                muxer->audioPacketCount += 1;
            }
        }
        return result;
    }

    std::string CloseLiveFlvMuxer(std::unique_ptr<LiveFlvMuxer> &muxer) {
        if (muxer == nullptr) {
            return "Live FLV muxer was not running.";
        }

        int result = 0;
        if (muxer->headerWritten && muxer->outputContext != nullptr) {
            result = av_write_trailer(muxer->outputContext);
        }

        std::ostringstream oss;
        if (result < 0) {
            oss << "ERROR: failed to finalize live FLV file: " << AvErrorToString(result);
            ReleaseLiveFlvMuxerResources(muxer.get(), true);
            muxer.reset();
            return oss.str();
        }

        oss << "Live FLV mux completed.\n"
            << "video packets: " << muxer->videoPacketCount << '\n'
            << "audio packets: " << muxer->audioPacketCount << '\n'
            << "output: " << muxer->outputPath;

        ReleaseLiveFlvMuxerResources(muxer.get(), false);
        muxer.reset();
        return oss.str();
    }

}  // namespace

extern "C"
JNIEXPORT jlong JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_makeNativeInstance(JNIEnv *env, jobject obj,
                                                                         jobject instance) {
    auto *holder = new InstanceHolder();
    return reinterpret_cast<jlong>(holder);
}



extern "C"
JNIEXPORT jstring JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_getInfo(JNIEnv *env, jobject obj,jlong nativeHandle) {
    std::string info = BuildFFmpegInfo();
    return env->NewStringUTF(info.c_str());
}

extern "C"
JNIEXPORT jstring JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_analyzeH264Stream(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle,
    jstring filePath
) {
    if (filePath == nullptr) {
        return env->NewStringUTF("ERROR: file path is null.");
    }

    const char *filePathChars = env->GetStringUTFChars(filePath, nullptr);
    std::string result = AnalyzeH264Stream(filePathChars);
    env->ReleaseStringUTFChars(filePath, filePathChars);
    return env->NewStringUTF(result.c_str());
}

extern "C"
JNIEXPORT jstring JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_probeHlsVideo(
    JNIEnv *env,
    jclass,
    jstring url,
    jlong targetPixelCount
) {
    if (url == nullptr) {
        return env->NewStringUTF("ERROR: HLS URL is null.");
    }
    const char *urlChars = env->GetStringUTFChars(url, nullptr);
    if (urlChars == nullptr) {
        return nullptr;
    }
    std::string report = ProbeHlsVideo(urlChars, targetPixelCount);
    env->ReleaseStringUTFChars(url, urlChars);
    return env->NewStringUTF(report.c_str());
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_lovelymaple_codec_video_HlsVideoDemuxer_nativeCreate(JNIEnv *, jobject) {
    return reinterpret_cast<jlong>(new HlsVideoDemuxer());
}

extern "C" JNIEXPORT jobject JNICALL
Java_com_lovelymaple_codec_video_HlsVideoDemuxer_nativeOpen(
    JNIEnv *env, jobject, jlong handle, jstring url, jlong targetPixelCount,
    jboolean observeSegments, jboolean includeAudio
) {
    auto &session = *reinterpret_cast<HlsVideoDemuxer *>(handle);
    session.deadlineUs = av_gettime_relative() + 30000000;
    session.input = avformat_alloc_context();
    session.packet = av_packet_alloc();
    if (session.input == nullptr || session.packet == nullptr) {
        ThrowDemuxError(env, "allocate demuxer", AVERROR(ENOMEM));
        return nullptr;
    }
    session.input->opaque = &session;
    session.input->interrupt_callback = {HlsVideoDemuxer::Interrupt, &session};
    if (observeSegments) {
        session.openIo = session.input->io_open;
        session.closeIo = session.input->io_close2;
        session.input->io_open = HlsVideoDemuxer::OpenIo;
        session.input->io_close2 = HlsVideoDemuxer::CloseIo;
    }

    const char *urlChars = env->GetStringUTFChars(url, nullptr);
    if (urlChars == nullptr) return nullptr;
    AVDictionary *options = nullptr;
    av_dict_set(&options, "rw_timeout", "12000000", 0);
    if (observeSegments) {
        // Let the diagnostic observe each segment open in read order.
        av_dict_set(&options, "http_persistent", "0", 0);
        av_dict_set(&options, "http_multiple", "0", 0);
    }
    int result = avformat_open_input(&session.input, urlChars, nullptr, &options);
    av_dict_free(&options);
    env->ReleaseStringUTFChars(url, urlChars);
    if (result < 0) {
        ThrowDemuxError(env, "avformat_open_input", result);
        return nullptr;
    }
    result = avformat_find_stream_info(session.input, nullptr);
    if (result < 0) {
        ThrowDemuxError(env, "avformat_find_stream_info", result);
        return nullptr;
    }
    const int videoIndex = SelectHlsVideoStream(session.input, targetPixelCount);
    if (videoIndex < 0) {
        ThrowDemuxError(env, "find video stream", videoIndex);
        return nullptr;
    }
    session.track = session.input->streams[videoIndex];
    if (session.input->start_time != AV_NOPTS_VALUE) {
        session.startUs = session.input->start_time;
    } else if (session.track->start_time != AV_NOPTS_VALUE) {
        session.startUs = av_rescale_q(session.track->start_time, session.track->time_base, AV_TIME_BASE_Q);
    }
    if (includeAudio) {
        const int audioIndex = av_find_best_stream(session.input, AVMEDIA_TYPE_AUDIO, -1, videoIndex, nullptr, 0);
        if (audioIndex >= 0) session.audioTrack = session.input->streams[audioIndex];
    }
    for (unsigned int index = 0; index < session.input->nb_streams; ++index) {
        if (session.input->streams[index] != session.track && session.input->streams[index] != session.audioTrack) {
            session.input->streams[index]->discard = AVDISCARD_ALL;
        }
    }

    jobject audio = nullptr;
    if (session.audioTrack != nullptr) {
        const AVCodecParameters *parameters = session.audioTrack->codecpar;
        jclass audioClass = env->FindClass("com/lovelymaple/codec/video/HlsAudioTrack");
        if (audioClass == nullptr) return nullptr;
        jmethodID audioCtor = env->GetMethodID(audioClass, "<init>", "(Ljava/lang/String;II[B)V");
        if (audioCtor == nullptr) return nullptr;
        jstring audioCodec = env->NewStringUTF(avcodec_get_name(parameters->codec_id));
        if (audioCodec == nullptr) return nullptr;
        jbyteArray audioConfig = CopyToJava(env, parameters->extradata, parameters->extradata_size);
        if (audioConfig == nullptr) return nullptr;
        audio = env->NewObject(audioClass, audioCtor, audioCodec, parameters->sample_rate,
                               parameters->ch_layout.nb_channels, audioConfig);
        if (audio == nullptr) return nullptr;
    }

    const AVCodecParameters *codec = session.track->codecpar;
    jbyteArray config = CopyVideoConfig(env, codec);
    if (config == nullptr) return nullptr;
    jclass trackClass = env->FindClass("com/lovelymaple/codec/video/HlsVideoTrack");
    if (trackClass == nullptr) return nullptr;
    jmethodID constructor = env->GetMethodID(
        trackClass, "<init>",
        "(Ljava/lang/String;II[BLcom/lovelymaple/codec/video/HlsAudioTrack;JLcom/lovelymaple/codec/video/MediaInfo;)V");
    if (constructor == nullptr) return nullptr;
    jstring codecName = env->NewStringUTF(avcodec_get_name(codec->codec_id));
    if (codecName == nullptr) return nullptr;
    jobject mediaInfo = CopyHlsMediaInfo(env, session, url);
    if (mediaInfo == nullptr) return nullptr;
    return env->NewObject(trackClass, constructor, codecName, codec->width, codec->height, config, audio,
                          static_cast<jlong>(session.startUs), mediaInfo);
}

extern "C" JNIEXPORT jobject JNICALL
Java_com_lovelymaple_codec_video_HlsVideoDemuxer_nativeReadSample(
    JNIEnv *env, jobject, jlong handle
) {
    auto &session = *reinterpret_cast<HlsVideoDemuxer *>(handle);
    session.deadlineUs = av_gettime_relative() + 15000000;
    AVPacket *packet = session.packet;
    while (!HlsVideoDemuxer::Interrupt(&session)) {
        const int result = av_read_frame(session.input, packet);
        if (result < 0) {
            if (result != AVERROR_EOF && !session.cancelled.load()) {
                ThrowDemuxError(env, "av_read_frame", result);
            }
            return nullptr;
        }
        const bool isAudio = session.audioTrack != nullptr && packet->stream_index == session.audioTrack->index;
        if ((isAudio || packet->stream_index == session.track->index) && packet->size > 0) {
            break;
        }
        av_packet_unref(packet);
    }
    if (packet->size <= 0) {
        if (!session.cancelled.load()) ThrowDemuxError(env, "av_read_frame", AVERROR(ETIMEDOUT));
        return nullptr;
    }

    const AVStream *stream = session.input->streams[packet->stream_index];
    auto toMicroseconds = [&](int64_t timestamp) -> jlong {
        return timestamp == AV_NOPTS_VALUE ? AV_NOPTS_VALUE :
            av_rescale_q(timestamp, stream->time_base, AV_TIME_BASE_Q);
    };
    const jlong ptsUs = toMicroseconds(packet->pts);
    const jlong dtsUs = toMicroseconds(packet->dts);
    const jboolean key = (packet->flags & AV_PKT_FLAG_KEY) != 0;
    const jlong position = packet->pos;
    jbyteArray data = CopyToJava(env, packet->data, packet->size);
    av_packet_unref(packet);
    if (data == nullptr) return nullptr;
    jclass sampleClass = env->FindClass("com/lovelymaple/codec/video/HlsSample");
    if (sampleClass == nullptr) return nullptr;
    jmethodID constructor = env->GetMethodID(sampleClass, "<init>", "([BJJZJIJZ)V");
    if (constructor == nullptr) return nullptr;
    return env->NewObject(sampleClass, constructor, data, ptsUs, dtsUs, key, position,
                          session.segmentsOpened, static_cast<jlong>(session.firstSegmentEnd),
                          static_cast<jboolean>(stream == session.audioTrack));
}

extern "C" JNIEXPORT void JNICALL
Java_com_lovelymaple_codec_video_HlsVideoDemuxer_nativeSeek(
    JNIEnv *env, jobject, jlong handle, jlong positionUs
) {
    auto &session = *reinterpret_cast<HlsVideoDemuxer *>(handle);
    session.deadlineUs = av_gettime_relative() + 15000000;
    const int64_t timestamp = av_rescale_q(session.startUs + positionUs, AV_TIME_BASE_Q,
                                          session.track->time_base);
    const int result = av_seek_frame(session.input, session.track->index, timestamp, AVSEEK_FLAG_BACKWARD);
    if (result < 0) ThrowDemuxError(env, "seek HLS", result);
}

extern "C" JNIEXPORT void JNICALL
Java_com_lovelymaple_codec_video_HlsVideoDemuxer_nativeCancel(JNIEnv *, jobject, jlong handle) {
    reinterpret_cast<HlsVideoDemuxer *>(handle)->cancelled.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_lovelymaple_codec_video_HlsVideoDemuxer_nativeClose(JNIEnv *, jobject, jlong handle) {
    delete reinterpret_cast<HlsVideoDemuxer *>(handle);
}

extern "C"
JNIEXPORT jstring JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_muxToFlv(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle,
    jstring videoPath,
    jstring audioPath,
    jstring outputPath
) {
    const char *videoPathChars = env->GetStringUTFChars(videoPath, nullptr);
    const char *audioPathChars = env->GetStringUTFChars(audioPath, nullptr);
    const char *outputPathChars = env->GetStringUTFChars(outputPath, nullptr);

    std::string result = MuxToFlv(videoPathChars, audioPathChars, outputPathChars);

    env->ReleaseStringUTFChars(videoPath, videoPathChars);
    env->ReleaseStringUTFChars(audioPath, audioPathChars);
    env->ReleaseStringUTFChars(outputPath, outputPathChars);

    return env->NewStringUTF(result.c_str());
}

extern "C"
JNIEXPORT jstring JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_openLiveFlvMuxer(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle,
    jstring outputPath,
    jint width,
    jint height,
    jint frameRate,
    jint videoBitrate,
    jbyteArray videoCsd0,
    jbyteArray videoCsd1,
    jint sampleRate,
    jint channelCount,
    jint audioBitrate,
    jbyteArray audioSpecificConfig
) {
    auto *holder = reinterpret_cast<InstanceHolder *>(nativeHandle);
    if (holder == nullptr) {
        return env->NewStringUTF("ERROR: native instance holder is null.");
    }

    const char *outputPathChars = env->GetStringUTFChars(outputPath, nullptr);
    std::vector<uint8_t> videoConfig0 = JByteArrayToVector(env, videoCsd0);
    std::vector<uint8_t> videoConfig1 = JByteArrayToVector(env, videoCsd1);
    std::vector<uint8_t> audioConfig = JByteArrayToVector(env, audioSpecificConfig);

    std::lock_guard<std::mutex> lock(holder->liveMuxerMutex);
    if (holder->liveMuxer != nullptr) {
        CloseLiveFlvMuxer(holder->liveMuxer);
    }
    holder->liveMuxer = std::make_unique<LiveFlvMuxer>();
    std::string result = OpenLiveFlvMuxer(
        holder->liveMuxer.get(),
        outputPathChars,
        width,
        height,
        frameRate,
        videoBitrate,
        videoConfig0,
        videoConfig1,
        sampleRate,
        channelCount,
        audioBitrate,
        audioConfig
    );
    if (result.rfind("OK:", 0) != 0) {
        holder->liveMuxer.reset();
    }

    env->ReleaseStringUTFChars(outputPath, outputPathChars);
    return env->NewStringUTF(result.c_str());
}

extern "C"
JNIEXPORT jint JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_writeLiveVideoPacket(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle,
    jbyteArray data,
    jlong ptsUs,
    jint flags
) {
    auto *holder = reinterpret_cast<InstanceHolder *>(nativeHandle);
    if (holder == nullptr) {
        return AVERROR(EINVAL);
    }

    std::vector<uint8_t> packetData = JByteArrayToVector(env, data);
    std::lock_guard<std::mutex> lock(holder->liveMuxerMutex);
    return WriteLivePacket(
        holder->liveMuxer.get(),
        packetData.data(),
        static_cast<int>(packetData.size()),
        ptsUs,
        flags,
        true
    );
}

extern "C"
JNIEXPORT jint JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_writeLiveAudioPacket(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle,
    jbyteArray data,
    jlong ptsUs,
    jint flags
) {
    auto *holder = reinterpret_cast<InstanceHolder *>(nativeHandle);
    if (holder == nullptr) {
        return AVERROR(EINVAL);
    }

    std::vector<uint8_t> packetData = JByteArrayToVector(env, data);
    std::lock_guard<std::mutex> lock(holder->liveMuxerMutex);
    return WriteLivePacket(
        holder->liveMuxer.get(),
        packetData.data(),
        static_cast<int>(packetData.size()),
        ptsUs,
        flags,
        false
    );
}

extern "C"
JNIEXPORT jstring JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_closeLiveFlvMuxer(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle
) {
    auto *holder = reinterpret_cast<InstanceHolder *>(nativeHandle);
    if (holder == nullptr) {
        return env->NewStringUTF("ERROR: native instance holder is null.");
    }

    std::lock_guard<std::mutex> lock(holder->liveMuxerMutex);
    std::string result = CloseLiveFlvMuxer(holder->liveMuxer);
    return env->NewStringUTF(result.c_str());
}

extern "C"
JNIEXPORT jstring JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_openSoftAacEncoder(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle,
    jstring outputPath,
    jint sampleRate,
    jint channelCount,
    jint bitrate,
    jint profile
) {
    auto *holder = reinterpret_cast<InstanceHolder *>(nativeHandle);
    if (holder == nullptr) {
        return env->NewStringUTF("ERROR: native instance holder is null.");
    }

    const char *outputPathChars = env->GetStringUTFChars(outputPath, nullptr);
    std::lock_guard<std::mutex> lock(holder->softAacEncoderMutex);
    if (holder->softAacEncoder != nullptr) {
        CloseSoftAacEncoder(holder->softAacEncoder);
    }
    holder->softAacEncoder = std::make_unique<SoftAacEncoder>();
    std::string result = OpenSoftAacEncoder(
        holder->softAacEncoder.get(),
        outputPathChars,
        sampleRate,
        channelCount,
        bitrate,
        profile
    );
    if (result.rfind("OK:", 0) != 0) {
        holder->softAacEncoder.reset();
    }

    env->ReleaseStringUTFChars(outputPath, outputPathChars);
    return env->NewStringUTF(result.c_str());
}

extern "C"
JNIEXPORT jstring JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_openSoftVideoEncoder(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle,
    jstring outputPath,
    jint width,
    jint height,
    jint frameRate,
    jint bitrate,
    jstring profile,
    jint iFrameInterval
) {
    auto *holder = reinterpret_cast<InstanceHolder *>(nativeHandle);
    if (holder == nullptr) {
        return env->NewStringUTF("ERROR: native instance holder is null.");
    }

    const char *outputPathChars = env->GetStringUTFChars(outputPath, nullptr);
    const char *profileChars = profile != nullptr ? env->GetStringUTFChars(profile, nullptr) : nullptr;

    std::lock_guard<std::mutex> lock(holder->softVideoEncoderMutex);
    if (holder->softVideoEncoder != nullptr) {
        CloseSoftVideoEncoder(holder->softVideoEncoder);
    }
    holder->softVideoEncoder = std::make_unique<SoftVideoEncoder>();
    std::string result = OpenSoftVideoEncoder(
        holder->softVideoEncoder.get(),
        outputPathChars,
        width,
        height,
        frameRate,
        bitrate,
        profileChars != nullptr ? profileChars : "baseline",
        iFrameInterval
    );
    if (result.rfind("OK:", 0) != 0) {
        holder->softVideoEncoder.reset();
    }

    if (profileChars != nullptr) {
        env->ReleaseStringUTFChars(profile, profileChars);
    }
    env->ReleaseStringUTFChars(outputPath, outputPathChars);
    return env->NewStringUTF(result.c_str());
}

extern "C"
JNIEXPORT jint JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_writeSoftVideoFrame(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle,
    jbyteArray i420Data,
    jint width,
    jint height,
    jlong ptsUs
) {
    auto *holder = reinterpret_cast<InstanceHolder *>(nativeHandle);
    if (holder == nullptr) {
        return AVERROR(EINVAL);
    }

    std::vector<uint8_t> frameBytes = JByteArrayToVector(env, i420Data);
    std::lock_guard<std::mutex> lock(holder->softVideoEncoderMutex);
    return WriteSoftVideoFrame(
        holder->softVideoEncoder.get(),
        frameBytes.data(),
        static_cast<int>(frameBytes.size()),
        width,
        height,
        ptsUs
    );
}

extern "C"
JNIEXPORT jstring JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_closeSoftVideoEncoder(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle
) {
    auto *holder = reinterpret_cast<InstanceHolder *>(nativeHandle);
    if (holder == nullptr) {
        return env->NewStringUTF("ERROR: native instance holder is null.");
    }

    std::lock_guard<std::mutex> lock(holder->softVideoEncoderMutex);
    std::string result = CloseSoftVideoEncoder(holder->softVideoEncoder);
    return env->NewStringUTF(result.c_str());
}

extern "C"
JNIEXPORT jint JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_writeSoftAacPcm(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle,
    jbyteArray pcmData,
    jint size
) {
    auto *holder = reinterpret_cast<InstanceHolder *>(nativeHandle);
    if (holder == nullptr) {
        return AVERROR(EINVAL);
    }

    std::vector<uint8_t> pcmBytes = JByteArrayToVector(env, pcmData);
    const int safeSize = std::min(static_cast<int>(pcmBytes.size()), static_cast<int>(size));
    std::lock_guard<std::mutex> lock(holder->softAacEncoderMutex);
    return WriteSoftAacPcm(
        holder->softAacEncoder.get(),
        pcmBytes.data(),
        safeSize
    );
}

extern "C"
JNIEXPORT jstring JNICALL
Java_io_ffmpegtutotial_player_internal_NativeInstance_closeSoftAacEncoder(
    JNIEnv *env,
    jobject obj,
    jlong nativeHandle
) {
    auto *holder = reinterpret_cast<InstanceHolder *>(nativeHandle);
    if (holder == nullptr) {
        return env->NewStringUTF("ERROR: native instance holder is null.");
    }

    std::lock_guard<std::mutex> lock(holder->softAacEncoderMutex);
    std::string result = CloseSoftAacEncoder(holder->softAacEncoder);
    return env->NewStringUTF(result.c_str());
}




