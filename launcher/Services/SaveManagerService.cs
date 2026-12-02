using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Text;

namespace MotorStormLauncher.Services;

public sealed class SaveSlotInfo
{
    public string FolderName { get; init; } = string.Empty;
    public string DisplayTitle { get; init; } = string.Empty;
    public string FullPath { get; init; } = string.Empty;
    public int FileCount { get; init; }
    public long TotalBytes { get; init; }
    public DateTime LastModifiedUtc { get; init; }
    public bool HasIconSys { get; init; }

    public string SizeText => TotalBytes switch
    {
        < 1024 => $"{TotalBytes} B",
        < 1024 * 1024 => $"{TotalBytes / 1024.0:0.#} KB",
        _ => $"{TotalBytes / (1024.0 * 1024.0):0.##} MB"
    };

    public string LastModifiedLocalText =>
        LastModifiedUtc == DateTime.MinValue
            ? "Unknown"
            : LastModifiedUtc.ToLocalTime().ToString("yyyy-MM-dd HH:mm", CultureInfo.CurrentCulture);

    public string SummaryLine =>
        $"{FileCount} {(FileCount == 1 ? "file" : "files")}  •  {SizeText}  •  Last saved {LastModifiedLocalText}";

    public bool ShowFolderBadge =>
        !string.Equals(DisplayTitle, FolderName, StringComparison.OrdinalIgnoreCase);
}

public sealed record SaveOperationResult(
    bool Succeeded,
    string Message,
    int AffectedCount = 0,
    string? BackupArchivePath = null);

public sealed class SaveManagerService
{
    public string Mc0Dir { get; }
    public string BackupsDir { get; }

    public SaveManagerService(string mc0Dir, string backupsDir)
    {
        if (string.IsNullOrWhiteSpace(mc0Dir))
            throw new ArgumentException("mc0 directory cannot be empty.", nameof(mc0Dir));
        if (string.IsNullOrWhiteSpace(backupsDir))
            throw new ArgumentException("backups directory cannot be empty.", nameof(backupsDir));

        Mc0Dir = Path.GetFullPath(mc0Dir);
        BackupsDir = Path.GetFullPath(backupsDir);
    }

    public static SaveManagerService CreateDefault() =>
        new(WorkspaceLocator.ResolveMc0Dir(), WorkspaceLocator.ResolveSaveBackupsDir());

    public void EnsureDirectories()
    {
        Directory.CreateDirectory(Mc0Dir);
        Directory.CreateDirectory(BackupsDir);
    }

    public IReadOnlyList<SaveSlotInfo> ListSaves()
    {
        if (!Directory.Exists(Mc0Dir))
            return [];

        var results = new List<SaveSlotInfo>();
        foreach (string dirPath in Directory.EnumerateDirectories(Mc0Dir))
        {
            var dirInfo = new DirectoryInfo(dirPath);
            if ((dirInfo.Attributes & FileAttributes.Hidden) != 0 ||
                dirInfo.Name.StartsWith(".", StringComparison.Ordinal))
            {
                continue;
            }

            FileInfo[] files = dirInfo.GetFiles("*", SearchOption.AllDirectories);
            long totalBytes = 0;
            DateTime latestUtc = dirInfo.LastWriteTimeUtc;
            foreach (FileInfo f in files)
            {
                totalBytes += f.Length;
                if (f.LastWriteTimeUtc > latestUtc)
                    latestUtc = f.LastWriteTimeUtc;
            }

            string iconSysPath = Path.Combine(dirPath, "icon.sys");
            bool hasIconSys = File.Exists(iconSysPath);
            string title = hasIconSys ? TryReadPs2IconSysTitle(iconSysPath) ?? dirInfo.Name : dirInfo.Name;

            results.Add(new SaveSlotInfo
            {
                FolderName = dirInfo.Name,
                DisplayTitle = title,
                FullPath = dirInfo.FullName,
                FileCount = files.Length,
                TotalBytes = totalBytes,
                LastModifiedUtc = latestUtc,
                HasIconSys = hasIconSys
            });
        }

        return results
            .OrderByDescending(s => s.LastModifiedUtc)
            .ThenBy(s => s.FolderName, StringComparer.OrdinalIgnoreCase)
            .ToList();
    }

