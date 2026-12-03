using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using MotorStormLauncher.Models;

namespace MotorStormLauncher.Services;

public enum UpdateCheckStatus
{
    UpToDate,
    UpdateAvailable,
    BuildNeeded,
    Offline,
    NoGitRepository,
    MissingToolchain,
    Error
}

public sealed record UpdateCheckResult(
    UpdateCheckStatus Status,
    string StatusSummary,
    string? Detail,
    string? RepoRoot,
    string? CurrentHeadSha,
    string? RemoteMainSha,
    string? LastBuiltSha,
    UpdateClassificationResult? Classification,
    bool HasDirtyTrackedFiles,
    IReadOnlyList<string> DirtyTrackedFiles);

public sealed record UpdateApplyResult(
    bool Succeeded,
    bool Cancelled,
    bool BlockedByDirtyTree,
    bool BlockedByRunningGame,
    string StatusSummary,
    string? Detail,
    string? NewBuiltSha,
    TimeSpan Elapsed,
    bool LauncherRestartPending = false,
    string? LauncherRestartScriptPath = null);

public sealed class AutoUpdaterService
{
    private static readonly TimeSpan GitCommandTimeout = TimeSpan.FromSeconds(10);
    private static readonly TimeSpan GitFetchTimeout = TimeSpan.FromSeconds(15);

    public static bool IsGameProcessRunning()
    {
        Process[] procs = Process.GetProcessesByName("msae_recomp");
        try
        {
            return procs.Length > 0;
        }
        finally
        {
            foreach (Process proc in procs)
                proc.Dispose();
        }
    }

