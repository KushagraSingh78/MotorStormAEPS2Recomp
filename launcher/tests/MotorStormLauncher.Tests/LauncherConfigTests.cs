using System.Collections.Generic;
using System.Text.Json;
using MotorStormLauncher.Models;
using NUnit.Framework;

namespace MotorStormLauncher.Tests;

[TestFixture]
public sealed class LauncherConfigTests
{
    private static readonly JsonSerializerOptions JsonOpts = new()
    {
        PropertyNamingPolicy = JsonNamingPolicy.CamelCase
    };

    [Test]
    public void CreateDefaults_EnablesHqReflectionsByDefault()
    {
        LauncherConfig cfg = LauncherConfig.CreateDefaults();
        Assert.That(cfg.HqReflections, Is.True);
    }

    [Test]
    public void ApplyEnvironmentVariables_SetsHqReflectionsFlag()
    {
        LauncherConfig cfg = LauncherConfig.CreateDefaults();
        var env = new Dictionary<string, string?>();

        cfg.HqReflections = true;
        cfg.ApplyEnvironmentVariables(env);
        Assert.That(env["MSAE_HQ_REFLECTIONS"], Is.EqualTo("1"));

        cfg.HqReflections = false;
        cfg.ApplyEnvironmentVariables(env);
        Assert.That(env["MSAE_HQ_REFLECTIONS"], Is.EqualTo("0"));
    }

    [Test]
    public void ApplyEnvironmentVariables_SetsMcDirAndClearsMcLog()
    {
        LauncherConfig cfg = LauncherConfig.CreateDefaults();
        var env = new Dictionary<string, string?>
        {
            ["MSAE_MC_LOG"] = "1"
        };

        cfg.ApplyEnvironmentVariables(env, @"C:\Temp\custom_mc0");
        Assert.That(env["MSAE_MC_DIR"], Is.EqualTo(@"C:\Temp\custom_mc0"));
        Assert.That(env.ContainsKey("MSAE_MC_LOG"), Is.False);
    }

    [Test]
    public void JsonRoundTrip_PreservesHqReflectionsAndDefaultsLegacyConfig()
    {
        LauncherConfig cfg = LauncherConfig.CreateDefaults();
        cfg.HqReflections = false;
        string json = JsonSerializer.Serialize(cfg, JsonOpts);

        LauncherConfig? roundTrip = JsonSerializer.Deserialize<LauncherConfig>(json, JsonOpts);
        Assert.That(roundTrip, Is.Not.Null);
        Assert.That(roundTrip!.HqReflections, Is.False);

        // Legacy config JSON without hqReflections property should default to true.
        LauncherConfig? legacy = JsonSerializer.Deserialize<LauncherConfig>(
            "{\"fpsCap\":\"60\",\"resScale\":2}", JsonOpts);
        Assert.That(legacy, Is.Not.Null);
        Assert.That(legacy!.HqReflections, Is.True);
        Assert.That(legacy.TextureReplacementsEnabled, Is.True);
    }

    [Test]
    public void ApplyEnvironmentVariables_SetsTextureReplacementVars()
    {
        LauncherConfig cfg = LauncherConfig.CreateDefaults();
        var env = new Dictionary<string, string?>();

        cfg.TextureReplacementsEnabled = true;
        cfg.ApplyEnvironmentVariables(env);
        Assert.That(env["MSAE_TEX_REPLACE"], Is.EqualTo("1"));
        Assert.That(env.ContainsKey("MSAE_TEX_REPLACE_DIR"), Is.True);

        cfg.TextureReplacementsEnabled = false;
        cfg.ApplyEnvironmentVariables(env);
        Assert.That(env["MSAE_TEX_REPLACE"], Is.EqualTo("0"));
        Assert.That(env.ContainsKey("MSAE_TEX_REPLACE_DIR"), Is.False);
    }

    [Test]
    public void NormalizeAndApplyEnvironment_SupportsUltrawideAndAutoAspects()
    {
        foreach (string ratio in new[] { "21:9", "32:9", "auto" })
        {
            LauncherConfig cfg = LauncherConfig.CreateDefaults();
            cfg.AspectRatio = ratio;
            cfg.Normalize();
            Assert.That(cfg.AspectRatio, Is.EqualTo(ratio));

            var env = new Dictionary<string, string?>();
            cfg.ApplyEnvironmentVariables(env);
            Assert.That(env["MSAE_ASPECT"], Is.EqualTo(ratio));
        }

        LauncherConfig invalid = LauncherConfig.CreateDefaults();
        invalid.AspectRatio = "99:1";
        invalid.Normalize();
        Assert.That(invalid.AspectRatio, Is.EqualTo("16:9"));
    }

    [Test]
    public void CustomMusic_DefaultsNormalizeAndApplyEnvironment()
    {
        LauncherConfig cfg = LauncherConfig.CreateDefaults();
        Assert.That(cfg.CustomMusicEnabled, Is.True);
        Assert.That(cfg.CustomMusicDir, Is.EqualTo(string.Empty));
        Assert.That(cfg.CustomMusicMode, Is.EqualTo("mix"));

        var env = new Dictionary<string, string?>();
        cfg.ApplyEnvironmentVariables(env);
        Assert.That(env["MSAE_CUSTOM_MUSIC"], Is.EqualTo("1"));
        Assert.That(env["MSAE_CUSTOM_MUSIC_MODE"], Is.EqualTo("mix"));
        Assert.That(env["MSAE_CUSTOM_MUSIC_DIR"], Is.EqualTo(
            MotorStormLauncher.Services.WorkspaceLocator.ResolveDefaultMusicDir()));

        cfg.CustomMusicDir = @"D:\MyMusic";
        cfg.CustomMusicMode = "custom_only";
        cfg.ApplyEnvironmentVariables(env);
        Assert.That(env["MSAE_CUSTOM_MUSIC_DIR"], Is.EqualTo(@"D:\MyMusic"));
        Assert.That(env["MSAE_CUSTOM_MUSIC_MODE"], Is.EqualTo("custom_only"));

        cfg.CustomMusicEnabled = false;
        cfg.CustomMusicMode = "invalid_mode";
        cfg.ApplyEnvironmentVariables(env);
        Assert.That(env["MSAE_CUSTOM_MUSIC"], Is.EqualTo("0"));
        Assert.That(env["MSAE_CUSTOM_MUSIC_MODE"], Is.EqualTo("mix"));
        Assert.That(env.ContainsKey("MSAE_CUSTOM_MUSIC_DIR"), Is.False);
    }
}
