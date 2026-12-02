using System;
using System.Collections.Generic;

namespace MotorStormLauncher.Services;

public enum UpdateTier
{
    Tier0NoRebuild = 0,
    Tier1GameRuntime = 1,
    Tier2Ps2Runtime = 2,
    Tier3FullRecomp = 3
}

public sealed record UpdateClassificationResult(
    UpdateTier Tier,
    IReadOnlyList<string> ChangedFiles,
    bool MsaeCMakeChanged,
    bool Ps2RecompCMakeChanged,
    bool Ps2RecompToolChanged,
    bool Ps2RuntimeOrIopChanged,
    bool RecompTomlChanged,
    bool LauncherChanged = false)
{
    public string TierDescription => Tier switch
    {
        UpdateTier.Tier0NoRebuild => "No rebuild (git pull only)",
        UpdateTier.Tier1GameRuntime => "Fast game runtime rebuild",
        UpdateTier.Tier2Ps2Runtime => "PS2 runtime / IOP rebuild",
        UpdateTier.Tier3FullRecomp => "Full recomp + rebuild",
        _ => "Unknown"
    };
}

public static class UpdateTierClassifier
{
    public static string NormalizeRepoPath(string rawPath)
    {
        if (string.IsNullOrWhiteSpace(rawPath))
            return string.Empty;

        string normalized = rawPath.Trim().Replace('\\', '/');

        while (normalized.Contains("//", StringComparison.Ordinal))
            normalized = normalized.Replace("//", "/", StringComparison.Ordinal);

        while (true)
        {
            if (normalized.StartsWith("./", StringComparison.Ordinal))
            {
                normalized = normalized[2..];
                continue;
            }

            if (normalized.StartsWith("/", StringComparison.Ordinal))
            {
                normalized = normalized[1..];
                continue;
            }

            break;
        }

        return normalized;
    }

    public static UpdateTier ClassifyPath(string rawPath)
    {
        string normalized = NormalizeRepoPath(rawPath);
        if (string.IsNullOrEmpty(normalized))
            return UpdateTier.Tier0NoRebuild;

        // Explicit Tier 0 (No Rebuild) paths
        if (normalized.EndsWith(".md", StringComparison.OrdinalIgnoreCase) ||
            string.Equals(normalized, ".gitignore", StringComparison.OrdinalIgnoreCase) ||
            normalized.EndsWith("/.gitignore", StringComparison.OrdinalIgnoreCase) ||
            normalized.StartsWith("docs/", StringComparison.OrdinalIgnoreCase) ||
            normalized.StartsWith("tools/", StringComparison.OrdinalIgnoreCase) ||
            normalized.StartsWith("launcher/", StringComparison.OrdinalIgnoreCase) ||
            (!normalized.Contains('/') &&
             normalized.StartsWith("play_msae_", StringComparison.OrdinalIgnoreCase) &&
             normalized.EndsWith(".bat", StringComparison.OrdinalIgnoreCase)) ||
            normalized.StartsWith("PS2Recomp/ps2xStudio/", StringComparison.OrdinalIgnoreCase) ||
            normalized.StartsWith("PS2Recomp/ps2xTest/", StringComparison.OrdinalIgnoreCase) ||
            normalized.StartsWith("PS2Recomp/ps2xAnalyzer/", StringComparison.OrdinalIgnoreCase))
        {
            return UpdateTier.Tier0NoRebuild;
        }

        // Tier 3 (Full Recomp + Rebuild)
        if (string.Equals(normalized, "msae_recomp/recomp.toml", StringComparison.OrdinalIgnoreCase) ||
            normalized.StartsWith("PS2Recomp/ps2xRecomp/", StringComparison.OrdinalIgnoreCase))
        {
            return UpdateTier.Tier3FullRecomp;
        }

        // Tier 2 (PS2 Runtime / IOP Rebuild)
        if (normalized.StartsWith("PS2Recomp/ps2xRuntime/", StringComparison.OrdinalIgnoreCase) ||
            normalized.StartsWith("PS2Recomp/ps2xIOP/", StringComparison.OrdinalIgnoreCase) ||
            string.Equals(normalized, "PS2Recomp/CMakeLists.txt", StringComparison.OrdinalIgnoreCase))
        {
            return UpdateTier.Tier2Ps2Runtime;
        }

        // Tier 1 (Fast Game Runtime Rebuild)
        if (normalized.StartsWith("msae_recomp/src/runtime/", StringComparison.OrdinalIgnoreCase) ||
            string.Equals(normalized, "msae_recomp/CMakeLists.txt", StringComparison.OrdinalIgnoreCase) ||
            normalized.StartsWith("msae_recomp/src/recompiled/", StringComparison.OrdinalIgnoreCase))
        {
            return UpdateTier.Tier1GameRuntime;
        }

        // Fallback for any other file under msae_recomp/
        if (normalized.StartsWith("msae_recomp/", StringComparison.OrdinalIgnoreCase))
            return UpdateTier.Tier1GameRuntime;

        return UpdateTier.Tier0NoRebuild;
    }

    public static UpdateClassificationResult ClassifyChanges(IEnumerable<string> changedPaths)
    {
        var files = new List<string>();
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

        UpdateTier highestTier = UpdateTier.Tier0NoRebuild;
        bool msaeCMakeChanged = false;
        bool ps2RecompCMakeChanged = false;
        bool ps2RecompToolChanged = false;
        bool ps2RuntimeOrIopChanged = false;
        bool recompTomlChanged = false;
        bool launcherChanged = false;

        foreach (string raw in changedPaths)
        {
            string normalized = NormalizeRepoPath(raw);
            if (string.IsNullOrEmpty(normalized) || !seen.Add(normalized))
                continue;

            files.Add(normalized);

            UpdateTier tier = ClassifyPath(normalized);
            if (tier > highestTier)
                highestTier = tier;

            if (normalized.EndsWith(".md", StringComparison.OrdinalIgnoreCase))
                continue;

            if (string.Equals(normalized, "msae_recomp/CMakeLists.txt", StringComparison.OrdinalIgnoreCase))
                msaeCMakeChanged = true;

            if (string.Equals(normalized, "PS2Recomp/CMakeLists.txt", StringComparison.OrdinalIgnoreCase))
                ps2RecompCMakeChanged = true;

            if (normalized.StartsWith("PS2Recomp/ps2xRecomp/", StringComparison.OrdinalIgnoreCase))
                ps2RecompToolChanged = true;

            if (normalized.StartsWith("PS2Recomp/ps2xRuntime/", StringComparison.OrdinalIgnoreCase) ||
                normalized.StartsWith("PS2Recomp/ps2xIOP/", StringComparison.OrdinalIgnoreCase))
            {
                ps2RuntimeOrIopChanged = true;
            }

            if (string.Equals(normalized, "msae_recomp/recomp.toml", StringComparison.OrdinalIgnoreCase))
                recompTomlChanged = true;

            if (normalized.StartsWith("launcher/", StringComparison.OrdinalIgnoreCase) &&
                !normalized.StartsWith("launcher/tests/", StringComparison.OrdinalIgnoreCase))
            {
                launcherChanged = true;
            }
        }

        return new UpdateClassificationResult(
            Tier: highestTier,
            ChangedFiles: files,
            MsaeCMakeChanged: msaeCMakeChanged,
            Ps2RecompCMakeChanged: ps2RecompCMakeChanged,
            Ps2RecompToolChanged: ps2RecompToolChanged,
            Ps2RuntimeOrIopChanged: ps2RuntimeOrIopChanged,
            RecompTomlChanged: recompTomlChanged,
            LauncherChanged: launcherChanged);
    }
}
