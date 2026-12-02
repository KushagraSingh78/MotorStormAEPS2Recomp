using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;

namespace MotorStormLauncher.Services;

public sealed class DetectedTexturePackInfo
{
    public string ZipPath { get; init; } = string.Empty;
    public string FileName { get; init; } = string.Empty;
    public int PngCount { get; init; }
    public long TotalBytes { get; init; }

    public string SizeText => TotalBytes switch
    {
        < 1024 => $"{TotalBytes} B",
        < 1024 * 1024 => $"{TotalBytes / 1024.0:0.#} KB",
        _ => $"{TotalBytes / (1024.0 * 1024.0):0.##} MB"
    };

    public string SummaryLine => $"{FileName}  •  {PngCount} PNG {(PngCount == 1 ? "texture" : "textures")}  •  {SizeText}";
}

public sealed record TextureDumpProgress(int Processed, int Total, int DumpedUnique, string Message);

public sealed record TexturePackResult(bool Succeeded, string Message, int AffectedCount = 0);

public sealed class TexturePackService
{
    public string TexturesRootDir { get; }
    public string DumpDir { get; }
    public string ReplacementDir { get; }

    public TexturePackService(string texturesRootDir)
    {
        if (string.IsNullOrWhiteSpace(texturesRootDir))
            throw new ArgumentException("Textures root directory cannot be empty.", nameof(texturesRootDir));

        TexturesRootDir = Path.GetFullPath(texturesRootDir);
        DumpDir = Path.Combine(TexturesRootDir, "dump");
        ReplacementDir = Path.Combine(TexturesRootDir, "replacement");
    }

    public static TexturePackService CreateDefault() => new(WorkspaceLocator.ResolveTexturesRootDir());

    public void EnsureDirectories()
    {
        Directory.CreateDirectory(TexturesRootDir);
        Directory.CreateDirectory(DumpDir);
        Directory.CreateDirectory(ReplacementDir);
    }

    public int CountDumpPngs() => CountPngFiles(DumpDir);

    public int CountReplacementPngs() => CountPngFiles(ReplacementDir);

    public IReadOnlyList<DetectedTexturePackInfo> DetectZipPacks()
    {
        var results = new List<DetectedTexturePackInfo>();
        if (!Directory.Exists(TexturesRootDir))
            return results;

        var candidateDirs = new List<string> { TexturesRootDir };
        string packsSubDir = Path.Combine(TexturesRootDir, "packs");
        if (Directory.Exists(packsSubDir))
            candidateDirs.Add(packsSubDir);

        var seenPaths = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (string dir in candidateDirs)
        {
            foreach (string zipPath in Directory.EnumerateFiles(dir, "*.zip", SearchOption.TopDirectoryOnly))
            {
                string fullZip = Path.GetFullPath(zipPath);
                if (!seenPaths.Add(fullZip))
                    continue;

                try
                {
                    int pngCount = CountPackReplacementPngs(fullZip);
                    if (pngCount <= 0)
                        continue;

                    var fi = new FileInfo(fullZip);
                    results.Add(new DetectedTexturePackInfo
                    {
                        ZipPath = fullZip,
                        FileName = fi.Name,
                        PngCount = pngCount,
                        TotalBytes = fi.Length
                    });
                }
                catch
                {
                    // Skip unreadable/corrupt zip files during discovery.
                }
            }
        }

        return results
            .OrderBy(p => p.FileName, StringComparer.OrdinalIgnoreCase)
            .ToList();
    }

