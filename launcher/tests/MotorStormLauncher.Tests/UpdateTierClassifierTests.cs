using System;
using System.IO;
using MotorStormLauncher.Models;
using MotorStormLauncher.Services;
using NUnit.Framework;

namespace MotorStormLauncher.Tests;

[TestFixture]
public sealed class UpdateTierClassifierTests
{
    [TestCase("docs/architecture.md", UpdateTier.Tier0NoRebuild)]
    [TestCase("tools/smoke_boot.ps1", UpdateTier.Tier0NoRebuild)]
    [TestCase("launcher/MainWindow.xaml.cs", UpdateTier.Tier0NoRebuild)]
    [TestCase("README.md", UpdateTier.Tier0NoRebuild)]
    [TestCase("STATUS.md", UpdateTier.Tier0NoRebuild)]
    [TestCase("handoff.md", UpdateTier.Tier0NoRebuild)]
    [TestCase("play_msae_3x_180fps_optimized.bat", UpdateTier.Tier0NoRebuild)]
    [TestCase("play_msae_2x_60fps.bat", UpdateTier.Tier0NoRebuild)]
    [TestCase(".gitignore", UpdateTier.Tier0NoRebuild)]
    [TestCase("PS2Recomp/ps2xStudio/main.cpp", UpdateTier.Tier0NoRebuild)]
    [TestCase("PS2Recomp/ps2xTest/tests.cpp", UpdateTier.Tier0NoRebuild)]
    [TestCase("PS2Recomp/ps2xAnalyzer/analyzer.cpp", UpdateTier.Tier0NoRebuild)]
    [TestCase("", UpdateTier.Tier0NoRebuild)]
    [TestCase("   ", UpdateTier.Tier0NoRebuild)]
    public void ClassifyPath_Tier0Paths_ReturnNoRebuild(string path, UpdateTier expected)
    {
        Assert.That(UpdateTierClassifier.ClassifyPath(path), Is.EqualTo(expected));
    }

    [TestCase("msae_recomp/src/runtime/main.cpp", UpdateTier.Tier1GameRuntime)]
    [TestCase("msae_recomp/src/runtime/decomp/msae_collision.cpp", UpdateTier.Tier1GameRuntime)]
    [TestCase("msae_recomp/CMakeLists.txt", UpdateTier.Tier1GameRuntime)]
    [TestCase("msae_recomp/src/recompiled/sub_00100008.cpp", UpdateTier.Tier1GameRuntime)]
    public void ClassifyPath_Tier1Paths_ReturnGameRuntimeRebuild(string path, UpdateTier expected)
    {
        Assert.That(UpdateTierClassifier.ClassifyPath(path), Is.EqualTo(expected));
    }

    [TestCase("PS2Recomp/ps2xRuntime/src/lib/gs/gs_gl_backend.cpp", UpdateTier.Tier2Ps2Runtime)]
    [TestCase("PS2Recomp/ps2xRuntime/include/ps2_runtime.h", UpdateTier.Tier2Ps2Runtime)]
    [TestCase("PS2Recomp/ps2xIOP/src/emulator/core/iop_memory.cpp", UpdateTier.Tier2Ps2Runtime)]
    [TestCase("PS2Recomp/CMakeLists.txt", UpdateTier.Tier2Ps2Runtime)]
    public void ClassifyPath_Tier2Paths_ReturnPs2RuntimeRebuild(string path, UpdateTier expected)
    {
        Assert.That(UpdateTierClassifier.ClassifyPath(path), Is.EqualTo(expected));
    }

    [TestCase("msae_recomp/recomp.toml", UpdateTier.Tier3FullRecomp)]
    [TestCase("PS2Recomp/ps2xRecomp/src/lib/fpu_translator.cpp", UpdateTier.Tier3FullRecomp)]
    [TestCase("PS2Recomp/ps2xRecomp/CMakeLists.txt", UpdateTier.Tier3FullRecomp)]
    public void ClassifyPath_Tier3Paths_ReturnFullRecomp(string path, UpdateTier expected)
    {
        Assert.That(UpdateTierClassifier.ClassifyPath(path), Is.EqualTo(expected));
    }

