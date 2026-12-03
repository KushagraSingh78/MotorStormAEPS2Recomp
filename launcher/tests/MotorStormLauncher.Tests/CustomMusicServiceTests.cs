using System;
using System.IO;
using MotorStormLauncher.Services;
using NUnit.Framework;

namespace MotorStormLauncher.Tests;

[TestFixture]
public sealed class CustomMusicServiceTests
{
    private string _tempDir = string.Empty;

    [SetUp]
    public void SetUp()
    {
        _tempDir = Path.Combine(Path.GetTempPath(), "msae_music_test_" + Guid.NewGuid().ToString("N"));
    }

    [TearDown]
    public void TearDown()
    {
        try
        {
            if (Directory.Exists(_tempDir))
                Directory.Delete(_tempDir, recursive: true);
        }
        catch
        {
            // Ignore cleanup issues in temp folder.
        }
    }

    [Test]
    public void ScanDirectory_FindsMultipleAudioFormatsRecursivelyAndIgnoresNonAudio()
    {
        var svc = new CustomMusicService();
        svc.EnsureDirectory(_tempDir);
        string subDir = Path.Combine(_tempDir, "Rock");
        Directory.CreateDirectory(subDir);

        string[] audioFiles =
        [
            "track1.mp3",
            "track2.flac",
            "track3.ogg",
            "track4.opus",
            "track5.wav",
            "track6.m4a",
            "track7.aac",
            "track8.wma",
            "track9.aiff",
            "track10.wv",
            Path.Combine("Rock", "track11.ape")
        ];

        foreach (string rel in audioFiles)
        {
            File.WriteAllBytes(Path.Combine(_tempDir, rel), [0x01, 0x02, 0x03]);
        }

        File.WriteAllText(Path.Combine(_tempDir, "readme.txt"), "not audio");
        File.WriteAllBytes(Path.Combine(_tempDir, "cover.png"), [0x89, 0x50]);

        CustomMusicScanResult scan = svc.ScanDirectory(_tempDir);
        Assert.That(scan.DirectoryExists, Is.True);
        Assert.That(scan.TrackCount, Is.EqualTo(audioFiles.Length));
        Assert.That(scan.FormatsFound, Does.Contain("MP3"));
        Assert.That(scan.FormatsFound, Does.Contain("FLAC"));
        Assert.That(scan.FormatsFound, Does.Contain("OGG"));
        Assert.That(scan.FormatsFound, Does.Contain("OPUS"));
        Assert.That(scan.FormatsFound, Does.Contain("WAV"));
        Assert.That(scan.FormatsFound, Does.Contain("M4A"));
        Assert.That(scan.FormatsFound, Does.Contain("APE"));
        Assert.That(scan.TrackNames, Does.Not.Contain("readme.txt"));
        Assert.That(scan.TrackNames, Does.Not.Contain("cover.png"));
    }

    [Test]
    public void ScanDirectory_MissingFolderReportsDirectoryExistsFalse()
    {
        var svc = new CustomMusicService();
        CustomMusicScanResult scan = svc.ScanDirectory(_tempDir);
        Assert.That(scan.DirectoryExists, Is.False);
        Assert.That(scan.TrackCount, Is.EqualTo(0));
    }
}