    public TexturePackResult InstallTexturePackZip(string zipPath)
    {
        if (string.IsNullOrWhiteSpace(zipPath) || !File.Exists(zipPath))
            return new TexturePackResult(false, "Selected texture pack archive was not found.");

        EnsureDirectories();
        string fullReplacementDir = Path.GetFullPath(ReplacementDir);
        if (!fullReplacementDir.EndsWith(Path.DirectorySeparatorChar))
            fullReplacementDir += Path.DirectorySeparatorChar;

        try
        {
            using ZipArchive archive = ZipFile.OpenRead(zipPath);
            List<ZipArchiveEntry> entries = SelectReplacementEntries(archive);
            if (entries.Count == 0)
            {
                return new TexturePackResult(
                    false,
                    "No replacement PNGs found. Expected 'replacements/<file_name>.png' inside the zip.");
            }

            int installed = 0;
            foreach (ZipArchiveEntry entry in entries)
            {
                string fileName = Path.GetFileName(entry.FullName.Replace('\\', '/'));
                if (string.IsNullOrWhiteSpace(fileName) ||
                    !fileName.EndsWith(".png", StringComparison.OrdinalIgnoreCase))
                {
                    continue;
                }

                string destPath = Path.GetFullPath(Path.Combine(ReplacementDir, fileName));
                if (!destPath.StartsWith(fullReplacementDir, StringComparison.OrdinalIgnoreCase))
                    return new TexturePackResult(false, $"Blocked unsafe zip entry path: '{entry.FullName}'.");

                entry.ExtractToFile(destPath, overwrite: true);
                installed++;
            }

            if (installed == 0)
            {
                return new TexturePackResult(false, "Archive did not contain any valid PNG files under replacements/.");
            }

            return new TexturePackResult(
                true,
                $"Installed {installed} replacement {(installed == 1 ? "texture" : "textures")} from '{Path.GetFileName(zipPath)}'.",
                installed);
        }
        catch (Exception ex)
        {
            return new TexturePackResult(false, $"Failed to install texture pack: {ex.Message}");
        }
    }

    public TexturePackResult ClearReplacements()
    {
        if (!Directory.Exists(ReplacementDir))
            return new TexturePackResult(true, "No replacement textures to clear.", 0);

        try
        {
            int removed = 0;
            foreach (string png in Directory.EnumerateFiles(ReplacementDir, "*.png", SearchOption.AllDirectories))
            {
                File.Delete(png);
                removed++;
            }
            return new TexturePackResult(
                true,
                removed == 0 ? "Replacement folder is already empty." : $"Cleared {removed} replacement {(removed == 1 ? "texture" : "textures")}.",
                removed);
        }
        catch (Exception ex)
        {
            return new TexturePackResult(false, $"Failed to clear replacements: {ex.Message}");
        }
    }

