using System;
using System.Diagnostics;
using System.IO;
using System.Text;
using System.Threading;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using Microsoft.Win32;
using MotorStormLauncher.Models;
using MotorStormLauncher.Services;

namespace MotorStormLauncher;

public partial class MainWindow : Window
{
    private readonly BuildPipelineService _buildService = new();
    private readonly StringBuilder _logBuffer = new();
    private readonly object _logLock = new();

    private LauncherConfig _config = new();
    private bool _isSuppressingConfigEvents;
    private bool _isBuilding;
    private bool _isIsoValid;
    private CancellationTokenSource? _buildCts;
    private Process? _runningGameProcess;

    public MainWindow()
    {
        InitializeComponent();
        LoadInitialState();
    }

    private void LoadInitialState()
    {
        _config = LauncherConfig.Load();
        ApplyConfigToUi();

        if (WorkspaceLocator.IsInstalled())
        {
            ShowPlayView();
        }
        else
        {
            ShowSetupView(allowBackToPlay: false);
        }
    }

    private void ShowSetupView(bool allowBackToPlay)
    {
        PlayView.Visibility = Visibility.Collapsed;
        SetupView.Visibility = Visibility.Visible;
        BackToPlayButton.Visibility = allowBackToPlay && WorkspaceLocator.IsInstalled()
            ? Visibility.Visible
            : Visibility.Collapsed;

        if (!string.IsNullOrWhiteSpace(_config.IsoPath) && File.Exists(_config.IsoPath))
        {
            SetupIsoPathBox.Text = _config.IsoPath;
            ValidateAndDisplaySetupIso(_config.IsoPath);
        }
        else
        {
            SetupIsoPathBox.Text = "No ISO selected...";
            _isIsoValid = false;
            InstallStartButton.IsEnabled = false;
        }
    }

    private void ShowPlayView()
    {
        SetupView.Visibility = Visibility.Collapsed;
        PlayView.Visibility = Visibility.Visible;
        ApplyConfigToUi();
    }

    private void ApplyConfigToUi()
    {
        _isSuppressingConfigEvents = true;
        try
        {
            SelectRadioByTag(FpsCapPanel, _config.FpsCap);
            SelectRadioByTag(ResScalePanel, _config.ResScale.ToString());
            SelectRadioByTag(AspectRatioPanel, _config.AspectRatio);
            SelectRadioByTag(WindowModePanel, _config.WindowMode);
            SelectRadioByTag(GsBackendPanel, _config.GsBackend);

            GfxEnhanceToggle.IsChecked = _config.GfxEnhance;
            AsyncVif1Toggle.IsChecked = _config.AsyncVif1;
            RumbleToggle.IsChecked = _config.Rumble;

            PlayIsoPathBox.Text = string.IsNullOrWhiteSpace(_config.IsoPath)
                ? "(Auto-detect / not explicitly pinned)"
                : _config.IsoPath;

            ActiveSummaryText.Text = _config.BuildSummaryText();
        }
        finally
        {
            _isSuppressingConfigEvents = false;
        }
    }

    private static void SelectRadioByTag(Panel container, string tagValue)
    {
        foreach (UIElement child in container.Children)
        {
            if (child is RadioButton rb && string.Equals(rb.Tag?.ToString(), tagValue, StringComparison.OrdinalIgnoreCase))
            {
                rb.IsChecked = true;
                break;
            }
        }
    }

    private static string? GetSelectedRadioTag(Panel container)
    {
        foreach (UIElement child in container.Children)
        {
            if (child is RadioButton rb && rb.IsChecked == true)
                return rb.Tag?.ToString();
        }
        return null;
    }

    private void SettingControl_Changed(object sender, RoutedEventArgs e)
    {
        if (_isSuppressingConfigEvents)
            return;

        _config.FpsCap = GetSelectedRadioTag(FpsCapPanel) ?? "60";
        if (int.TryParse(GetSelectedRadioTag(ResScalePanel), out int resScale))
            _config.ResScale = resScale;
        _config.AspectRatio = GetSelectedRadioTag(AspectRatioPanel) ?? "16:9";
        _config.WindowMode = GetSelectedRadioTag(WindowModePanel) ?? "borderless";
        _config.GsBackend = GetSelectedRadioTag(GsBackendPanel) ?? "gl";

        _config.GfxEnhance = GfxEnhanceToggle.IsChecked == true;
        _config.AsyncVif1 = AsyncVif1Toggle.IsChecked == true;
        _config.Rumble = RumbleToggle.IsChecked == true;

        _config.Save();
        ActiveSummaryText.Text = _config.BuildSummaryText();
    }

    private void BrowseSetupIsoButton_Click(object sender, RoutedEventArgs e)
    {
        string? picked = PromptForIsoFile(_config.IsoPath);
        if (string.IsNullOrWhiteSpace(picked))
            return;

        SetupIsoPathBox.Text = picked;
        ValidateAndDisplaySetupIso(picked);
    }