    public async Task<UpdateCheckResult> CheckForUpdatesAsync(
        Action<string> log,
        CancellationToken ct)
    {
        string? repoRoot = WorkspaceLocator.FindRepoRoot();
        if (string.IsNullOrEmpty(repoRoot) || !WorkspaceLocator.IsGitRepository(repoRoot))
        {
            log("[updater] No Git repository found for auto-updates.");
            return new UpdateCheckResult(
                Status: UpdateCheckStatus.NoGitRepository,
                StatusSummary: "Offline (no Git repo)",
                Detail: "Source Git repository was not found beside the launcher.",
                RepoRoot: repoRoot,
                CurrentHeadSha: null,
                RemoteMainSha: null,
                LastBuiltSha: BuildState.Load()?.LastBuiltSha,
                Classification: null,
                HasDirtyTrackedFiles: false,
                DirtyTrackedFiles: []);
        }

        string? gitExe = WorkspaceLocator.FindGitExe();
        if (string.IsNullOrEmpty(gitExe))
        {
            WorkspaceLocator.RefreshProcessPathFromRegistry();
            gitExe = WorkspaceLocator.FindGitExe();
        }

        if (string.IsNullOrEmpty(gitExe))
        {
            const string msg = "Install Git for Windows (https://git-scm.com) or add git.exe to PATH.";
            log($"[updater] Git not found. {msg}");
            return new UpdateCheckResult(
                Status: UpdateCheckStatus.MissingToolchain,
                StatusSummary: "Git not found",
                Detail: msg,
                RepoRoot: repoRoot,
                CurrentHeadSha: null,
                RemoteMainSha: null,
                LastBuiltSha: BuildState.Load()?.LastBuiltSha,
                Classification: null,
                HasDirtyTrackedFiles: false,
                DirtyTrackedFiles: []);
        }

        // 1. Resolve current HEAD
        string? headSha = await TryGetGitCommitShaAsync(gitExe, repoRoot, "HEAD", ct);
        if (string.IsNullOrWhiteSpace(headSha))
        {
            return new UpdateCheckResult(
                Status: UpdateCheckStatus.Error,
                StatusSummary: "Git check failed",
                Detail: "Could not resolve current git HEAD.",
                RepoRoot: repoRoot,
                CurrentHeadSha: null,
                RemoteMainSha: null,
                LastBuiltSha: BuildState.Load()?.LastBuiltSha,
                Classification: null,
                HasDirtyTrackedFiles: false,
                DirtyTrackedFiles: []);
        }

        // 2. Load or initialize build_state.json
        string repoExePath = WorkspaceLocator.GetRepoBuiltExePath(repoRoot);
        bool builtExeExists = File.Exists(repoExePath);
        BuildState? state = BuildState.Load();
        string? lastBuiltSha = state?.LastBuiltSha;

        if (state is null || string.IsNullOrWhiteSpace(lastBuiltSha))
        {
            if (builtExeExists)
            {
                var initialState = new BuildState
                {
                    LastBuiltSha = headSha,
                    LastBuiltUtc = DateTimeOffset.UtcNow,
                    LastBuiltTier = null
                };
                initialState.Save();
                lastBuiltSha = headSha;
                log($"[updater] Initialized build_state.json with current HEAD ({ShortSha(headSha)}).");
            }
            else
            {
                lastBuiltSha = null;
                log("[updater] build_state.json missing and msae_recomp.exe not built yet; build marked as needed.");
            }
        }

        // 3. Check for dirty tracked files
        IReadOnlyList<string> dirtyTracked = await GetDirtyTrackedFilesAsync(gitExe, repoRoot, ct);
        bool hasDirty = dirtyTracked.Count > 0;

        // 4. Fetch origin/main with timeout and graceful offline fallback
        bool fetchOk = false;
        string? fetchError = null;
        try
        {
            using var fetchCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            fetchCts.CancelAfter(GitFetchTimeout);

            log("[updater] Running: git fetch origin main");
            var fetchResult = await RunCaptureAsync(gitExe, "fetch origin main", repoRoot, fetchCts.Token);
            if (fetchResult.ExitCode == 0)
            {
                fetchOk = true;
            }
            else
            {
                fetchError = string.IsNullOrWhiteSpace(fetchResult.StdErr)
                    ? $"git fetch exited with code {fetchResult.ExitCode}"
                    : fetchResult.StdErr.Trim();
            }
        }
        catch (OperationCanceledException) when (!ct.IsCancellationRequested)
        {
            fetchError = "Timed out reaching origin/main.";
        }

        if (!fetchOk)
        {
            log($"[updater] Offline fallback ({fetchError ?? "git fetch failed"}).");
            if (!builtExeExists || string.IsNullOrWhiteSpace(lastBuiltSha))
            {
                UpdateTier localTier = DetermineMinimumLocalBuildTier(repoRoot);
                var localCls = new UpdateClassificationResult(
                    Tier: localTier,
                    ChangedFiles: [],
                    MsaeCMakeChanged: false,
                    Ps2RecompCMakeChanged: false,
                    Ps2RecompToolChanged: false,
                    Ps2RuntimeOrIopChanged: localTier >= UpdateTier.Tier2Ps2Runtime,
                    RecompTomlChanged: localTier >= UpdateTier.Tier3FullRecomp);

                return new UpdateCheckResult(
                    Status: UpdateCheckStatus.BuildNeeded,
                    StatusSummary: $"Build needed (Tier {(int)localTier})",
                    Detail: $"Offline ({fetchError ?? "cannot reach origin/main"}), and a local Release build is still needed ({localCls.TierDescription}).",
                    RepoRoot: repoRoot,
                    CurrentHeadSha: headSha,
                    RemoteMainSha: null,
                    LastBuiltSha: lastBuiltSha,
                    Classification: localCls,
                    HasDirtyTrackedFiles: hasDirty,
                    DirtyTrackedFiles: dirtyTracked);
            }

            return new UpdateCheckResult(
                Status: UpdateCheckStatus.Offline,
                StatusSummary: "Offline",
                Detail: $"Could not reach origin/main ({fetchError ?? "network error"}). You can still launch the current build.",
                RepoRoot: repoRoot,
                CurrentHeadSha: headSha,
                RemoteMainSha: null,
                LastBuiltSha: lastBuiltSha,
                Classification: null,
                HasDirtyTrackedFiles: hasDirty,
                DirtyTrackedFiles: dirtyTracked);
        }

        string? remoteSha = await TryGetGitCommitShaAsync(gitExe, repoRoot, "origin/main", ct);
        if (string.IsNullOrWhiteSpace(remoteSha))
        {
            return new UpdateCheckResult(
                Status: UpdateCheckStatus.Offline,
                StatusSummary: "Offline",
                Detail: "Could not resolve origin/main after fetch. You can still launch the current build.",
                RepoRoot: repoRoot,
                CurrentHeadSha: headSha,
                RemoteMainSha: null,
                LastBuiltSha: lastBuiltSha,
                Classification: null,
                HasDirtyTrackedFiles: hasDirty,
                DirtyTrackedFiles: dirtyTracked);
        }

        // 5. If build is missing or build_state wasn't initialized
        if (!builtExeExists || string.IsNullOrWhiteSpace(lastBuiltSha))
        {
            UpdateTier minLocalTier = DetermineMinimumLocalBuildTier(repoRoot);
            IReadOnlyList<string> diffFiles = [];

            if (!string.Equals(headSha, remoteSha, StringComparison.OrdinalIgnoreCase))
            {
                diffFiles = await GetDiffNameOnlyAsync(gitExe, repoRoot, $"{headSha}..{remoteSha}", log, ct) ?? [];
            }

            UpdateClassificationResult diffCls = UpdateTierClassifier.ClassifyChanges(diffFiles);
            UpdateTier effectiveTier = diffCls.Tier > minLocalTier ? diffCls.Tier : minLocalTier;
            var combinedCls = diffCls with
            {
                Tier = effectiveTier,
                Ps2RuntimeOrIopChanged = diffCls.Ps2RuntimeOrIopChanged || effectiveTier >= UpdateTier.Tier2Ps2Runtime,
                RecompTomlChanged = diffCls.RecompTomlChanged || effectiveTier >= UpdateTier.Tier3FullRecomp
            };

            string fileNoun = combinedCls.ChangedFiles.Count == 1 ? "file" : "files";
            string summary = combinedCls.ChangedFiles.Count > 0
                ? $"Update available (Tier {(int)effectiveTier}: {combinedCls.ChangedFiles.Count} {fileNoun})"
                : $"Build needed (Tier {(int)effectiveTier})";
            string detail = $"{combinedCls.TierDescription}.";
            if (hasDirty)
                detail += $" Warning: {dirtyTracked.Count} tracked file(s) have uncommitted local changes.";

            return new UpdateCheckResult(
                Status: UpdateCheckStatus.BuildNeeded,
                StatusSummary: summary,
                Detail: detail,
                RepoRoot: repoRoot,
                CurrentHeadSha: headSha,
                RemoteMainSha: remoteSha,
                LastBuiltSha: lastBuiltSha,
                Classification: combinedCls,
                HasDirtyTrackedFiles: hasDirty,
                DirtyTrackedFiles: dirtyTracked);
        }

        // 6. Both builtExeExists and lastBuiltSha are present
        if (string.Equals(lastBuiltSha, remoteSha, StringComparison.OrdinalIgnoreCase) &&
            string.Equals(headSha, remoteSha, StringComparison.OrdinalIgnoreCase))
        {
            string upToDateDetail = hasDirty
                ? $"Local build matches origin/main ({ShortSha(headSha)}). Note: {dirtyTracked.Count} tracked file(s) have local modifications."
                : $"Build matches origin/main ({ShortSha(headSha)}).";
            log($"[updater] Up to date at {ShortSha(headSha)}.");

            return new UpdateCheckResult(
                Status: UpdateCheckStatus.UpToDate,
                StatusSummary: $"Up to date ({ShortSha(headSha)})",
                Detail: upToDateDetail,
                RepoRoot: repoRoot,
                CurrentHeadSha: headSha,
                RemoteMainSha: remoteSha,
                LastBuiltSha: lastBuiltSha,
                Classification: null,
                HasDirtyTrackedFiles: hasDirty,
                DirtyTrackedFiles: dirtyTracked);
        }

        IReadOnlyList<string>? changedPaths = await GetDiffNameOnlyAsync(gitExe, repoRoot, $"{lastBuiltSha}..origin/main", log, ct);
        if (changedPaths is null)
        {
            log($"[updater] Could not diff {ShortSha(lastBuiltSha)}..origin/main; falling back to HEAD..origin/main.");
            changedPaths = await GetDiffNameOnlyAsync(gitExe, repoRoot, "HEAD..origin/main", log, ct);
        }

        UpdateClassificationResult classification;
        if (changedPaths is null)
        {
            log("[updater] Diff fallback failed; conservatively classifying as Tier 3 full recomp + rebuild.");
            classification = new UpdateClassificationResult(
                Tier: UpdateTier.Tier3FullRecomp,
                ChangedFiles: ["msae_recomp/recomp.toml"],
                MsaeCMakeChanged: false,
                Ps2RecompCMakeChanged: false,
                Ps2RecompToolChanged: false,
                Ps2RuntimeOrIopChanged: true,
                RecompTomlChanged: true);
        }
        else
        {
            classification = UpdateTierClassifier.ClassifyChanges(changedPaths);
        }

        if (classification.ChangedFiles.Count == 0 &&
            string.Equals(headSha, remoteSha, StringComparison.OrdinalIgnoreCase))
        {
            new BuildState
            {
                LastBuiltSha = headSha,
                LastBuiltUtc = DateTimeOffset.UtcNow,
                LastBuiltTier = (int)UpdateTier.Tier0NoRebuild
            }.Save();

            return new UpdateCheckResult(
                Status: UpdateCheckStatus.UpToDate,
                StatusSummary: $"Up to date ({ShortSha(headSha)})",
                Detail: $"Build matches origin/main ({ShortSha(headSha)}).",
                RepoRoot: repoRoot,
                CurrentHeadSha: headSha,
                RemoteMainSha: remoteSha,
                LastBuiltSha: headSha,
                Classification: null,
                HasDirtyTrackedFiles: hasDirty,
                DirtyTrackedFiles: dirtyTracked);
        }

        string countNoun = classification.ChangedFiles.Count == 1 ? "file" : "files";
        string updateSummary = $"Update available (Tier {(int)classification.Tier}: {classification.ChangedFiles.Count} {countNoun})";
        string updateDetail = $"{classification.TierDescription} ({ShortSha(lastBuiltSha)} → {ShortSha(remoteSha)}).";
        if (hasDirty)
            updateDetail += $" Warning: {dirtyTracked.Count} tracked file(s) have local edits — commit/stash before updating or launch current build.";

        log($"[updater] {updateSummary} — {classification.TierDescription}");

        return new UpdateCheckResult(
            Status: UpdateCheckStatus.UpdateAvailable,
            StatusSummary: updateSummary,
            Detail: updateDetail,
            RepoRoot: repoRoot,
            CurrentHeadSha: headSha,
            RemoteMainSha: remoteSha,
            LastBuiltSha: lastBuiltSha,
            Classification: classification,
            HasDirtyTrackedFiles: hasDirty,
            DirtyTrackedFiles: dirtyTracked);
    }

