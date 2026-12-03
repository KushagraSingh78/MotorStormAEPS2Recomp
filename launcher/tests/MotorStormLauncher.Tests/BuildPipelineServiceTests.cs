using System;
using System.IO;
using MotorStormLauncher.Services;
using NUnit.Framework;

namespace MotorStormLauncher.Tests;

[TestFixture]
public class BuildPipelineServiceTests
{
    private const long GiB = 1024L * 1024L * 1024L;

    [TestCase(1, 16L * GiB, ExpectedResult = 1)]
    [TestCase(12, 8L * GiB, ExpectedResult = 3)]
    [TestCase(20, 16L * GiB, ExpectedResult = 10)]
    [TestCase(16, 32L * GiB, ExpectedResult = 16)]
    [TestCase(32, 64L * GiB, ExpectedResult = 32)]
    [TestCase(12, 0L, ExpectedResult = 12)]
    [TestCase(8, 2L * GiB, ExpectedResult = 2)]
    public int ComputeParallelJobCount_RespectsCpuAndRamBudget(int logicalProcessors, long totalMemoryBytes)
    {
        return BuildPipelineService.ComputeParallelJobCount(logicalProcessors, totalMemoryBytes);
    }

    [Test]
    public void BuildMsBuildParallelArgs_IncludesMultiToolTaskFlags()
    {
        string args = BuildPipelineService.BuildMsBuildParallelArgs(12);

        Assert.That(args, Does.Contain("/m:12"));
        Assert.That(args, Does.Contain("/p:UseMultiToolTask=true"));
        Assert.That(args, Does.Contain("/p:EnforceProcessCountAcrossBuilds=true"));
        Assert.That(args, Does.Contain("/p:MultiProcMaxCount=12"));
        Assert.That(args, Does.Contain("/p:CL_MPCount=12"));
        Assert.That(args, Does.Contain("/nologo"));
    }

    [Test]
    public void ParseVsWhereJson_ParsesVs2026AndVs2022()
    {
        const string json = """
        [
          {
            "installationPath": "C:\\Program Files\\Microsoft Visual Studio\\18\\Community",
            "installationVersion": "18.1.12345.0"
          },
          {
            "installationPath": "C:\\Program Files\\Microsoft Visual Studio\\2022\\BuildTools",
            "installationVersion": "17.14.37614.0"
          }
        ]
        """;

        var list = WorkspaceLocator.ParseVsWhereJson(json, verifyDirectoryExists: false);

        Assert.That(list, Has.Count.EqualTo(2));
        Assert.That(list[0].GeneratorName, Is.EqualTo("Visual Studio 18 2026"));
        Assert.That(list[1].GeneratorName, Is.EqualTo("Visual Studio 17 2022"));
    }

    [Test]
    public void CmakeHelpContainsGenerator_MatchesExactGeneratorLine()
    {
        const string cmake328Help = """
        Generators
          Visual Studio 17 2022        = Generates Visual Studio 2022 project files.
          Visual Studio 16 2019        = Generates Visual Studio 2019 project files.
        """;

        const string cmake44Help = """
        Generators
        * Visual Studio 18 2026        = Generates Visual Studio 2026 project files.
          Visual Studio 17 2022        = Generates Visual Studio 2022 project files.
        """;

        Assert.That(WorkspaceLocator.CmakeHelpContainsGenerator(cmake328Help, "Visual Studio 18 2026"), Is.False);
        Assert.That(WorkspaceLocator.CmakeHelpContainsGenerator(cmake328Help, "Visual Studio 17 2022"), Is.True);
        Assert.That(WorkspaceLocator.CmakeHelpContainsGenerator(cmake44Help, "Visual Studio 18 2026"), Is.True);
    }

    [Test]
    public void ResolveCompatibleToolchain_PrefersMatchingVs2026CmakeOrFallsBackToVs2022()
    {
        var vs2026 = new VisualStudioInfo("Visual Studio 18 2026", @"C:\VS18\Community", "18.0.0");
        var vs2022 = new VisualStudioInfo("Visual Studio 17 2022", @"C:\VS2022\BuildTools", "17.14.0");
        string bundled2026 = @"C:\VS18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe";
        string oldPathCmake = @"C:\Program Files\CMake\bin\cmake.exe";

        var oldOnly = WorkspaceLocator.ResolveCompatibleToolchain(
            [vs2026, vs2022],
            [oldPathCmake],
            (cmake, gen) => cmake == oldPathCmake && gen == "Visual Studio 17 2022");

        Assert.That(oldOnly, Is.Not.Null);
        Assert.That(oldOnly!.Value.Vs.GeneratorName, Is.EqualTo("Visual Studio 17 2022"));

        var bundledMatch = WorkspaceLocator.ResolveCompatibleToolchain(
            [vs2026, vs2022],
            [oldPathCmake, bundled2026],
            (cmake, gen) => cmake == bundled2026 ? gen is "Visual Studio 18 2026" or "Visual Studio 17 2022" : gen == "Visual Studio 17 2022");

        Assert.That(bundledMatch, Is.Not.Null);
        Assert.That(bundledMatch!.Value.CmakeExe, Is.EqualTo(bundled2026));
        Assert.That(bundledMatch.Value.Vs.GeneratorName, Is.EqualTo("Visual Studio 18 2026"));

        var incompatible = WorkspaceLocator.ResolveCompatibleToolchain(
            [vs2026],
            [oldPathCmake],
            (_, gen) => gen == "Visual Studio 17 2022");
        Assert.That(incompatible, Is.Null);
    }

    [Test]
    public void ResetBuildCacheIfGeneratorMismatch_ClearsMismatchedOrIncompleteCacheAndPreservesValidCache()
    {
        string tempRoot = Path.Combine(Path.GetTempPath(), $"msae_cmake_cache_test_{Guid.NewGuid():N}");
        Directory.CreateDirectory(tempRoot);
        try
        {
            string cacheFile = Path.Combine(tempRoot, "CMakeCache.txt");
            string cmakeFiles = Path.Combine(tempRoot, "CMakeFiles");
            Directory.CreateDirectory(cmakeFiles);

            // 1. Valid matching cache should be preserved.
            File.WriteAllText(cacheFile, "CMAKE_GENERATOR:INTERNAL=Visual Studio 17 2022\nCMAKE_PROJECT_NAME:STATIC=PS2RetroX\n");
            Assert.That(BuildPipelineService.ResetBuildCacheIfGeneratorMismatch(tempRoot, "Visual Studio 17 2022"), Is.False);
            Assert.That(File.Exists(cacheFile), Is.True);

            // 2. Generator mismatch should clear CMakeCache.txt + CMakeFiles.
            Assert.That(BuildPipelineService.ResetBuildCacheIfGeneratorMismatch(tempRoot, "Visual Studio 18 2026"), Is.True);
            Assert.That(File.Exists(cacheFile), Is.False);
            Assert.That(Directory.Exists(cmakeFiles), Is.False);

            // 3. Incomplete cache missing CMAKE_PROJECT_NAME should also be cleared.
            Directory.CreateDirectory(cmakeFiles);
            File.WriteAllText(cacheFile, "CMAKE_GENERATOR:INTERNAL=Visual Studio 18 2026\n");
            Assert.That(BuildPipelineService.ResetBuildCacheIfGeneratorMismatch(tempRoot, "Visual Studio 18 2026"), Is.True);
            Assert.That(File.Exists(cacheFile), Is.False);
        }
        finally
        {
            if (Directory.Exists(tempRoot))
                Directory.Delete(tempRoot, recursive: true);
        }
    }
}
