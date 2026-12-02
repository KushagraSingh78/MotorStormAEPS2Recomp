using System;
using System.IO;
using System.IO.Compression;
using MotorStormLauncher.Services;
using NUnit.Framework;

namespace MotorStormLauncher.Tests;

[TestFixture]
public sealed class TexturePackServiceTests
{
    private string _tempDir = string.Empty;
    private TexturePackService _service = null!;

    [SetUp]
    public void SetUp()
    {
        _tempDir = Path.Combine(Path.GetTempPath(), $"msae_tex_test_{Guid.NewGuid():N}");
        _service = new TexturePackService(Path.Combine(_tempDir, "Textures"));
        _service.EnsureDirectories();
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
            // Ignore temp cleanup errors.
        }
    }

    [Test]
    public void DetectZipPacks_FindsPacksWithReplacementsPng()
    {
        string validPack = Path.Combine(_service.TexturesRootDir, "upscale_pack.zip");
        using (ZipArchive zip = ZipFile.Open(validPack, ZipArchiveMode.Create))
        {
            ZipArchiveEntry e1 = zip.CreateEntry("replacements/0123456789abcdef_car.png");
            using (var sw = new StreamWriter(e1.Open()))
                sw.Write("png1");
            ZipArchiveEntry e2 = zip.CreateEntry("replacements/fedcba9876543210.png");
            using (var sw = new StreamWriter(e2.Open()))
                sw.Write("png2");
            ZipArchiveEntry ignored = zip.CreateEntry("readme.txt");
            using (var sw = new StreamWriter(ignored.Open()))
                sw.Write("ignore");
        }

        string unrelatedZip = Path.Combine(_service.TexturesRootDir, "other.zip");
        using (ZipArchive zip = ZipFile.Open(unrelatedZip, ZipArchiveMode.Create))
        {
            ZipArchiveEntry e = zip.CreateEntry("docs/notes.txt");
            using var sw = new StreamWriter(e.Open());
            sw.Write("not a texture pack");
        }

        var detected = _service.DetectZipPacks();
        Assert.That(detected, Has.Count.EqualTo(1));
        Assert.That(detected[0].FileName, Is.EqualTo("upscale_pack.zip"));
        Assert.That(detected[0].PngCount, Is.EqualTo(2));
    }

    [Test]
    public void InstallTexturePackZip_ExtractsIntoReplacementDirAndRejectsNonPack()
    {
        string packZip = Path.Combine(_tempDir, "hd_ui.zip");
        using (ZipArchive zip = ZipFile.Open(packZip, ZipArchiveMode.Create))
        {
            ZipArchiveEntry e = zip.CreateEntry("replacements/0011223344556677_ui.png");
            using var sw = new StreamWriter(e.Open());
            sw.Write("fake-png-bytes");
        }

        TexturePackResult res = _service.InstallTexturePackZip(packZip);
        Assert.That(res.Succeeded, Is.True);
        Assert.That(res.AffectedCount, Is.EqualTo(1));
        Assert.That(File.Exists(Path.Combine(_service.ReplacementDir, "0011223344556677_ui.png")), Is.True);
        Assert.That(_service.CountReplacementPngs(), Is.EqualTo(1));

        TexturePackResult clearRes = _service.ClearReplacements();
        Assert.That(clearRes.Succeeded, Is.True);
        Assert.That(_service.CountReplacementPngs(), Is.EqualTo(0));
    }
}
