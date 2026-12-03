using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Net.Http;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;

namespace MotorStormLauncher.Services;

public sealed record ToolchainInfo(string CmakeExe, string? GitExe, string VisualStudioGenerator);

public static class ToolchainBootstrapper
{
    private const string VsBuildToolsUrl = "https://aka.ms/vs/17/release/vs_BuildTools.exe";
    private const string CmakeApiLatestUrl = "https://api.github.com/repos/Kitware/CMake/releases/latest";
    private const string CmakeFallbackZipUrl = "https://github.com/Kitware/CMake/releases/download/v4.5.1/cmake-4.5.1-windows-x86_64.zip";

    private static readonly HttpClient Http = CreateHttpClient();

    private static HttpClient CreateHttpClient()
    {
        var client = new HttpClient
        {
            Timeout = TimeSpan.FromMinutes(30)
        };
        client.DefaultRequestHeaders.UserAgent.ParseAdd("MotorStormArcticEdgeLauncher/1.0");
        return client;
    }

    public static async Task<ToolchainInfo> EnsureToolchainAsync(
        IProgress<(double Pct, string Status)> progress,
        Action<string> log,
        CancellationToken ct)
    {
        // 1. Visual Studio C++ Build Tools (MSVC x64)
        progress.Report((2, "Checking MSVC C++ Build Tools..."));
        IReadOnlyList<VisualStudioInfo> vsInstalls = WorkspaceLocator.DetectAllVisualStudios();
        if (vsInstalls.Count == 0)
        {
            log("[tools] Visual Studio C++ Build Tools not detected. Installing Microsoft Build Tools (VCTools)...");
            progress.Report((4, "Downloading Visual Studio C++ Build Tools..."));

            string installerPath = Path.Combine(Path.GetTempPath(), "vs_BuildTools.exe");
            await DownloadFileAsync(VsBuildToolsUrl, installerPath, progress, 4, 8, "Downloading VS Build Tools...", log, ct);

            progress.Report((8, "Installing MSVC C++ Build Tools (UAC prompt may appear)..."));
            log("[tools] Launching vs_BuildTools.exe --passive --wait --norestart --nocache --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended");

            try
            {
                var psi = new ProcessStartInfo
                {
                    FileName = installerPath,
                    Arguments = "--passive --wait --norestart --nocache --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended",
                    UseShellExecute = true,
                    Verb = "runas"
                };

                using var proc = Process.Start(psi)
                    ?? throw new InvalidOperationException("Failed to launch Visual Studio Build Tools installer.");

                using CancellationTokenRegistration reg = ct.Register(() =>
                {
                    try { if (!proc.HasExited) proc.Kill(entireProcessTree: true); } catch { }
                });

                await proc.WaitForExitAsync(ct);
                log($"[tools] vs_BuildTools.exe exited with code {proc.ExitCode}.");
            }
            catch (Win32Exception ex) when (ex.NativeErrorCode == 1223)
            {
                throw new InvalidOperationException(
                    "Administrator permission was declined for Visual Studio C++ Build Tools installation.", ex);
            }

            WorkspaceLocator.RefreshProcessPathFromRegistry();
            vsInstalls = WorkspaceLocator.DetectAllVisualStudios();
            if (vsInstalls.Count == 0)
            {
                throw new InvalidOperationException(
                    "MSVC C++ Build Tools are still not detected after installation. A system restart or manual VCTools install may be required.");
            }
        }

        foreach (VisualStudioInfo detectedVs in vsInstalls)
            log($"[tools] Detected Visual Studio C++ tools: {detectedVs.GeneratorName} ({detectedVs.Version}) at {detectedVs.InstallationPath}");

        // 2. CMake (ensure the selected CMake supports an installed Visual Studio generator)
        progress.Report((10, "Checking CMake & Visual Studio generator compatibility..."));
        IReadOnlyList<string> cmakeCandidates = WorkspaceLocator.FindAllCmakeCandidates(vsInstalls);
        (string CmakeExe, VisualStudioInfo Vs)? matched = WorkspaceLocator.ResolveCompatibleToolchain(
            vsInstalls,
            cmakeCandidates,
            WorkspaceLocator.CmakeSupportsGenerator);

        if (matched is null)
        {
            if (cmakeCandidates.Count > 0)
            {
                log($"[tools] Found CMake at '{cmakeCandidates[0]}', but it does not support generator '{vsInstalls[0].GeneratorName}'. Downloading latest portable CMake (v4.x)...");
            }
            else
            {
                log("[tools] CMake not found. Attempting installation...");
                string? winget = WorkspaceLocator.FindWingetExe();
                if (!string.IsNullOrEmpty(winget))
                {
                    progress.Report((11, "Installing CMake via winget..."));
                    int exitCode = await RunSilentToolAsync(
                        winget,
                        "install --id Kitware.CMake -e --source winget --accept-package-agreements --accept-source-agreements --silent",
                        WorkspaceLocator.LauncherDir,
                        log,
                        ct);
                    log($"[tools] winget CMake exit code: {exitCode}");
                    WorkspaceLocator.RefreshProcessPathFromRegistry();
                    cmakeCandidates = WorkspaceLocator.FindAllCmakeCandidates(vsInstalls);
                    matched = WorkspaceLocator.ResolveCompatibleToolchain(
                        vsInstalls,
                        cmakeCandidates,
                        WorkspaceLocator.CmakeSupportsGenerator);
                }
            }

            if (matched is null)
            {
                log("[tools] Downloading latest portable CMake ZIP into launcher/tools/cmake...");
                string portableCmake = await InstallPortableCmakeAsync(progress, log, ct);
                foreach (VisualStudioInfo candidateVs in vsInstalls)
                {
                    if (WorkspaceLocator.CmakeSupportsGenerator(portableCmake, candidateVs.GeneratorName))
                    {
                        matched = (portableCmake, candidateVs);
                        break;
                    }
                }

                if (matched is null)
                {
                    throw new InvalidOperationException(
                        $"CMake at '{portableCmake}' does not support detected Visual Studio generator '{vsInstalls[0].GeneratorName}'. Update CMake or install Visual Studio 2022 C++ Build Tools.");
                }
            }
        }

        string cmakeExe = matched.Value.CmakeExe;
        VisualStudioInfo selectedVs = matched.Value.Vs;
        log($"[tools] CMake (verified): {cmakeExe}");
        log($"[tools] Generator         : {selectedVs.GeneratorName}");

        // 3. Git (optional — ZIP source download fallback is available if missing)
        progress.Report((13, "Checking Git..."));
        string? gitExe = WorkspaceLocator.FindGitExe();
        if (string.IsNullOrEmpty(gitExe))
        {
            string? winget = WorkspaceLocator.FindWingetExe();
            if (!string.IsNullOrEmpty(winget))
            {
                log("[tools] Git not found. Installing Git via winget...");
                progress.Report((14, "Installing Git via winget..."));
                int exitCode = await RunSilentToolAsync(
                    winget,
                    "install --id Git.Git -e --source winget --accept-package-agreements --accept-source-agreements --silent",
                    WorkspaceLocator.LauncherDir,
                    log,
                    ct);
                log($"[tools] winget Git exit code: {exitCode}");
                WorkspaceLocator.RefreshProcessPathFromRegistry();
                gitExe = WorkspaceLocator.FindGitExe();
            }

            if (string.IsNullOrEmpty(gitExe))
                log("[tools] Git unavailable; source download will use GitHub ZIP fallback if needed.");
        }
        if (!string.IsNullOrEmpty(gitExe))
            log($"[tools] Git: {gitExe}");

        progress.Report((15, "Build toolchain ready."));
        return new ToolchainInfo(cmakeExe, gitExe, selectedVs.GeneratorName);
    }

