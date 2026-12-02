using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Text;
using MotorStormLauncher.Services;
using NUnit.Framework;

namespace MotorStormLauncher.Tests;

[TestFixture]
public sealed class SaveManagerServiceTests
{
    private string _tempRoot = string.Empty;
    private string _mc0Dir = string.Empty;
    private string _backupsDir = string.Empty;
    private SaveManagerService _service = null!;

    [SetUp]
    public void SetUp()
    {
        _tempRoot = Path.Combine(Path.GetTempPath(), "msae_savemgr_tests_" + Guid.NewGuid().ToString("N"));
        _mc0Dir = Path.Combine(_tempRoot, "saves", "mc0");
        _backupsDir = Path.Combine(_tempRoot, "saves", "backups");
        Directory.CreateDirectory(_mc0Dir);
        Directory.CreateDirectory(_backupsDir);
        _service = new SaveManagerService(_mc0Dir, _backupsDir);
    }

    [TearDown]
    public void TearDown()
    {
        if (Directory.Exists(_tempRoot))
            Directory.Delete(_tempRoot, recursive: true);
    }

    private string CreateSampleSave(string folderName, byte[] payload, string? iconSysTitle = null, ushort lineBreakOffset = 0)
    {
        string dir = Path.Combine(_mc0Dir, folderName);
        Directory.CreateDirectory(dir);
        File.WriteAllBytes(Path.Combine(dir, "SAVE.DAT"), payload);
        if (iconSysTitle is not null)
            File.WriteAllBytes(Path.Combine(dir, "icon.sys"), BuildFakeIconSys(iconSysTitle, lineBreakOffset));
        return dir;
    }

    private static byte[] BuildFakeIconSys(string asciiTitle, ushort lineBreakOffset)
    {
        byte[] data = new byte[0x3C4];
        data[0] = (byte)'P';
        data[1] = (byte)'S';
        data[2] = (byte)'2';
        data[3] = (byte)'D';
        BitConverter.GetBytes(lineBreakOffset).CopyTo(data, 0x06);
        byte[] titleBytes = Encoding.ASCII.GetBytes(asciiTitle);
        Array.Copy(titleBytes, 0, data, 0xC0, Math.Min(titleBytes.Length, 67));
        return data;
    }

    [Test]
    public void ListSaves_ReturnsEmptyWhenNoSavesExist()
    {
        IReadOnlyList<SaveSlotInfo> saves = _service.ListSaves();
        Assert.That(saves, Is.Empty);
    }

    [Test]
    public void ListSaves_ParsesIconSysTitleAndFileMetadata()
    {
        CreateSampleSave("BESCES-55573MSAE", new byte[128], "MotorStormArctic Edge", lineBreakOffset: 10);
        CreateSampleSave("BESCES-55573ALT", new byte[64]);

        IReadOnlyList<SaveSlotInfo> saves = _service.ListSaves();
        Assert.That(saves, Has.Count.EqualTo(2));

        SaveSlotInfo mainSave = saves.Single(s => s.FolderName == "BESCES-55573MSAE");
        Assert.That(mainSave.HasIconSys, Is.True);
        Assert.That(mainSave.DisplayTitle, Is.EqualTo("MotorStorm — Arctic Edge"));
        Assert.That(mainSave.FileCount, Is.EqualTo(2));
        Assert.That(mainSave.TotalBytes, Is.EqualTo(128 + 0x3C4));

        SaveSlotInfo altSave = saves.Single(s => s.FolderName == "BESCES-55573ALT");
        Assert.That(altSave.HasIconSys, Is.False);
        Assert.That(altSave.DisplayTitle, Is.EqualTo("BESCES-55573ALT"));
        Assert.That(altSave.FileCount, Is.EqualTo(1));
    }

    [Test]
    public void ExportAndImportSaveArchive_RoundTripsExactFilesAndBacksUpOverwrite()
    {
        byte[] originalPayload = [1, 2, 3, 4, 5, 6];
        CreateSampleSave("BESCES-55573MSAE", originalPayload, "MotorStorm: Arctic Edge");

        string exportZip = Path.Combine(_tempRoot, "export_single.zip");
        SaveOperationResult exportRes = _service.ExportSave("BESCES-55573MSAE", exportZip);
        Assert.That(exportRes.Succeeded, Is.True);
        Assert.That(File.Exists(exportZip), Is.True);

        // Mutate the live save in mc0 so we can verify overwrite + pre_import backup.
        byte[] modifiedPayload = [99, 98, 97];
        File.WriteAllBytes(Path.Combine(_mc0Dir, "BESCES-55573MSAE", "SAVE.DAT"), modifiedPayload);

        SaveOperationResult importRes = _service.ImportSaveArchive(exportZip, backupExisting: true);
        Assert.That(importRes.Succeeded, Is.True);
        Assert.That(importRes.BackupArchivePath, Is.Not.Null);
        Assert.That(File.Exists(importRes.BackupArchivePath!), Is.True);

        byte[] restoredBytes = File.ReadAllBytes(Path.Combine(_mc0Dir, "BESCES-55573MSAE", "SAVE.DAT"));
        Assert.That(restoredBytes, Is.EqualTo(originalPayload));
    }

