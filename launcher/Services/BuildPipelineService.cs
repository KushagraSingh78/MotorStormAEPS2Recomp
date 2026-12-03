using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using MotorStormLauncher.Models;

namespace MotorStormLauncher.Services;

public sealed class BuildPipelineService
{
    public static bool ResetBuildCacheIfGeneratorMismatch(
        string buildDir,
        string expectedGenerator,
        Action<string>? log = null)
    {
        if (string.IsNullOrWhiteSpace(buildDir) || string.IsNullOrWhiteSpace(expectedGenerator))
            return false;

        string cachePath = Path.Combine(buildDir, "CMakeCache.txt");
        if (!File.Exists(cachePath))
            return false;

        string? cachedGenerator = null;
        bool hasProjectName = false;
        try
        {
            foreach (string rawLine in File.ReadLines(cachePath))
            {
                if (rawLine.StartsWith("CMAKE_GENERATOR:INTERNAL=", StringComparison.OrdinalIgnoreCase))
                {
                    cachedGenerator = rawLine["CMAKE_GENERATOR:INTERNAL=".Length..].Trim();
                }
                else if (rawLine.StartsWith("CMAKE_PROJECT_NAME:STATIC=", StringComparison.OrdinalIgnoreCase))
                {
                    hasProjectName = rawLine.Length > "CMAKE_PROJECT_NAME:STATIC=".Length;
                }
            }
        }
        catch
        {
            return false;
        }

        bool mismatch = string.IsNullOrWhiteSpace(cachedGenerator) ||
                        !string.Equals(cachedGenerator, expectedGenerator, StringComparison.OrdinalIgnoreCase) ||
                        !hasProjectName;
        if (!mismatch)
            return false;

        try
        {
            File.Delete(cachePath);
            string cmakeFilesDir = Path.Combine(buildDir, "CMakeFiles");
            if (Directory.Exists(cmakeFilesDir))
                Directory.Delete(cmakeFilesDir, recursive: true);
            log?.Invoke($"[cmake] Cleared stale/mismatched CMake cache in {buildDir} (cached='{cachedGenerator ?? "<none>"}', expected='{expectedGenerator}').");
            return true;
        }
        catch
        {
            return false;
        }
    }
    public static int ComputeParallelJobCount() =>
        ComputeParallelJobCount(Environment.ProcessorCount, GC.GetGCMemoryInfo().TotalAvailableMemoryBytes);

    public static int ComputeParallelJobCount(int logicalProcessors, long totalAvailableMemoryBytes)
    {
        int cpus = Math.Max(1, logicalProcessors);
        if (cpus <= 1)
            return 1;

        if (totalAvailableMemoryBytes <= 0)
            return cpus;

        // Reserve 3.5 GiB for OS/launcher/MSBuild and budget 1.25 GiB per concurrent /O2 /arch:AVX2 cl.exe worker.
        long usableBytes = Math.Max(0, totalAvailableMemoryBytes - 3_758_096_384L);
        int ramCapped = Math.Max(2, (int)(usableBytes / 1_342_177_280L));
        return Math.Clamp(ramCapped, 1, cpus);
    }

    public static string BuildMsBuildParallelArgs(int jobs)
    {
        int workerCount = Math.Max(1, jobs);
        return $"-- /m:{workerCount} /p:UseMultiToolTask=true /p:EnforceProcessCountAcrossBuilds=true /p:MultiProcMaxCount={workerCount} /p:CL_MPCount={workerCount} /nologo";
    }

