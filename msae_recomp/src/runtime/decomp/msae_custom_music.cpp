#include "msae_custom_music.h"

#include "raylib.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4244 4267 4996)
#endif
extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace msae::decomp::custom_music
{
    namespace
    {
        constexpr int kOutputSampleRate = 48000;
        constexpr int kOutputChannels = 2;
        // 2 seconds of stereo int16 PCM samples (power-of-two friendly / ring wrapped).
        constexpr size_t kRingCapacitySamples = static_cast<size_t>(kOutputSampleRate) * kOutputChannels * 2u;

        std::mutex g_metaMutex;
        std::vector<CustomTrackMeta> g_tracks;

        std::array<int16_t, kRingCapacitySamples> g_ringBuffer{};
        std::atomic<size_t> g_ringReadIdx{0u};
        std::atomic<size_t> g_ringWriteIdx{0u};

        std::atomic<bool> g_audioStreamReady{false};
        AudioStream g_customAudioStream{};

        std::atomic<bool> g_threadStop{false};
        std::atomic<bool> g_playing{false};
        std::atomic<bool> g_paused{false};
        std::atomic<bool> g_eofDecoded{false};
        std::atomic<bool> g_trackFinished{false};
        std::atomic<uint64_t> g_playGen{0u};
        std::atomic<uint64_t> g_requestedTrackIdx{0u};
        std::atomic<float> g_targetVolume{0.85f};
        std::atomic<uint64_t> g_decodedSampleCount{0u};

        std::mutex g_wakeMutex;
        std::condition_variable g_wakeCv;
        std::thread g_decoderThread;
        std::mutex g_lifecycleMutex;

        std::string pathToUtf8(const std::filesystem::path &p)
        {
            const std::u8string u8 = p.u8string();
            return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
        }

        std::filesystem::path utf8ToPath(const std::string &s)
        {
            return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t *>(s.data()), s.size()));
        }

        std::string toLowerAscii(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        }

        std::string toUpperAscii(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return s;
        }

        std::string trimAscii(const std::string &s)
        {
            size_t b = 0u;
            while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
                ++b;
            size_t e = s.size();
            while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1u])))
                --e;
            return s.substr(b, e - b);
        }

        std::string sanitizeForNativeFont(const std::string &raw)
        {
            std::string out;
            out.reserve(raw.size());
            for (size_t i = 0u; i < raw.size(); ++i)
            {
                const unsigned char ch = static_cast<unsigned char>(raw[i]);
                if (ch == 0xE2u && i + 2u < raw.size() &&
                    static_cast<unsigned char>(raw[i + 1u]) == 0x80u &&
                    (static_cast<unsigned char>(raw[i + 2u]) == 0x93u ||
                     static_cast<unsigned char>(raw[i + 2u]) == 0x94u))
                {
                    out.push_back(' ');
                    i += 2u;
                    continue;
                }
                if (ch < 0x20u || ch >= 0x7Fu)
                    continue;
                char c = static_cast<char>(ch);
                if (c == '_' || c == '|')
                    c = ' ';
                out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
            }
            return trimAscii(out);
        }

        std::string stripLeadingTrackNumber(const std::string &stem)
        {
            size_t pos = 0u;
            while (pos < stem.size() && std::isdigit(static_cast<unsigned char>(stem[pos])))
                ++pos;
            if (pos > 0u && pos < stem.size())
            {
                size_t sep = pos;
                while (sep < stem.size() &&
                       (stem[sep] == ' ' || stem[sep] == '.' || stem[sep] == '-' || stem[sep] == '_'))
                {
                    ++sep;
                }
                if (sep > pos && sep < stem.size())
                    return stem.substr(sep);
            }
            return stem;
        }

        void populateFallbackFromStem(const std::string &stemUtf8, std::string &outTitle, std::string &outArtist)
        {
            const size_t dashPos = stemUtf8.find(" - ");
            if (dashPos != std::string::npos)
            {
                std::string left = sanitizeForNativeFont(stripLeadingTrackNumber(stemUtf8.substr(0u, dashPos)));
                std::string right = sanitizeForNativeFont(stemUtf8.substr(dashPos + 3u));
                if (!right.empty())
                {
                    if (outTitle.empty())
                        outTitle = right;
                    if (outArtist.empty() && !left.empty())
                        outArtist = left;
                }
            }
            if (outTitle.empty())
            {
                outTitle = sanitizeForNativeFont(stripLeadingTrackNumber(stemUtf8));
            }
            if (outTitle.empty())
            {
                outTitle = sanitizeForNativeFont(stemUtf8);
            }
            if (outTitle.empty())
            {
                outTitle = "CUSTOM TRACK";
            }
            if (outArtist.empty())
            {
                outArtist = "CUSTOM TRACK";
            }
        }

        std::string readDictTag(AVDictionary *dict, const char *key)
        {
            if (!dict)
                return {};
            AVDictionaryEntry *entry = av_dict_get(dict, key, nullptr, AV_DICT_IGNORE_SUFFIX);
            if (!entry || !entry->value)
                return {};
            return sanitizeForNativeFont(entry->value);
        }

        void customMusicAudioCallback(void *bufferData, unsigned int frames)
        {
            auto *out = static_cast<int16_t *>(bufferData);
            const size_t totalSamples = static_cast<size_t>(frames) * kOutputChannels;
            if (!out || totalSamples == 0u)
                return;

            static float s_curGain = 0.85f;
            const float targetGain = std::clamp(g_targetVolume.load(std::memory_order_acquire), 0.0f, 1.0f);

            if (!g_playing.load(std::memory_order_acquire) || g_paused.load(std::memory_order_acquire))
            {
                std::memset(out, 0, totalSamples * sizeof(int16_t));
                s_curGain = targetGain;
                return;
            }

            size_t r = g_ringReadIdx.load(std::memory_order_relaxed);
            const size_t w = g_ringWriteIdx.load(std::memory_order_acquire);
            const size_t avail = w - r;
            const size_t toCopy = std::min(totalSamples, avail);

            const float step = (totalSamples > 0u) ? ((targetGain - s_curGain) / static_cast<float>(totalSamples)) : 0.0f;
            for (size_t i = 0u; i < toCopy; ++i)
            {
                s_curGain += step;
                const int32_t sample = g_ringBuffer[(r + i) % kRingCapacitySamples];
                const int32_t scaled = static_cast<int32_t>(std::lround(static_cast<float>(sample) * s_curGain));
                out[i] = static_cast<int16_t>(std::clamp<int32_t>(scaled, -32768, 32767));
            }
            s_curGain = targetGain;

            if (toCopy < totalSamples)
            {
                std::memset(out + toCopy, 0, (totalSamples - toCopy) * sizeof(int16_t));
            }

            g_ringReadIdx.store(r + toCopy, std::memory_order_release);

            if (g_eofDecoded.load(std::memory_order_acquire) && (w - (r + toCopy)) == 0u)
            {
                g_playing.store(false, std::memory_order_release);
                g_trackFinished.store(true, std::memory_order_release);
            }
        }

        void ensureAudioStreamInitialized()
        {
            if (g_audioStreamReady.load(std::memory_order_acquire))
                return;
            if (!IsAudioDeviceReady())
                return;
            SetAudioStreamBufferSizeDefault(2048);
            g_customAudioStream = LoadAudioStream(kOutputSampleRate, 16, kOutputChannels);
            SetAudioStreamCallback(g_customAudioStream, customMusicAudioCallback);
            PlayAudioStream(g_customAudioStream);
            g_audioStreamReady.store(true, std::memory_order_release);
        }

        void pushRingSamples(const int16_t *pcm, size_t sampleCount, uint64_t myGen)
        {
            size_t offset = 0u;
            while (offset < sampleCount &&
                   !g_threadStop.load(std::memory_order_acquire) &&
                   g_playGen.load(std::memory_order_acquire) == myGen)
            {
                const size_t r = g_ringReadIdx.load(std::memory_order_acquire);
                const size_t w = g_ringWriteIdx.load(std::memory_order_relaxed);
                const size_t used = w - r;
                const size_t freeSpace = (kRingCapacitySamples > used) ? (kRingCapacitySamples - used) : 0u;
                if (freeSpace == 0u)
                {
                    std::unique_lock<std::mutex> lk(g_wakeMutex);
                    g_wakeCv.wait_for(lk, std::chrono::milliseconds(8), [&]() {
                        return g_threadStop.load(std::memory_order_acquire) ||
                               g_playGen.load(std::memory_order_acquire) != myGen;
                    });
                    continue;
                }

                const size_t chunk = std::min(sampleCount - offset, freeSpace);
                for (size_t i = 0u; i < chunk; ++i)
                {
                    g_ringBuffer[(w + i) % kRingCapacitySamples] = pcm[offset + i];
                }
                g_ringWriteIdx.store(w + chunk, std::memory_order_release);
                g_decodedSampleCount.fetch_add(chunk, std::memory_order_relaxed);
                offset += chunk;
            }
        }

        void decodeTrackSession(const CustomTrackMeta &meta, uint64_t myGen)
        {
            AVFormatContext *fmt = nullptr;
            AVCodecContext *codecCtx = nullptr;
            SwrContext *swr = nullptr;
            AVPacket *pkt = nullptr;
            AVFrame *frame = nullptr;
            uint8_t *outBuf = nullptr;
            int outBufSamples = 0;

            AVChannelLayout outLayout{};
            av_channel_layout_default(&outLayout, kOutputChannels);
            AVChannelLayout inLayout{};
            bool hasInLayout = false;

            auto cleanup = [&]() {
                if (outBuf)
                    av_freep(&outBuf);
                if (frame)
                    av_frame_free(&frame);
                if (pkt)
                    av_packet_free(&pkt);
                if (swr)
                    swr_free(&swr);
                if (hasInLayout)
                    av_channel_layout_uninit(&inLayout);
                av_channel_layout_uninit(&outLayout);
                if (codecCtx)
                    avcodec_free_context(&codecCtx);
                if (fmt)
                    avformat_close_input(&fmt);
            };

            if (avformat_open_input(&fmt, meta.pathUtf8.c_str(), nullptr, nullptr) < 0)
            {
                std::fprintf(stderr, "[msae][custom-music] failed to open '%s'\n", meta.pathUtf8.c_str());
                cleanup();
                g_eofDecoded.store(true, std::memory_order_release);
                return;
            }

            if (avformat_find_stream_info(fmt, nullptr) < 0)
            {
                cleanup();
                g_eofDecoded.store(true, std::memory_order_release);
                return;
            }

            const AVCodec *decoder = nullptr;
            const int audioStreamIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
            if (audioStreamIdx < 0 || !decoder)
            {
                cleanup();
                g_eofDecoded.store(true, std::memory_order_release);
                return;
            }

            codecCtx = avcodec_alloc_context3(decoder);
            if (!codecCtx ||
                avcodec_parameters_to_context(codecCtx, fmt->streams[audioStreamIdx]->codecpar) < 0 ||
                avcodec_open2(codecCtx, decoder, nullptr) < 0)
            {
                cleanup();
                g_eofDecoded.store(true, std::memory_order_release);
                return;
            }

            if (codecCtx->ch_layout.nb_channels <= 0)
            {
                av_channel_layout_default(&inLayout, 2);
                hasInLayout = true;
            }
            else if (av_channel_layout_copy(&inLayout, &codecCtx->ch_layout) >= 0)
            {
                hasInLayout = true;
            }

            if (!hasInLayout ||
                swr_alloc_set_opts2(&swr,
                                    &outLayout, AV_SAMPLE_FMT_S16, kOutputSampleRate,
                                    &inLayout, codecCtx->sample_fmt, codecCtx->sample_rate,
                                    0, nullptr) < 0 ||
                !swr ||
                swr_init(swr) < 0)
            {
                cleanup();
                g_eofDecoded.store(true, std::memory_order_release);
                return;
            }

            pkt = av_packet_alloc();
            frame = av_frame_alloc();
            if (!pkt || !frame)
            {
                cleanup();
                g_eofDecoded.store(true, std::memory_order_release);
                return;
            }

            auto convertAndPush = [&](const AVFrame *f) {
                const int inSamples = f ? f->nb_samples : 0;
                const int64_t delay = swr_get_delay(swr, codecCtx->sample_rate);
                const int dstNbSamples = static_cast<int>(
                    av_rescale_rnd(delay + inSamples, kOutputSampleRate, codecCtx->sample_rate, AV_ROUND_UP));
                if (dstNbSamples <= 0)
                    return;

                if (dstNbSamples > outBufSamples)
                {
                    av_freep(&outBuf);
                    int linesize = 0;
                    if (av_samples_alloc(&outBuf, &linesize, kOutputChannels, dstNbSamples, AV_SAMPLE_FMT_S16, 1) < 0)
                    {
                        outBuf = nullptr;
                        outBufSamples = 0;
                        return;
                    }
                    outBufSamples = dstNbSamples;
                }

                const uint8_t **inPtr = f ? const_cast<const uint8_t **>(f->extended_data) : nullptr;
                const int converted = swr_convert(swr, &outBuf, dstNbSamples, inPtr, inSamples);
                if (converted > 0)
                {
                    pushRingSamples(reinterpret_cast<const int16_t *>(outBuf),
                                    static_cast<size_t>(converted) * kOutputChannels,
                                    myGen);
                }
            };

            while (!g_threadStop.load(std::memory_order_acquire) &&
                   g_playGen.load(std::memory_order_acquire) == myGen)
            {
                const int rd = av_read_frame(fmt, pkt);
                if (rd < 0)
                {
                    avcodec_send_packet(codecCtx, nullptr);
                    while (avcodec_receive_frame(codecCtx, frame) == 0)
                    {
                        convertAndPush(frame);
                        av_frame_unref(frame);
                    }
                    convertAndPush(nullptr); // flush resampler
                    break;
                }

                if (pkt->stream_index == audioStreamIdx)
                {
                    if (avcodec_send_packet(codecCtx, pkt) >= 0)
                    {
                        while (!g_threadStop.load(std::memory_order_acquire) &&
                               g_playGen.load(std::memory_order_acquire) == myGen &&
                               avcodec_receive_frame(codecCtx, frame) == 0)
                        {
                            convertAndPush(frame);
                            av_frame_unref(frame);
                        }
                    }
                }
                av_packet_unref(pkt);
            }

            if (g_playGen.load(std::memory_order_acquire) == myGen)
            {
                g_eofDecoded.store(true, std::memory_order_release);
            }
            cleanup();
        }

        void decoderThreadMain()
        {
            uint64_t lastHandledGen = 0u;
            while (!g_threadStop.load(std::memory_order_acquire))
            {
                uint64_t curGen = 0u;
                size_t trackIdx = 0u;
                bool active = false;

                {
                    std::unique_lock<std::mutex> lk(g_wakeMutex);
                    g_wakeCv.wait(lk, [&]() {
                        return g_threadStop.load(std::memory_order_acquire) ||
                               (g_playing.load(std::memory_order_acquire) &&
                                g_playGen.load(std::memory_order_acquire) != lastHandledGen);
                    });
                    if (g_threadStop.load(std::memory_order_acquire))
                        break;
                    curGen = g_playGen.load(std::memory_order_acquire);
                    trackIdx = static_cast<size_t>(g_requestedTrackIdx.load(std::memory_order_acquire));
                    active = g_playing.load(std::memory_order_acquire);
                }

                if (!active || curGen == lastHandledGen)
                    continue;

                lastHandledGen = curGen;
                CustomTrackMeta meta{};
                {
                    std::lock_guard<std::mutex> lock(g_metaMutex);
                    if (trackIdx >= g_tracks.size())
                        continue;
                    meta = g_tracks[trackIdx];
                }

                decodeTrackSession(meta, curGen);
            }
        }
    } // namespace

    bool isSupportedAudioExtension(const std::string &extLower)
    {
        static const char *const kExts[] = {
            ".mp3", ".flac", ".ogg", ".oga", ".opus", ".wav", ".wave", ".m4a",
            ".aac", ".wma", ".aiff", ".aif", ".aifc", ".alac", ".wv", ".ape",
            ".mpc", ".ac3", ".eac3", ".dts", ".mp2", ".m4b", ".m4r", ".mka",
            ".webm", ".mp4", ".mkv", ".tta", ".caf", ".au", ".snd", ".amr",
            ".spx", ".dsf", ".dff", ".asf", ".ra", ".rm"
        };
        for (const char *ext : kExts)
        {
            if (extLower == ext)
                return true;
        }
        return false;
    }

    void init(const std::string &dirPath)
    {
        std::lock_guard<std::mutex> lifeLock(g_lifecycleMutex);

        std::vector<CustomTrackMeta> scanned;
        std::error_code ec;
        const std::filesystem::path rootPath = utf8ToPath(dirPath);
        if (!dirPath.empty() && std::filesystem::exists(rootPath, ec) && std::filesystem::is_directory(rootPath, ec))
        {
            std::vector<std::filesystem::path> audioFiles;
            for (const auto &entry : std::filesystem::recursive_directory_iterator(
                     rootPath, std::filesystem::directory_options::skip_permission_denied, ec))
            {
                if (!entry.is_regular_file(ec))
                    continue;
                const std::string extLower = toLowerAscii(pathToUtf8(entry.path().extension()));
                if (isSupportedAudioExtension(extLower))
                {
                    audioFiles.push_back(entry.path());
                }
            }

            std::sort(audioFiles.begin(), audioFiles.end(), [&](const auto &a, const auto &b) {
                const std::string ra = toLowerAscii(pathToUtf8(std::filesystem::relative(a, rootPath, ec)));
                const std::string rb = toLowerAscii(pathToUtf8(std::filesystem::relative(b, rootPath, ec)));
                return ra < rb;
            });

            scanned.reserve(audioFiles.size());
            for (const auto &p : audioFiles)
            {
                CustomTrackMeta meta{};
                meta.pathUtf8 = pathToUtf8(p);
                std::string ext = pathToUtf8(p.extension());
                if (!ext.empty() && ext[0] == '.')
                    ext = ext.substr(1u);
                meta.formatLabel = toUpperAscii(ext);

                AVFormatContext *fmt = nullptr;
                if (avformat_open_input(&fmt, meta.pathUtf8.c_str(), nullptr, nullptr) >= 0 && fmt)
                {
                    meta.title = readDictTag(fmt->metadata, "title");
                    meta.artist = readDictTag(fmt->metadata, "artist");
                    if (meta.title.empty() || meta.artist.empty())
                    {
                        for (unsigned int s = 0u; s < fmt->nb_streams; ++s)
                        {
                            if (fmt->streams[s] && fmt->streams[s]->codecpar &&
                                fmt->streams[s]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
                            {
                                if (meta.title.empty())
                                    meta.title = readDictTag(fmt->streams[s]->metadata, "title");
                                if (meta.artist.empty())
                                    meta.artist = readDictTag(fmt->streams[s]->metadata, "artist");
                                break;
                            }
                        }
                    }
                    avformat_close_input(&fmt);
                }

                populateFallbackFromStem(pathToUtf8(p.stem()), meta.title, meta.artist);
                scanned.push_back(std::move(meta));
            }
        }

        {
            std::lock_guard<std::mutex> lock(g_metaMutex);
            g_tracks = std::move(scanned);
        }

        if (!g_decoderThread.joinable() && !g_tracks.empty())
        {
            g_threadStop.store(false, std::memory_order_release);
            g_decoderThread = std::thread(decoderThreadMain);
        }

        std::fprintf(stderr, "[msae][custom-music] loaded %zu custom track(s) from '%s'\n",
                     trackCount(), dirPath.c_str());
    }

    void shutdown()
    {
        std::lock_guard<std::mutex> lifeLock(g_lifecycleMutex);
        stop();
        g_threadStop.store(true, std::memory_order_release);
        g_wakeCv.notify_all();
        if (g_decoderThread.joinable())
        {
            g_decoderThread.join();
        }
        if (g_audioStreamReady.exchange(false, std::memory_order_acq_rel) && IsAudioDeviceReady())
        {
            StopAudioStream(g_customAudioStream);
            UnloadAudioStream(g_customAudioStream);
        }
        std::lock_guard<std::mutex> lock(g_metaMutex);
        g_tracks.clear();
    }

    size_t trackCount()
    {
        std::lock_guard<std::mutex> lock(g_metaMutex);
        return g_tracks.size();
    }

    CustomTrackMeta getTrackMeta(size_t idx)
    {
        std::lock_guard<std::mutex> lock(g_metaMutex);
        if (idx >= g_tracks.size())
            return {};
        return g_tracks[idx];
    }

    bool playTrack(size_t idx)
    {
        if (idx >= trackCount())
            return false;

        ensureAudioStreamInitialized();

        g_playing.store(false, std::memory_order_release);
        g_playGen.fetch_add(1u, std::memory_order_acq_rel);
        g_ringReadIdx.store(0u, std::memory_order_release);
        g_ringWriteIdx.store(0u, std::memory_order_release);
        g_eofDecoded.store(false, std::memory_order_release);
        g_trackFinished.store(false, std::memory_order_release);
        g_paused.store(false, std::memory_order_release);
        g_requestedTrackIdx.store(static_cast<uint64_t>(idx), std::memory_order_release);
        g_playing.store(true, std::memory_order_release);
        g_wakeCv.notify_all();
        return true;
    }

    void stop()
    {
        g_playing.store(false, std::memory_order_release);
        g_paused.store(false, std::memory_order_release);
        g_eofDecoded.store(false, std::memory_order_release);
        g_trackFinished.store(false, std::memory_order_release);
        g_playGen.fetch_add(1u, std::memory_order_acq_rel);
        g_ringReadIdx.store(0u, std::memory_order_release);
        g_ringWriteIdx.store(0u, std::memory_order_release);
        g_wakeCv.notify_all();
    }

    void setPaused(bool paused)
    {
        g_paused.store(paused, std::memory_order_release);
    }

    void setVolume(float volume01)
    {
        const float clamped = std::isfinite(volume01) ? std::clamp(volume01, 0.0f, 1.0f) : 0.0f;
        g_targetVolume.store(clamped, std::memory_order_release);
    }

    bool isPlaying()
    {
        return g_playing.load(std::memory_order_acquire);
    }

    bool consumeFinished()
    {
        return g_trackFinished.exchange(false, std::memory_order_acq_rel);
    }

    uint64_t decodedSampleCount()
    {
        return g_decodedSampleCount.load(std::memory_order_acquire);
    }
} // namespace msae::decomp::custom_music