    [Test]
    public void ImportSaveArchive_SupportsMc0PrefixedArchives()
    {
        string zipPath = Path.Combine(_tempRoot, "mc0_prefixed.zip");
        using (FileStream fs = File.Create(zipPath))
        using (var zip = new ZipArchive(fs, ZipArchiveMode.Create))
        {
            ZipArchiveEntry entry = zip.CreateEntry("mc0/BESCES-55573IMPORT/PROFILE.BIN");
            using Stream s = entry.Open();
            s.Write([10, 20, 30, 40]);
        }

        SaveOperationResult res = _service.ImportSaveArchive(zipPath, backupExisting: false);
        Assert.That(res.Succeeded, Is.True);

        string expectedFile = Path.Combine(_mc0Dir, "BESCES-55573IMPORT", "PROFILE.BIN");
        Assert.That(File.Exists(expectedFile), Is.True);
        Assert.That(File.ReadAllBytes(expectedFile), Is.EqualTo(new byte[] { 10, 20, 30, 40 }));
    }

    [Test]
    public void ImportSaveArchive_RejectsZipSlipTraversal()
    {
        string evilZip = Path.Combine(_tempRoot, "evil.zip");
        using (FileStream fs = File.Create(evilZip))
        using (var zip = new ZipArchive(fs, ZipArchiveMode.Create))
        {
            ZipArchiveEntry entry = zip.CreateEntry("../../escaped.txt");
            using Stream s = entry.Open();
            s.Write("pwn"u8);
        }

        SaveOperationResult res = _service.ImportSaveArchive(evilZip, backupExisting: false);
        Assert.That(res.Succeeded, Is.False);
        Assert.That(File.Exists(Path.Combine(_tempRoot, "escaped.txt")), Is.False);
    }

    [Test]
    public void ImportSaveFolder_SupportsSingleSaveFolderAndMc0ParentFolder()
    {
        string externalSingle = Path.Combine(_tempRoot, "external", "BESCES-55573EXT");
        Directory.CreateDirectory(externalSingle);
        File.WriteAllBytes(Path.Combine(externalSingle, "DATA.BIN"), [7, 8, 9]);

        SaveOperationResult singleRes = _service.ImportSaveFolder(externalSingle, backupExisting: false);
        Assert.That(singleRes.Succeeded, Is.True);
        Assert.That(File.Exists(Path.Combine(_mc0Dir, "BESCES-55573EXT", "DATA.BIN")), Is.True);

        string externalMc0 = Path.Combine(_tempRoot, "external_mc0");
        string slotA = Path.Combine(externalMc0, "BESCES-55573A");
        string slotB = Path.Combine(externalMc0, "BESCES-55573B");
        Directory.CreateDirectory(slotA);
        Directory.CreateDirectory(slotB);
        File.WriteAllBytes(Path.Combine(slotA, "A.BIN"), [1]);
        File.WriteAllBytes(Path.Combine(slotB, "B.BIN"), [2]);

        SaveOperationResult multiRes = _service.ImportSaveFolder(externalMc0, backupExisting: false);
        Assert.That(multiRes.Succeeded, Is.True);
        Assert.That(multiRes.AffectedCount, Is.EqualTo(2));
        Assert.That(File.Exists(Path.Combine(_mc0Dir, "BESCES-55573A", "A.BIN")), Is.True);
        Assert.That(File.Exists(Path.Combine(_mc0Dir, "BESCES-55573B", "B.BIN")), Is.True);
    }

    [Test]
    public void DeleteSaveAndRestoreBackup_RecoversDeletedSave()
    {
        byte[] payload = [42, 43, 44, 45];
        CreateSampleSave("BESCES-55573DEL", payload, "MotorStorm Test");

        SaveOperationResult delRes = _service.DeleteSave("BESCES-55573DEL", backupBeforeDelete: true);
        Assert.That(delRes.Succeeded, Is.True);
        Assert.That(delRes.BackupArchivePath, Is.Not.Null);
        Assert.That(Directory.Exists(Path.Combine(_mc0Dir, "BESCES-55573DEL")), Is.False);

        SaveOperationResult restoreRes = _service.RestoreBackup(delRes.BackupArchivePath!);
        Assert.That(restoreRes.Succeeded, Is.True);
        Assert.That(File.ReadAllBytes(Path.Combine(_mc0Dir, "BESCES-55573DEL", "SAVE.DAT")), Is.EqualTo(payload));
    }

    [Test]
    public void ExportAllSaves_ExportsAllSlotsIntoSingleArchive()
    {
        CreateSampleSave("BESCES-55573S1", [1, 2]);
        CreateSampleSave("BESCES-55573S2", [3, 4]);

        string allZip = Path.Combine(_tempRoot, "all_saves.zip");
        SaveOperationResult res = _service.ExportAllSaves(allZip);
        Assert.That(res.Succeeded, Is.True);
        Assert.That(res.AffectedCount, Is.EqualTo(2));

        using ZipArchive archive = ZipFile.OpenRead(allZip);
        List<string> entryNames = archive.Entries.Select(e => e.FullName).ToList();
        Assert.That(entryNames, Does.Contain("BESCES-55573S1/SAVE.DAT"));
        Assert.That(entryNames, Does.Contain("BESCES-55573S2/SAVE.DAT"));
    }
}