    public async Task<TexturePackResult> DumpAllTexturesAsync(
        string exePath,
        string gameDataDir,
        IProgress<TextureDumpProgress>? progress = null,
        CancellationToken ct = default)
    {
        if (string.IsNullOrWhiteSpace(exePath) || !File.Exists(exePath))
            return new TexturePackResult(false, "msae_recomp.exe not found. Build or install the game first.");

        if (string.IsNullOrWhiteSpace(gameDataDir) || !Directory.Exists(gameDataDir))
            return new TexturePackResult(false, "game_data folder with FE.PAK / MAIN.PAK not found.");

        EnsureDirectories();

        var psi = new ProcessStartInfo
        {
            FileName = exePath,
            Arguments = $"--dump-textures \"{gameDataDir}\" \"{DumpDir}\"",
            WorkingDirectory = Path.GetDirectoryName(exePath) ?? TexturesRootDir,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            CreateNoWindow = true
        };

        using var proc = Process.Start(psi);
        if (proc is null)
            return new TexturePackResult(false, "Failed to start texture dumper process.");

        using CancellationTokenRegistration reg = ct.Register(() =>
        {
            try
            {
                if (!proc.HasExited)
                    proc.Kill(entireProcessTree: true);
            }
            catch
            {
                // Ignore kill race.
            }
        });

        int dumpedFinal = 0;
        int totalFinal = 0;
        string? line;
        while ((line = await proc.StandardOutput.ReadLineAsync(ct)) is not null)
        {
            if (line.StartsWith("DUMP_PROGRESS ", StringComparison.Ordinal))
            {
                string[] parts = line.Split(' ', StringSplitOptions.RemoveEmptyEntries);
                if (parts.Length >= 4 &&
                    int.TryParse(parts[1], NumberStyles.Integer, CultureInfo.InvariantCulture, out int procCount) &&
                    int.TryParse(parts[2], NumberStyles.Integer, CultureInfo.InvariantCulture, out int totalCount) &&
                    int.TryParse(parts[3], NumberStyles.Integer, CultureInfo.InvariantCulture, out int dumpedCount))
                {
                    dumpedFinal = dumpedCount;
                    totalFinal = totalCount;
                    progress?.Report(new TextureDumpProgress(
                        procCount,
                        totalCount,
                        dumpedCount,
                        $"Dumping textures... {procCount}/{totalCount} ({dumpedCount} unique PNGs)"));
                }
            }
            else if (line.StartsWith("DUMP_DONE ", StringComparison.Ordinal))
            {
                foreach (string token in line.Split(' ', StringSplitOptions.RemoveEmptyEntries))
                {
                    if (token.StartsWith("dumped=", StringComparison.Ordinal) &&
                        int.TryParse(token.Substring(7), NumberStyles.Integer, CultureInfo.InvariantCulture, out int d))
                    {
                        dumpedFinal = d;
                    }
                    else if (token.StartsWith("total=", StringComparison.Ordinal) &&
                             int.TryParse(token.Substring(6), NumberStyles.Integer, CultureInfo.InvariantCulture, out int t))
                    {
                        totalFinal = t;
                    }
                }
            }
        }

        string err = await proc.StandardError.ReadToEndAsync(ct);
        await proc.WaitForExitAsync(ct);

        if (proc.ExitCode != 0)
        {
            string reason = string.IsNullOrWhiteSpace(err) ? $"exit code {proc.ExitCode}" : err.Trim();
            return new TexturePackResult(false, $"Texture dump failed: {reason}");
        }

        return new TexturePackResult(
            true,
            $"Dumped {dumpedFinal} unique textures (from {totalFinal} PAK entries) to Textures/dump.",
            dumpedFinal);
    }

    private static int CountPngFiles(string dir)
    {
        if (!Directory.Exists(dir))
            return 0;

        try
        {
            return Directory.EnumerateFiles(dir, "*.png", SearchOption.TopDirectoryOnly).Count();
        }
        catch
        {
            return 0;
        }
    }

    private static int CountPackReplacementPngs(string zipPath)
    {
        using ZipArchive archive = ZipFile.OpenRead(zipPath);
        return SelectReplacementEntries(archive).Count;
    }

    private static List<ZipArchiveEntry> SelectReplacementEntries(ZipArchive archive)
    {
        var matches = new List<ZipArchiveEntry>();
        foreach (ZipArchiveEntry entry in archive.Entries)
        {
            if (string.IsNullOrEmpty(entry.Name))
                continue;

            string norm = entry.FullName.Replace('\\', '/').TrimStart('/');
            if (!norm.EndsWith(".png", StringComparison.OrdinalIgnoreCase))
                continue;

            if (IsReplacementPath(norm))
                matches.Add(entry);
        }
        return matches;
    }

    private static bool IsReplacementPath(string normalizedPath)
    {
        string[] segments = normalizedPath.Split('/', StringSplitOptions.RemoveEmptyEntries);
        if (segments.Length < 2)
            return false;

        // Accept replacements/<file>.png, replacement/<file>.png, or <root>/replacements/<file>.png
        for (int i = 0; i < segments.Length - 1; i++)
        {
            if (string.Equals(segments[i], "replacements", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(segments[i], "replacement", StringComparison.OrdinalIgnoreCase))
            {
                return true;
            }
        }
        return false;
    }
}
