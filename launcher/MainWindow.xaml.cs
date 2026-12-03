using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Threading;
using Microsoft.Win32;
using MotorStormLauncher.Models;
using MotorStormLauncher.Services;

namespace MotorStormLauncher;

public partial class MainWindow : Window
{
    private readonly BuildPipelineService _buildService = new();
    private readonly AutoUpdaterService _updaterService = new();
    private readonly SaveManagerService _saveManager = SaveManagerService.CreateDefault();
    private readonly TexturePackService _texturePackService = TexturePackService.CreateDefault();
    private readonly CustomMusicService _customMusicService = new();

    private readonly StringBuilder _logBuffer = new();
    private readonly object _logLock = new();
    private bool _buildLogDirty;

    private readonly StringBuilder _updateLogBuffer = new();
    private readonly object _updateLogLock = new();
    private bool _updateLogDirty;

    private readonly object _progressLock = new();
    private bool _setupProgressDirty;
    private (double Percent, string Status) _pendingSetupProgress;
    private bool _updateProgressDirty;
    private (double? Percent, string Status) _pendingUpdateProgress;

    private readonly DispatcherTimer _setupElapsedTimer;
    private readonly Stopwatch _setupStopwatch = new();

    private readonly DispatcherTimer _updateElapsedTimer;
    private readonly Stopwatch _updateStopwatch = new();
    private readonly DispatcherTimer _uiFlushTimer;

    private sealed class CallbackProgress<T>(Action<T> handler) : IProgress<T>
    {
        public void Report(T value) => handler(value);
    }

    private LauncherConfig _config = new();
    private bool _isSuppressingConfigEvents;
    private bool _isBuilding;
    private bool _isCheckingUpdates;
    private bool _isUpdating;
    private bool _isDumpingTextures;
    private bool _isIsoValid;

    private CancellationTokenSource? _buildCts;
    private CancellationTokenSource? _updateCheckCts;
    private CancellationTokenSource? _updateApplyCts;
    private UpdateCheckResult? _lastCheckResult;
    private Process? _runningGameProcess;

    public MainWindow()
    {
        InitializeComponent();

        _setupElapsedTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(250) };
        _setupElapsedTimer.Tick += (_, _) =>
        {
            SetupElapsedText.Text = $"Elapsed: {FormatElapsed(_setupStopwatch.Elapsed)}";
        };