    private void ValidateAndDisplaySetupIso(string isoPath)
    {
        IsoValidationResult result = Iso9660Extractor.ValidatePalIso(isoPath);
        _isIsoValid = result.IsValid;

        if (result.IsValid)
        {
            _config.IsoPath = isoPath;
            _config.Save();

            IsoValidationBadge.Background = new SolidColorBrush(Color.FromArgb(0x33, 0x22, 0xC5, 0x5E));
            IsoValidationBadge.BorderBrush = new SolidColorBrush(Color.FromArgb(0x88, 0x22, 0xC5, 0x5E));
            IsoValidationIcon.Text = "✔";
            IsoValidationIcon.Foreground = new SolidColorBrush(Color.FromRgb(0x86, 0xEF, 0xAC));
            IsoValidationText.Text = result.Message;
            IsoValidationText.Foreground = new SolidColorBrush(Color.FromRgb(0xDC, 0xFC, 0xE7));
            InstallStartButton.IsEnabled = !_isBuilding;
        }
        else
        {
            IsoValidationBadge.Background = new SolidColorBrush(Color.FromArgb(0x33, 0xE1, 0x1D, 0x48));
            IsoValidationBadge.BorderBrush = new SolidColorBrush(Color.FromArgb(0x88, 0xE1, 0x1D, 0x48));
            IsoValidationIcon.Text = "✖";
            IsoValidationIcon.Foreground = new SolidColorBrush(Color.FromRgb(0xFD, 0xA4, 0xAF));
            IsoValidationText.Text = result.Message;
            IsoValidationText.Foreground = new SolidColorBrush(Color.FromRgb(0xFF, 0xE4, 0xE6));
            InstallStartButton.IsEnabled = false;
        }
    }

    private async void InstallStartButton_Click(object sender, RoutedEventArgs e)
    {
        if (_isBuilding)
        {
            _buildCts?.Cancel();
            InstallStartButton.IsEnabled = false;
            SetupStatusText.Text = "Cancelling build...";
            return;
        }

        if (!_isIsoValid || string.IsNullOrWhiteSpace(_config.IsoPath))
            return;

        _isBuilding = true;
        _buildCts = new CancellationTokenSource();

        BrowseSetupIsoButton.IsEnabled = false;
        BackToPlayButton.IsEnabled = false;
        InstallStartButton.Content = "CANCEL";
        InstallStartButton.Style = (Style)FindResource("DangerCtaButtonStyle");
        InstallStartButton.IsEnabled = true;

        BuildProgressBar.Value = 0;
        SetupPercentText.Text = "0%";
        BuildLogExpander.IsExpanded = true;
        ClearBuildLog();

        var progress = new Progress<(double Percent, string Status)>(p =>
        {
            double clamped = Math.Clamp(p.Percent, 0, 100);
            BuildProgressBar.Value = clamped;
            SetupPercentText.Text = $"{clamped:F0}%";
            SetupStatusText.Text = p.Status;
        });

        try
        {
            await _buildService.RunInstallAndBuildAsync(_config.IsoPath, progress, AppendBuildLog, _buildCts.Token);
            _config.Save();
            ShowPlayView();
            PlayStatusMessage.Text = "Installation & Release build completed cleanly.";
            PlayStatusMessage.Foreground = new SolidColorBrush(Color.FromRgb(0x86, 0xEF, 0xAC));
        }
        catch (OperationCanceledException)
        {
            SetupStatusText.Text = "Build cancelled by user.";
            AppendBuildLog("[setup] Build cancelled.");
        }
        catch (Exception ex)
        {
            SetupStatusText.Text = $"Build failed: {ex.Message}";
            AppendBuildLog($"[ERROR] {ex}");
        }
        finally
        {
            _isBuilding = false;
            _buildCts?.Dispose();
            _buildCts = null;

            BrowseSetupIsoButton.IsEnabled = true;
            BackToPlayButton.IsEnabled = true;
            InstallStartButton.Content = "INSTALL / START";
            InstallStartButton.Style = (Style)FindResource("PrimaryCtaButtonStyle");
            InstallStartButton.IsEnabled = _isIsoValid;
        }
    }

    private void ChangePlayIsoButton_Click(object sender, RoutedEventArgs e)
    {
        string? picked = PromptForIsoFile(_config.IsoPath);
        if (string.IsNullOrWhiteSpace(picked))
            return;

        IsoValidationResult result = Iso9660Extractor.ValidatePalIso(picked);
        if (result.IsValid)
        {
            _config.IsoPath = picked;
            _config.Save();
            PlayIsoPathBox.Text = picked;
            PlayStatusMessage.Text = result.Message;
            PlayStatusMessage.Foreground = new SolidColorBrush(Color.FromRgb(0x86, 0xEF, 0xAC));
        }
        else
        {
            PlayStatusMessage.Text = result.Message;
            PlayStatusMessage.Foreground = new SolidColorBrush(Color.FromRgb(0xFD, 0xA4, 0xAF));
        }
    }