    public async Task<UpdateApplyResult> ApplyUpdateAsync(
        UpdateCheckResult check,
        Func<Task<bool>> promptToCloseRunningGameAsync,
        IProgress<(double? Percent, string Status)> progress,
        Action<string> log,
        CancellationToken ct)
    {
        var sw = Stopwatch.StartNew();

        string? repoRoot = check.RepoRoot ?? WorkspaceLocator.FindRepoRoot();
        if (string.IsNullOrEmpty(repoRoot) || !WorkspaceLocator.IsGitRepository(repoRoot))
        {
            return new UpdateApplyResult(
                Succeeded: false,
                Cancelled: false,
                BlockedByDirtyTree: false,
                BlockedByRunningGame: false,
                StatusSummary: "Update failed",
                Detail: "Source Git repository was not found.",
                NewBuiltSha: null,
                Elapsed: sw.Elapsed);
        }

        string? gitExe = WorkspaceLocator.FindGitExe();
        if (string.IsNullOrEmpty(gitExe))
        {
            WorkspaceLocator.RefreshProcessPathFromRegistry();
            gitExe = WorkspaceLocator.FindGitExe();
        }
        if (string.IsNullOrEmpty(gitExe))
        {
            return new UpdateApplyResult(
                Succeeded: false,
                Cancelled: false,
                BlockedByDirtyTree: false,
                BlockedByRunningGame: false,
                StatusSummary: "Git not found",
                Detail: "Git executable was not found. Install Git for Windows or add git.exe to PATH.",
                NewBuiltSha: null,
                Elapsed: sw.Elapsed);
        }

        UpdateClassificationResult cls = check.Classification ?? new UpdateClassificationResult(
            Tier: UpdateTier.Tier0NoRebuild,
            ChangedFiles: [],
            MsaeCMakeChanged: false,
            Ps2RecompCMakeChanged: false,
            Ps2RecompToolChanged: false,
            Ps2RuntimeOrIopChanged: false,
            RecompTomlChanged: false);

        try
        {
            bool needsGitPull = !string.IsNullOrWhiteSpace(check.RemoteMainSha) &&
                                !string.Equals(check.CurrentHeadSha, check.RemoteMainSha, StringComparison.OrdinalIgnoreCase);

            // 1. Safety guard: uncommitted local changes in tracked files
            if (needsGitPull)
            {
                progress.Report((5, "Checking working tree status..."));
                IReadOnlyList<string> dirtyFiles = await GetDirtyTrackedFilesAsync(gitExe, repoRoot, ct);
                if (dirtyFiles.Count > 0)
                {
                    log("[updater] Aborted git pull: uncommitted changes detected in tracked files:");
                    foreach (string f in dirtyFiles)
                        log($"[updater]   {f}");

                    return new UpdateApplyResult(
                        Succeeded: false,
                        Cancelled: false,
                        BlockedByDirtyTree: true,
                        BlockedByRunningGame: false,
                        StatusSummary: "Local changes detected",
                        Detail: $"Tracked files have uncommitted local changes ({string.Join(", ", dirtyFiles.Take(3))}{(dirtyFiles.Count > 3 ? ", …" : string.Empty)}). Not overwriting; launch the current build or stash/commit changes first.",
                        NewBuiltSha: null,
                        Elapsed: sw.Elapsed);
                }
            }

            // 2. Verify CMake & VS generator before starting if any build is required
            string? cmakeExe = null;
            string vsGenerator = "Visual Studio 17 2022";
            if (cls.Tier >= UpdateTier.Tier1GameRuntime)
            {
                IReadOnlyList<VisualStudioInfo> vsInstalls = WorkspaceLocator.DetectAllVisualStudios();
                IReadOnlyList<string> cmakeCandidates = WorkspaceLocator.FindAllCmakeCandidates(vsInstalls);
                if (cmakeCandidates.Count == 0)
                {
                    WorkspaceLocator.RefreshProcessPathFromRegistry();
                    vsInstalls = WorkspaceLocator.DetectAllVisualStudios();
                    cmakeCandidates = WorkspaceLocator.FindAllCmakeCandidates(vsInstalls);
                }

                (string CmakeExe, VisualStudioInfo Vs)? matched = WorkspaceLocator.ResolveCompatibleToolchain(
                    vsInstalls,
                    cmakeCandidates,
                    WorkspaceLocator.CmakeSupportsGenerator);

                if (matched is not null)
                {
                    cmakeExe = matched.Value.CmakeExe;
                    vsGenerator = matched.Value.Vs.GeneratorName;
                }
                else
                {
                    cmakeExe = cmakeCandidates.FirstOrDefault();
                    if (vsInstalls.Count > 0)
                        vsGenerator = vsInstalls[0].GeneratorName;
                }

                if (string.IsNullOrEmpty(cmakeExe))
                {
                    return new UpdateApplyResult(
                        Succeeded: false,
                        Cancelled: false,
                        BlockedByDirtyTree: false,
                        BlockedByRunningGame: false,
                        StatusSummary: "CMake not found",
                        Detail: "CMake was not found in PATH, launcher/tools/cmake, or standard Visual Studio install locations. Install CMake or Visual Studio C++ Build Tools.",
                        NewBuiltSha: null,
                        Elapsed: sw.Elapsed);
                }

                if (vsInstalls.Count > 0 && matched is null)
                {
                    log($"[updater] Warning: CMake '{cmakeExe}' did not advertise generator '{vsGenerator}'; continuing configure attempt.");
                }

                log($"[updater] CMake: {cmakeExe}");
                log($"[updater] Generator: {vsGenerator}");

                // 3. Running process guard before starting build
                while (IsGameProcessRunning())
                {
                    ct.ThrowIfCancellationRequested();
                    log("[updater] Waiting for running msae_recomp.exe process to close...");
                    bool retry = await promptToCloseRunningGameAsync();
                    if (!retry)
                    {
                        return new UpdateApplyResult(
                            Succeeded: false,
                            Cancelled: false,
                            BlockedByDirtyTree: false,
                            BlockedByRunningGame: true,
                            StatusSummary: "Game is running",
                            Detail: "Close msae_recomp.exe before building so linking does not fail with LNK1168.",
                            NewBuiltSha: null,
                            Elapsed: sw.Elapsed);
                    }
                }
            }

            // 4. Pull origin/main fast-forward
            if (needsGitPull)
            {
                progress.Report((12, "Pulling updates (git pull --ff-only origin main)..."));
                log("[updater] Running: git pull --ff-only origin main");
                int pullExit = await RunStreamingAsync(gitExe, "pull --ff-only origin main", repoRoot, log, ct);
                if (pullExit != 0)
                {
                    return new UpdateApplyResult(
                        Succeeded: false,
                        Cancelled: false,
                        BlockedByDirtyTree: false,
                        BlockedByRunningGame: false,
                        StatusSummary: "Git pull failed",
                        Detail: $"git pull --ff-only origin main failed with exit code {pullExit}. You can still launch the current build.",
                        NewBuiltSha: null,
                        Elapsed: sw.Elapsed);
                }
            }

            string msaeDir = Path.Combine(repoRoot, "msae_recomp");
            string msaeBuildDir = Path.Combine(msaeDir, "build");
            string ps2Root = Path.Combine(repoRoot, "PS2Recomp");
            string ps2BuildDir = Path.Combine(ps2Root, "out", "build");
            string ps2RecompExe = Path.Combine(ps2BuildDir, "ps2xRecomp", "Release", "ps2_recomp.exe");
            int jobs = BuildPipelineService.ComputeParallelJobCount();
            string msbuildParallelArgs = BuildPipelineService.BuildMsBuildParallelArgs(jobs);
            log($"[updater] Parallel compile: {jobs} worker(s) ({Environment.ProcessorCount} logical CPUs)");

            // 5. Execute minimum tier rebuild
            if (cls.Tier == UpdateTier.Tier0NoRebuild)
            {
                progress.Report((95, "No rebuild required (Tier 0)."));
                log("[updater] Tier 0: Only non-build files changed; skipped CMake.");
            }
            else if (cls.Tier == UpdateTier.Tier1GameRuntime)
            {
                await EnsureMsaeConfiguredAsync(cmakeExe!, msaeDir, msaeBuildDir, vsGenerator, cls.MsaeCMakeChanged, repoRoot, progress, log, ct);
                await EnsureGameClosedBeforeLinkAsync(promptToCloseRunningGameAsync, log, ct);
                await BuildMsaeRecompTargetAsync(cmakeExe!, msaeBuildDir, jobs, repoRoot, progress, 45, 92, log, ct);
            }
            else if (cls.Tier == UpdateTier.Tier2Ps2Runtime)
            {
                await EnsurePs2RecompConfiguredAsync(cmakeExe!, ps2Root, ps2BuildDir, vsGenerator, cls.Ps2RecompCMakeChanged, repoRoot, progress, log, ct);

                progress.Report((30, "Building PS2Recomp runtime & IOP (ps2_runtime ps2_iop)..."));
                log($"[updater] Building PS2Recomp targets: ps2_runtime ps2_iop {msbuildParallelArgs}");
                int ps2Exit = await RunStreamingAsync(
                    cmakeExe!,
                    $"--build \"{ps2BuildDir}\" --config Release --target ps2_runtime ps2_iop {msbuildParallelArgs}",
                    repoRoot,
                    log,
                    ct);
                if (ps2Exit != 0)
                    throw new InvalidOperationException($"PS2Recomp build failed with exit code {ps2Exit}.");

                await EnsureMsaeConfiguredAsync(cmakeExe!, msaeDir, msaeBuildDir, vsGenerator, cls.MsaeCMakeChanged, repoRoot, progress, log, ct);
                await EnsureGameClosedBeforeLinkAsync(promptToCloseRunningGameAsync, log, ct);
                await BuildMsaeRecompTargetAsync(cmakeExe!, msaeBuildDir, jobs, repoRoot, progress, 65, 92, log, ct);
            }
            else // Tier 3: Full Recomp + Rebuild
            {
                await EnsurePs2RecompConfiguredAsync(cmakeExe!, ps2Root, ps2BuildDir, vsGenerator, cls.Ps2RecompCMakeChanged, repoRoot, progress, log, ct);

                var ps2Targets = new List<string>();
                if (cls.Ps2RecompToolChanged || !File.Exists(ps2RecompExe))
                    ps2Targets.Add("ps2_recomp");
                if (cls.Ps2RuntimeOrIopChanged || !HasPs2RuntimeAndIopLibs(ps2BuildDir))
                {
                    ps2Targets.Add("ps2_runtime");
                    ps2Targets.Add("ps2_iop");
                }

                if (ps2Targets.Count > 0)
                {
                    string targetList = string.Join(" ", ps2Targets);
                    progress.Report((26, $"Building PS2Recomp ({targetList})..."));
                    log($"[updater] Building PS2Recomp targets: {targetList} {msbuildParallelArgs}");
                    int ps2Exit = await RunStreamingAsync(
                        cmakeExe!,
                        $"--build \"{ps2BuildDir}\" --config Release --target {targetList} {msbuildParallelArgs}",
                        repoRoot,
                        log,
                        ct);
                    if (ps2Exit != 0)
                        throw new InvalidOperationException($"PS2Recomp build failed with exit code {ps2Exit}.");
                }

                if (!File.Exists(ps2RecompExe))
                    throw new FileNotFoundException("Expected ps2_recomp.exe was not built.", ps2RecompExe);

                // Ensure ELF is staged in repo game_data/SCES_555.73 for recomp.toml relative paths
                string repoGameData = Path.Combine(repoRoot, "game_data");
                string repoElf = Path.Combine(repoGameData, "SCES_555.73");
                if (!File.Exists(repoElf) && File.Exists(WorkspaceLocator.LocalElfPath))
                {
                    Directory.CreateDirectory(repoGameData);
                    File.Copy(WorkspaceLocator.LocalElfPath, repoElf, overwrite: false);
                    log($"[updater] Staged SCES_555.73 into {repoGameData} for recomp.toml");
                }

                progress.Report((45, "Running static recompilation (ps2_recomp.exe recomp.toml)..."));
                log("[updater] Running: ..\\PS2Recomp\\out\\build\\ps2xRecomp\\Release\\ps2_recomp.exe recomp.toml");
                int recompExit = await RunStreamingAsync(ps2RecompExe, "recomp.toml", msaeDir, log, ct);
                if (recompExit != 0)
                    throw new InvalidOperationException($"ps2_recomp.exe exited with code {recompExit}.");

                await EnsureMsaeConfiguredAsync(cmakeExe!, msaeDir, msaeBuildDir, vsGenerator, cls.MsaeCMakeChanged, repoRoot, progress, log, ct);
                await EnsureGameClosedBeforeLinkAsync(promptToCloseRunningGameAsync, log, ct);
                await BuildMsaeRecompTargetAsync(cmakeExe!, msaeBuildDir, jobs, repoRoot, progress, 68, 92, log, ct);
            }

            // 6. Stage exe & DLLs if running standalone outside repo root
            if (cls.Tier >= UpdateTier.Tier1GameRuntime)
            {
                string releaseOutDir = Path.Combine(msaeBuildDir, "Release");
                string builtExe = Path.Combine(releaseOutDir, "msae_recomp.exe");
                if (!File.Exists(builtExe))
                    throw new FileNotFoundException("Expected Release executable was not produced.", builtExe);

                StageOutputsIfStandalone(repoRoot, releaseOutDir, ps2BuildDir, log, ct);
            }

            // 7. Only update build_state.json after all commands finish with exit code 0
            string? newHeadSha = await TryGetGitCommitShaAsync(gitExe, repoRoot, "HEAD", ct);
            if (!string.IsNullOrWhiteSpace(newHeadSha))
            {
                new BuildState
                {
                    LastBuiltSha = newHeadSha,
                    LastBuiltUtc = DateTimeOffset.UtcNow,
                    LastBuiltTier = (int)cls.Tier
                }.Save();
                log($"[updater] Saved build_state.json -> {ShortSha(newHeadSha)} (Tier {(int)cls.Tier}).");
            }

            // 8. If launcher source changed, rebuild & stage launcher self-update
            bool launcherRestartPending = false;
            string? launcherSwapScriptPath = null;
            if (cls.LauncherChanged)
            {
                (launcherRestartPending, launcherSwapScriptPath) =
                    await TryStageLauncherSelfUpdateAsync(repoRoot, progress, log, ct);
            }

            progress.Report((100, launcherRestartPending
                ? "Update complete. Restarting launcher…"
                : "Update complete."));
            return new UpdateApplyResult(
                Succeeded: true,
                Cancelled: false,
                BlockedByDirtyTree: false,
                BlockedByRunningGame: false,
                StatusSummary: $"Up to date ({ShortSha(newHeadSha)})",
                Detail: launcherRestartPending
                    ? $"Updated via Tier {(int)cls.Tier} ({cls.TierDescription}) in {sw.Elapsed:mm\\:ss}. Restarting launcher to apply launcher update…"
                    : $"Updated via Tier {(int)cls.Tier} ({cls.TierDescription}) in {sw.Elapsed:mm\\:ss}.",
                NewBuiltSha: newHeadSha,
                Elapsed: sw.Elapsed,
                LauncherRestartPending: launcherRestartPending,
                LauncherRestartScriptPath: launcherSwapScriptPath);
        }
        catch (OperationCanceledException)
        {
            log("[updater] Update cancelled.");
            return new UpdateApplyResult(
                Succeeded: false,
                Cancelled: true,
                BlockedByDirtyTree: false,
                BlockedByRunningGame: false,
                StatusSummary: "Update cancelled",
                Detail: "Update was cancelled; build_state.json was not updated.",
                NewBuiltSha: null,
                Elapsed: sw.Elapsed);
        }
        catch (Exception ex)
        {
            log($"[updater] [ERROR] {ex.Message}");
            return new UpdateApplyResult(
                Succeeded: false,
                Cancelled: false,
                BlockedByDirtyTree: false,
                BlockedByRunningGame: false,
                StatusSummary: "Update failed",
                Detail: ex.Message,
                NewBuiltSha: null,
                Elapsed: sw.Elapsed);
        }
    }

