using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Text.Json;
using System.Text.Json.Serialization;
using MotorStormLauncher.Services;

namespace MotorStormLauncher.Models;

public sealed class LauncherConfig
{
    public static readonly string[] ValidFpsCaps = ["30", "60", "120", "180", "Uncapped"];
    public static readonly int[] ValidResScales = [1, 2, 3, 4];
    public static readonly string[] ValidAspectRatios = ["16:9", "21:9", "32:9", "4:3", "auto"];
    public static readonly string[] ValidWindowModes = ["borderless", "windowed", "fullscreen"];
    public static readonly string[] ValidBackends = ["gl", "cpu"];
    public static readonly string[] ValidAaModes = ["off", "smaa2x", "smaa3x", "smaa4x"];
    public static readonly string[] ValidFsrModes = ["off", "easu_rcas", "rcas"];
    public static readonly int[] ValidAnisoLevels = [2, 4, 8, 16];
    public static readonly string[] ValidCustomMusicModes = ["mix", "custom_only"];

    private static readonly JsonSerializerOptions JsonOptions = new()
    {
        WriteIndented = true,
        PropertyNamingPolicy = JsonNamingPolicy.CamelCase,
        DefaultIgnoreCondition = JsonIgnoreCondition.Never
    };

    public string IsoPath { get; set; } = string.Empty;
    public string FpsCap { get; set; } = "60";
    public int ResScale { get; set; } = 2;
    public string AspectRatio { get; set; } = "16:9";
    public string WindowMode { get; set; } = "borderless";
    public string GsBackend { get; set; } = "gl";
    public bool VSync { get; set; } = false;
    public string AaMode { get; set; } = "off";
    public string FsrMode { get; set; } = "off";
    public double FsrSharpness { get; set; } = 0.50;
    public bool AnisoEnabled { get; set; } = true;
    public int AnisoLevel { get; set; } = 16;
    public bool GfxEnhance { get; set; } = true;
    public bool HqReflections { get; set; } = true;
    public bool TextureReplacementsEnabled { get; set; } = true;
    public bool AsyncVif1 { get; set; } = true;
    public bool Rumble { get; set; } = true;
    public bool ShowFpsMeter { get; set; } = false;
    public bool AutoUpdateOnStartup { get; set; } = false;
    public bool CustomMusicEnabled { get; set; } = true;
    public string CustomMusicDir { get; set; } = string.Empty;
    public string CustomMusicMode { get; set; } = "mix";

    public static string ConfigFilePath =>
        Path.Combine(AppContext.BaseDirectory, "launcher_config.json");

    public static LauncherConfig CreateDefaults(string? preserveIsoPath = null) => new()
    {
        IsoPath = preserveIsoPath ?? string.Empty,
        FpsCap = "60",
        ResScale = 2,
        AspectRatio = "16:9",
        WindowMode = "borderless",
        GsBackend = "gl",
        VSync = false,
        AaMode = "off",
        FsrMode = "off",
        FsrSharpness = 0.50,
        AnisoEnabled = true,
        AnisoLevel = 16,
        GfxEnhance = true,
        HqReflections = true,
        TextureReplacementsEnabled = true,
        AsyncVif1 = true,
        Rumble = true,
        ShowFpsMeter = false,
        AutoUpdateOnStartup = false,
        CustomMusicEnabled = true,
        CustomMusicDir = string.Empty,
        CustomMusicMode = "mix"
    };

    public void Normalize()
    {
        IsoPath ??= string.Empty;
        if (Array.IndexOf(ValidFpsCaps, FpsCap) < 0)
            FpsCap = "60";
        if (Array.IndexOf(ValidResScales, ResScale) < 0)
            ResScale = 2;
        if (Array.IndexOf(ValidAspectRatios, AspectRatio) < 0)
            AspectRatio = "16:9";
        if (Array.IndexOf(ValidWindowModes, WindowMode) < 0)
            WindowMode = "borderless";
        if (Array.IndexOf(ValidBackends, GsBackend) < 0)
            GsBackend = "gl";
        if (Array.IndexOf(ValidAaModes, AaMode) < 0)
            AaMode = "off";
        if (Array.IndexOf(ValidFsrModes, FsrMode) < 0)
            FsrMode = "off";
        if (!double.IsFinite(FsrSharpness))
            FsrSharpness = 0.50;
        FsrSharpness = Math.Clamp(FsrSharpness, 0.0, 1.0);
        if (Array.IndexOf(ValidAnisoLevels, AnisoLevel) < 0)
            AnisoLevel = 16;
        CustomMusicDir = string.IsNullOrWhiteSpace(CustomMusicDir) ? string.Empty : CustomMusicDir.Trim();
        if (Array.IndexOf(ValidCustomMusicModes, CustomMusicMode) < 0)
            CustomMusicMode = "mix";
    }