    private void ResetDefaultsButton_Click(object sender, RoutedEventArgs e)
    {
        _config = LauncherConfig.CreateDefaults(_config.IsoPath);
        _config.Save();
        ApplyConfigToUi();
        PlayStatusMessage.Text = "Settings reset to verified defaults (60 FPS, 2x OpenGL, 16:9, Borderless).";
        PlayStatusMessage.Foreground = (Brush)FindResource("IceLightBrush");
    }

    private void RebuildSetupButton_Click(object sender, RoutedEventArgs e)
    {
        ShowSetupView(allowBackToPlay: true);
    }

    private void BackToPlayButton_Click(object sender, RoutedEventArgs e)
    {
        ShowPlayView();
    }

    private async void PlayButton_Click(object sender, RoutedEventArgs e)
    {
        if (_runningGameProcess is not null && !_runningGameProcess.HasExited)
            return;

        string exePath = WorkspaceLocator.LocalExePath;
        string elfPath = WorkspaceLocator.LocalElfPath;

        if (!File.Exists(exePath) || !File.Exists(elfPath))
        {
            PlayStatusMessage.Text = "Executable or SCES_555.73 missing. Returning to Setup.";
            ShowSetupView(allowBackToPlay: false);
            return;
        }

        _config.Save();

        var psi = new ProcessStartInfo
        {
            FileName = exePath,
            Arguments = $"\"{elfPath}\"",
            WorkingDirectory = WorkspaceLocator.LauncherDir,
            UseShellExecute = false
        };
        _config.ApplyEnvironmentVariables(psi.Environment);

        try
        {
            _runningGameProcess = Process.Start(psi);
            if (_runningGameProcess is null)
                throw new InvalidOperationException("Failed to start msae_recomp.exe.");

            PlayButton.IsEnabled = false;
            PlayButton.Content = "RUNNING...";
            RebuildSetupButton.IsEnabled = false;
            InstallStatusBadgeText.Text = "GAME RUNNING";
            PlayStatusMessage.Text = "Launched MotorStorm: Arctic Edge.";
            PlayStatusMessage.Foreground = (Brush)FindResource("IceLightBrush");

            await _runningGameProcess.WaitForExitAsync();
            int exitCode = _runningGameProcess.ExitCode;

            if (exitCode == 0)
            {
                PlayStatusMessage.Text = "Last session exited cleanly (code 0).";
                PlayStatusMessage.Foreground = new SolidColorBrush(Color.FromRgb(0x86, 0xEF, 0xAC));
            }
            else
            {
                PlayStatusMessage.Text = $"Game exited with code {exitCode}.";
                PlayStatusMessage.Foreground = new SolidColorBrush(Color.FromRgb(0xFD, 0xA4, 0xAF));
            }
        }
        catch (Exception ex)
        {
            PlayStatusMessage.Text = $"Launch failed: {ex.Message}";
            PlayStatusMessage.Foreground = new SolidColorBrush(Color.FromRgb(0xFD, 0xA4, 0xAF));
        }
        finally
        {
            _runningGameProcess?.Dispose();
            _runningGameProcess = null;
            PlayButton.IsEnabled = true;
            PlayButton.Content = "PLAY";
            RebuildSetupButton.IsEnabled = true;
            InstallStatusBadgeText.Text = "READY TO RACE";
        }
    }

    private static string? PromptForIsoFile(string? currentPath)
    {
        var dialog = new OpenFileDialog
        {
            Title = "Select MotorStorm - Arctic Edge (Europe, Australia) ISO",
            Filter = "PS2 Disc Images (*.iso)|*.iso|All Files (*.*)|*.*",
            CheckFileExists = true
        };

        if (!string.IsNullOrWhiteSpace(currentPath))
        {
            string? dir = Path.GetDirectoryName(currentPath);
            if (!string.IsNullOrEmpty(dir) && Directory.Exists(dir))
                dialog.InitialDirectory = dir;
        }
        else
        {
            dialog.InitialDirectory = WorkspaceLocator.LauncherDir;
        }

        return dialog.ShowDialog() == true ? dialog.FileName : null;
    }

    private void ClearBuildLog()
    {
        lock (_logLock)
        {
            _logBuffer.Clear();
        }
        BuildLogBox.Clear();
    }

    private void AppendBuildLog(string line)
    {
        string text;
        lock (_logLock)
        {
            _logBuffer.AppendLine(line);
            if (_logBuffer.Length > 120_000)
                _logBuffer.Remove(0, _logBuffer.Length - 100_000);
            text = _logBuffer.ToString();
        }

        Dispatcher.BeginInvoke(() =>
        {
            BuildLogBox.Text = text;
            BuildLogBox.ScrollToEnd();
        });
    }

    private void MinimizeButton_Click(object sender, RoutedEventArgs e)
    {
        WindowState = WindowState.Minimized;
    }

    private void CloseButton_Click(object sender, RoutedEventArgs e)
    {
        if (_isBuilding)
            _buildCts?.Cancel();
        Close();
    }
}