    [Test]
    public void ClassifyPath_NormalizesBackslashesLeadingSlashAndCase()
    {
        Assert.That(
            UpdateTierClassifier.NormalizeRepoPath(@"  .\msae_recomp\\src\runtime\main.cpp  "),
            Is.EqualTo("msae_recomp/src/runtime/main.cpp"));

        Assert.That(
            UpdateTierClassifier.ClassifyPath(@"PS2Recomp\ps2xRuntime\src\lib\ps2_runtime.cpp"),
            Is.EqualTo(UpdateTier.Tier2Ps2Runtime));

        Assert.That(
            UpdateTierClassifier.ClassifyPath(@"/MSAE_RECOMP/RECOMP.TOML"),
            Is.EqualTo(UpdateTier.Tier3FullRecomp));

        Assert.That(
            UpdateTierClassifier.ClassifyPath(@".\DOCS\notes.MD"),
            Is.EqualTo(UpdateTier.Tier0NoRebuild));

        Assert.That(
            UpdateTierClassifier.ClassifyPath(@"./PS2RECOMP/PS2XRECOMP/main.cpp"),
            Is.EqualTo(UpdateTier.Tier3FullRecomp));
    }

    [Test]
    public void ClassifyChanges_EmptyList_ReturnsTier0()
    {
        UpdateClassificationResult result = UpdateTierClassifier.ClassifyChanges([]);

        Assert.That(result.Tier, Is.EqualTo(UpdateTier.Tier0NoRebuild));
        Assert.That(result.ChangedFiles, Is.Empty);
        Assert.That(result.MsaeCMakeChanged, Is.False);
        Assert.That(result.Ps2RecompCMakeChanged, Is.False);
        Assert.That(result.Ps2RecompToolChanged, Is.False);
        Assert.That(result.Ps2RuntimeOrIopChanged, Is.False);
        Assert.That(result.RecompTomlChanged, Is.False);
    }

    [Test]
    public void ClassifyChanges_MixedTierDiffs_HighestTierWinsAndFlagsPreserved()
    {
        // Tier 0 + Tier 1 -> Tier 1
        UpdateClassificationResult t0And1 = UpdateTierClassifier.ClassifyChanges([
            "README.md",
            @"tools\smoke_boot.ps1",
            @"msae_recomp\src\runtime\decomp\msae_camera.cpp",
            "msae_recomp/CMakeLists.txt"
        ]);
        Assert.That(t0And1.Tier, Is.EqualTo(UpdateTier.Tier1GameRuntime));
        Assert.That(t0And1.MsaeCMakeChanged, Is.True);
        Assert.That(t0And1.Ps2RecompCMakeChanged, Is.False);
        Assert.That(t0And1.ChangedFiles, Has.Count.EqualTo(4));

        // Tier 0 + Tier 1 + Tier 2 -> Tier 2
        UpdateClassificationResult t012 = UpdateTierClassifier.ClassifyChanges([
            "launcher/MainWindow.xaml",
            "msae_recomp/src/runtime/main.cpp",
            @"PS2Recomp\ps2xIOP\src\emulator\core\iop_memory.cpp",
            "PS2Recomp/CMakeLists.txt"
        ]);
        Assert.That(t012.Tier, Is.EqualTo(UpdateTier.Tier2Ps2Runtime));
        Assert.That(t012.Ps2RecompCMakeChanged, Is.True);
        Assert.That(t012.Ps2RuntimeOrIopChanged, Is.True);
        Assert.That(t012.Ps2RecompToolChanged, Is.False);

        // Tier 0 + Tier 2 + Tier 3 -> Tier 3
        UpdateClassificationResult t023 = UpdateTierClassifier.ClassifyChanges([
            "STATUS.md",
            "PS2Recomp/ps2xRuntime/src/lib/gs/gs_gl_backend.cpp",
            @"msae_recomp\recomp.toml"
        ]);
        Assert.That(t023.Tier, Is.EqualTo(UpdateTier.Tier3FullRecomp));
        Assert.That(t023.Ps2RuntimeOrIopChanged, Is.True);
        Assert.That(t023.RecompTomlChanged, Is.True);
        Assert.That(t023.Ps2RecompToolChanged, Is.False);

        // Tier 1 + Tier 3 -> Tier 3 (with deduplication across slash variants)
        UpdateClassificationResult t1And3 = UpdateTierClassifier.ClassifyChanges([
            "msae_recomp/CMakeLists.txt",
            @"./msae_recomp\CMakeLists.txt",
            @"PS2Recomp\ps2xRecomp\src\lib\ps2_recompiler.cpp"
        ]);
        Assert.That(t1And3.Tier, Is.EqualTo(UpdateTier.Tier3FullRecomp));
        Assert.That(t1And3.MsaeCMakeChanged, Is.True);
        Assert.That(t1And3.Ps2RecompToolChanged, Is.True);
        Assert.That(t1And3.ChangedFiles, Has.Count.EqualTo(2));
    }