    public static async Task<string> EnsureSourceCodeAsync(
        string? gitExe,
        IProgress<(double Pct, string Status)> progress,
        Action<string> log,
        CancellationToken ct)
    {
        string? existingRoot = WorkspaceLocator.FindRepoRoot();
        if (!string.IsNullOrEmpty(existingRoot))
        {
            log($"[source] Using existing source repository: {existingRoot}");
            progress.Report((25, "Source repository ready."));
            return existingRoot;
        }

        string targetSourceDir = WorkspaceLocator.LocalSourceDir;
        log($"[source] No local source repository found. Downloading latest code to {targetSourceDir}...");

        if (Directory.Exists(targetSourceDir))
            Directory.Delete(targetSourceDir, recursive: true);

        bool clonedWithGit = false;
        if (!string.IsNullOrEmpty(gitExe))
        {
            progress.Report((17, "Cloning MotorStormAEPS2Recomp from GitHub..."));
            int exitCode = await RunSilentToolAsync(
                gitExe,
                $"clone --depth 1 --branch main --single-branch \"{WorkspaceLocator.RepoCloneUrl}\" \"{targetSourceDir}\"",
                WorkspaceLocator.LauncherDir,
                log,
                ct);

            if (exitCode == 0 && WorkspaceLocator.IsRepoRoot(targetSourceDir))
            {
                clonedWithGit = true;
                log("[source] Repository cloned via git.");
            }
            else
            {
                log($"[source] git clone failed (exit {exitCode}); falling back to ZIP download.");
                if (Directory.Exists(targetSourceDir))
                    Directory.Delete(targetSourceDir, recursive: true);
            }
        }

        if (!clonedWithGit)
        {
            string tempZip = Path.Combine(Path.GetTempPath(), $"msae_source_{Guid.NewGuid():N}.zip");
            string tempExtract = Path.Combine(Path.GetTempPath(), $"msae_extract_{Guid.NewGuid():N}");

            try
            {
                await DownloadFileAsync(
                    WorkspaceLocator.RepoZipUrl,
                    tempZip,
                    progress,
                    17,
                    23,
                    "Downloading latest source archive from GitHub...",
                    log,
                    ct);

                progress.Report((24, "Extracting source archive..."));
                ZipFile.ExtractToDirectory(tempZip, tempExtract, overwriteFiles: true);

                string? extractedRoot = null;
                foreach (string subDir in Directory.EnumerateDirectories(tempExtract))
                {
                    if (WorkspaceLocator.IsRepoRoot(subDir))
                    {
                        extractedRoot = subDir;
                        break;
                    }
                }

                if (extractedRoot is null)
                    throw new InvalidOperationException("Downloaded GitHub archive did not contain msae_recomp/CMakeLists.txt and PS2Recomp/.");

                Directory.Move(extractedRoot, targetSourceDir);
                log("[source] Source archive extracted successfully.");
            }
            finally
            {
                try { if (File.Exists(tempZip)) File.Delete(tempZip); } catch { }
                try { if (Directory.Exists(tempExtract)) Directory.Delete(tempExtract, recursive: true); } catch { }
            }
        }

        if (!WorkspaceLocator.IsRepoRoot(targetSourceDir))
        {
            throw new InvalidOperationException(
                $"Source repository at '{targetSourceDir}' is missing msae_recomp/CMakeLists.txt or PS2Recomp/.");
        }

        progress.Report((25, "Latest source code ready."));
        return targetSourceDir;
    }

