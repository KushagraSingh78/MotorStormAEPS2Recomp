using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using MotorStormLauncher.Models;

namespace MotorStormLauncher.Services;

public sealed class BuildPipelineService
{
    public async Task RunInstallAndBuildAsync(
        string isoPath,
        IProgress<(double Percent, string Status)> progress,
        Action<string> log,
        CancellationToken ct)
    {
        string launcherDir = WorkspaceLocator.LauncherDir;
        string targetGameData = WorkspaceLocator.LocalGameDataDir;

        log($"[setup] Launcher directory : {launcherDir}");

        // Stage 1 (0% - 15%): Ensure MSVC C++ Build Tools, CMake, and Git (optional)
        ToolchainInfo toolchain = await ToolchainBootstrapper.EnsureToolchainAsync(progress, log, ct);

        // Stage 2 (15% - 25%): Ensure MotorStormAEPS2Recomp source code exists (clone/download if missing)
        string repoRoot = await ToolchainBootstrapper.EnsureSourceCodeAsync(toolchain.GitExe, progress, log, ct);

        log($"[setup] Source repository  : {repoRoot}");
        log($"[setup] CMake executable   : {toolchain.CmakeExe}");
        log($"[setup] CMake generator    : {toolchain.VisualStudioGenerator}");

        // Stage 3 (25% - 40%): Extract ISO into game_data/ beside the launcher
        progress.Report((25, "Step 3/6: Extracting disc files from ISO..."));
        var extractProgress = new Progress<(double Pct, string Msg)>(p =>
        {
            double mapped = 25.0 + Math.Clamp(p.Pct * 0.15, 0, 15);
            progress.Report((mapped, $"Step 3/6: {p.Msg}"));
        });
        await Iso9660Extractor.ExtractRequiredFilesAsync(isoPath, targetGameData, extractProgress, log, ct);

        // Ensure repo game_data/SCES_555.73 exists if launcher is running outside repo root
        string repoGameData = Path.Combine(repoRoot, "game_data");
        string repoElf = Path.Combine(repoGameData, "SCES_555.73");
        if (!File.Exists(repoElf) && File.Exists(WorkspaceLocator.LocalElfPath))
        {
            Directory.CreateDirectory(repoGameData);
            File.Copy(WorkspaceLocator.LocalElfPath, repoElf, overwrite: false);
            log($"[setup] Staged SCES_555.73 into {repoGameData} for recomp.toml");
        }

        // Stage 4 (40% - 52%): Ensure PS2Recomp tools & runtime libs are built
        string ps2RecompRoot = Path.Combine(repoRoot, "PS2Recomp");
        string ps2RecompBuild = Path.Combine(ps2RecompRoot, "out", "build");
        string ps2RecompExe = Path.Combine(ps2RecompBuild, "ps2xRecomp", "Release", "ps2_recomp.exe");
        string ps2RuntimeBuildDir = Path.Combine(ps2RecompBuild, "ps2xRuntime");
        bool hasPs2Runtime = Directory.Exists(ps2RuntimeBuildDir) &&
                             Directory.EnumerateFiles(ps2RuntimeBuildDir, "ps2_runtime.lib", SearchOption.AllDirectories)
                                      .Any(p => p.Contains($"{Path.DirectorySeparatorChar}Release{Path.DirectorySeparatorChar}", StringComparison.OrdinalIgnoreCase));

        if (!File.Exists(ps2RecompExe) || !hasPs2Runtime)
        {
            progress.Report((41, "Step 4/6: Configuring PS2Recomp toolchain (Release)..."));
            log("[cmake] Configuring PS2Recomp toolchain in Release mode...");

            await RunProcessAsync(
                toolchain.CmakeExe,
                $"-S \"{ps2RecompRoot}\" -B \"{ps2RecompBuild}\" -G \"{toolchain.VisualStudioGenerator}\" -A x64 -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF -DPS2X_BUILD_ANALYZER=OFF",
                repoRoot,
                log,
                ct);

            progress.Report((44, "Step 4/6: Compiling PS2Recomp runtime & recompiler..."));
            int jobs = Math.Max(1, Environment.ProcessorCount);
            await RunProcessAsync(
                toolchain.CmakeExe,
                $"--build \"{ps2RecompBuild}\" --config Release --target ps2_recomp ps2_runtime ps2_iop -j {jobs}",
                repoRoot,
                log,
                ct);
        }
        else
        {
            log("[setup] PS2Recomp Release toolchain already built.");
        }
        progress.Report((52, "Step 4/6: PS2Recomp toolchain ready."));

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
        progress.Report((63, "Step 6/6: Configuring CMake Release build (AVX2 / LTCG)..."));
        log("[cmake] Configuring msae_recomp Release build...");
        await RunProcessAsync(
            toolchain.CmakeExe,
            $"-S \"{msaeRecompDir}\" -B \"{msaeBuildDir}\" -G \"{toolchain.VisualStudioGenerator}\" -A x64 -DMSAE_ENABLE_TRACY=OFF",
            repoRoot,
            log,
            ct);

        progress.Report((68, "Step 6/6: Compiling msae_recomp in Release mode (this may take a few minutes)..."));
        int cpuCount = Math.Max(1, Environment.ProcessorCount);
        int compiledTick = 0;
        await RunProcessAsync(
            toolchain.CmakeExe,
            $"--build \"{msaeBuildDir}\" --config Release --target msae_recomp -j {cpuCount}",
            repoRoot,
            line =>
            {
                log(line);
                if (line.Contains(".cpp", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains(".obj", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains("Generating code", StringComparison.OrdinalIgnoreCase))
                {
                    compiledTick++;
                    double pct = Math.Min(94.0, 68.0 + (compiledTick * 0.07));
                    progress.Report((pct, "Step 6/6: Compiling Release binaries (/O2 /arch:AVX2 /LTCG)..."));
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

        process.OutputDataReceived += (_, e) =>
        {
            if (e.Data is null) outputTcs.TrySetResult();
            else log(e.Data);
        };
        process.ErrorDataReceived += (_, e) =>
        {
            if (e.Data is null) errorTcs.TrySetResult();
            else log(e.Data);
        };

        if (!process.Start())
            throw new InvalidOperationException($"Failed to start process: {fileName}");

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
            throw new InvalidOperationException(
                $"Command failed (exit code {process.ExitCode}): {Path.GetFileName(fileName)} {arguments}");
        }
    }
}