    public SaveOperationResult ExportSave(string folderName, string destZipPath)
    {
        if (!IsValidSingleFolderName(folderName))
            return new SaveOperationResult(false, "Invalid save folder name.");

        string sourceDir = Path.Combine(Mc0Dir, folderName);
        if (!Directory.Exists(sourceDir))
            return new SaveOperationResult(false, $"Save '{folderName}' does not exist.");

        try
        {
            return WriteFoldersToZip([folderName], destZipPath, $"Exported '{folderName}'");
        }
        catch (Exception ex)
        {
            return new SaveOperationResult(false, $"Export failed: {ex.Message}");
        }
    }

    public SaveOperationResult ExportAllSaves(string destZipPath)
    {
        IReadOnlyList<SaveSlotInfo> saves = ListSaves();
        if (saves.Count == 0)
            return new SaveOperationResult(false, "No save folders found in Memory Card 1.");

        try
        {
            return WriteFoldersToZip(
                saves.Select(s => s.FolderName).ToList(),
                destZipPath,
                $"Exported {saves.Count} save {(saves.Count == 1 ? "slot" : "slots")}");
        }
        catch (Exception ex)
        {
            return new SaveOperationResult(false, $"Export all failed: {ex.Message}");
        }
    }

    public SaveOperationResult CreateBackup(string? folderName = null, string reason = "manual")
    {
        EnsureDirectories();
        string stamp = DateTime.Now.ToString("yyyyMMdd_HHmmss", CultureInfo.InvariantCulture);
        string safeReason = SanitizeFileNameSegment(reason, "backup");

        if (!string.IsNullOrWhiteSpace(folderName))
        {
            if (!IsValidSingleFolderName(folderName) || !Directory.Exists(Path.Combine(Mc0Dir, folderName)))
                return new SaveOperationResult(false, $"Save '{folderName}' not found for backup.");

            string safeFolder = SanitizeFileNameSegment(folderName, "save");
            string dest = MakeUniqueFilePath(BackupsDir, $"backup_{safeFolder}_{safeReason}_{stamp}.zip");
            SaveOperationResult res = WriteFoldersToZip([folderName], dest, $"Backed up '{folderName}'");
            return res with { BackupArchivePath = res.Succeeded ? dest : null };
        }

        IReadOnlyList<SaveSlotInfo> saves = ListSaves();
        if (saves.Count == 0)
            return new SaveOperationResult(false, "No saves to back up.");

        string allDest = MakeUniqueFilePath(BackupsDir, $"backup_mc0_{safeReason}_{stamp}.zip");
        SaveOperationResult allRes = WriteFoldersToZip(
            saves.Select(s => s.FolderName).ToList(),
            allDest,
            $"Backed up {saves.Count} save {(saves.Count == 1 ? "slot" : "slots")}");
        return allRes with { BackupArchivePath = allRes.Succeeded ? allDest : null };
    }

    public IReadOnlyList<FileInfo> ListBackups()
    {
        if (!Directory.Exists(BackupsDir))
            return [];

        return new DirectoryInfo(BackupsDir)
            .GetFiles("*.zip", SearchOption.TopDirectoryOnly)
            .OrderByDescending(f => f.LastWriteTimeUtc)
            .ToList();
    }

    public SaveOperationResult RestoreBackup(string backupZipPath) =>
        ImportSaveArchive(backupZipPath, backupExisting: true);