    private static async Task<string> InstallPortableCmakeAsync(
        IProgress<(double Pct, string Status)> progress,
        Action<string> log,
        CancellationToken ct)
    {
        string zipUrl = await ResolveLatestCmakeZipUrlAsync(log, ct);
        string tempZip = Path.Combine(Path.GetTempPath(), $"cmake_portable_{Guid.NewGuid():N}.zip");
        string cmakeRoot = Path.Combine(WorkspaceLocator.LocalToolsDir, "cmake");

        try
        {
            await DownloadFileAsync(zipUrl, tempZip, progress, 11, 13, "Downloading portable CMake...", log, ct);

            if (Directory.Exists(cmakeRoot))
                Directory.Delete(cmakeRoot, recursive: true);
            Directory.CreateDirectory(cmakeRoot);

            ZipFile.ExtractToDirectory(tempZip, cmakeRoot, overwriteFiles: true);

            string? cmakeExe = WorkspaceLocator.FindPortableCmakeExe();
            if (string.IsNullOrEmpty(cmakeExe))
                throw new InvalidOperationException("Portable CMake extraction succeeded but launcher/tools/cmake/*/bin/cmake.exe was not found.");

            return cmakeExe;
        }
        finally
        {
            try { if (File.Exists(tempZip)) File.Delete(tempZip); } catch { }
        }
    }

