using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;

namespace MotorStormLauncher.Services;

public sealed record CustomMusicScanResult(
    int TrackCount,
    IReadOnlyList<string> TrackNames,
    IReadOnlyList<string> FormatsFound,
    bool DirectoryExists,
    string SummaryLine);

public sealed class CustomMusicService
{
    public static readonly HashSet<string> SupportedExtensions = new(StringComparer.OrdinalIgnoreCase)
    {
        ".mp3", ".flac", ".ogg", ".oga", ".opus", ".wav", ".wave", ".m4a",
        ".aac", ".wma", ".aiff", ".aif", ".aifc", ".alac", ".wv", ".ape",
        ".mpc", ".ac3", ".eac3", ".dts", ".mp2", ".m4b", ".m4r", ".mka",
        ".webm", ".mp4", ".mkv", ".tta", ".caf", ".au", ".snd", ".amr",
        ".spx", ".dsf", ".dff", ".asf", ".ra", ".rm"
    };

    public static bool IsSupportedAudioFile(string filePath)
    {
        if (string.IsNullOrWhiteSpace(filePath))
            return false;
        string ext = Path.GetExtension(filePath);
        return !string.IsNullOrEmpty(ext) && SupportedExtensions.Contains(ext);
    }

    public void EnsureDirectory(string dirPath)
    {
        if (string.IsNullOrWhiteSpace(dirPath))
            return;
        Directory.CreateDirectory(dirPath);
    }

    public CustomMusicScanResult ScanDirectory(string dirPath)
    {
        if (string.IsNullOrWhiteSpace(dirPath) || !Directory.Exists(dirPath))
        {
            return new CustomMusicScanResult(
                TrackCount: 0,
                TrackNames: Array.Empty<string>(),
                FormatsFound: Array.Empty<string>(),
                DirectoryExists: false,
                SummaryLine: "Folder does not exist yet — click Open Folder or Play to create it.");
        }

        var tracks = new List<string>();
        var formats = new SortedSet<string>(StringComparer.OrdinalIgnoreCase);

        try
        {
            var opts = new EnumerationOptions
            {
                RecurseSubdirectories = true,
                IgnoreInaccessible = true
            };

            foreach (string file in Directory.EnumerateFiles(dirPath, "*", opts))
            {
                if (!IsSupportedAudioFile(file))
                    continue;

                string rel = Path.GetRelativePath(dirPath, file);
                tracks.Add(rel);
                string ext = Path.GetExtension(file).TrimStart('.').ToUpperInvariant();
                if (!string.IsNullOrEmpty(ext))
                    formats.Add(ext);
            }
        }
        catch
        {
            // Keep partial/empty scan results resilient if a folder is transient or locked.
        }

        tracks.Sort(StringComparer.OrdinalIgnoreCase);
        var formatList = formats.ToList();

        string summary = tracks.Count > 0
            ? $"{tracks.Count} track{(tracks.Count == 1 ? "" : "s")} ready ({string.Join(", ", formatList)})"
            : "0 tracks found — supports MP3, FLAC, OGG, OPUS, WAV, M4A, AAC, WMA, AIFF, WV, APE, & more";

        return new CustomMusicScanResult(
            TrackCount: tracks.Count,
            TrackNames: tracks,
            FormatsFound: formatList,
            DirectoryExists: true,
            SummaryLine: summary);
    }
}