    public static LauncherConfig Load()
    {
        try
        {
            if (File.Exists(ConfigFilePath))
            {
                string json = File.ReadAllText(ConfigFilePath);
                LauncherConfig? loaded = JsonSerializer.Deserialize<LauncherConfig>(json, JsonOptions);
                if (loaded is not null)
                {
                    loaded.Normalize();
                    return loaded;
                }
            }
        }
        catch
        {
            // Fall back to safe defaults if config file is corrupt or unreadable.
        }

        return CreateDefaults();
    }

    public void Save()
    {
        Normalize();
        string json = JsonSerializer.Serialize(this, JsonOptions);
        File.WriteAllText(ConfigFilePath, json);
    }

    public void ApplyEnvironmentVariables(IDictionary<string, string?> env, string? mcDirPath = null)
    {
        Normalize();

        // Clear debug, autopad, and prototype diff flags.
        string[] varsToRemove =
        [
            "MSAE_AUTOPAD",
            "MSAE_DECOMP_DIFF",
            "MSAE_VU1_HLE_DIFF",
            "MSAE_VU1_KERN_PROBE",
            "MSAE_VU1_HLE",
            "MSAE_VU1_HLE_CULL",
            "MSAE_VU1_HLE_EMPTY",
            "MSAE_PERF",
            "MSAE_PERF_DETAIL",
            "MSAE_FPS_LOG",
            "MSAE_PAD_LOG",
            "MSAE_INPUT_LOG",
            "MSAE_MC_LOG",
            "MSAE_VRAM_RESIDENCY",
            "MSAE_FOV_DEG"
        ];
        foreach (string key in varsToRemove)
            env.Remove(key);

        // Memory card 1 (mc0) directory
        string resolvedMcDir = !string.IsNullOrWhiteSpace(mcDirPath)
            ? mcDirPath
            : WorkspaceLocator.ResolveMc0Dir();
        env["MSAE_MC_DIR"] = resolvedMcDir;

        // Texture replacements (Textures/replacement)
        env["MSAE_TEX_REPLACE"] = TextureReplacementsEnabled ? "1" : "0";
        if (TextureReplacementsEnabled)
            env["MSAE_TEX_REPLACE_DIR"] = WorkspaceLocator.ResolveTexturesReplacementDir();
        else
            env.Remove("MSAE_TEX_REPLACE_DIR");

        // Custom soundtrack directory & playback mode
        env["MSAE_CUSTOM_MUSIC"] = CustomMusicEnabled ? "1" : "0";
        env["MSAE_CUSTOM_MUSIC_MODE"] = CustomMusicMode;
        if (CustomMusicEnabled)
            env["MSAE_CUSTOM_MUSIC_DIR"] = WorkspaceLocator.ResolveCustomMusicDir(CustomMusicDir);
        else
            env.Remove("MSAE_CUSTOM_MUSIC_DIR");

        // Graphics & display pacing
        env["MSAE_GS_BACKEND"] = GsBackend;
        env["MSAE_RES_SCALE"] = ResScale.ToString(CultureInfo.InvariantCulture);
        env["MSAE_ASPECT"] = AspectRatio;
        env["MSAE_WINDOW_MODE"] = WindowMode;
        env["MSAE_VSYNC"] = VSync ? "1" : "0";
        env["MSAE_AA_MODE"] = AaMode;
        env["MSAE_FSR_MODE"] = FsrMode;
        env["MSAE_FSR_SHARPNESS"] = FsrSharpness.ToString("0.00", CultureInfo.InvariantCulture);
        env["MSAE_ANISO"] = AnisoEnabled ? AnisoLevel.ToString(CultureInfo.InvariantCulture) : "1";
        env["MSAE_SHOW_FPS"] = ShowFpsMeter ? "1" : "0";

        if (string.Equals(FpsCap, "Uncapped", StringComparison.OrdinalIgnoreCase))
        {
            env["MSAE_TARGET_FPS"] = "0";
            env["MSAE_MAX_FPS"] = "0";
        }
        else
        {
            env["MSAE_TARGET_FPS"] = FpsCap;
            env["MSAE_MAX_FPS"] = FpsCap;
        }

        // Full verified optimization & native decomp flag set
        env["MSAE_ASYNC_VIF1"] = AsyncVif1 ? "1" : "0";
        env["MSAE_VU1_HLE_KERNEL"] = "1";
        env["MSAE_VU1_HLE_CARD2"] = "1";
        env["MSAE_DIRECT_VBO"] = "1";
        env["MSAE_GPU_VU1_HLE"] = "1";
        env["MSAE_DIRECT_STRIP"] = "1";
        env["MSAE_GL_UBO_STATE"] = "1";
        env["MSAE_GL_MULTIDRAW"] = "1";

        env["MSAE_DECOMP_ALL"] = "1";
        env["MSAE_DECOMP_BUCKETS"] = "1";
        env["MSAE_DECOMP_FRAMEPACING"] = "1";
        env["MSAE_DECOMP_VEHSKIN"] = "1";
        env["MSAE_DECOMP_SOUNDBANK"] = "1";
        env["MSAE_DECOMP_COLLISION"] = "1";
        env["MSAE_DECOMP_CAMERA"] = "1";
        env["MSAE_DECOMP_CULLING"] = "1";
        env["MSAE_DECOMP_POSTFX"] = "1";
        env["MSAE_DECOMP_AUDIO3D"] = "1";
        env["MSAE_DECOMP_REVERB"] = "1";
        env["MSAE_DECOMP_VOICES"] = "1";
        env["MSAE_DECOMP_MUSIC"] = "1";
        env["MSAE_DECOMP_CAMERA_CTRL"] = "1";
        env["MSAE_DECOMP_LIGHTING"] = "1";
        env["MSAE_DECOMP_SHADOWS"] = "1";
        env["MSAE_DECOMP_MENU_UI"] = "1";
        env["MSAE_VU1_HLE_WORLD"] = "1";
        env["MSAE_CAM_SMOOTH"] = "1";
        env["MSAE_CAM_ORBIT"] = "1";
        env["MSAE_DYNAMIC_SHADOWS"] = "1";
        env["MSAE_HQ_REFLECTIONS"] = HqReflections ? "1" : "0";

        // Visual enhancements
        if (GfxEnhance)
        {
            env["MSAE_GFX_ENHANCE"] = "1";
            env["MSAE_FOV_SCALE"] = "1.1";
            env["MSAE_DRAW_DIST_SCALE"] = "1.5";
            env["MSAE_EXPOSURE_BIAS"] = "0.95";
            env["MSAE_BLOOM_SCALE"] = "0.95";
            env["MSAE_MOTION_BLUR"] = "0";
        }
        else
        {
            env["MSAE_GFX_ENHANCE"] = "0";
            env.Remove("MSAE_FOV_SCALE");
            env.Remove("MSAE_DRAW_DIST_SCALE");
            env.Remove("MSAE_EXPOSURE_BIAS");
            env.Remove("MSAE_BLOOM_SCALE");
            env.Remove("MSAE_MOTION_BLUR");
        }

        // Controller & DualShock 2 rumble
        if (Rumble)
        {
            env["MSAE_RUMBLE"] = "1";
            env["MSAE_RUMBLE_GAIN"] = "1.0";
            env["MSAE_STICK_DEADZONE"] = "0.12";
        }
        else
        {
            env["MSAE_RUMBLE"] = "0";
        }

        // Original unmodified ISO path for IOP CDVD reads
        if (!string.IsNullOrWhiteSpace(IsoPath) && File.Exists(IsoPath))
        {
            env["MSAE_CD_IMAGE"] = IsoPath;
        }
        else
        {
            env.Remove("MSAE_CD_IMAGE");
        }
    }

    public string BuildSummaryText()
    {
        string fpsLabel = FpsCap == "Uncapped" ? "Uncapped FPS" : $"{FpsCap} FPS";
        string backendLabel = GsBackend == "gl" ? "OpenGL" : "CPU Reference";
        string modeLabel = WindowMode switch
        {
            "borderless" => "Borderless",
            "windowed" => "Windowed",
            "fullscreen" => "Fullscreen",
            _ => WindowMode
        };
        string aspectLabel = string.Equals(AspectRatio, "auto", StringComparison.OrdinalIgnoreCase)
            ? "Auto"
            : AspectRatio;
        return $"{fpsLabel}  •  {ResScale}x {backendLabel}  •  {aspectLabel}  •  {modeLabel}";
    }
}