    private static async Task<string> ResolveLatestCmakeZipUrlAsync(Action<string> log, CancellationToken ct)
    {
        try
        {
            using HttpResponseMessage resp = await Http.GetAsync(CmakeApiLatestUrl, ct);
            if (resp.IsSuccessStatusCode)
            {
                string json = await resp.Content.ReadAsStringAsync(ct);
                using JsonDocument doc = JsonDocument.Parse(json);
                if (doc.RootElement.TryGetProperty("assets", out JsonElement assets))
                {
                    foreach (JsonElement asset in assets.EnumerateArray())
                    {
                        string? name = asset.TryGetProperty("name", out JsonElement n) ? n.GetString() : null;
                        string? url = asset.TryGetProperty("browser_download_url", out JsonElement u) ? u.GetString() : null;
                        if (!string.IsNullOrEmpty(name) &&
                            !string.IsNullOrEmpty(url) &&
                            name.EndsWith("windows-x86_64.zip", StringComparison.OrdinalIgnoreCase))
                        {
                            return url;
                        }
                    }
                }
            }
        }
        catch (Exception ex)
        {
            log($"[tools] Could not query latest CMake release ({ex.Message}); using fallback URL.");
        }

        return CmakeFallbackZipUrl;
    }

    private static async Task DownloadFileAsync(
        string url,
        string destinationPath,
        IProgress<(double Pct, string Status)> progress,
        double startPct,
        double endPct,
        string statusPrefix,
        Action<string> log,
        CancellationToken ct)
    {
        string? parent = Path.GetDirectoryName(destinationPath);
        if (!string.IsNullOrEmpty(parent))
            Directory.CreateDirectory(parent);

        log($"[download] {url}");
        using HttpResponseMessage response = await Http.GetAsync(url, HttpCompletionOption.ResponseHeadersRead, ct);
        response.EnsureSuccessStatusCode();

        long? contentLength = response.Content.Headers.ContentLength;
        await using Stream input = await response.Content.ReadAsStreamAsync(ct);
        await using var output = new FileStream(destinationPath, FileMode.Create, FileAccess.Write, FileShare.None, 81920, useAsync: true);

        byte[] buffer = new byte[81920];
        long totalRead = 0;
        int lastPercentReported = -1;

        while (true)
        {
            int read = await input.ReadAsync(buffer, ct);
            if (read <= 0)
                break;

            await output.WriteAsync(buffer.AsMemory(0, read), ct);
            totalRead += read;

            if (contentLength is > 0)
            {
                double frac = Math.Clamp((double)totalRead / contentLength.Value, 0, 1);
                int pctInt = (int)(frac * 100);
                if (pctInt != lastPercentReported && pctInt % 5 == 0)
                {
                    lastPercentReported = pctInt;
                    double mapped = startPct + (endPct - startPct) * frac;
                    progress.Report((mapped, $"{statusPrefix} ({pctInt}%)"));
                }
            }
        }
    }

    private static async Task<int> RunSilentToolAsync(
        string fileName,
        string arguments,
        string workingDirectory,
        Action<string> log,
        CancellationToken ct)
    {
        var psi = new ProcessStartInfo
        {
            FileName = fileName,
            Arguments = arguments,
            WorkingDirectory = workingDirectory,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            CreateNoWindow = true
        };

        using var process = new Process { StartInfo = psi, EnableRaisingEvents = true };
        var outDone = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var errDone = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);

        process.OutputDataReceived += (_, e) =>
        {
            if (e.Data is null) outDone.TrySetResult();
            else if (!string.IsNullOrWhiteSpace(e.Data)) log(e.Data);
        };
        process.ErrorDataReceived += (_, e) =>
        {
            if (e.Data is null) errDone.TrySetResult();
            else if (!string.IsNullOrWhiteSpace(e.Data)) log(e.Data);
        };

        if (!process.Start())
            throw new InvalidOperationException($"Failed to start {fileName}");

        process.BeginOutputReadLine();
        process.BeginErrorReadLine();

        using CancellationTokenRegistration reg = ct.Register(() =>
        {
            try { if (!process.HasExited) process.Kill(entireProcessTree: true); } catch { }
        });

        await process.WaitForExitAsync(ct);
        await Task.WhenAll(outDone.Task, errDone.Task);
        return process.ExitCode;
    }
}
