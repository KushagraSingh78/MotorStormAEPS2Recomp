using System;
using System.IO;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace MotorStormLauncher.Models;

public sealed class BuildState
{
    private static readonly JsonSerializerOptions JsonOptions = new()
    {
        WriteIndented = true,
        PropertyNamingPolicy = JsonNamingPolicy.CamelCase,
        DefaultIgnoreCondition = JsonIgnoreCondition.Never
    };

    public string? LastBuiltSha { get; set; }
    public DateTimeOffset? LastBuiltUtc { get; set; }
    public int? LastBuiltTier { get; set; }

    public static string StateFilePath =>
        Path.Combine(AppContext.BaseDirectory, "build_state.json");

    public static BuildState? Load(string? filePath = null)
    {
        string path = string.IsNullOrWhiteSpace(filePath) ? StateFilePath : filePath;
        try
        {
            if (!File.Exists(path))
                return null;

            string json = File.ReadAllText(path);
            if (string.IsNullOrWhiteSpace(json))
                return null;

            return JsonSerializer.Deserialize<BuildState>(json, JsonOptions);
        }
        catch
        {
            return null;
        }
    }

    public void Save(string? filePath = null)
    {
        string path = string.IsNullOrWhiteSpace(filePath) ? StateFilePath : filePath;
        string? directory = Path.GetDirectoryName(path);
        if (!string.IsNullOrEmpty(directory))
            Directory.CreateDirectory(directory);

        string json = JsonSerializer.Serialize(this, JsonOptions);
        string tempPath = Path.Combine(
            string.IsNullOrEmpty(directory) ? "." : directory,
            $"{Path.GetFileName(path)}.{Guid.NewGuid():N}.tmp");

        File.WriteAllText(tempPath, json);
        File.Move(tempPath, path, overwrite: true);
    }
}