    private static async Task<(bool Staged, string? SwapScriptPath)> TryStageLauncherSelfUpdateAsync(
        string repoRoot,
        IProgress<(double? Percent, string Status)> progress,
        Action<string> log,
        CancellationToken ct)
    {
        string launcherProj = Path.Combine(repoRoot, "launcher", "MotorStormLauncher.csproj");
        if (!File.Exists(launcherProj))
            return (false, null);

        string? dotnetExe = FindDotnetExecutable();
        if (string.IsNullOrWhiteSpace(dotnetExe))
        {
            log("[updater] [WARN] Launcher files changed, but dotnet SDK was not found; skipping launcher self-rebuild.");
            return (false, null);
        }

        string? currentExePath = Environment.ProcessPath;
        if (string.IsNullOrWhiteSpace(currentExePath))
            currentExePath = Path.Combine(AppContext.BaseDirectory, "MotorStormLauncher.exe");

        if (!currentExePath.EndsWith(".exe", StringComparison.OrdinalIgnoreCase))
            return (false, null);

        string? currentExeDir = Path.GetDirectoryName(currentExePath);
        if (string.IsNullOrWhiteSpace(currentExeDir))
            return (false, null);

        progress.Report((95, "Rebuilding launcher (dotnet publish)…"));
        string stageDir = Path.Combine(Path.GetTempPath(), $"msae_launcher_update_{Guid.NewGuid():N}");
        Directory.CreateDirectory(stageDir);

        bool isSingleFile = !File.Exists(Path.Combine(currentExeDir, "MotorStormLauncher.dll"));
        string publishArgs = isSingleFile
            ? $"publish \"{launcherProj}\" -c Release -r win-x64 --self-contained true -p:PublishSingleFile=true -o \"{stageDir}\" --nologo"
            : $"publish \"{launcherProj}\" -c Release -o \"{stageDir}\" --nologo";

        log($"[updater] Launcher files changed; running: dotnet {publishArgs}");
        int publishExit = await RunStreamingAsync(dotnetExe, publishArgs, repoRoot, log, ct);
        string stagedExe = Path.Combine(stageDir, "MotorStormLauncher.exe");
        if (publishExit != 0 || !File.Exists(stagedExe))
        {
            log($"[updater] [WARN] Launcher self-rebuild failed (exit {publishExit}); keeping existing launcher binary.");
            try { Directory.Delete(stageDir, recursive: true); } catch { }
            return (false, null);
        }

        string swapScriptPath = Path.Combine(Path.GetTempPath(), $"msae_launcher_swap_{Guid.NewGuid():N}.cmd");
        int pid = Environment.ProcessId;
        string script =
            "@echo off\r\n" +
            "setlocal\r\n" +
            "for /L %%i in (1,1,30) do (\r\n" +
            $"  tasklist /FI \"PID eq {pid}\" 2>nul | find \"{pid}\" >nul\r\n" +
            "  if errorlevel 1 goto copy_files\r\n" +
            "  ping 127.0.0.1 -n 2 >nul\r\n" +
            ")\r\n" +
            ":copy_files\r\n" +
            $"xcopy /E /Y /I /Q \"{stageDir}\\*\" \"{currentExeDir}\\\" >nul\r\n" +
            $"start \"\" \"{currentExePath}\"\r\n" +
            $"rmdir /S /Q \"{stageDir}\" >nul 2>&1\r\n" +
            "del /F /Q \"%~f0\" >nul 2>&1\r\n";

        await File.WriteAllTextAsync(swapScriptPath, script, ct);
        log($"[updater] Staged updated launcher in {stageDir}; swap script ready.");
        return (true, swapScriptPath);
    }