    [Test]
    public void BuildState_SaveAndLoad_RoundTripAndHandlesMissingOrCorruptFiles()
    {
        string tempDir = Path.Combine(Path.GetTempPath(), $"msae_buildstate_test_{Guid.NewGuid():N}");
        Directory.CreateDirectory(tempDir);
        try
        {
            string statePath = Path.Combine(tempDir, "build_state.json");

            // Missing file returns null
            Assert.That(BuildState.Load(statePath), Is.Null);

            // Corrupt JSON returns null
            File.WriteAllText(statePath, "{ not valid json");
            Assert.That(BuildState.Load(statePath), Is.Null);

            // Round-trip save & load
            var expected = new BuildState
            {
                LastBuiltSha = "0123456789abcdef0123456789abcdef01234567",
                LastBuiltUtc = new DateTimeOffset(2026, 12, 2, 10, 30, 0, TimeSpan.Zero),
                LastBuiltTier = 2
            };
            expected.Save(statePath);

            BuildState? loaded = BuildState.Load(statePath);
            Assert.That(loaded, Is.Not.Null);
            Assert.That(loaded!.LastBuiltSha, Is.EqualTo(expected.LastBuiltSha));
            Assert.That(loaded.LastBuiltUtc, Is.EqualTo(expected.LastBuiltUtc));
            Assert.That(loaded.LastBuiltTier, Is.EqualTo(2));
        }
        finally
        {
            if (Directory.Exists(tempDir))
                Directory.Delete(tempDir, recursive: true);
        }
    }

    [Test]
    public void ClassifyChanges_TracksLauncherChangedFlag()
    {
        UpdateClassificationResult launcherSource = UpdateTierClassifier.ClassifyChanges([
            "launcher/Models/LauncherConfig.cs",
            "launcher/MainWindow.xaml.cs"
        ]);
        Assert.That(launcherSource.Tier, Is.EqualTo(UpdateTier.Tier0NoRebuild));
        Assert.That(launcherSource.LauncherChanged, Is.True);

        UpdateClassificationResult docsAndTestsOnly = UpdateTierClassifier.ClassifyChanges([
            "launcher/README.md",
            "launcher/tests/MotorStormLauncher.Tests/UpdateTierClassifierTests.cs",
            "msae_recomp/src/runtime/main.cpp"
        ]);
        Assert.That(docsAndTestsOnly.Tier, Is.EqualTo(UpdateTier.Tier1GameRuntime));
        Assert.That(docsAndTestsOnly.LauncherChanged, Is.False);
    }
}
