using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

namespace MotorStormLauncher.Services;

public sealed record IsoValidationResult(bool IsValid, string Message, long TotalRequiredBytes);

public static class Iso9660Extractor
{
    private const int SectorSize = 2048;
    private const int PvdSector = 16;
    private const string TargetElfName = "SCES_555.73";

    private static readonly HashSet<string> RequiredRootFiles = new(StringComparer.OrdinalIgnoreCase)
    {
        "SCES_555.73",
        "SYSTEM.CNF",
        "FE.PAK",
        "MAIN.PAK"
    };

    private sealed record IsoEntry(string Name, uint Lba, uint Size, bool IsDirectory);

    public static IsoValidationResult ValidatePalIso(string isoPath)
    {
        if (string.IsNullOrWhiteSpace(isoPath) || !File.Exists(isoPath))
            return new IsoValidationResult(false, "Selected ISO file does not exist.", 0);

        try
        {
            using var fs = new FileStream(isoPath, FileMode.Open, FileAccess.Read, FileShare.Read);
            if (fs.Length < (PvdSector + 2L) * SectorSize)
                return new IsoValidationResult(false, "File is too small to be a valid PS2 ISO9660 image.", 0);

            (uint rootLba, uint rootSize, string? pvdError) = ReadPrimaryVolumeDescriptor(fs);
            if (pvdError is not null)
                return new IsoValidationResult(false, pvdError, 0);

            List<IsoEntry> rootEntries = ReadDirectory(fs, rootLba, rootSize);
            IsoEntry? elf = FindEntry(rootEntries, TargetElfName);
            if (elf is null || elf.IsDirectory)
                return new IsoValidationResult(false, $"Not a PAL MotorStorm: Arctic Edge disc ({TargetElfName} not found).", 0);

            IsoEntry? systemCnf = FindEntry(rootEntries, "SYSTEM.CNF");
            if (systemCnf is not null && !systemCnf.IsDirectory && systemCnf.Size is > 0 and <= 4096)
            {
                byte[] cnfBytes = ReadBytes(fs, systemCnf.Lba, (int)systemCnf.Size);
                string cnfText = Encoding.ASCII.GetString(cnfBytes);
                if (!cnfText.Contains(TargetElfName, StringComparison.OrdinalIgnoreCase))
                    return new IsoValidationResult(false, $"SYSTEM.CNF does not boot {TargetElfName}.", 0);
            }

            List<(IsoEntry Entry, string RelativePath)> plan = BuildExtractionPlan(fs, rootEntries);
            long totalBytes = 0;
            foreach ((IsoEntry entry, _) in plan)
                totalBytes += entry.Size;

            double sizeGb = totalBytes / (1024.0 * 1024.0 * 1024.0);
            return new IsoValidationResult(true, $"Verified PAL disc ({TargetElfName}) — {plan.Count} files ({sizeGb:F2} GB to extract)", totalBytes);
        }
        catch (Exception ex)
        {
            return new IsoValidationResult(false, $"Failed to read ISO: {ex.Message}", 0);
        }
    }

    public static async Task ExtractRequiredFilesAsync(
        string isoPath,
        string targetGameDataDir,
        IProgress<(double Percent, string Status)>? progress,
        Action<string>? log,
        CancellationToken ct)
    {
        if (string.IsNullOrWhiteSpace(isoPath) || !File.Exists(isoPath))
            throw new FileNotFoundException("ISO image not found.", isoPath);

        Directory.CreateDirectory(targetGameDataDir);

        await Task.Run(async () =>
        {
            using var fs = new FileStream(isoPath, FileMode.Open, FileAccess.Read, FileShare.Read, 1024 * 1024, useAsync: true);
            (uint rootLba, uint rootSize, string? pvdError) = ReadPrimaryVolumeDescriptor(fs);
            if (pvdError is not null)
                throw new InvalidDataException(pvdError);

            List<IsoEntry> rootEntries = ReadDirectory(fs, rootLba, rootSize);
            IsoEntry? elf = FindEntry(rootEntries, TargetElfName);
            if (elf is null || elf.IsDirectory)
                throw new InvalidDataException($"ISO does not contain {TargetElfName}.");

            List<(IsoEntry Entry, string RelativePath)> plan = BuildExtractionPlan(fs, rootEntries);
            long totalBytes = 0;
            foreach ((IsoEntry entry, _) in plan)
                totalBytes += entry.Size;

            long extractedTotal = 0;
            byte[] buffer = new byte[1024 * 1024];

            foreach ((IsoEntry entry, string relPath) in plan)
            {
                ct.ThrowIfCancellationRequested();

                string destPath = Path.Combine(targetGameDataDir, relPath);
                string? destDir = Path.GetDirectoryName(destPath);
                if (!string.IsNullOrEmpty(destDir))
                    Directory.CreateDirectory(destDir);

                log?.Invoke($"[iso] Extracting {relPath} ({entry.Size:N0} bytes)...");

                long remaining = entry.Size;
                fs.Position = (long)entry.Lba * SectorSize;

                using var outFs = new FileStream(destPath, FileMode.Create, FileAccess.Write, FileShare.None, 1024 * 1024, useAsync: true);
                while (remaining > 0)
                {
                    ct.ThrowIfCancellationRequested();
                    int toRead = (int)Math.Min(buffer.Length, remaining);
                    int read = await fs.ReadAsync(buffer.AsMemory(0, toRead), ct);
                    if (read <= 0)
                        throw new EndOfStreamException($"Unexpected EOF while extracting {relPath} from ISO.");

                    await outFs.WriteAsync(buffer.AsMemory(0, read), ct);
                    remaining -= read;
                    extractedTotal += read;

                    double pct = totalBytes > 0 ? (double)extractedTotal / totalBytes * 100.0 : 100.0;
                    progress?.Report((pct, $"Extracting {relPath} ({pct:F1}%)"));
                }
            }

            log?.Invoke($"[iso] Extracted {plan.Count} files ({extractedTotal:N0} bytes) into {targetGameDataDir}");
            progress?.Report((100.0, "ISO extraction complete."));
        }, ct);
    }

