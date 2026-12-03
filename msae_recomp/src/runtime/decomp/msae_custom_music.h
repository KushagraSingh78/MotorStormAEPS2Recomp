#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace msae::decomp::custom_music
{
    struct CustomTrackMeta
    {
        std::string pathUtf8;
        std::string title;
        std::string artist;
        std::string formatLabel;
    };

    bool isSupportedAudioExtension(const std::string &extLower);

    void init(const std::string &dirPath);
    void shutdown();

    size_t trackCount();
    CustomTrackMeta getTrackMeta(size_t idx);

    bool playTrack(size_t idx);
    void stop();
    void setPaused(bool paused);
    void setVolume(float volume01);

    bool isPlaying();
    bool consumeFinished();
    uint64_t decodedSampleCount();
} // namespace msae::decomp::custom_music