    public SaveOperationResult ImportSaveArchive(string sourceZipPath, bool backupExisting = true)
    {
        if (string.IsNullOrWhiteSpace(sourceZipPath) || !File.Exists(sourceZipPath))
            return new SaveOperationResult(false, "Selected archive file does not exist.");

        EnsureDirectories();
        string stagingRoot = Path.Combine(
            Path.GetTempPath(),
            "msae_save_import_" + Guid.NewGuid().ToString("N"));

        try
        {
            using ZipArchive archive = ZipFile.OpenRead(sourceZipPath);
            var fileEntries = new List<(ZipArchiveEntry Entry, string[] Segments)>();

            foreach (ZipArchiveEntry entry in archive.Entries)
            {
                // Skip directory entries and macOS resource fork metadata.
                if (string.IsNullOrEmpty(entry.Name) ||
                    entry.FullName.EndsWith("/", StringComparison.Ordinal) ||
                    entry.FullName.EndsWith("\\", StringComparison.Ordinal))
                {
                    continue;
                }

                if (!TrySplitSafeRelativePath(entry.FullName, out string[] segments))
                    return new SaveOperationResult(false, $"Archive contains an unsafe path: '{entry.FullName}'.");

                if (segments.Length > 0 && string.Equals(segments[0], "__MACOSX", StringComparison.OrdinalIgnoreCase))
                    continue;

                fileEntries.Add((entry, segments));
            }

            if (fileEntries.Count == 0)
                return new SaveOperationResult(false, "Archive contains no save files.");

            // Detect layout:
            // 1) mc0/<SaveFolder>/<file...> -> strip leading "mc0"
            // 2) <SaveFolder>/<file...> -> keep as-is
            // 3) Flat files at root (<file> with length 1) -> wrap into sanitized zip stem
            bool allUnderMc0 = fileEntries.All(e =>
                e.Segments.Length >= 3 &&
                string.Equals(e.Segments[0], "mc0", StringComparison.OrdinalIgnoreCase));

            bool allFlat = fileEntries.All(e => e.Segments.Length == 1);
            string fallbackFolder = SanitizeFileNameSegment(
                Path.GetFileNameWithoutExtension(sourceZipPath),
                "IMPORTED_SAVE");

            Directory.CreateDirectory(stagingRoot);
            var stagedFolders = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

            foreach ((ZipArchiveEntry entry, string[] rawSegments) in fileEntries)
            {
                string[] normalizedSegments;
                if (allUnderMc0)
                {
                    normalizedSegments = rawSegments[1..];
                }
                else if (allFlat)
                {
                    normalizedSegments = [fallbackFolder, rawSegments[0]];
                }
                else
                {
                    if (rawSegments.Length < 2)
                        continue; // Ignore stray root-level metadata files like README.txt
                    normalizedSegments = rawSegments;
                }

                string targetFolder = normalizedSegments[0];
                if (!IsValidSingleFolderName(targetFolder))
                    return new SaveOperationResult(false, $"Invalid save folder name '{targetFolder}' in archive.");

                stagedFolders.Add(targetFolder);

                string destFile = Path.GetFullPath(Path.Combine([stagingRoot, .. normalizedSegments]));
                string stagingPrefix = stagingRoot.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar) +
                                         Path.DirectorySeparatorChar;
                if (!destFile.StartsWith(stagingPrefix, StringComparison.OrdinalIgnoreCase))
                    return new SaveOperationResult(false, $"Archive entry escapes staging directory: '{entry.FullName}'.");

                Directory.CreateDirectory(Path.GetDirectoryName(destFile)!);
                entry.ExtractToFile(destFile, overwrite: true);
            }

            if (stagedFolders.Count == 0)
                return new SaveOperationResult(false, "Archive did not contain any valid PS2 save folders.");

            return CommitStagedFolders(stagingRoot, stagedFolders, backupExisting, "pre_import");
        }
        catch (InvalidDataException)
        {
            return new SaveOperationResult(false, "Selected file is not a valid .zip archive.");
        }
        catch (Exception ex)
        {
            return new SaveOperationResult(false, $"Import failed: {ex.Message}");
        }
        finally
        {
            TryDeleteDirectory(stagingRoot);
        }
    }

    public SaveOperationResult ImportSaveFolder(string sourceFolderPath, bool backupExisting = true)
    {
        if (string.IsNullOrWhiteSpace(sourceFolderPath) || !Directory.Exists(sourceFolderPath))
            return new SaveOperationResult(false, "Selected folder does not exist.");

        EnsureDirectories();
        string fullSource = Path.GetFullPath(sourceFolderPath)
            .TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);

        if (string.Equals(fullSource, Mc0Dir, StringComparison.OrdinalIgnoreCase))
            return new SaveOperationResult(false, "Selected folder is already the active Memory Card 1 directory.");

        string stagingRoot = Path.Combine(
            Path.GetTempPath(),
            "msae_folder_import_" + Guid.NewGuid().ToString("N"));

        try
        {
            Directory.CreateDirectory(stagingRoot);
            var stagedFolders = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

            string[] directFiles = Directory.GetFiles(fullSource, "*", SearchOption.TopDirectoryOnly);
            string[] directSubdirs = Directory.GetDirectories(fullSource);

            // If the user picked an entire mc0-style directory (no top-level files, >=1 subdirectories),
            // import each save subdirectory inside it; otherwise import the selected folder itself as one save slot.
            if (directFiles.Length == 0 && directSubdirs.Length > 0)
            {
                foreach (string subDir in directSubdirs)
                {
                    string name = Path.GetFileName(subDir);
                    if (!IsValidSingleFolderName(name) || name.StartsWith(".", StringComparison.Ordinal))
                        continue;

                    if (Directory.GetFiles(subDir, "*", SearchOption.AllDirectories).Length == 0)
                        continue;

                    CopyDirectoryRecursive(subDir, Path.Combine(stagingRoot, name));
                    stagedFolders.Add(name);
                }
            }
            else
            {
                string folderName = Path.GetFileName(fullSource);
                if (!IsValidSingleFolderName(folderName))
                    return new SaveOperationResult(false, $"Invalid save folder name '{folderName}'.");

                if (Directory.GetFiles(fullSource, "*", SearchOption.AllDirectories).Length == 0)
                    return new SaveOperationResult(false, "Selected folder contains no files.");

                CopyDirectoryRecursive(fullSource, Path.Combine(stagingRoot, folderName));
                stagedFolders.Add(folderName);
            }

            if (stagedFolders.Count == 0)
                return new SaveOperationResult(false, "Selected folder contains no valid save data.");

            return CommitStagedFolders(stagingRoot, stagedFolders, backupExisting, "pre_import");
        }
        catch (Exception ex)
        {
            return new SaveOperationResult(false, $"Folder import failed: {ex.Message}");
        }
        finally
        {
            TryDeleteDirectory(stagingRoot);
        }
    }

    public SaveOperationResult DeleteSave(string folderName, bool backupBeforeDelete = true)
    {
        if (!IsValidSingleFolderName(folderName))
            return new SaveOperationResult(false, "Invalid save folder name.");

        string targetDir = Path.Combine(Mc0Dir, folderName);
        if (!Directory.Exists(targetDir))
            return new SaveOperationResult(false, $"Save '{folderName}' does not exist.");

        string? backupPath = null;
        if (backupBeforeDelete)
        {
            SaveOperationResult backupRes = CreateBackup(folderName, "pre_delete");
            if (!backupRes.Succeeded)
                return new SaveOperationResult(false, $"Delete aborted because pre-delete backup failed: {backupRes.Message}");
            backupPath = backupRes.BackupArchivePath;
        }

        try
        {
            Directory.Delete(targetDir, recursive: true);
            string msg = backupPath is not null
                ? $"Deleted '{folderName}' (backup saved to {Path.GetFileName(backupPath)})."
                : $"Deleted '{folderName}'.";
            return new SaveOperationResult(true, msg, 1, backupPath);
        }
        catch (Exception ex)
        {
            return new SaveOperationResult(false, $"Delete failed: {ex.Message}", 0, backupPath);
        }
    }

    private SaveOperationResult CommitStagedFolders(
        string stagingRoot,
        HashSet<string> stagedFolders,
        bool backupExisting,
        string backupReason)
    {
        string? backupPath = null;
        if (backupExisting)
        {
            List<string> conflicting = stagedFolders
                .Where(f => Directory.Exists(Path.Combine(Mc0Dir, f)))
                .ToList();

            if (conflicting.Count > 0)
            {
                SaveOperationResult backupRes = conflicting.Count == 1
                    ? CreateBackup(conflicting[0], backupReason)
                    : CreateBackup(null, backupReason);
                if (!backupRes.Succeeded)
                    return new SaveOperationResult(false, $"Import aborted because pre-import backup failed: {backupRes.Message}");
                backupPath = backupRes.BackupArchivePath;
            }
        }

        foreach (string folderName in stagedFolders)
        {
            string stagedDir = Path.Combine(stagingRoot, folderName);
            string destDir = Path.Combine(Mc0Dir, folderName);
            if (Directory.Exists(destDir))
                Directory.Delete(destDir, recursive: true);

            CopyDirectoryRecursive(stagedDir, destDir);
        }

        string msg = backupPath is not null
            ? $"Imported {stagedFolders.Count} save {(stagedFolders.Count == 1 ? "slot" : "slots")} (previous save backed up to {Path.GetFileName(backupPath)})."
            : $"Imported {stagedFolders.Count} save {(stagedFolders.Count == 1 ? "slot" : "slots")}.";
        return new SaveOperationResult(true, msg, stagedFolders.Count, backupPath);
    }

    private SaveOperationResult WriteFoldersToZip(
        IReadOnlyList<string> folderNames,
        string destZipPath,
        string successPrefix)
    {
        string? destDir = Path.GetDirectoryName(Path.GetFullPath(destZipPath));
        if (!string.IsNullOrEmpty(destDir))
            Directory.CreateDirectory(destDir);

        string tempZip = Path.Combine(
            destDir ?? Path.GetTempPath(),
            $".tmp_{Guid.NewGuid():N}.zip");

        int fileCount = 0;
        try
        {
            using (FileStream fs = File.Create(tempZip))
            using (var archive = new ZipArchive(fs, ZipArchiveMode.Create))
            {
                foreach (string folderName in folderNames)
                {
                    string folderPath = Path.Combine(Mc0Dir, folderName);
                    if (!Directory.Exists(folderPath))
                        continue;

                    foreach (string filePath in Directory.EnumerateFiles(folderPath, "*", SearchOption.AllDirectories))
                    {
                        string relPath = Path.GetRelativePath(Mc0Dir, filePath).Replace('\\', '/');
                        archive.CreateEntryFromFile(filePath, relPath, CompressionLevel.Optimal);
                        fileCount++;
                    }
                }
            }

            if (fileCount == 0)
            {
                File.Delete(tempZip);
                return new SaveOperationResult(false, "Selected save folder contains no files to export.");
            }

            File.Move(tempZip, destZipPath, overwrite: true);
            return new SaveOperationResult(
                true,
                $"{successPrefix} ({fileCount} {(fileCount == 1 ? "file" : "files")}) to '{Path.GetFileName(destZipPath)}'.",
                folderNames.Count);
        }
        catch
        {
            if (File.Exists(tempZip))
                File.Delete(tempZip);
            throw;
        }
    }

    internal static string? TryReadPs2IconSysTitle(string iconSysPath)
    {
        try
        {
            byte[] data = File.ReadAllBytes(iconSysPath);
            // PS2 icon.sys layout:
            //   0x00..0x03: "PS2D"
            //   0x06..0x07: uint16 line-break byte offset in title (usually 0..68)
            //   0xC0..0x103: 68-byte Shift-JIS title (null-terminated)
            if (data.Length < 0x104 ||
                data[0] != (byte)'P' || data[1] != (byte)'S' ||
                data[2] != (byte)'2' || data[3] != (byte)'D')
            {
                return null;
            }

            int lineBreakOffset = BitConverter.ToUInt16(data, 0x06);
            ReadOnlySpan<byte> titleBytes = data.AsSpan(0xC0, 68);
            int nullIdx = titleBytes.IndexOf((byte)0);
            if (nullIdx >= 0)
                titleBytes = titleBytes[..nullIdx];

            if (titleBytes.IsEmpty)
                return null;

            string decoded;
            if (lineBreakOffset > 0 && lineBreakOffset < titleBytes.Length)
            {
                string line1 = DecodePs2ShiftJisTitle(titleBytes[..lineBreakOffset]).Trim();
                string line2 = DecodePs2ShiftJisTitle(titleBytes[lineBreakOffset..]).Trim();
                decoded = string.IsNullOrEmpty(line2) ? line1 : $"{line1} — {line2}";
            }
            else
            {
                decoded = DecodePs2ShiftJisTitle(titleBytes).Trim();
            }

            return string.IsNullOrWhiteSpace(decoded) ? null : decoded;
        }
        catch
        {
            return null;
        }
    }

    private static string DecodePs2ShiftJisTitle(ReadOnlySpan<byte> bytes)
    {
        // PS2 icon.sys titles commonly use Shift-JIS fullwidth ASCII (0x82xx / 0x81xx)
        // as well as plain ASCII. Try Windows Shift-JIS (CP932) if registered, and
        // normalize fullwidth ASCII + spaces so titles always render cleanly.
        try
        {
            Encoding.RegisterProvider(CodePagesEncodingProvider.Instance);
            string s = Encoding.GetEncoding(932).GetString(bytes);
            return NormalizeFullwidthAscii(s);
        }
        catch
        {
            // Fallback: decode plain ASCII and common Shift-JIS fullwidth ASCII (0x81 0x40 space, 0x82 0x4F..0x9A)
            var sb = new StringBuilder(bytes.Length);
            for (int i = 0; i < bytes.Length; i++)
            {
                byte b = bytes[i];
                if (b is >= 0x20 and <= 0x7E)
                {
                    sb.Append((char)b);
                }
                else if (i + 1 < bytes.Length)
                {
                    byte b2 = bytes[i + 1];
                    if (b == 0x81 && b2 == 0x40)
                    {
                        sb.Append(' ');
                        i++;
                    }
                    else if (b == 0x82 && b2 is >= 0x4F and <= 0x58)
                    {
                        sb.Append((char)('0' + (b2 - 0x4F)));
                        i++;
                    }
                    else if (b == 0x82 && b2 is >= 0x60 and <= 0x79)
                    {
                        sb.Append((char)('A' + (b2 - 0x60)));
                        i++;
                    }
                    else if (b == 0x82 && b2 is >= 0x81 and <= 0x9A)
                    {
                        sb.Append((char)('a' + (b2 - 0x81)));
                        i++;
                    }
                }
            }
            return sb.ToString();
        }
    }

    private static string NormalizeFullwidthAscii(string input)
    {
        var sb = new StringBuilder(input.Length);
        foreach (char ch in input)
        {
            if (ch == '\u3000')
                sb.Append(' ');
            else if (ch is >= '\uFF01' and <= '\uFF5E')
                sb.Append((char)(ch - 0xFEE0));
            else
                sb.Append(ch);
        }
        return sb.ToString();
    }

    private static bool TrySplitSafeRelativePath(string rawEntryName, out string[] segments)
    {
        segments = [];
        if (string.IsNullOrWhiteSpace(rawEntryName) || Path.IsPathRooted(rawEntryName))
            return false;

        string normalized = rawEntryName.Replace('\\', '/').TrimStart('/');
        if (normalized.Contains(':', StringComparison.Ordinal))
            return false;

        string[] parts = normalized.Split('/', StringSplitOptions.RemoveEmptyEntries);
        if (parts.Length == 0)
            return false;

        foreach (string part in parts)
        {
            if (part is "." or ".." || part.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0)
                return false;
        }

        segments = parts;
        return true;
    }

    private static bool IsValidSingleFolderName(string? name)
    {
        if (string.IsNullOrWhiteSpace(name))
            return false;
        if (name is "." or "..")
            return false;
        if (name.Contains('/') || name.Contains('\\') || name.Contains(':'))
            return false;
        return name.IndexOfAny(Path.GetInvalidFileNameChars()) < 0;
    }

    private static string SanitizeFileNameSegment(string raw, string fallback)
    {
        if (string.IsNullOrWhiteSpace(raw))
            return fallback;

        char[] invalid = Path.GetInvalidFileNameChars();
        var sb = new StringBuilder(raw.Length);
        foreach (char c in raw.Trim())
        {
            sb.Append(Array.IndexOf(invalid, c) >= 0 ? '_' : c);
        }
        string result = sb.ToString().Trim('.', ' ');
        return string.IsNullOrEmpty(result) ? fallback : result;
    }

    private static string MakeUniqueFilePath(string directory, string fileName)
    {
        string candidate = Path.Combine(directory, fileName);
        if (!File.Exists(candidate))
            return candidate;

        string stem = Path.GetFileNameWithoutExtension(fileName);
        string ext = Path.GetExtension(fileName);
        for (int i = 1; i < 1000; i++)
        {
            string next = Path.Combine(directory, $"{stem}_{i}{ext}");
            if (!File.Exists(next))
                return next;
        }
        return Path.Combine(directory, $"{stem}_{Guid.NewGuid():N}{ext}");
    }

    private static void CopyDirectoryRecursive(string sourceDir, string destDir)
    {
        Directory.CreateDirectory(destDir);
        foreach (string file in Directory.GetFiles(sourceDir, "*", SearchOption.TopDirectoryOnly))
        {
            File.Copy(file, Path.Combine(destDir, Path.GetFileName(file)), overwrite: true);
        }
        foreach (string subDir in Directory.GetDirectories(sourceDir))
        {
            CopyDirectoryRecursive(subDir, Path.Combine(destDir, Path.GetFileName(subDir)));
        }
    }

    private static void TryDeleteDirectory(string path)
    {
        try
        {
            if (Directory.Exists(path))
                Directory.Delete(path, recursive: true);
        }
        catch
        {
            // Best-effort cleanup of temp staging dir.
        }
    }
}