        _updateElapsedTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(250) };
        _updateElapsedTimer.Tick += (_, _) =>
        {
            UpdateElapsedText.Text = $"Elapsed: {FormatElapsed(_updateStopwatch.Elapsed)}";
        };

        _uiFlushTimer = new DispatcherTimer(DispatcherPriority.Background)
        {
            Interval = TimeSpan.FromMilliseconds(100)
        };
        _uiFlushTimer.Tick += (_, _) => FlushPendingUiUpdates();
        _uiFlushTimer.Start();

        Loaded += MainWindow_Loaded;
        LoadInitialState();
    }

    private async void MainWindow_Loaded(object sender, RoutedEventArgs e)
    {
        if (PlayView.Visibility == Visibility.Visible)
        {
            await CheckForUpdatesAsync(isStartup: true);
        }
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
        RefreshSavesList();
        RefreshTexturesUi();
        RefreshCustomMusicUi(ensureDefaultDir: true);
        RefreshPlayButtonsState();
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

            SelectComboByTag(AaModeCombo, _config.AaMode);
            SelectComboByTag(FsrModeCombo, _config.FsrMode);
            FsrSharpnessSlider.Value = _config.FsrSharpness;
            AnisoEnabledToggle.IsChecked = _config.AnisoEnabled;
            AnisoLevelSlider.Value = Array.IndexOf(LauncherConfig.ValidAnisoLevels, _config.AnisoLevel) is int idx && idx >= 0
                ? idx
                : 3;
            VSyncToggle.IsChecked = _config.VSync;

            GfxEnhanceToggle.IsChecked = _config.GfxEnhance;
            HqReflectionsToggle.IsChecked = _config.HqReflections;
            TextureReplacementsToggle.IsChecked = _config.TextureReplacementsEnabled;
            AsyncVif1Toggle.IsChecked = _config.AsyncVif1;
            RumbleToggle.IsChecked = _config.Rumble;
            ShowFpsToggle.IsChecked = _config.ShowFpsMeter;
            AutoUpdateToggle.IsChecked = _config.AutoUpdateOnStartup;
            CustomMusicToggle.IsChecked = _config.CustomMusicEnabled;
            SelectRadioByTag(CustomMusicModePanel, _config.CustomMusicMode);
            CustomMusicDirBox.Text = WorkspaceLocator.ResolveCustomMusicDir(_config.CustomMusicDir);

            UpdateDependentGraphicsControlStates();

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

    private static void SelectComboByTag(ComboBox combo, string tagValue)
    {
        foreach (object item in combo.Items)
        {
            if (item is ComboBoxItem cbi && string.Equals(cbi.Tag?.ToString(), tagValue, StringComparison.OrdinalIgnoreCase))
            {
                combo.SelectedItem = cbi;
                return;
            }
        }
        if (combo.Items.Count > 0)
            combo.SelectedIndex = 0;
    }

    private static string? GetSelectedComboTag(ComboBox combo) =>
        (combo.SelectedItem as ComboBoxItem)?.Tag?.ToString();

    private void UpdateDependentGraphicsControlStates()
    {
        bool fsrActive = !string.Equals(_config.FsrMode, "off", StringComparison.OrdinalIgnoreCase);
        FsrSharpnessPanel.IsEnabled = fsrActive;
        FsrSharpnessPanel.Opacity = fsrActive ? 1.0 : 0.45;
        FsrSharpnessValueText.Text = _config.FsrSharpness.ToString("0.00");

        AnisoLevelSlider.IsEnabled = _config.AnisoEnabled;
        AnisoLevelValueText.Opacity = _config.AnisoEnabled ? 1.0 : 0.5;
        AnisoLevelValueText.Text = _config.AnisoEnabled
            ? $"{_config.AnisoLevel}x"
            : $"Off ({_config.AnisoLevel}x)";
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

        _config.AaMode = GetSelectedComboTag(AaModeCombo) ?? "off";
        _config.FsrMode = GetSelectedComboTag(FsrModeCombo) ?? "off";
        _config.FsrSharpness = Math.Round(FsrSharpnessSlider.Value, 2);
        _config.AnisoEnabled = AnisoEnabledToggle.IsChecked == true;
        int anisoIdx = Math.Clamp((int)Math.Round(AnisoLevelSlider.Value), 0, LauncherConfig.ValidAnisoLevels.Length - 1);
        _config.AnisoLevel = LauncherConfig.ValidAnisoLevels[anisoIdx];
        _config.VSync = VSyncToggle.IsChecked == true;

        _config.GfxEnhance = GfxEnhanceToggle.IsChecked == true;
        _config.HqReflections = HqReflectionsToggle.IsChecked == true;
        _config.TextureReplacementsEnabled = TextureReplacementsToggle.IsChecked == true;
        _config.AsyncVif1 = AsyncVif1Toggle.IsChecked == true;
        _config.Rumble = RumbleToggle.IsChecked == true;
        _config.ShowFpsMeter = ShowFpsToggle.IsChecked == true;
        _config.AutoUpdateOnStartup = AutoUpdateToggle.IsChecked == true;
        _config.CustomMusicEnabled = CustomMusicToggle.IsChecked == true;
        _config.CustomMusicMode = GetSelectedRadioTag(CustomMusicModePanel) ?? "mix";

        UpdateDependentGraphicsControlStates();
        _config.Save();
        ActiveSummaryText.Text = _config.BuildSummaryText();
        RefreshCustomMusicUi();
    }

    private void AaModeCombo_SelectionChanged(object sender, SelectionChangedEventArgs e) =>
        SettingControl_Changed(sender, e);

    private void FsrModeCombo_SelectionChanged(object sender, SelectionChangedEventArgs e) =>
        SettingControl_Changed(sender, e);

    private void FsrSharpnessSlider_ValueChanged(object sender, RoutedPropertyChangedEventArgs<double> e) =>
        SettingControl_Changed(sender, e);

    private void AnisoLevelSlider_ValueChanged(object sender, RoutedPropertyChangedEventArgs<double> e) =>
        SettingControl_Changed(sender, e);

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
        SetupElapsedText.Text = "Elapsed: 00:00";
        SetupElapsedText.Visibility = Visibility.Visible;
        _setupStopwatch.Restart();
        _setupElapsedTimer.Start();

        BuildLogExpander.IsExpanded = true;
        ClearBuildLog();

        var progress = new CallbackProgress<(double Percent, string Status)>(p =>
        {
            lock (_progressLock)
            {
                _pendingSetupProgress = p;
                _setupProgressDirty = true;
            }
        });

        try
        {
            await _buildService.RunInstallAndBuildAsync(_config.IsoPath, progress, AppendBuildLog, _buildCts.Token);
            _setupStopwatch.Stop();
            _setupElapsedTimer.Stop();
            SetupElapsedText.Text = $"Elapsed: {FormatElapsed(_setupStopwatch.Elapsed)}";

            _config.Save();
            ShowPlayView();
            PlayStatusMessage.Text = $"Installation & Release build completed cleanly ({FormatElapsed(_setupStopwatch.Elapsed)}).";
            PlayStatusMessage.Foreground = new SolidColorBrush(Color.FromRgb(0x86, 0xEF, 0xAC));
            await CheckForUpdatesAsync(isStartup: false);
        }
        catch (OperationCanceledException)
        {
            _setupStopwatch.Stop();
            _setupElapsedTimer.Stop();
            SetupElapsedText.Text = $"Elapsed: {FormatElapsed(_setupStopwatch.Elapsed)}";
            SetupStatusText.Text = "Build cancelled by user.";
            AppendBuildLog("[setup] Build cancelled.");
            FlushPendingUiUpdates();
        }
        catch (Exception ex)
        {
            _setupStopwatch.Stop();
            _setupElapsedTimer.Stop();
            SetupElapsedText.Text = $"Elapsed: {FormatElapsed(_setupStopwatch.Elapsed)}";
            SetupStatusText.Text = $"Build failed: {ex.Message}";
            AppendBuildLog($"[ERROR] {ex}");
            FlushPendingUiUpdates();
        }
        finally
        {
            FlushPendingUiUpdates();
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

    private async void CheckUpdatesButton_Click(object sender, RoutedEventArgs e)
    {
        await CheckForUpdatesAsync(isStartup: false);
    }

    private async void UpdateNowButton_Click(object sender, RoutedEventArgs e)
    {
        if (_lastCheckResult is null || _isUpdating || _isCheckingUpdates)
            return;

        await RunUpdateApplyAsync(_lastCheckResult);
    }

    private void CancelUpdateButton_Click(object sender, RoutedEventArgs e)
    {
        if (!_isUpdating)
            return;

        _updateApplyCts?.Cancel();
        CancelUpdateButton.IsEnabled = false;
        UpdateStatusText.Text = "Cancelling update...";
    }

    private async Task CheckForUpdatesAsync(bool isStartup)
    {
        if (_isCheckingUpdates || _isUpdating)
            return;

        _isCheckingUpdates = true;
        _updateCheckCts?.Cancel();
        _updateCheckCts?.Dispose();
        _updateCheckCts = new CancellationTokenSource();

        if (!isStartup)
            ClearUpdateLog();

        SetUpdateStatusVisual(
            dotColor: Color.FromRgb(0x38, 0xBD, 0xF8),
            statusText: "Checking for updates…",
            detailText: null);

        CheckUpdatesButton.IsEnabled = false;
        UpdateNowButton.Visibility = Visibility.Collapsed;

        try
        {
            UpdateCheckResult result = await _updaterService.CheckForUpdatesAsync(AppendUpdateLog, _updateCheckCts.Token);
            _lastCheckResult = result;
            ApplyCheckResultToUi(result);

            bool shouldAutoApply = isStartup &&
                                   _config.AutoUpdateOnStartup &&
                                   (result.Status == UpdateCheckStatus.UpdateAvailable || result.Status == UpdateCheckStatus.BuildNeeded) &&
                                   !result.HasDirtyTrackedFiles &&
                                   !AutoUpdaterService.IsGameProcessRunning();

            if (shouldAutoApply)
            {
                AppendUpdateLog("[updater] Auto-update enabled; starting update automatically...");
                await RunUpdateApplyAsync(result);
            }
        }
        catch (OperationCanceledException)
        {
            SetUpdateStatusVisual(
                dotColor: Color.FromRgb(0x94, 0xA3, 0xB8),
                statusText: "Update check cancelled",
                detailText: null);
        }
        catch (Exception ex)
        {
            AppendUpdateLog($"[updater] [ERROR] {ex.Message}");
            SetUpdateStatusVisual(
                dotColor: Color.FromRgb(0xFB, 0xBF, 0x24),
                statusText: "Update check failed",
                detailText: ex.Message);
        }
        finally
        {
            _isCheckingUpdates = false;
            CheckUpdatesButton.IsEnabled = !_isUpdating;
            RefreshPlayButtonsState();
        }
    }

    private void ApplyCheckResultToUi(UpdateCheckResult result)
    {
        switch (result.Status)
        {
            case UpdateCheckStatus.UpToDate:
                SetUpdateStatusVisual(
                    dotColor: Color.FromRgb(0x22, 0xC5, 0x5E),
                    statusText: result.StatusSummary,
                    detailText: result.HasDirtyTrackedFiles ? result.Detail : null,
                    detailIsWarning: result.HasDirtyTrackedFiles);
                UpdateNowButton.Visibility = Visibility.Collapsed;
                break;

            case UpdateCheckStatus.UpdateAvailable:
            case UpdateCheckStatus.BuildNeeded:
                SetUpdateStatusVisual(
                    dotColor: result.HasDirtyTrackedFiles
                        ? Color.FromRgb(0xFB, 0xBF, 0x24)
                        : Color.FromRgb(0xFF, 0x7A, 0x18),
                    statusText: result.StatusSummary,
                    detailText: result.Detail,
                    detailIsWarning: result.HasDirtyTrackedFiles);
                UpdateNowButton.Visibility = Visibility.Visible;
                break;

            case UpdateCheckStatus.Offline:
            case UpdateCheckStatus.NoGitRepository:
                SetUpdateStatusVisual(
                    dotColor: Color.FromRgb(0x94, 0xA3, 0xB8),
                    statusText: result.StatusSummary,
                    detailText: result.Detail);
                UpdateNowButton.Visibility = Visibility.Collapsed;
                break;

            case UpdateCheckStatus.MissingToolchain:
            case UpdateCheckStatus.Error:
                SetUpdateStatusVisual(
                    dotColor: Color.FromRgb(0xE1, 0x1D, 0x48),
                    statusText: result.StatusSummary,
                    detailText: result.Detail,
                    detailIsWarning: true);
                UpdateNowButton.Visibility = Visibility.Collapsed;
                break;
        }
    }

    private async Task RunUpdateApplyAsync(UpdateCheckResult check)
    {
        if (_isUpdating)
            return;

        _isUpdating = true;
        _updateApplyCts?.Cancel();
        _updateApplyCts?.Dispose();
        _updateApplyCts = new CancellationTokenSource();

        ClearUpdateLog();
        UpdateLogExpander.IsExpanded = true;
        UpdateProgressBar.Visibility = Visibility.Visible;
        UpdateProgressBar.IsIndeterminate = false;
        UpdateProgressBar.Value = 0;

        UpdateElapsedText.Text = "Elapsed: 00:00";
        UpdateElapsedText.Visibility = Visibility.Visible;
        _updateStopwatch.Restart();
        _updateElapsedTimer.Start();

        CheckUpdatesButton.IsEnabled = false;
        UpdateNowButton.Visibility = Visibility.Collapsed;
        CancelUpdateButton.Visibility = Visibility.Visible;
        CancelUpdateButton.IsEnabled = true;

        int tierNum = (int)(check.Classification?.Tier ?? UpdateTier.Tier0NoRebuild);
        SetUpdateStatusVisual(
            dotColor: Color.FromRgb(0x38, 0xBD, 0xF8),
            statusText: $"Updating… (Tier {tierNum})",
            detailText: check.Classification?.TierDescription);

        RefreshPlayButtonsState();

        var progress = new CallbackProgress<(double? Percent, string Status)>(p =>
        {
            lock (_progressLock)
            {
                _pendingUpdateProgress = p;
                _updateProgressDirty = true;
            }
        });

        try
        {
            UpdateApplyResult applyResult = await _updaterService.ApplyUpdateAsync(
                check,
                PromptToCloseRunningGameAsync,
                progress,
                AppendUpdateLog,
                _updateApplyCts.Token);

            _updateStopwatch.Stop();
            _updateElapsedTimer.Stop();
            UpdateElapsedText.Text = $"Elapsed: {FormatElapsed(applyResult.Elapsed)}";

            if (applyResult.Succeeded)
            {
                UpdateProgressBar.Value = 100;
                SetUpdateStatusVisual(
                    dotColor: Color.FromRgb(0x22, 0xC5, 0x5E),
                    statusText: applyResult.StatusSummary,
                    detailText: applyResult.Detail);

                _lastCheckResult = null;
                UpdateNowButton.Visibility = Visibility.Collapsed;
                PlayStatusMessage.Text = applyResult.Detail ?? "Update completed cleanly.";
                PlayStatusMessage.Foreground = new SolidColorBrush(Color.FromRgb(0x86, 0xEF, 0xAC));

                if (applyResult.LauncherRestartPending &&
                    !string.IsNullOrWhiteSpace(applyResult.LauncherRestartScriptPath))
                {
                    PlayStatusMessage.Text = "Restarting launcher to apply launcher update…";
                    Process.Start(new ProcessStartInfo
                    {
                        FileName = "cmd.exe",
                        Arguments = $"/c \"\"{applyResult.LauncherRestartScriptPath}\"\"",
                        UseShellExecute = false,
                        CreateNoWindow = true,
                        WindowStyle = ProcessWindowStyle.Hidden
                    });
                    Application.Current.Shutdown();
                }
            }
            else if (applyResult.BlockedByDirtyTree || applyResult.BlockedByRunningGame)
            {
                SetUpdateStatusVisual(
                    dotColor: Color.FromRgb(0xFB, 0xBF, 0x24),
                    statusText: applyResult.StatusSummary,
                    detailText: applyResult.Detail,
                    detailIsWarning: true);
                UpdateNowButton.Visibility = Visibility.Visible;
                PlayStatusMessage.Text = applyResult.Detail ?? applyResult.StatusSummary;
                PlayStatusMessage.Foreground = new SolidColorBrush(Color.FromRgb(0xFD, 0xBA, 0x74));
            }
            else if (applyResult.Cancelled)
            {
                SetUpdateStatusVisual(
                    dotColor: Color.FromRgb(0x94, 0xA3, 0xB8),
                    statusText: "Update cancelled",
                    detailText: applyResult.Detail);
                UpdateNowButton.Visibility = _lastCheckResult is not null ? Visibility.Visible : Visibility.Collapsed;
            }
            else
            {
                SetUpdateStatusVisual(
                    dotColor: Color.FromRgb(0xE1, 0x1D, 0x48),
                    statusText: applyResult.StatusSummary,
                    detailText: applyResult.Detail,
                    detailIsWarning: true);
                UpdateNowButton.Visibility = _lastCheckResult is not null ? Visibility.Visible : Visibility.Collapsed;
            }
        }
        finally
        {
            FlushPendingUiUpdates();
            _updateStopwatch.Stop();
            _updateElapsedTimer.Stop();
            _isUpdating = false;

            _updateApplyCts?.Dispose();
            _updateApplyCts = null;

            CancelUpdateButton.Visibility = Visibility.Collapsed;
            UpdateProgressBar.Visibility = Visibility.Collapsed;
            CheckUpdatesButton.IsEnabled = !_isCheckingUpdates;
            RefreshPlayButtonsState();
        }
    }

    private async Task<bool> PromptToCloseRunningGameAsync()
    {
        return await Dispatcher.InvokeAsync(() =>
        {
            MessageBoxResult answer = MessageBox.Show(
                this,
                "MotorStorm: Arctic Edge (msae_recomp.exe) is currently running.\n\n" +
                "Please close the game before linking so the build does not fail with LNK1168.\n\n" +
                "Close the game and click OK to continue, or Cancel to abort the update.",
                "Close Running Game Before Build",
                MessageBoxButton.OKCancel,
                MessageBoxImage.Warning);

            return answer == MessageBoxResult.OK;
        });
    }

    private void SetUpdateStatusVisual(
        Color dotColor,
        string statusText,
        string? detailText,
        bool detailIsWarning = false)
    {
        UpdateStatusDot.Fill = new SolidColorBrush(dotColor);
        UpdateStatusText.Text = statusText;

        if (string.IsNullOrWhiteSpace(detailText))
        {
            UpdateDetailText.Text = string.Empty;
            UpdateDetailText.Visibility = Visibility.Collapsed;
        }
        else
        {
            UpdateDetailText.Text = detailText;
            UpdateDetailText.Foreground = detailIsWarning
                ? new SolidColorBrush(Color.FromRgb(0xFD, 0xBA, 0x74))
                : (Brush)FindResource("MutedIceBrush");
            UpdateDetailText.Visibility = Visibility.Visible;
        }
    }

    private void RefreshPlayButtonsState()
    {
        bool isGameRunning = _runningGameProcess is not null && !_runningGameProcess.HasExited;

        if (_isUpdating)
        {
            PlayButton.IsEnabled = false;
            PlayButton.Content = "UPDATING...";
            RebuildSetupButton.IsEnabled = false;
            InstallStatusBadgeText.Text = "UPDATING";
            UpdateSaveActionButtonsState();
            UpdateTextureActionButtonsState();
            return;
        }

        if (isGameRunning)
        {
            PlayButton.IsEnabled = false;
            PlayButton.Content = "RUNNING...";
            RebuildSetupButton.IsEnabled = false;
            InstallStatusBadgeText.Text = "GAME RUNNING";
            UpdateSaveActionButtonsState();
            UpdateTextureActionButtonsState();
            return;
        }

        bool hasPlayableBuild = WorkspaceLocator.IsInstalled();
        PlayButton.IsEnabled = hasPlayableBuild;

        bool hasPendingUpdate = _lastCheckResult is { Status: UpdateCheckStatus.UpdateAvailable };
        PlayButton.Content = hasPendingUpdate && hasPlayableBuild
            ? "LAUNCH CURRENT BUILD"
            : "PLAY";

        RebuildSetupButton.IsEnabled = true;
        InstallStatusBadgeText.Text = hasPlayableBuild ? "READY TO RACE" : "BUILD NEEDED";
        UpdateSaveActionButtonsState();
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
        if (_isUpdating)
            return;

        ShowSetupView(allowBackToPlay: true);
    }

    private void BackToPlayButton_Click(object sender, RoutedEventArgs e)
    {
        ShowPlayView();
    }

    private async void PlayButton_Click(object sender, RoutedEventArgs e)
    {
        if (_isUpdating)
            return;

        if (_runningGameProcess is not null && !_runningGameProcess.HasExited)
            return;

        string? exePath = WorkspaceLocator.ResolvePlayableExePath();
        string? elfPath = WorkspaceLocator.ResolvePlayableElfPath();

        if (string.IsNullOrEmpty(exePath) || string.IsNullOrEmpty(elfPath) || !File.Exists(exePath) || !File.Exists(elfPath))
        {
            PlayStatusMessage.Text = "Executable or SCES_555.73 missing. Returning to Setup.";
            ShowSetupView(allowBackToPlay: false);
            return;
        }

        _config.Save();

        if (_config.CustomMusicEnabled)
        {
            _customMusicService.EnsureDirectory(WorkspaceLocator.ResolveCustomMusicDir(_config.CustomMusicDir));
        }

        var psi = new ProcessStartInfo
        {
            FileName = exePath,
            Arguments = $"\"{elfPath}\"",
            WorkingDirectory = WorkspaceLocator.ResolveGameWorkingDirectory(),
            UseShellExecute = false
        };
        _config.ApplyEnvironmentVariables(psi.Environment);

        try
        {
            _runningGameProcess = Process.Start(psi);
            if (_runningGameProcess is null)
                throw new InvalidOperationException("Failed to start msae_recomp.exe.");

            RefreshPlayButtonsState();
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
            RefreshSavesList();
        RefreshTexturesUi();
            RefreshPlayButtonsState();
        }
    }

    private void RefreshSavesList(string? selectFolderName = null)
    {
        _saveManager.EnsureDirectories();
        SaveDirPathText.Text = _saveManager.Mc0Dir;

        var saves = _saveManager.ListSaves();
        SaveSlotsListBox.ItemsSource = saves;
        SaveEmptyStateText.Visibility = saves.Count == 0 ? Visibility.Visible : Visibility.Collapsed;

        if (!string.IsNullOrWhiteSpace(selectFolderName))
        {
            foreach (SaveSlotInfo item in saves)
            {
                if (string.Equals(item.FolderName, selectFolderName, StringComparison.OrdinalIgnoreCase))
                {
                    SaveSlotsListBox.SelectedItem = item;
                    break;
                }
            }
        }
        else if (SaveSlotsListBox.SelectedItem is null && saves.Count > 0)
        {
            SaveSlotsListBox.SelectedIndex = 0;
        }

        UpdateSaveActionButtonsState();
    }

    private void UpdateSaveActionButtonsState()
    {
        bool isGameRunning = IsAnyGameInstanceRunning();
        bool hasSelection = SaveSlotsListBox.SelectedItem is SaveSlotInfo;
        bool hasAnySaves = SaveSlotsListBox.Items.Count > 0;
        bool hasBackups = _saveManager.ListBackups().Count > 0;

        ExportSaveButton.IsEnabled = hasSelection;
        ExportAllSavesButton.IsEnabled = hasAnySaves;
        ImportSaveZipButton.IsEnabled = !isGameRunning;
        ImportSaveFolderButton.IsEnabled = !isGameRunning;
        BackupSavesButton.IsEnabled = hasAnySaves;
        RestoreBackupButton.IsEnabled = !isGameRunning && hasBackups;
        DeleteSaveButton.IsEnabled = !isGameRunning && hasSelection;
    }

    private bool IsAnyGameInstanceRunning() =>
        (_runningGameProcess is not null && !_runningGameProcess.HasExited) ||
        AutoUpdaterService.IsGameProcessRunning();

    private void SetSaveStatus(string message, bool isError = false, bool isWarning = false)
    {
        SaveStatusMessage.Text = message;
        SaveStatusMessage.Foreground = isError
            ? new SolidColorBrush(Color.FromRgb(0xFD, 0xA4, 0xAF))
            : isWarning
                ? new SolidColorBrush(Color.FromRgb(0xFD, 0xBA, 0x74))
                : new SolidColorBrush(Color.FromRgb(0x86, 0xEF, 0xAC));
        SaveStatusMessage.Visibility = string.IsNullOrWhiteSpace(message)
            ? Visibility.Collapsed
            : Visibility.Visible;
    }

    private void RefreshTexturesUi()
    {
        _texturePackService.EnsureDirectories();
        int dumpCount = _texturePackService.CountDumpPngs();
        int repCount = _texturePackService.CountReplacementPngs();
        TexturesSummaryText.Text =
            $"Dump: {dumpCount} PNG{(dumpCount == 1 ? "" : "s")}  •  Replacements: {repCount} PNG{(repCount == 1 ? "" : "s")}";
        TexturesDirPathText.Text = _texturePackService.TexturesRootDir;

        var packs = _texturePackService.DetectZipPacks();
        DetectedTexturePacksListBox.ItemsSource = packs;
        TexturePacksEmptyText.Visibility = packs.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
        if (DetectedTexturePacksListBox.SelectedItem is null && packs.Count > 0)
            DetectedTexturePacksListBox.SelectedIndex = 0;

        UpdateTextureActionButtonsState();
    }

    private void UpdateTextureActionButtonsState()
    {
        bool isGameRunning = IsAnyGameInstanceRunning();
        bool busy = _isDumpingTextures || isGameRunning;
        bool hasPackSelection = DetectedTexturePacksListBox.SelectedItem is DetectedTexturePackInfo;
        bool hasReplacements = _texturePackService.CountReplacementPngs() > 0;

        DumpTexturesButton.IsEnabled = !busy;
        InstallTexturePackZipButton.IsEnabled = !busy;
        InstallDetectedPackButton.IsEnabled = !busy && hasPackSelection;
        ClearReplacementsButton.IsEnabled = !busy && hasReplacements;
        RefreshTexturesButton.IsEnabled = !_isDumpingTextures;
        TextureReplacementsToggle.IsEnabled = !isGameRunning;
    }

    private void SetTextureStatus(string message, bool isError = false, bool isWarning = false)
    {
        TextureStatusMessage.Text = message;
        TextureStatusMessage.Foreground = isError
            ? new SolidColorBrush(Color.FromRgb(0xFD, 0xA4, 0xAF))
            : isWarning
                ? new SolidColorBrush(Color.FromRgb(0xFD, 0xBA, 0x74))
                : new SolidColorBrush(Color.FromRgb(0x86, 0xEF, 0xAC));
        TextureStatusMessage.Visibility = string.IsNullOrWhiteSpace(message)
            ? Visibility.Collapsed
            : Visibility.Visible;
    }

    private void DetectedTexturePacksListBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        UpdateTextureActionButtonsState();
    }

    private void RefreshTexturesButton_Click(object sender, RoutedEventArgs e)
    {
        RefreshTexturesUi();
        SetTextureStatus("Refreshed texture dump, replacements, and detected packs.");
    }

    private void OpenDumpFolderButton_Click(object sender, RoutedEventArgs e)
    {
        _texturePackService.EnsureDirectories();
        Process.Start(new ProcessStartInfo
        {
            FileName = _texturePackService.DumpDir,
            UseShellExecute = true
        });
    }

    private void OpenReplacementFolderButton_Click(object sender, RoutedEventArgs e)
    {
        _texturePackService.EnsureDirectories();
        Process.Start(new ProcessStartInfo
        {
            FileName = _texturePackService.ReplacementDir,
            UseShellExecute = true
        });
    }

    private async void DumpTexturesButton_Click(object sender, RoutedEventArgs e)
    {
        if (_isDumpingTextures)
            return;
        if (IsAnyGameInstanceRunning())
        {
            SetTextureStatus("Close MotorStorm: Arctic Edge before dumping textures.", isWarning: true);
            return;
        }

        string? exePath = WorkspaceLocator.ResolvePlayableExePath();
        string? gameDataDir = WorkspaceLocator.ResolvePlayableGameDataDir();
        if (string.IsNullOrEmpty(exePath) || string.IsNullOrEmpty(gameDataDir))
        {
            SetTextureStatus("Game executable or game_data (FE.PAK / MAIN.PAK) not found.", isError: true);
            return;
        }

        _isDumpingTextures = true;
        TextureDumpProgressBar.Visibility = Visibility.Visible;
        TextureDumpProgressBar.Value = 0;
        UpdateTextureActionButtonsState();
        SetTextureStatus("Starting automatic offline PAK texture dump...", isWarning: true);

        var progress = new Progress<TextureDumpProgress>(p =>
        {
            if (p.Total > 0)
                TextureDumpProgressBar.Value = Math.Clamp(p.Processed * 100.0 / p.Total, 0.0, 100.0);
            SetTextureStatus(p.Message, isWarning: true);
        });

        try
        {
            TexturePackResult result = await _texturePackService.DumpAllTexturesAsync(exePath, gameDataDir, progress);
            RefreshTexturesUi();
            SetTextureStatus(result.Message, isError: !result.Succeeded);
        }
        finally
        {
            _isDumpingTextures = false;
            TextureDumpProgressBar.Visibility = Visibility.Collapsed;
            UpdateTextureActionButtonsState();
        }
    }

    private void InstallTexturePackZipButton_Click(object sender, RoutedEventArgs e)
    {
        if (IsAnyGameInstanceRunning())
        {
            SetTextureStatus("Close MotorStorm: Arctic Edge before installing texture packs.", isWarning: true);
            return;
        }

        _texturePackService.EnsureDirectories();
        var dialog = new OpenFileDialog
        {
            Title = "Install Texture Pack (.zip)",
            Filter = "Texture Pack Archives (*.zip)|*.zip",
            InitialDirectory = _texturePackService.TexturesRootDir,
            CheckFileExists = true
        };

        if (dialog.ShowDialog(this) != true)
            return;

        TexturePackResult result = _texturePackService.InstallTexturePackZip(dialog.FileName);
        RefreshTexturesUi();
        SetTextureStatus(result.Message, isError: !result.Succeeded);
    }

    private void InstallDetectedPackButton_Click(object sender, RoutedEventArgs e)
    {
        if (IsAnyGameInstanceRunning())
        {
            SetTextureStatus("Close MotorStorm: Arctic Edge before installing texture packs.", isWarning: true);
            return;
        }

        if (DetectedTexturePacksListBox.SelectedItem is not DetectedTexturePackInfo pack)
            return;

        TexturePackResult result = _texturePackService.InstallTexturePackZip(pack.ZipPath);
        RefreshTexturesUi();
        SetTextureStatus(result.Message, isError: !result.Succeeded);
    }

    private void ClearReplacementsButton_Click(object sender, RoutedEventArgs e)
    {
        if (IsAnyGameInstanceRunning())
        {
            SetTextureStatus("Close MotorStorm: Arctic Edge before clearing replacements.", isWarning: true);
            return;
        }

        MessageBoxResult confirm = MessageBox.Show(
            this,
            "Delete all PNG files from Textures/replacement?\n\nYour original dumped textures in Textures/dump will not be affected.",
            "Confirm Clear Replacements",
            MessageBoxButton.YesNo,
            MessageBoxImage.Warning);

        if (confirm != MessageBoxResult.Yes)
            return;

        TexturePackResult result = _texturePackService.ClearReplacements();
        RefreshTexturesUi();
        SetTextureStatus(result.Message, isError: !result.Succeeded);
    }

    private void SaveSlotsListBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        UpdateSaveActionButtonsState();
    }

    private void RefreshSavesButton_Click(object sender, RoutedEventArgs e)
    {
        string? selected = (SaveSlotsListBox.SelectedItem as SaveSlotInfo)?.FolderName;
        RefreshSavesList(selected);
        SetSaveStatus($"Refreshed Memory Card 1 ({SaveSlotsListBox.Items.Count} {(SaveSlotsListBox.Items.Count == 1 ? "slot" : "slots")}).");
    }

    private void OpenSavesFolderButton_Click(object sender, RoutedEventArgs e)
    {
        _saveManager.EnsureDirectories();
        Process.Start(new ProcessStartInfo
        {
            FileName = _saveManager.Mc0Dir,
            UseShellExecute = true
        });
    }

    private void ExportSaveButton_Click(object sender, RoutedEventArgs e)
    {
        if (SaveSlotsListBox.SelectedItem is not SaveSlotInfo slot)
            return;

        var dialog = new SaveFileDialog
        {
            Title = $"Export Save '{slot.FolderName}'",
            Filter = "MotorStorm Save Archive (*.zip)|*.zip",
            FileName = $"{slot.FolderName}_{DateTime.Now:yyyyMMdd_HHmm}.zip",
            DefaultExt = ".zip",
            AddExtension = true
        };

        if (dialog.ShowDialog(this) != true)
            return;

        SaveOperationResult result = _saveManager.ExportSave(slot.FolderName, dialog.FileName);
        SetSaveStatus(result.Message, isError: !result.Succeeded);
    }

    private void ExportAllSavesButton_Click(object sender, RoutedEventArgs e)
    {
        var dialog = new SaveFileDialog
        {
            Title = "Export All Memory Card 1 Saves",
            Filter = "MotorStorm Save Archive (*.zip)|*.zip",
            FileName = $"MotorStorm_AE_mc0_{DateTime.Now:yyyyMMdd_HHmm}.zip",
            DefaultExt = ".zip",
            AddExtension = true
        };

        if (dialog.ShowDialog(this) != true)
            return;

        SaveOperationResult result = _saveManager.ExportAllSaves(dialog.FileName);
        SetSaveStatus(result.Message, isError: !result.Succeeded);
    }

    private void ImportSaveZipButton_Click(object sender, RoutedEventArgs e)
    {
        if (IsAnyGameInstanceRunning())
        {
            SetSaveStatus("Close MotorStorm: Arctic Edge before importing saves.", isWarning: true);
            return;
        }

        var dialog = new OpenFileDialog
        {
            Title = "Import Save Archive (.zip)",
            Filter = "Save Archives (*.zip)|*.zip|All Files (*.*)|*.*",
            CheckFileExists = true
        };

        if (dialog.ShowDialog(this) != true)
            return;

        SaveOperationResult result = _saveManager.ImportSaveArchive(dialog.FileName, backupExisting: true);
        RefreshSavesList();
        RefreshTexturesUi();
        SetSaveStatus(result.Message, isError: !result.Succeeded);
    }

    private void ImportSaveFolderButton_Click(object sender, RoutedEventArgs e)
    {
        if (IsAnyGameInstanceRunning())
        {
            SetSaveStatus("Close MotorStorm: Arctic Edge before importing saves.", isWarning: true);
            return;
        }

        var dialog = new OpenFolderDialog
        {
            Title = "Select PS2 Save Folder (e.g. BESCES-55573...) or mc0 Folder"
        };

        if (dialog.ShowDialog(this) != true || string.IsNullOrWhiteSpace(dialog.FolderName))
            return;

        SaveOperationResult result = _saveManager.ImportSaveFolder(dialog.FolderName, backupExisting: true);
        RefreshSavesList();
        RefreshTexturesUi();
        SetSaveStatus(result.Message, isError: !result.Succeeded);
    }

    private void BackupSavesButton_Click(object sender, RoutedEventArgs e)
    {
        string? selected = (SaveSlotsListBox.SelectedItem as SaveSlotInfo)?.FolderName;
        SaveOperationResult result = _saveManager.CreateBackup(selected, "manual");
        UpdateSaveActionButtonsState();
        SetSaveStatus(result.Message, isError: !result.Succeeded);
    }

    private void RestoreBackupButton_Click(object sender, RoutedEventArgs e)
    {
        if (IsAnyGameInstanceRunning())
        {
            SetSaveStatus("Close MotorStorm: Arctic Edge before restoring a backup.", isWarning: true);
            return;
        }

        _saveManager.EnsureDirectories();
        var dialog = new OpenFileDialog
        {
            Title = "Restore Save Backup",
            Filter = "Backup Archives (*.zip)|*.zip",
            InitialDirectory = _saveManager.BackupsDir,
            CheckFileExists = true
        };

        if (dialog.ShowDialog(this) != true)
            return;

        SaveOperationResult result = _saveManager.RestoreBackup(dialog.FileName);
        RefreshSavesList();
        RefreshTexturesUi();
        SetSaveStatus(result.Message, isError: !result.Succeeded);
    }

    private void DeleteSaveButton_Click(object sender, RoutedEventArgs e)
    {
        if (SaveSlotsListBox.SelectedItem is not SaveSlotInfo slot)
            return;

        if (IsAnyGameInstanceRunning())
        {
            SetSaveStatus("Close MotorStorm: Arctic Edge before deleting saves.", isWarning: true);
            return;
        }

        MessageBoxResult confirm = MessageBox.Show(
            this,
            $"Delete save '{slot.DisplayTitle}' ({slot.FolderName})?\n\n" +
            "An automatic pre-delete backup (.zip) will be saved in saves\\backups before removal.",
            "Confirm Save Deletion",
            MessageBoxButton.YesNo,
            MessageBoxImage.Warning);

        if (confirm != MessageBoxResult.Yes)
            return;

        SaveOperationResult result = _saveManager.DeleteSave(slot.FolderName, backupBeforeDelete: true);
        RefreshSavesList();
        RefreshTexturesUi();
        SetSaveStatus(result.Message, isError: !result.Succeeded);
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

    private void FlushPendingUiUpdates()
    {
        bool hasSetupProg = false;
        (double Percent, string Status) setupProg = default;
        bool hasUpdateProg = false;
        (double? Percent, string Status) updateProg = default;

        lock (_progressLock)
        {
            if (_setupProgressDirty)
            {
                hasSetupProg = true;
                setupProg = _pendingSetupProgress;
                _setupProgressDirty = false;
            }
            if (_updateProgressDirty)
            {
                hasUpdateProg = true;
                updateProg = _pendingUpdateProgress;
                _updateProgressDirty = false;
            }
        }

        if (hasSetupProg)
        {
            double clamped = Math.Clamp(setupProg.Percent, 0, 100);
            BuildProgressBar.Value = clamped;
            SetupPercentText.Text = $"{clamped:F0}%";
            SetupStatusText.Text = setupProg.Status;
        }

        if (hasUpdateProg)
        {
            if (updateProg.Percent is double pct)
            {
                UpdateProgressBar.IsIndeterminate = false;
                UpdateProgressBar.Value = Math.Clamp(pct, 0, 100);
            }
            else
            {
                UpdateProgressBar.IsIndeterminate = true;
            }
            UpdateStatusText.Text = $"Updating… ({updateProg.Status})";
        }

        string? buildText = null;
        lock (_logLock)
        {
            if (_buildLogDirty)
            {
                buildText = _logBuffer.ToString();
                _buildLogDirty = false;
            }
        }
        if (buildText is not null)
        {
            BuildLogBox.Text = buildText;
            BuildLogBox.ScrollToEnd();
        }

        string? updateText = null;
        lock (_updateLogLock)
        {
            if (_updateLogDirty)
            {
                updateText = _updateLogBuffer.ToString();
                _updateLogDirty = false;
            }
        }
        if (updateText is not null)
        {
            UpdateLogBox.Text = updateText;
            UpdateLogBox.ScrollToEnd();
        }
    }

    private void ClearBuildLog()
    {
        lock (_logLock)
        {
            _logBuffer.Clear();
            _buildLogDirty = false;
        }
        BuildLogBox.Clear();
    }

    private void AppendBuildLog(string line)
    {
        lock (_logLock)
        {
            _logBuffer.AppendLine(line);
            if (_logBuffer.Length > 40_000)
            {
                int cut = _logBuffer.Length - 30_000;
                while (cut < _logBuffer.Length && _logBuffer[cut] != '\n')
                    cut++;
                if (cut < _logBuffer.Length)
                    cut++;
                _logBuffer.Remove(0, cut);
            }
            _buildLogDirty = true;
        }
    }

    private void ClearUpdateLog()
    {
        lock (_updateLogLock)
        {
            _updateLogBuffer.Clear();
            _updateLogDirty = false;
        }
        UpdateLogBox.Clear();
    }

    private void AppendUpdateLog(string line)
    {
        lock (_updateLogLock)
        {
            _updateLogBuffer.AppendLine(line);
            if (_updateLogBuffer.Length > 40_000)
            {
                int cut = _updateLogBuffer.Length - 30_000;
                while (cut < _updateLogBuffer.Length && _updateLogBuffer[cut] != '\n')
                    cut++;
                if (cut < _updateLogBuffer.Length)
                    cut++;
                _updateLogBuffer.Remove(0, cut);
            }
            _updateLogDirty = true;
        }
    }

    private static string FormatElapsed(TimeSpan elapsed)
    {
        if (elapsed.TotalHours >= 1)
            return elapsed.ToString(@"hh\:mm\:ss");

        return elapsed.ToString(@"mm\:ss");
    }

    private void MinimizeButton_Click(object sender, RoutedEventArgs e)
    {
        WindowState = WindowState.Minimized;
    }

    private void CloseButton_Click(object sender, RoutedEventArgs e)
    {
        Close();
    }

    protected override void OnClosing(CancelEventArgs e)
    {
        if (_isBuilding)
            _buildCts?.Cancel();
        if (_isCheckingUpdates)
            _updateCheckCts?.Cancel();
        if (_isUpdating)
            _updateApplyCts?.Cancel();

        _setupElapsedTimer.Stop();
        _updateElapsedTimer.Stop();

        base.OnClosing(e);
    }

    private void RefreshCustomMusicUi(bool ensureDefaultDir = false)
    {
        string dir = WorkspaceLocator.ResolveCustomMusicDir(_config.CustomMusicDir);
        if (ensureDefaultDir && string.IsNullOrWhiteSpace(_config.CustomMusicDir))
        {
            _customMusicService.EnsureDirectory(dir);
        }

        CustomMusicDirBox.Text = dir;
        CustomMusicScanResult scan = _customMusicService.ScanDirectory(dir);
        CustomMusicSummaryText.Text = scan.SummaryLine;
        CustomMusicTracksListBox.ItemsSource = scan.TrackNames;
        CustomMusicEmptyText.Visibility = scan.TrackCount == 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    private void RefreshCustomMusicButton_Click(object sender, RoutedEventArgs e)
    {
        RefreshCustomMusicUi();
    }

    private void BrowseCustomMusicButton_Click(object sender, RoutedEventArgs e)
    {
        string currentDir = WorkspaceLocator.ResolveCustomMusicDir(_config.CustomMusicDir);
        var dialog = new OpenFolderDialog
        {
            Title = "Select Custom Music Folder"
        };
        if (Directory.Exists(currentDir))
            dialog.InitialDirectory = currentDir;

        if (dialog.ShowDialog(this) != true || string.IsNullOrWhiteSpace(dialog.FolderName))
            return;

        _config.CustomMusicDir = dialog.FolderName.Trim();
        _config.Save();
        RefreshCustomMusicUi();
    }

    private void ResetCustomMusicDirButton_Click(object sender, RoutedEventArgs e)
    {
        _config.CustomMusicDir = string.Empty;
        _config.Save();
        RefreshCustomMusicUi(ensureDefaultDir: true);
    }

    private void OpenCustomMusicFolderButton_Click(object sender, RoutedEventArgs e)
    {
        string dir = WorkspaceLocator.ResolveCustomMusicDir(_config.CustomMusicDir);
        _customMusicService.EnsureDirectory(dir);
        Process.Start(new ProcessStartInfo
        {
            FileName = "explorer.exe",
            Arguments = $"\"{dir}\"",
            UseShellExecute = true
        });
    }
}
