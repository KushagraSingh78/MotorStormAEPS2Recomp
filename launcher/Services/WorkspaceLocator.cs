using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text.Json;
using Microsoft.Win32;

namespace MotorStormLauncher.Services;

public sealed record VisualStudioInfo(string GeneratorName, string InstallationPath, string Version);

public static class WorkspaceLocator
{
    public const string RepoCloneUrl = "https://github.com/KushagraSingh78/MotorStormAEPS2Recomp.git";
    public const string RepoZipUrl = "https://github.com/KushagraSingh78/MotorStormAEPS2Recomp/archive/refs/heads/main.zip";

    public static string LauncherDir =>
        AppContext.BaseDirectory.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);

    public static string LocalExePath => Path.Combine(LauncherDir, "msae_recomp.exe");

    public static string LocalGameDataDir => Path.Combine(LauncherDir, "game_data");

    public static string LocalElfPath => Path.Combine(LocalGameDataDir, "SCES_555.73");

    public static string LocalSourceDir => Path.Combine(LauncherDir, "source");

    public static string LocalToolsDir => Path.Combine(LauncherDir, "tools");

    public static string GetRepoBuiltExePath(string repoRoot) =>
        Path.Combine(repoRoot, "msae_recomp", "build", "Release", "msae_recomp.exe");

    public static string GetRepoElfPath(string repoRoot) =>
        Path.Combine(repoRoot, "game_data", "SCES_555.73");

    public static string? ResolvePlayableExePath()
    {
        if (File.Exists(LocalExePath))
            return LocalExePath;

        string? repoRoot = FindRepoRoot();
        if (!string.IsNullOrEmpty(repoRoot))
        {
            string repoExe = GetRepoBuiltExePath(repoRoot);
            if (File.Exists(repoExe))
                return repoExe;
        }

        return null;
    }

    public static string? ResolvePlayableElfPath()
    {
        if (File.Exists(LocalElfPath))
            return LocalElfPath;

        string? repoRoot = FindRepoRoot();
        if (!string.IsNullOrEmpty(repoRoot))
        {
            string repoElf = GetRepoElfPath(repoRoot);
            if (File.Exists(repoElf))
                return repoElf;
        }

        return null;
    }

    public static string ResolveGameWorkingDirectory()
    {
        if (File.Exists(LocalExePath))
            return LauncherDir;

        return FindRepoRoot() ?? LauncherDir;
    }

    public static string ResolveSavesRootDir()
    {
        if (File.Exists(LocalExePath))
            return Path.Combine(LauncherDir, "saves");

        return Path.Combine(FindRepoRoot() ?? LauncherDir, "saves");
    }

    public static string ResolveMc0Dir() => Path.Combine(ResolveSavesRootDir(), "mc0");

    public static string ResolveSaveBackupsDir() => Path.Combine(ResolveSavesRootDir(), "backups");

    public static string ResolveTexturesRootDir()
    {
        if (File.Exists(LocalExePath))
            return Path.Combine(LauncherDir, "Textures");

        return Path.Combine(FindRepoRoot() ?? LauncherDir, "Textures");
    }

    public static string ResolveTexturesDumpDir() => Path.Combine(ResolveTexturesRootDir(), "dump");

    public static string ResolveTexturesReplacementDir() => Path.Combine(ResolveTexturesRootDir(), "replacement");

    public static string ResolveDefaultMusicDir() => Path.Combine(LauncherDir, "Music");

    public static string ResolveCustomMusicDir(string? configuredDir) =>
        !string.IsNullOrWhiteSpace(configuredDir) ? configuredDir.Trim() : ResolveDefaultMusicDir();

    public static string? ResolvePlayableGameDataDir()
    {
        if (File.Exists(Path.Combine(LocalGameDataDir, "FE.PAK")) ||
            File.Exists(Path.Combine(LocalGameDataDir, "MAIN.PAK")))
        {
            return LocalGameDataDir;
        }

        string? repoRoot = FindRepoRoot();
        if (!string.IsNullOrEmpty(repoRoot))
        {
            string repoGameData = Path.Combine(repoRoot, "game_data");
            if (File.Exists(Path.Combine(repoGameData, "FE.PAK")) ||
                File.Exists(Path.Combine(repoGameData, "MAIN.PAK")))
            {
                return repoGameData;
            }
        }

        return null;
    }

    public static bool IsInstalled() =>
        !string.IsNullOrEmpty(ResolvePlayableExePath()) && !string.IsNullOrEmpty(ResolvePlayableElfPath());

    public static bool IsGitRepository(string? dirPath)
    {
        if (string.IsNullOrWhiteSpace(dirPath) || !Directory.Exists(dirPath))
            return false;

        string gitPath = Path.Combine(dirPath, ".git");
        return Directory.Exists(gitPath) || File.Exists(gitPath);
    }

    public static bool IsRepoRoot(string? dirPath)
    {
        if (string.IsNullOrWhiteSpace(dirPath) || !Directory.Exists(dirPath))
            return false;

        string cmakePath = Path.Combine(dirPath, "msae_recomp", "CMakeLists.txt");
        string ps2RecompDir = Path.Combine(dirPath, "PS2Recomp");
        return File.Exists(cmakePath) && Directory.Exists(ps2RecompDir);
    }

    public static string? FindRepoRoot()
    {
        if (IsRepoRoot(LocalSourceDir))
            return LocalSourceDir;

        string[] seeds = [LauncherDir, Directory.GetCurrentDirectory()];
        var visited = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

        foreach (string seed in seeds)
        {
            if (string.IsNullOrWhiteSpace(seed))
                continue;

            DirectoryInfo? dir = new DirectoryInfo(seed);
            while (dir is not null)
            {
                if (visited.Add(dir.FullName) && IsRepoRoot(dir.FullName))
                    return dir.FullName;
                dir = dir.Parent;
            }
        }

        return null;
    }

    public static string? FindGitExe()
    {
        string? fromPath = FindOnPath("git.exe");
        if (!string.IsNullOrEmpty(fromPath))
            return fromPath;

        string programFiles = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles);
        string programFilesX86 = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86);
        string localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);

        string[] candidates =
        [
            Path.Combine(programFiles, "Git", "cmd", "git.exe"),
            Path.Combine(programFiles, "Git", "bin", "git.exe"),
            Path.Combine(programFilesX86, "Git", "cmd", "git.exe"),
            Path.Combine(localAppData, "Programs", "Git", "cmd", "git.exe")
        ];

        foreach (string path in candidates)
        {
            if (File.Exists(path))
                return path;
        }

        return null;
    }

    public static string? FindWingetExe()
    {
        string? fromPath = FindOnPath("winget.exe");
        if (!string.IsNullOrEmpty(fromPath))
            return fromPath;

        string localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        string candidate = Path.Combine(localAppData, "Microsoft", "WindowsApps", "winget.exe");
        return File.Exists(candidate) ? candidate : null;
    }

    public static string? FindVsWhereExe()
    {
        string programFilesX86 = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86);
        string candidate = Path.Combine(programFilesX86, "Microsoft Visual Studio", "Installer", "vswhere.exe");
        return File.Exists(candidate) ? candidate : null;
    }

    public static string MapVisualStudioVersionToGenerator(string? version)
    {
        if (!string.IsNullOrWhiteSpace(version))
        {
            string majorPart = version.Split('.')[0];
            if (int.TryParse(majorPart, out int major))
            {
                return major switch
                {
                    18 => "Visual Studio 18 2026",
                    17 => "Visual Studio 17 2022",
                    16 => "Visual Studio 16 2019",
                    _ when major > 18 => "Visual Studio 18 2026",
                    _ => "Visual Studio 17 2022"
                };
            }
        }

        return "Visual Studio 17 2022";
    }

    public static IReadOnlyList<VisualStudioInfo> ParseVsWhereJson(string json, bool verifyDirectoryExists = true)
    {
        var results = new List<VisualStudioInfo>();
        if (string.IsNullOrWhiteSpace(json))
            return results;

        try
        {
            using JsonDocument doc = JsonDocument.Parse(json);
            if (doc.RootElement.ValueKind != JsonValueKind.Array)
                return results;

            var seenPaths = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (JsonElement item in doc.RootElement.EnumerateArray())
            {
                if (item.ValueKind != JsonValueKind.Object)
                    continue;

                string? installPath = item.TryGetProperty("installationPath", out JsonElement p)
                    ? p.GetString()
                    : null;
                string? version = item.TryGetProperty("installationVersion", out JsonElement v)
                    ? v.GetString()
                    : null;

                if (string.IsNullOrWhiteSpace(installPath))
                    continue;

                string trimmedPath = installPath.Trim();
                if (verifyDirectoryExists && !Directory.Exists(trimmedPath))
                    continue;

                if (!seenPaths.Add(trimmedPath))
                    continue;

                string generator = MapVisualStudioVersionToGenerator(version);
                results.Add(new VisualStudioInfo(generator, trimmedPath, version?.Trim() ?? string.Empty));
            }
        }
        catch
        {
            // Ignore malformed vswhere JSON; caller falls back to property query.
        }

        return results;
    }

    public static IReadOnlyList<VisualStudioInfo> DetectAllVisualStudios()
    {
        string? vsWhere = FindVsWhereExe();
        if (string.IsNullOrEmpty(vsWhere))
            return [];

        try
        {
            string? jsonOutput = RunVsWhereArgs(
                vsWhere,
                "-products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -sort -format json");
            if (!string.IsNullOrWhiteSpace(jsonOutput))
            {
                IReadOnlyList<VisualStudioInfo> parsed = ParseVsWhereJson(jsonOutput, verifyDirectoryExists: true);
                if (parsed.Count > 0)
                    return parsed;
            }
        }
        catch
        {
            // Fall through to single-property query below.
        }

        try
        {
            string? installPath = RunVsWhereProperty(vsWhere, "installationPath");
            string? version = RunVsWhereProperty(vsWhere, "installationVersion");
            if (string.IsNullOrWhiteSpace(installPath) || !Directory.Exists(installPath))
                return [];

            string generator = MapVisualStudioVersionToGenerator(version);
            return [new VisualStudioInfo(generator, installPath, version ?? string.Empty)];
        }
        catch
        {
            return [];
        }
    }

    public static VisualStudioInfo? DetectVisualStudio() =>
        DetectAllVisualStudios().FirstOrDefault();

    public static string? FindPortableCmakeExe()
    {
        string portableBase = Path.Combine(LocalToolsDir, "cmake");
        string portableDirect = Path.Combine(portableBase, "bin", "cmake.exe");
        if (File.Exists(portableDirect))
            return portableDirect;

        if (Directory.Exists(portableBase))
        {
            foreach (string subDir in Directory.EnumerateDirectories(portableBase))
            {
                string nested = Path.Combine(subDir, "bin", "cmake.exe");
                if (File.Exists(nested))
                    return nested;
            }
        }

        return null;
    }

    public static string? GetBundledVsCmakePath(VisualStudioInfo vs)
    {
        if (string.IsNullOrWhiteSpace(vs.InstallationPath))
            return null;

        string candidate = Path.Combine(
            vs.InstallationPath,
            "Common7",
            "IDE",
            "CommonExtensions",
            "Microsoft",
            "CMake",
            "CMake",
            "bin",
            "cmake.exe");
        return File.Exists(candidate) ? candidate : null;
    }

    public static IReadOnlyList<string> FindAllCmakeCandidates(IReadOnlyList<VisualStudioInfo>? vsInstalls = null)
    {
        var candidates = new List<string>();
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

        void TryAdd(string? path)
        {
            if (string.IsNullOrWhiteSpace(path))
                return;
            try
            {
                string full = Path.GetFullPath(path.Trim());
                if (File.Exists(full) && seen.Add(full))
                    candidates.Add(full);
            }
            catch
            {
                // Ignore invalid paths.
            }
        }

        // 1. Portable CMake staged under launcher/tools/cmake takes highest priority.
        TryAdd(FindPortableCmakeExe());

        // 2. Bundled CMake inside detected Visual Studio installs.
        IReadOnlyList<VisualStudioInfo> detectedVs = vsInstalls ?? DetectAllVisualStudios();
        foreach (VisualStudioInfo vs in detectedVs)
            TryAdd(GetBundledVsCmakePath(vs));

        // 3. PATH cmake.exe.
        TryAdd(FindOnPath("cmake.exe"));

        // 4. Known standard CMake / VS installation locations.
        string programFiles = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles);
        string programFilesX86 = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86);

        string[] knownPaths =
        [
            Path.Combine(programFiles, "CMake", "bin", "cmake.exe"),
            Path.Combine(programFilesX86, "CMake", "bin", "cmake.exe"),
            Path.Combine(programFiles, "Microsoft Visual Studio", "18", "Community", "Common7", "IDE", "CommonExtensions", "Microsoft", "CMake", "CMake", "bin", "cmake.exe"),
            Path.Combine(programFiles, "Microsoft Visual Studio", "18", "Professional", "Common7", "IDE", "CommonExtensions", "Microsoft", "CMake", "CMake", "bin", "cmake.exe"),
            Path.Combine(programFiles, "Microsoft Visual Studio", "18", "Enterprise", "Common7", "IDE", "CommonExtensions", "Microsoft", "CMake", "CMake", "bin", "cmake.exe"),
            Path.Combine(programFiles, "Microsoft Visual Studio", "18", "BuildTools", "Common7", "IDE", "CommonExtensions", "Microsoft", "CMake", "CMake", "bin", "cmake.exe"),
            Path.Combine(programFiles, "Microsoft Visual Studio", "2022", "Community", "Common7", "IDE", "CommonExtensions", "Microsoft", "CMake", "CMake", "bin", "cmake.exe"),
            Path.Combine(programFiles, "Microsoft Visual Studio", "2022", "Professional", "Common7", "IDE", "CommonExtensions", "Microsoft", "CMake", "CMake", "bin", "cmake.exe"),
            Path.Combine(programFiles, "Microsoft Visual Studio", "2022", "Enterprise", "Common7", "IDE", "CommonExtensions", "Microsoft", "CMake", "CMake", "bin", "cmake.exe"),
            Path.Combine(programFiles, "Microsoft Visual Studio", "2022", "BuildTools", "Common7", "IDE", "CommonExtensions", "Microsoft", "CMake", "CMake", "bin", "cmake.exe"),
            Path.Combine(programFilesX86, "Microsoft Visual Studio", "2022", "BuildTools", "Common7", "IDE", "CommonExtensions", "Microsoft", "CMake", "CMake", "bin", "cmake.exe")
        ];

        foreach (string path in knownPaths)
            TryAdd(path);

        return candidates;
    }

    public static string? FindCmakeExe() =>
        FindAllCmakeCandidates().FirstOrDefault();

    public static bool CmakeHelpContainsGenerator(string helpOutput, string generatorName)
    {
        if (string.IsNullOrWhiteSpace(helpOutput) || string.IsNullOrWhiteSpace(generatorName))
            return false;

        foreach (string rawLine in helpOutput.Split(['\r', '\n'], StringSplitOptions.RemoveEmptyEntries))
        {
            string line = rawLine.TrimStart(' ', '\t', '*');
            if (!line.StartsWith(generatorName, StringComparison.OrdinalIgnoreCase))
                continue;

            if (line.Length == generatorName.Length)
                return true;

            char next = line[generatorName.Length];
            if (next == '=' || char.IsWhiteSpace(next))
                return true;
        }

        return false;
    }

    public static bool CmakeSupportsGenerator(string cmakeExe, string generatorName)
    {
        if (string.IsNullOrWhiteSpace(cmakeExe) || string.IsNullOrWhiteSpace(generatorName) || !File.Exists(cmakeExe))
            return false;

        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = cmakeExe,
                Arguments = "--help",
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                CreateNoWindow = true
            };

            using var proc = Process.Start(psi);
            if (proc is null)
                return false;

            string stdout = proc.StandardOutput.ReadToEnd();
            string stderr = proc.StandardError.ReadToEnd();
            if (!proc.WaitForExit(10_000))
            {
                try { proc.Kill(entireProcessTree: true); } catch { }
                return false;
            }

            return CmakeHelpContainsGenerator(stdout + "\n" + stderr, generatorName);
        }
        catch
        {
            return false;
        }
    }

    public static (string CmakeExe, VisualStudioInfo Vs)? ResolveCompatibleToolchain(
        IReadOnlyList<VisualStudioInfo> vsInstalls,
        IReadOnlyList<string> cmakeCandidates,
        Func<string, string, bool> supportsGenerator)
    {
        if (vsInstalls.Count == 0 || cmakeCandidates.Count == 0)
            return null;

        foreach (VisualStudioInfo vs in vsInstalls)
        {
            string vsBundledPrefix = string.IsNullOrWhiteSpace(vs.InstallationPath)
                ? string.Empty
                : Path.GetFullPath(vs.InstallationPath).TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar)
                  + Path.DirectorySeparatorChar;

            string? bundledCandidate = string.IsNullOrEmpty(vsBundledPrefix)
                ? null
                : cmakeCandidates.FirstOrDefault(c => c.StartsWith(vsBundledPrefix, StringComparison.OrdinalIgnoreCase));

            if (!string.IsNullOrEmpty(bundledCandidate) && supportsGenerator(bundledCandidate, vs.GeneratorName))
                return (bundledCandidate, vs);

            foreach (string cand in cmakeCandidates)
            {
                if (string.Equals(cand, bundledCandidate, StringComparison.OrdinalIgnoreCase))
                    continue;

                if (supportsGenerator(cand, vs.GeneratorName))
                    return (cand, vs);
            }
        }

        return null;
    }

    public static void RefreshProcessPathFromRegistry()
    {
        try
        {
            string? machinePath = Registry.LocalMachine
                .OpenSubKey(@"SYSTEM\CurrentControlSet\Control\Session Manager\Environment")
                ?.GetValue("Path") as string;

            string? userPath = Registry.CurrentUser
                .OpenSubKey(@"Environment")
                ?.GetValue("Path") as string;

            string? currentPath = Environment.GetEnvironmentVariable("PATH");
            var merged = new List<string>();
            var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

            foreach (string? raw in new[] { machinePath, userPath, currentPath })
            {
                if (string.IsNullOrWhiteSpace(raw))
                    continue;
                foreach (string part in raw.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries))
                {
                    string trimmed = part.Trim().Trim('"');
                    if (!string.IsNullOrEmpty(trimmed) && seen.Add(trimmed))
                        merged.Add(trimmed);
                }
            }

            if (merged.Count > 0)
                Environment.SetEnvironmentVariable("PATH", string.Join(Path.PathSeparator, merged));
        }
        catch
        {
            // Ignore registry read failures; fallback path probing still runs.
        }
    }

    private static string? FindOnPath(string exeName)
    {
        string? pathEnv = Environment.GetEnvironmentVariable("PATH");
        if (string.IsNullOrWhiteSpace(pathEnv))
            return null;

        foreach (string entry in pathEnv.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries))
        {
            string trimmed = entry.Trim().Trim('"');
            if (string.IsNullOrEmpty(trimmed))
                continue;

            string candidate = Path.Combine(trimmed, exeName);
            if (File.Exists(candidate))
                return candidate;
        }

        return null;
    }

    private static string? RunVsWhereArgs(string vsWhereExe, string arguments)
    {
        var psi = new ProcessStartInfo
        {
            FileName = vsWhereExe,
            Arguments = arguments,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            CreateNoWindow = true
        };

        using var proc = Process.Start(psi);
        if (proc is null)
            return null;

        string output = proc.StandardOutput.ReadToEnd();
        proc.WaitForExit(10_000);
        if (proc.ExitCode != 0)
            return null;

        return output;
    }

    private static string? RunVsWhereProperty(string vsWhereExe, string propertyName)
    {
        string? output = RunVsWhereArgs(
            vsWhereExe,
            $"-latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property {propertyName}");
        if (string.IsNullOrWhiteSpace(output))
            return null;

        foreach (string line in output.Split(['\r', '\n'], StringSplitOptions.RemoveEmptyEntries))
        {
            string trimmed = line.Trim();
            if (!string.IsNullOrEmpty(trimmed))
                return trimmed;
        }

        return null;
    }
}