    public async Task RunInstallAndBuildAsync(
        string isoPath,
        IProgress<(double Percent, string Status)> progress,
        Action<string> log,
        CancellationToken ct)
    {
        string launcherDir = WorkspaceLocator.LauncherDir;
        string targetGameData = WorkspaceLocator.LocalGameDataDir;
        int jobs = ComputeParallelJobCount();
        string msbuildParallelArgs = BuildMsBuildParallelArgs(jobs);

        log($"[setup] Launcher directory : {launcherDir}");
        log($"[setup] Parallel compile   : {jobs} worker(s) ({Environment.ProcessorCount} logical CPUs)");

        // Stage 1 (0% - 15%): Ensure MSVC C++ Build Tools, CMake, and Git (optional)
        ToolchainInfo toolchain = await ToolchainBootstrapper.EnsureToolchainAsync(progress, log, ct);

        // Stage 2 (15% - 25%): Ensure MotorStormAEPS2Recomp source code exists (clone/download if missing)
        string repoRoot = await ToolchainBootstrapper.EnsureSourceCodeAsync(toolchain.GitExe, progress, log, ct);

        log($"[setup] Source repository  : {repoRoot}");
        log($"[setup] CMake executable   : {toolchain.CmakeExe}");
        log($"[setup] CMake generator    : {toolchain.VisualStudioGenerator}");

        // Stage 3 & 4 (25% - 52%): Extract ISO into game_data/ and (in parallel if needed) build PS2Recomp toolchain
        string ps2RecompRoot = Path.Combine(repoRoot, "PS2Recomp");
        string ps2RecompBuild = Path.Combine(ps2RecompRoot, "out", "build");
        string ps2RecompExe = Path.Combine(ps2RecompBuild, "ps2xRecomp", "Release", "ps2_recomp.exe");
        string ps2RuntimeBuildDir = Path.Combine(ps2RecompBuild, "ps2xRuntime");
        bool hasPs2Runtime = Directory.Exists(ps2RuntimeBuildDir) &&
                             Directory.EnumerateFiles(ps2RuntimeBuildDir, "ps2_runtime.lib", SearchOption.AllDirectories)
                                      .Any(p => p.Contains($"{Path.DirectorySeparatorChar}Release{Path.DirectorySeparatorChar}", StringComparison.OrdinalIgnoreCase));
        bool needsPs2Build = !File.Exists(ps2RecompExe) || !hasPs2Runtime;

        var progressLock = new object();
        double isoFrac = 0.0;
        double ps2Frac = needsPs2Build ? 0.0 : 1.0;
        double lastReportedPct = 25.0;
        string isoStatusMsg = "Extracting disc files from ISO...";
        string ps2StatusMsg = needsPs2Build ? "Configuring PS2Recomp toolchain (Release)..." : "PS2Recomp toolchain ready.";

        void ReportOverlapProgress()
        {
            lock (progressLock)
            {
                double combinedFrac = needsPs2Build
                    ? (isoFrac * 0.55) + (ps2Frac * 0.45)
                    : isoFrac;
                double mapped = Math.Max(lastReportedPct, 25.0 + Math.Clamp(combinedFrac, 0.0, 1.0) * 27.0);
                lastReportedPct = mapped;
                string status = needsPs2Build
                    ? (ps2Frac < 1.0 && isoFrac >= 1.0
                        ? $"Step 4/6: {ps2StatusMsg}"
                        : $"Step 3-4/6: {isoStatusMsg}")
                    : $"Step 3/6: {isoStatusMsg}";
                progress.Report((mapped, status));
            }
        }

        progress.Report((25, needsPs2Build
            ? "Step 3-4/6: Extracting ISO & building PS2Recomp toolchain in parallel..."
            : "Step 3/6: Extracting disc files from ISO..."));

        var extractProgress = new Progress<(double Pct, string Msg)>(p =>
        {
            lock (progressLock)
            {
                isoFrac = Math.Clamp(p.Pct / 100.0, 0.0, 1.0);
                isoStatusMsg = p.Msg;
            }
            ReportOverlapProgress();
        });

        Task extractTask = Iso9660Extractor.ExtractRequiredFilesAsync(isoPath, targetGameData, extractProgress, log, ct);
        Task ps2BuildTask = Task.CompletedTask;

        if (needsPs2Build)
        {
            string? resolvedGit = !string.IsNullOrWhiteSpace(toolchain.GitExe)
                ? toolchain.GitExe
                : WorkspaceLocator.FindGitExe();
            if (string.IsNullOrWhiteSpace(resolvedGit))
            {
                throw new InvalidOperationException(
                    "Git for Windows is required to fetch PS2Recomp dependencies (raylib/elfio/fmt/libdwarf/rabbitizer). Please install Git from https://git-scm.com and retry.");
            }

            ps2BuildTask = Task.Run(async () =>
            {
                ResetBuildCacheIfGeneratorMismatch(ps2RecompBuild, toolchain.VisualStudioGenerator, log);
                log("[cmake] Configuring PS2Recomp toolchain in Release mode...");
                await RunProcessAsync(
                    toolchain.CmakeExe,
                    $"-S \"{ps2RecompRoot}\" -B \"{ps2RecompBuild}\" -G \"{toolchain.VisualStudioGenerator}\" -A x64 -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DGIT_EXECUTABLE=\"{resolvedGit}\" -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_ENABLE_DEBUG_UI=OFF -DMSAE_ENABLE_PDB=OFF",
                    repoRoot,
                    log,
                    ct);

                lock (progressLock)
                {
                    ps2Frac = 0.2;
                    ps2StatusMsg = $"Compiling PS2Recomp runtime & recompiler ({jobs} workers)...";
                }
                ReportOverlapProgress();

                int ps2Tick = 0;
                await RunProcessAsync(
                    toolchain.CmakeExe,
                    $"--build \"{ps2RecompBuild}\" --config Release --target ps2_recomp ps2_runtime ps2_iop {msbuildParallelArgs}",
                    repoRoot,
                    line =>
                    {
                        log(line);
                        if (line.Contains(".cpp", StringComparison.OrdinalIgnoreCase) ||
                            line.Contains(".c", StringComparison.OrdinalIgnoreCase) ||
                            line.Contains(".obj", StringComparison.OrdinalIgnoreCase))
                        {
                            lock (progressLock)
                            {
                                ps2Tick++;
                                ps2Frac = Math.Min(0.95, 0.2 + (ps2Tick * 0.008));
                            }
                            ReportOverlapProgress();
                        }
                    },
                    ct);

                lock (progressLock)
                {
                    ps2Frac = 1.0;
                    ps2StatusMsg = "PS2Recomp toolchain ready.";
                }
                ReportOverlapProgress();
            }, ct);
        }
        else
        {
            log("[setup] PS2Recomp Release toolchain already built.");
        }

        await Task.WhenAll(extractTask, ps2BuildTask);

        // Ensure repo game_data/SCES_555.73 exists if launcher is running outside repo root
        string repoGameData = Path.Combine(repoRoot, "game_data");
        string repoElf = Path.Combine(repoGameData, "SCES_555.73");
        if (!File.Exists(repoElf) && File.Exists(WorkspaceLocator.LocalElfPath))
        {
            Directory.CreateDirectory(repoGameData);
            File.Copy(WorkspaceLocator.LocalElfPath, repoElf, overwrite: false);
            log($"[setup] Staged SCES_555.73 into {repoGameData} for recomp.toml");
        }
        progress.Report((52, "Step 4/6: ISO extracted & PS2Recomp toolchain ready."));

        // Stage 5 (52% - 62%): Static recompilation (ps2_recomp.exe recomp.toml)
        string msaeRecompDir = Path.Combine(repoRoot, "msae_recomp");
        progress.Report((53, "Step 5/6: Running static recompilation (ps2_recomp.exe recomp.toml)..."));
        log("[recomp] Running ps2_recomp.exe recomp.toml...");
        await RunProcessAsync(
            ps2RecompExe,
            "recomp.toml",
            msaeRecompDir,
            log,
            ct);
        progress.Report((62, "Step 5/6: Static recompilation complete."));

        // Stage 6 (62% - 100%): CMake Configure, Release Build, and Stage Runtime
        string msaeBuildDir = Path.Combine(msaeRecompDir, "build");
        ResetBuildCacheIfGeneratorMismatch(msaeBuildDir, toolchain.VisualStudioGenerator, log);
        progress.Report((63, "Step 6/6: Configuring CMake Release build (AVX2 / LTCG)..."));
        log("[cmake] Configuring msae_recomp Release build...");
        await RunProcessAsync(
            toolchain.CmakeExe,
            $"-S \"{msaeRecompDir}\" -B \"{msaeBuildDir}\" -G \"{toolchain.VisualStudioGenerator}\" -A x64 -DMSAE_ENABLE_TRACY=OFF -DMSAE_ENABLE_PDB=OFF -DMSAE_PGO_MODE=OFF",
            repoRoot,
            log,
            ct);

        progress.Report((68, $"Step 6/6: Compiling msae_recomp in Release mode ({jobs} workers)..."));
        int compiledTick = 0;
        await RunProcessAsync(
            toolchain.CmakeExe,
            $"--build \"{msaeBuildDir}\" --config Release --target msae_recomp {msbuildParallelArgs}",
            repoRoot,
            line =>
            {
                log(line);
                if (line.Contains(".cxx", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains(".cpp", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains(".obj", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains("Generating code", StringComparison.OrdinalIgnoreCase))
                {
                    compiledTick++;
                    double pct = Math.Min(94.0, 68.0 + (compiledTick * 0.05));
                    progress.Report((pct, $"Step 6/6: Compiling Release binaries (/O2 /arch:AVX2 /LTCG, {jobs} workers)..."));
                }
            },
            ct);

        progress.Report((95, "Step 6/6: Staging msae_recomp.exe and runtime DLLs beside launcher..."));
        string releaseOutDir = Path.Combine(msaeBuildDir, "Release");
        string builtExe = Path.Combine(releaseOutDir, "msae_recomp.exe");
        if (!File.Exists(builtExe))
            throw new FileNotFoundException("Expected Release executable was not produced.", builtExe);

        if (!string.Equals(Path.GetFullPath(releaseOutDir).TrimEnd('\\'), Path.GetFullPath(launcherDir).TrimEnd('\\'), StringComparison.OrdinalIgnoreCase))
        {
            File.Copy(builtExe, WorkspaceLocator.LocalExePath, overwrite: true);
            log($"[stage] Copied msae_recomp.exe -> {WorkspaceLocator.LocalExePath}");

            foreach (string dllPath in Directory.EnumerateFiles(releaseOutDir, "*.dll"))
            {
                ct.ThrowIfCancellationRequested();
                string fileName = Path.GetFileName(dllPath);
                string destDll = Path.Combine(launcherDir, fileName);
                File.Copy(dllPath, destDll, overwrite: true);
            }
            string localSdl2Dll = Path.Combine(launcherDir, "SDL2.dll");
            string builtSdl2Dll = Path.Combine(ps2RecompBuild, "_deps", "sdl2-build", "Release", "SDL2.dll");
            if (!File.Exists(localSdl2Dll) && File.Exists(builtSdl2Dll))
            {
                File.Copy(builtSdl2Dll, localSdl2Dll, overwrite: true);
            }
            log("[stage] Copied runtime DLLs (FFmpeg / SDL2) beside launcher.");
        }

        Directory.CreateDirectory(Path.Combine(launcherDir, "mc0"));
        Directory.CreateDirectory(Path.Combine(launcherDir, "mc1"));
        log("[stage] Ensured mc0/ and mc1/ memory card directories exist.");

        if (!string.IsNullOrEmpty(toolchain.GitExe) && WorkspaceLocator.IsGitRepository(repoRoot))
        {
            string? sha = await TryReadGitHeadShaAsync(toolchain.GitExe, repoRoot, ct);
            if (!string.IsNullOrWhiteSpace(sha))
            {
                new BuildState
                {
                    LastBuiltSha = sha,
                    LastBuiltUtc = DateTimeOffset.UtcNow,
                    LastBuiltTier = (int)UpdateTier.Tier3FullRecomp
                }.Save();
                log($"[stage] Recorded build_state.json -> {sha[..Math.Min(7, sha.Length)]}");
            }
        }

        progress.Report((100, "Installation & Release build finished!"));
    }

    private static async Task<string?> TryReadGitHeadShaAsync(string gitExe, string repoRoot, CancellationToken ct)
    {
        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = gitExe,
                Arguments = "rev-parse HEAD",
                WorkingDirectory = repoRoot,
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                CreateNoWindow = true
            };
            using var proc = Process.Start(psi);
            if (proc is null)
                return null;

            string output = await proc.StandardOutput.ReadToEndAsync(ct);
            await proc.WaitForExitAsync(ct);
            if (proc.ExitCode != 0)
                return null;

            string sha = output.Trim();
            return string.IsNullOrWhiteSpace(sha) ? null : sha;
        }
        catch
        {
            return null;
        }
    }

    private static async Task RunProcessAsync(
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
        var outputTcs = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var errorTcs = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var errorTailLock = new object();
        var errorTail = new Queue<string>(8);

        void RecordErrorLine(string line)
        {
            if (string.IsNullOrWhiteSpace(line))
                return;
            lock (errorTailLock)
            {
                if (errorTail.Count >= 8)
                    errorTail.Dequeue();
                errorTail.Enqueue(line.Trim());
            }
        }

        process.OutputDataReceived += (_, e) =>
        {
            if (e.Data is null) outputTcs.TrySetResult();
            else
            {
                log(e.Data);
                if (e.Data.Contains("CMake Error", StringComparison.OrdinalIgnoreCase) ||
                    e.Data.Contains(": error ", StringComparison.OrdinalIgnoreCase))
                {
                    RecordErrorLine(e.Data);
                }
            }
        };
        process.ErrorDataReceived += (_, e) =>
        {
            if (e.Data is null) errorTcs.TrySetResult();
            else
            {
                log(e.Data);
                RecordErrorLine(e.Data);
            }
        };

        if (!process.Start())
            throw new InvalidOperationException($"Failed to start process: {fileName}");

        try { process.PriorityClass = ProcessPriorityClass.BelowNormal; } catch { }

        process.BeginOutputReadLine();
        process.BeginErrorReadLine();

        using CancellationTokenRegistration reg = ct.Register(() =>
        {
            try
            {
                if (!process.HasExited)
                    process.Kill(entireProcessTree: true);
            }
            catch
            {
                // Ignore kill errors if process already exited.
            }
        });

        await process.WaitForExitAsync(ct);
        await Task.WhenAll(outputTcs.Task, errorTcs.Task);

        if (process.ExitCode != 0)
        {
            string details;
            lock (errorTailLock)
            {
                details = errorTail.Count > 0
                    ? $"\nDetails:\n{string.Join('\n', errorTail)}"
                    : string.Empty;
            }
            throw new InvalidOperationException(
                $"Command failed (exit code {process.ExitCode}): {Path.GetFileName(fileName)} {arguments}{details}");
        }
    }
}