    private static List<(IsoEntry Entry, string RelativePath)> BuildExtractionPlan(FileStream fs, List<IsoEntry> rootEntries)
    {
        var result = new List<(IsoEntry, string)>();

        foreach (string reqName in RequiredRootFiles)
        {
            IsoEntry? found = FindEntry(rootEntries, reqName);
            if (found is not null && !found.IsDirectory)
                result.Add((found, found.Name));
        }

        IsoEntry? irxDir = FindEntry(rootEntries, "IRX");
        if (irxDir is not null && irxDir.IsDirectory)
        {
            List<IsoEntry> irxEntries = ReadDirectory(fs, irxDir.Lba, irxDir.Size);
            foreach (IsoEntry child in irxEntries)
            {
                if (!child.IsDirectory)
                    result.Add((child, Path.Combine("IRX", child.Name)));
            }
        }

        return result;
    }

    private static (uint RootLba, uint RootSize, string? Error) ReadPrimaryVolumeDescriptor(FileStream fs)
    {
        byte[] sector = new byte[SectorSize];
        for (int s = PvdSector; s < PvdSector + 32; s++)
        {
            long offset = (long)s * SectorSize;
            if (offset + SectorSize > fs.Length)
                break;

            fs.Position = offset;
            ReadExact(fs, sector, 0, SectorSize);

            string magic = Encoding.ASCII.GetString(sector, 1, 5);
            if (magic != "CD001")
                return (0, 0, "Invalid ISO9660 volume descriptor (CD001 signature not found; 2048-byte sector ISO required).");

            byte type = sector[0];
            if (type == 1)
            {
                // Root Directory Record starts at byte 156 (34 bytes)
                uint rootLba = BinaryPrimitives.ReadUInt32LittleEndian(sector.AsSpan(156 + 2, 4));
                uint rootSize = BinaryPrimitives.ReadUInt32LittleEndian(sector.AsSpan(156 + 10, 4));
                return (rootLba, rootSize, null);
            }
            if (type == 255)
                break;
        }

        return (0, 0, "ISO9660 Primary Volume Descriptor not found.");
    }

    private static List<IsoEntry> ReadDirectory(FileStream fs, uint dirLba, uint dirSize)
    {
        var entries = new List<IsoEntry>();
        byte[] data = ReadBytes(fs, dirLba, (int)dirSize);

        int pos = 0;
        while (pos < data.Length)
        {
            int recordLen = data[pos];
            if (recordLen == 0)
            {
                // Advance to next 2048-byte sector boundary
                int nextSector = ((pos / SectorSize) + 1) * SectorSize;
                if (nextSector <= pos)
                    break;
                pos = nextSector;
                continue;
            }

            if (pos + recordLen > data.Length || recordLen < 34)
                break;

            uint extentLba = BinaryPrimitives.ReadUInt32LittleEndian(data.AsSpan(pos + 2, 4));
            uint dataLen = BinaryPrimitives.ReadUInt32LittleEndian(data.AsSpan(pos + 10, 4));
            byte flags = data[pos + 25];
            int nameLen = data[pos + 32];

            if (nameLen > 0 && pos + 33 + nameLen <= pos + recordLen)
            {
                bool isDotOrDotDot = nameLen == 1 && (data[pos + 33] == 0x00 || data[pos + 33] == 0x01);
                if (!isDotOrDotDot)
                {
                    string rawName = Encoding.ASCII.GetString(data, pos + 33, nameLen);
                    int semiIdx = rawName.IndexOf(';');
                    if (semiIdx >= 0)
                        rawName = rawName[..semiIdx];
                    rawName = rawName.TrimEnd('.');

                    bool isDir = (flags & 0x02) != 0;
                    entries.Add(new IsoEntry(rawName, extentLba, dataLen, isDir));
                }
            }

            pos += recordLen;
        }

        return entries;
    }

    private static IsoEntry? FindEntry(List<IsoEntry> entries, string name)
    {
        foreach (IsoEntry entry in entries)
        {
            if (string.Equals(entry.Name, name, StringComparison.OrdinalIgnoreCase))
                return entry;
        }
        return null;
    }

    private static byte[] ReadBytes(FileStream fs, uint lba, int length)
    {
        byte[] buffer = new byte[length];
        fs.Position = (long)lba * SectorSize;
        ReadExact(fs, buffer, 0, length);
        return buffer;
    }

    private static void ReadExact(FileStream fs, byte[] buffer, int offset, int count)
    {
        int totalRead = 0;
        while (totalRead < count)
        {
            int read = fs.Read(buffer, offset + totalRead, count - totalRead);
            if (read <= 0)
                throw new EndOfStreamException("Unexpected end of ISO stream.");
            totalRead += read;
        }
    }
}