    private static string? FindDotnetExecutable()
    {
        string? pathVar = Environment.GetEnvironmentVariable("PATH");
        if (!string.IsNullOrWhiteSpace(pathVar))
        {
            foreach (string dir in pathVar.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries))
            {
                string candidate = Path.Combine(dir, "dotnet.exe");
                if (File.Exists(candidate))
                    return candidate;
            }
        }

        string defaultDotnet = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "dotnet", "dotnet.exe");
        return File.Exists(defaultDotnet) ? defaultDotnet : null;
    }

    private static async Task EnsureGameClosedBeforeLinkAsync(
        Func<Task<bool>> promptToCloseRunningGameAsync,
        Action<string> log,
        CancellationToken ct)
    {
        while (IsGameProcessRunning())
        {
            ct.ThrowIfCancellationRequested();
            log("[updater] msae_recomp.exe is running; prompting user before linking...");
            bool retry = await promptToCloseRunningGameAsync();
            if (!retry)
                throw new InvalidOperationException("msae_recomp.exe is still running; aborted before linking to avoid LNK1168.");
        }
    }

    private static async Task EnsureMsaeConfiguredAsync(
        string cmakeExe,
        string msaeDir,
        string msaeBuildDir,
        string vsGenerator,
        bool msaeCMakeChanged,
        string repoRoot,
        IProgress<(double? Percent, string Status)> progress,
        Action<string> log,
        CancellationToken ct)
    {
        bool clearedCache = BuildPipelineService.ResetBuildCacheIfGeneratorMismatch(msaeBuildDir, vsGenerator, log);
        bool needsConfigure = clearedCache ||
                              !Directory.Exists(msaeBuildDir) ||
                              !File.Exists(Path.Combine(msaeBuildDir, "CMakeCache.txt")) ||
                              msaeCMakeChanged;

        if (!needsConfigure)
            return;

        progress.Report((35, "Configuring msae_recomp CMake..."));
        string args = $"-S \"{msaeDir}\" -B \"{msaeBuildDir}\" -G \"{vsGenerator}\" -A x64 -DMSAE_ENABLE_TRACY=OFF -DMSAE_ENABLE_PDB=OFF -DMSAE_PGO_MODE=OFF";
        log($"[updater] Running: cmake {args}");
        int exit = await RunStreamingAsync(cmakeExe, args, repoRoot, log, ct);
        if (exit != 0)
            throw new InvalidOperationException($"msae_recomp CMake configure failed with exit code {exit}.");
    }

    private static async Task EnsurePs2RecompConfiguredAsync(
        string cmakeExe,
        string ps2Root,
        string ps2BuildDir,
        string vsGenerator,
        bool ps2CMakeChanged,
        string repoRoot,
        IProgress<(double? Percent, string Status)> progress,
        Action<string> log,
        CancellationToken ct,
        string? gitExe = null)
    {
        bool clearedCache = BuildPipelineService.ResetBuildCacheIfGeneratorMismatch(ps2BuildDir, vsGenerator, log);
        bool needsConfigure = clearedCache ||
                              !Directory.Exists(ps2BuildDir) ||
                              !File.Exists(Path.Combine(ps2BuildDir, "CMakeCache.txt")) ||
                              ps2CMakeChanged;

        if (!needsConfigure)
            return;

        string? resolvedGit = !string.IsNullOrWhiteSpace(gitExe) ? gitExe : WorkspaceLocator.FindGitExe();
        string gitArg = !string.IsNullOrWhiteSpace(resolvedGit)
            ? $" -DGIT_EXECUTABLE=\"{resolvedGit}\""
            : string.Empty;

        progress.Report((20, "Configuring PS2Recomp CMake..."));
        string args = $"-S \"{ps2Root}\" -B \"{ps2BuildDir}\" -G \"{vsGenerator}\" -A x64 -DCMAKE_POLICY_VERSION_MINIMUM=3.5{gitArg} -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_ENABLE_DEBUG_UI=OFF -DMSAE_ENABLE_PDB=OFF";
        log($"[updater] Running: cmake {args}");
        int exit = await RunStreamingAsync(cmakeExe, args, repoRoot, log, ct);
        if (exit != 0)
            throw new InvalidOperationException($"PS2Recomp CMake configure failed with exit code {exit}.");
    }

    private static async Task BuildMsaeRecompTargetAsync(
        string cmakeExe,
        string msaeBuildDir,
        int jobs,
        string repoRoot,
        IProgress<(double? Percent, string Status)> progress,
        double startPct,
        double endPct,
        Action<string> log,
        CancellationToken ct)
    {
        progress.Report((startPct, $"Building msae_recomp (Release, {jobs} workers)..."));
        string args = $"--build \"{msaeBuildDir}\" --config Release --target msae_recomp {BuildPipelineService.BuildMsBuildParallelArgs(jobs)}";
        log($"[updater] Running: cmake {args}");

        int tick = 0;
        int exit = await RunStreamingAsync(
            cmakeExe,
            args,
            repoRoot,
            line =>
            {
                log(line);
                if (line.Contains(".cxx", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains(".cpp", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains(".obj", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains("Generating code", StringComparison.OrdinalIgnoreCase))
                {
                    tick++;
                    double pct = Math.Min(endPct, startPct + (tick * 0.05));
                    progress.Report((pct, $"Building msae_recomp (Release, {jobs} workers)..."));
                }
            },
            ct);

        if (exit != 0)
            throw new InvalidOperationException($"msae_recomp build failed with exit code {exit}.");
    }

    private static void StageOutputsIfStandalone(
        string repoRoot,
        string releaseOutDir,
        string ps2BuildDir,
        Action<string> log,
        CancellationToken ct)
    {
        string launcherDir = WorkspaceLocator.LauncherDir;
        string normalizedOut = Path.GetFullPath(releaseOutDir).TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
        string normalizedLauncher = Path.GetFullPath(launcherDir).TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
        if (string.Equals(normalizedOut, normalizedLauncher, StringComparison.OrdinalIgnoreCase))
            return;

        string normalizedRepo = Path.GetFullPath(repoRoot).TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
        string normalizedLocalSource = Path.GetFullPath(WorkspaceLocator.LocalSourceDir).TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
        bool isStandaloneInstall = File.Exists(WorkspaceLocator.LocalExePath) ||
                                   string.Equals(normalizedRepo, normalizedLocalSource, StringComparison.OrdinalIgnoreCase);

        if (!isStandaloneInstall)
            return;

        string builtExe = Path.Combine(releaseOutDir, "msae_recomp.exe");
        File.Copy(builtExe, WorkspaceLocator.LocalExePath, overwrite: true);
        log($"[updater] Staged msae_recomp.exe -> {WorkspaceLocator.LocalExePath}");

        foreach (string dllPath in Directory.EnumerateFiles(releaseOutDir, "*.dll"))
        {
            ct.ThrowIfCancellationRequested();
            string destDll = Path.Combine(launcherDir, Path.GetFileName(dllPath));
            File.Copy(dllPath, destDll, overwrite: true);
        }

        string localSdl2Dll = Path.Combine(launcherDir, "SDL2.dll");
        string builtSdl2Dll = Path.Combine(ps2BuildDir, "_deps", "sdl2-build", "Release", "SDL2.dll");
        if (!File.Exists(localSdl2Dll) && File.Exists(builtSdl2Dll))
        {
            File.Copy(builtSdl2Dll, localSdl2Dll, overwrite: true);
        }
    }

    private static UpdateTier DetermineMinimumLocalBuildTier(string repoRoot)
    {
        string recompiledDir = Path.Combine(repoRoot, "msae_recomp", "src", "recompiled");
        bool hasRecompiled = Directory.Exists(recompiledDir) &&
                             Directory.EnumerateFiles(recompiledDir, "*.cpp", SearchOption.TopDirectoryOnly).Any();
        if (!hasRecompiled)
            return UpdateTier.Tier3FullRecomp;

        string ps2BuildDir = Path.Combine(repoRoot, "PS2Recomp", "out", "build");
        if (!HasPs2RuntimeAndIopLibs(ps2BuildDir))
            return UpdateTier.Tier2Ps2Runtime;

        return UpdateTier.Tier1GameRuntime;
    }

    private static bool HasPs2RuntimeAndIopLibs(string ps2BuildDir)
    {
        string runtimeDir = Path.Combine(ps2BuildDir, "ps2xRuntime");
        string iopDir = Path.Combine(ps2BuildDir, "ps2xIOP");

        bool hasRuntime = Directory.Exists(runtimeDir) &&
                          Directory.EnumerateFiles(runtimeDir, "ps2_runtime.lib", SearchOption.AllDirectories)
                                   .Any(p => p.Contains($"{Path.DirectorySeparatorChar}Release{Path.DirectorySeparatorChar}", StringComparison.OrdinalIgnoreCase));

        bool hasIop = Directory.Exists(iopDir) &&
                      Directory.EnumerateFiles(iopDir, "ps2_iop.lib", SearchOption.AllDirectories)
                               .Any(p => p.Contains($"{Path.DirectorySeparatorChar}Release{Path.DirectorySeparatorChar}", StringComparison.OrdinalIgnoreCase));

        return hasRuntime && hasIop;
    }

    private static async Task<string?> TryGetGitCommitShaAsync(
        string gitExe,
        string repoRoot,
        string revision,
        CancellationToken ct)
    {
        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeoutCts.CancelAfter(GitCommandTimeout);

        var res = await RunCaptureAsync(gitExe, $"rev-parse {revision}", repoRoot, timeoutCts.Token);
        if (res.ExitCode != 0)
            return null;

        string sha = res.StdOut.Trim();
        return string.IsNullOrWhiteSpace(sha) ? null : sha;
    }

    private static async Task<IReadOnlyList<string>> GetDirtyTrackedFilesAsync(
        string gitExe,
        string repoRoot,
        CancellationToken ct)
    {
        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeoutCts.CancelAfter(GitCommandTimeout);

        var res = await RunCaptureAsync(gitExe, "status --porcelain --untracked-files=no", repoRoot, timeoutCts.Token);
        if (res.ExitCode != 0 || string.IsNullOrWhiteSpace(res.StdOut))
            return [];

        var dirty = new List<string>();
        foreach (string line in res.StdOut.Split(['\r', '\n'], StringSplitOptions.RemoveEmptyEntries))
        {
            if (line.Length > 3)
                dirty.Add(line[3..].Trim());
            else if (!string.IsNullOrWhiteSpace(line))
                dirty.Add(line.Trim());
        }
        return dirty;
    }

    private static async Task<IReadOnlyList<string>?> GetDiffNameOnlyAsync(
        string gitExe,
        string repoRoot,
        string rangeSpec,
        Action<string> log,
        CancellationToken ct)
    {
        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeoutCts.CancelAfter(GitCommandTimeout);

        var res = await RunCaptureAsync(gitExe, $"diff --name-only {rangeSpec}", repoRoot, timeoutCts.Token);
        if (res.ExitCode != 0)
        {
            log($"[updater] git diff --name-only {rangeSpec} exited with {res.ExitCode}: {res.StdErr.Trim()}");
            return null;
        }

        string[] lines = res.StdOut.Split(['\r', '\n'], StringSplitOptions.RemoveEmptyEntries);
        return lines;
    }

    private static string ShortSha(string? sha)
    {
        if (string.IsNullOrWhiteSpace(sha))
            return "unknown";

        string trimmed = sha.Trim();
        return trimmed.Length <= 7 ? trimmed : trimmed[..7];
    }

    private static async Task<(int ExitCode, string StdOut, string StdErr)> RunCaptureAsync(
        string fileName,
        string arguments,
        string workingDirectory,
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
        var stdOut = new StringBuilder();
        var stdErr = new StringBuilder();
        var outDone = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var errDone = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);

        process.OutputDataReceived += (_, e) =>
        {
            if (e.Data is null) outDone.TrySetResult();
            else stdOut.AppendLine(e.Data);
        };
        process.ErrorDataReceived += (_, e) =>
        {
            if (e.Data is null) errDone.TrySetResult();
            else stdErr.AppendLine(e.Data);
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
            }
        });

        await process.WaitForExitAsync(ct);
        await Task.WhenAny(Task.WhenAll(outDone.Task, errDone.Task), Task.Delay(2000, CancellationToken.None));
        return (process.ExitCode, stdOut.ToString(), stdErr.ToString());
    }

    private static async Task<int> RunStreamingAsync(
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
            else log(e.Data);
        };
        process.ErrorDataReceived += (_, e) =>
        {
            if (e.Data is null) errDone.TrySetResult();
            else log(e.Data);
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
            }
        });

        await process.WaitForExitAsync(ct);
        await Task.WhenAny(Task.WhenAll(outDone.Task, errDone.Task), Task.Delay(2000, CancellationToken.None));
        return process.ExitCode;
    }
}
