using MotorStormLauncher.Services;
using NUnit.Framework;

namespace MotorStormLauncher.Tests;

[TestFixture]
public class BuildPipelineServiceTests
{
    private const long GiB = 1024L * 1024L * 1024L;

    [TestCase(1, 16L * GiB, ExpectedResult = 1)]
    [TestCase(12, 8L * GiB, ExpectedResult = 7)]
    [TestCase(20, 16L * GiB, ExpectedResult = 18)]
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
}
