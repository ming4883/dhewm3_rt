#Requires -Version 7.4
using namespace WinUIShell.Microsoft.UI.Xaml
using namespace WinUIShell.Microsoft.UI.Xaml.Controls

<#
.SYNOPSIS
  GUI launcher for dhewm3 with the RTGL1 (Vulkan path tracing) backend.

.DESCRIPTION
  WinUI 3 front-end built with WinUIShell 0.14.0. Configures the four launcher
  paths, launch switches and a curated subset of the rtgl-debug.cfg cvars,
  writes the generated config into the VFS config dir, then starts dhewm3.exe.

  Double-click launch-dhewm3_rtgl.bat (the shim) to run this script.
  -NoGui / -DryRun / -Args are supported for scripting and A/B.

.NOTES
  Paths are stored in launch-config.json (git-ignored), NOT in this file, so
  machine-specific values never get committed.
#>

[CmdletBinding()]
param(
    [switch]$NoGui,
    [switch]$DryRun,
    [string]$ExtraArgs = ''
)

$ErrorActionPreference = 'Stop'
$Root = $PSScriptRoot
$CfgSrc = Join-Path $Root 'rtgl-debug.cfg'
$PbrCfgSrc = Join-Path $Root 'base\pbr\pbr_materials.cfg'
$ConfigPath = Join-Path $Root 'launch-config.json'
$VfsCfgDir = Join-Path $env:USERPROFILE 'Documents\My Games\dhewm3\base'

# RTGL_EnsurePbrTableLoaded() reads "pbr/pbr_materials.cfg" through the
# engine VFS, whose first search path is $VfsCfgDir (fs_basepath points at the
# Steam data dir). The authored table only lives in the repo, so stage it into
# the VFS on every launch. Without this the game silently falls back to the
# heuristic PBR defaults in rtgl_material.cpp and edited @cat values never
# take effect. Loaded once per process -> a restart is required to pick up edits.
function Sync-PbrMaterialCfg {
    if (-not (Test-Path -LiteralPath $PbrCfgSrc)) { return 'pbr_materials.cfg (source missing)' }
    $destDir = Join-Path $VfsCfgDir 'pbr'
    if (-not (Test-Path -LiteralPath $destDir)) { New-Item -ItemType Directory -Path $destDir -Force | Out-Null }
    $dest = Join-Path $destDir 'pbr_materials.cfg'
    Copy-Item -LiteralPath $PbrCfgSrc -Destination $dest -Force
    return 'pbr_materials.cfg -> VFS'
}

# ---------------------------------------------------------------------------
# Option schema: the curated set of cvars exposed in the GUI.
# Everything not listed here keeps the pinned value from rtgl-debug.cfg.
# ---------------------------------------------------------------------------
$script:ToggleOptions = @(
    @{ Cvar='rt_dbg_validateIDs';       Label='Validate unique object IDs';       Default=$true  },
    @{ Cvar='rt_dbg_skipSubViews';      Label='Skip subview geometry (A/B)';      Default=$true  },
    @{ Cvar='rt_ui_enable';             Label='In-game 2D UI overlay';            Default=$true  },
    @{ Cvar='rt_ui_worldGuis';          Label='In-world GUI panels';               Default=$true  },
    @{ Cvar='rt_decal_multiply';        Label='Multiply-blend decals';            Default=$true  },
    @{ Cvar='rt_normalmap_enable';      Label='Bind Doom bump as normal maps';    Default=$true  },
    @{ Cvar='rt_pbr_enable';            Label='Per-material PBR';                 Default=$true  },
    @{ Cvar='rt_mirror_enable';         Label='Ray-traced mirror';                Default=$true  },
    @{ Cvar='rt_mirror_subviewGeom';    Label='Mirror subview geometry in BLAS';  Default=$true  },
    @{ Cvar='rt_mirror_playerViewer';   Label='Player body only in reflection';   Default=$true  },
    @{ Cvar='rt_light_enable';          Label='Imported lights (master)';         Default=$true  },
    @{ Cvar='rt_light_worldSet';        Label='Authoritative world light set';    Default=$true  },
    @{ Cvar='rt_volume_allLights';      Label='All-light volumetric fog';         Default=$true  },
    @{ Cvar='rt_sun_enable';            Label='Directional sun';                  Default=$false }
)

$script:NumberOptions = @(
    @{ Cvar='rt_mirror_grime';      Label='Mirror grime (0=clean, 1=full)'; Default=0.2;  Min=0;    Max=1;     Step=0.05 },
    @{ Cvar='rt_dbg_stats';         Label='Stats every N frames (0=off)';    Default=0;    Min=0;    Max=10000; Step=1 },
    @{ Cvar='rt_dbg_dumpLights';    Label='Dump lights every N frames';      Default=0;    Min=0;    Max=10000; Step=1 },
    @{ Cvar='rt_dbg_printRepeat';   Label='Log spam throttle (0=off)';       Default=300;  Min=0;    Max=100000; Step=10 },
    @{ Cvar='rt_light_intensity';   Label='Base light intensity';            Default=4000; Min=0;    Max=100000; Step=100 },
    @{ Cvar='rt_volume_scatter';    Label='Fog scatter density';             Default=0.2;  Min=0;    Max=10;    Step=0.1 }
)

$script:ChoiceOptions = @(
    @{ Cvar='rt_dbg_colorMode'; Label='Debug color mode';
       Default=0; Choices=@('0 normal','1 objectID hash','2 static/dynamic','3 primIndex','4 entity','5 material') },
    @{ Cvar='rt_decal_mode'; Label='Decal mode';
       Default=1; Choices=@('0 legacy','1 baked-alpha (default)','2 skip','3 DECAL overlay') },
    @{ Cvar='rt_spectrum_mode'; Label='Invisible-ink spectrum';
       Default=1; Choices=@('0 always show','1 faithful (default)','2 always hide') },
    @{ Cvar='rt_ui_worldGuisMode'; Label='In-world GUI mode';
       Default=1; Choices=@('0 swapchain','1 WORLD raster (default)') },
    @{ Cvar='rt_volume_enable'; Label='Volumetric fog';
       Default=1; Choices=@('0 off','1 volumetric (default)','2 simple depth fog') }
)

# ---------------------------------------------------------------------------
# Config load / save
# ---------------------------------------------------------------------------
function Get-DefaultConfig {
    $c = [ordered]@{
        RtglBin   = Join-Path $Root 'build\rtgl-on\RelWithDebInfo'
        StockBin  = 'D:\Sandbox\dhewm3-libs\x86_64-w64-mingw32\bin'
        GameData  = 'G:\SteamLibrary\steamapps\common\Doom 3'
        RtglDir   = Join-Path $Root 'build\rtgl-runtime'
        ExtraArgs = ''
        NativeVulkan = $false
        Fullscreen   = $false
        ViewLog      = $true
        OverrideCfg  = $false
        DeveloperMode = $false
        Cvars        = [ordered]@{}
    }
    foreach ($o in $script:ToggleOptions) { $c.Cvars[$o.Cvar] = $o.Default }
    foreach ($o in $script:NumberOptions) { $c.Cvars[$o.Cvar] = $o.Default }
    foreach ($o in $script:ChoiceOptions) { $c.Cvars[$o.Cvar] = $o.Default }
    return $c
}

function Read-Config {
    $c = Get-DefaultConfig
    if (Test-Path -LiteralPath $ConfigPath) {
        try {
            $j = Get-Content -LiteralPath $ConfigPath -Raw | ConvertFrom-Json -AsHashtable
            foreach ($k in @('RtglBin','StockBin','GameData','RtglDir','ExtraArgs')) {
                if ($null -ne $j[$k]) { $c[$k] = [string]$j[$k] }
            }
            foreach ($k in @('NativeVulkan','Fullscreen','ViewLog','OverrideCfg','DeveloperMode')) {
                if ($null -ne $j[$k]) { $c[$k] = [bool]$j[$k] }
            }
            if ($j['Cvars']) {
                foreach ($k in $j['Cvars'].Keys) {
                    if ($c.Cvars.Contains($k)) { $c.Cvars[$k] = $j['Cvars'][$k] }
                }
            }
        } catch {
            Write-Warning "launch-config.json invalid, using defaults: $($_.Exception.Message)"
        }
    }
    # Environment overrides, same names as the old batch file.
    if ($env:D3RTGL_BIN)   { $c.RtglBin  = $env:D3RTGL_BIN }
    if ($env:D3RTGL_DIR)   { $c.RtglDir  = $env:D3RTGL_DIR }
    if ($env:D3RTGL_DRYRUN){ $script:DryRun = $true }
    # No saved config yet: mirror the real RTGL1.json state into the toggle.
    if (-not (Test-Path -LiteralPath $ConfigPath)) {
        $c.DeveloperMode = Get-RtglDeveloperMode $c
    }
    return $c
}

function Save-Config([hashtable]$c) {
    $c | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $ConfigPath -Encoding utf8
}

# ---------------------------------------------------------------------------
# RTGL1.json developerMode (the "RTGL1 Dev" ImGui debug panel)
# Read once in VulkanDevice's ctor (VulkanDevice_Init.cpp:230/308), so it must
# be set BEFORE launching dhewm3.exe -- no live toggle exists.
# ---------------------------------------------------------------------------
function Get-RtglJsonPath([hashtable]$c) {
    return Join-Path $c.RtglDir 'RTGL1.json'
}

function Get-RtglDeveloperMode([hashtable]$c) {
    $p = Get-RtglJsonPath $c
    if (-not (Test-Path -LiteralPath $p)) { return $false }
    try {
        $j = Get-Content -LiteralPath $p -Raw | ConvertFrom-Json -AsHashtable
        return [bool]$j['developerMode']
    } catch { return $false }
}

function Set-RtglDeveloperMode([hashtable]$c, [bool]$enabled) {
    $p = Get-RtglJsonPath $c
    $j = Get-Content -LiteralPath $p -Raw | ConvertFrom-Json -AsHashtable
    $changed = ([bool]$j['developerMode']) -ne $enabled
    $j['developerMode'] = $enabled
    $j | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $p -Encoding utf8
    return "RTGL dev panel: $($j['developerMode']) -> $p$(if (-not $changed) { ' (unchanged)' })"
}

# ---------------------------------------------------------------------------
# Validation
# ---------------------------------------------------------------------------
function Test-LauncherPaths([hashtable]$c) {
    $problems = [System.Collections.Generic.List[string]]::new()
    $checks = @(
        @('RTGL exe',      (Join-Path $c.RtglBin 'dhewm3.exe')),
        @('base.dll',      (Join-Path $c.RtglBin 'base.dll')),
        @('d3xp.dll',      (Join-Path $c.RtglBin 'd3xp.dll')),
        @('SDL2.dll',      (Join-Path $c.StockBin 'SDL2.dll')),
        @('OpenAL32.dll',  (Join-Path $c.StockBin 'OpenAL32.dll')),
        @('game data',     (Join-Path $c.GameData 'base\pak000.pk4')),
        @('RTGL1.dll',     (Join-Path $c.RtglDir 'bin\RTGL1.dll')),
        @('RTGL1.json',    (Join-Path $c.RtglDir 'RTGL1.json'))
    )
    foreach ($ch in $checks) {
        if (-not (Test-Path -LiteralPath $ch[1])) { $problems.Add("Missing $($ch[0]): $($ch[1])") }
    }
    $shaders = Join-Path $c.RtglDir 'shaders'
    if (-not (Get-ChildItem -LiteralPath $shaders -Filter '*.spv' -ErrorAction SilentlyContinue)) {
        $problems.Add("No compiled shaders in $shaders")
    }
    return ,$problems
}

# ---------------------------------------------------------------------------
# Generated cfg (only /* */ comments: Doom 3's config parser)
# ---------------------------------------------------------------------------
function Write-GeneratedCfg([hashtable]$c) {
    if (-not $c.OverrideCfg) {
        # Ship the pinned rtgl-debug.cfg unchanged.
        if (Test-Path -LiteralPath $CfgSrc) {
            if (-not (Test-Path -LiteralPath $VfsCfgDir)) { New-Item -ItemType Directory -Path $VfsCfgDir -Force | Out-Null }
            Copy-Item -LiteralPath $CfgSrc -Destination (Join-Path $VfsCfgDir 'rtgl-debug.cfg') -Force
        }
        return 'rtgl-debug.cfg (pinned defaults)'
    }
    $lines = [System.Collections.Generic.List[string]]::new()
    $lines.Add('/* Generated by launch-dhewm3_rtgl.ps1 -- do not edit by hand. */')
    $lines.Add('/* Doom 3 config files only understand slash-star comments. */')
    $lines.Add('')
    foreach ($o in $script:ToggleOptions) {
        $v = if ([bool]$c.Cvars[$o.Cvar]) { 1 } else { 0 }
        $lines.Add("set $($o.Cvar) $v")
    }
    foreach ($o in $script:NumberOptions) {
        $v = [double]$c.Cvars[$o.Cvar]
        $lines.Add(('set {0} {1}' -f $o.Cvar, $v.ToString([System.Globalization.CultureInfo]::InvariantCulture)))
    }
    foreach ($o in $script:ChoiceOptions) {
        $lines.Add("set $($o.Cvar) $([int]$c.Cvars[$o.Cvar])")
    }
    # Pass through every OTHER pinned cvar from rtgl-debug.cfg so untouched
    # behaviour stays identical to the shipped config.
    if (Test-Path -LiteralPath $CfgSrc) {
        $exposed = @{}
        foreach ($o in $script:ToggleOptions + $script:NumberOptions + $script:ChoiceOptions) { $exposed[$o.Cvar] = $true }
        foreach ($line in (Get-Content -LiteralPath $CfgSrc)) {
            if ($line -match '^\s*set\s+(rt_\S+)\s+(\S+)') {
                $name = $Matches[1]
                if (-not $exposed.ContainsKey($name)) { $lines.Add("set $name $($Matches[2])") }
            }
        }
    }
    if (-not (Test-Path -LiteralPath $VfsCfgDir)) { New-Item -ItemType Directory -Path $VfsCfgDir -Force | Out-Null }
    $dest = Join-Path $VfsCfgDir 'rtgl-debug.cfg'
    Set-Content -LiteralPath $dest -Value $lines -Encoding ascii
    return "$($lines.Count) cvars -> $dest"
}

# ---------------------------------------------------------------------------
# Argument list + launch
# ---------------------------------------------------------------------------
# Start-Process -ArgumentList joins array elements with a plain SPACE and does
# NOT quote them. Our GameData ("...\common\Doom 3") contains a space, so the
# array form was passed as `... +set fs_basepath G:\...\common\Doom 3 ...`
# -> CRT argv split it into "G:\...\common\Doom" and "3". fs_basepath then
# pointed at a non-existent dir, no pk4 files were found, and the engine died
# with `Couldn't load default.cfg` (FileSystem.cpp:2703-2738). Fix: build ONE
# command-line string with each arg escaped per Windows/CRT rules, like the old
# .bat did with "quotes".
function Quote-Arg([string]$s) {
    if ($s -notmatch '[\s"]') { return $s }
    # Escape backslashes that precede a quote, and the trailing backslashes
    # that precede the closing quote; then wrap in quotes.
    $e = $s -replace '(\\*)"', '$1$1\"'
    $e = $e -replace '(\\+)$', '$1$1'
    return '"' + $e + '"'
}

function Get-LaunchArgs([hashtable]$c) {
    $uri = $c.RtglDir -replace '\\','/'
    $a = [System.Collections.Generic.List[string]]::new()
    $a.Add('+set'); $a.Add('r_rtgl_enable'); $a.Add('1')
    $a.Add('+set'); $a.Add('r_rtgl_overridePath'); $a.Add($uri)
    $a.Add('+set'); $a.Add('fs_basepath'); $a.Add($c.GameData)
    $a.Add('+set'); $a.Add('r_fullscreen'); $a.Add($(if ($c.Fullscreen) { '1' } else { '0' }))
    if ($c.NativeVulkan) { $a.Add('+set'); $a.Add('r_rtgl_dxgi'); $a.Add('0') }
    if ($c.ViewLog)      { $a.Add('+set'); $a.Add('win_viewlog'); $a.Add('1') }
    $a.Add('+exec'); $a.Add('rtgl-debug.cfg')
    return ,$a
}

function Get-LaunchCmdLine([hashtable]$c) {
    $parts = [System.Collections.Generic.List[string]]::new()
    foreach ($a in (Get-LaunchArgs $c)) { $parts.Add((Quote-Arg $a)) }
    # ExtraArgs is a free-form engine arg string (e.g. "+map game/mars_city1"),
    # already tokenized by the user -- append verbatim.
    if ($c.ExtraArgs) { $parts.Add($c.ExtraArgs) }
    if ($ExtraArgs)   { $parts.Add($ExtraArgs) }
    return $parts -join ' '
}

function Invoke-Launch([hashtable]$c) {
    $problems = Test-LauncherPaths $c
    if ($problems.Count -gt 0) { return "FAILED`n" + ($problems -join "`n") }

    $exe = Join-Path $c.RtglBin 'dhewm3.exe'
    $cmdline = Get-LaunchCmdLine $c
    $cfgMsg = Write-GeneratedCfg $c
    $pbrMsg = Sync-PbrMaterialCfg
    $devMsg = "RTGL dev panel: $(Get-RtglDeveloperMode $c) -> $($c.DeveloperMode) ($(Get-RtglJsonPath $c))"

    if ($script:DryRun) {
        return "DRYRUN OK`n$cfgMsg`n$pbrMsg`n$devMsg`n`nEXE : $exe`nARGS: $cmdline`nPATH: $($c.StockBin);`$env:PATH`nCWD : $($c.RtglBin)"
    }

    $devMsg = Set-RtglDeveloperMode $c ([bool]$c.DeveloperMode)

    # D3D12 Agility SDK junction: DXGI present loads D3D12Core.dll from <exe>\rt\bin.
    $junction = Join-Path $c.RtglBin 'rt'
    $core = Join-Path $junction 'bin\D3D12Core.dll'
    if (-not (Test-Path -LiteralPath $core)) {
        if (Test-Path -LiteralPath $junction) { Remove-Item -LiteralPath $junction -Recurse -Force -ErrorAction SilentlyContinue }
        New-Item -ItemType Junction -Path $junction -Target $c.RtglDir -ErrorAction SilentlyContinue | Out-Null
    }

    $env:PATH = "$($c.StockBin);$env:PATH"
    $prev = Get-Location
    try {
        Set-Location -LiteralPath $c.RtglBin
        $p = Start-Process -FilePath $exe -ArgumentList $cmdline -PassThru -Wait
        return "dhewm3 exited with code $($p.ExitCode)`n$cfgMsg`n$pbrMsg`n$devMsg"
    } finally {
        Set-Location -LiteralPath $prev
    }
}

# ---------------------------------------------------------------------------
# GUI
# ---------------------------------------------------------------------------
function Show-LauncherGui([hashtable]$c) {
    Import-Module WinUIShell -ErrorAction Stop

    $win = [WinUIShell.Microsoft.UI.Xaml.Window]::new()
    $win.Title = 'dhewm3 RTGL Launcher'
    $win.AppWindow.ResizeClient(660, 900)

    $sv = [ScrollViewer]::new()
    $sv.VerticalScrollBarVisibility = 'Auto'
    $root = [StackPanel]::new()
    $root.Orientation = 'Vertical'
    $root.Spacing = 6
    $root.Padding = [Thickness]::new(24.0, 18.0, 24.0, 18.0)
    $sv.Content = $root

    # Each settings group is a collapsible Expander (WinUI 3's group box).
    function New-Group([string]$title, [bool]$expanded) {
        $ex = [Expander]::new()
        $ex.Header = $title
        $ex.IsExpanded = $expanded
        $ex.HorizontalAlignment = 'Stretch'
        $ex.Margin = [Thickness]::new(0.0, 6.0, 0.0, 0.0)
        $panel = [StackPanel]::new()
        $panel.Orientation = 'Vertical'
        $panel.Spacing = 6
        $panel.Padding = [Thickness]::new(12.0, 8.0, 12.0, 8.0)
        $ex.Content = $panel
        $root.Children.Add($ex)
        return $panel
    }
    function Add-Note([StackPanel]$panel, [string]$text) {
        $t = [TextBlock]::new(); $t.Text = $text
        $t.TextWrapping = 'Wrap'; $t.FontSize = 12.0
        $panel.Children.Add($t)
    }
    # Modern WinAppSDK folder picker. Constructed with the window's WindowId,
    # opened from a Button callback; WaitForCompleted() blocks the IPC call
    # until the user picks or cancels, then returns a PickFolderResult (or null).
    function Pick-Folder([string]$title, [string]$current, [string]$key) {
        $fp = [WinUIShell.Microsoft.Windows.Storage.Pickers.FolderPicker]::new($win.AppWindow.Id)
        $fp.Title = $title
        $fp.CommitButtonText = 'Select Folder'
        $fp.ViewMode = 'List'
        # Keep each path field's picker state separate, so browsing GameData
        # doesn't make the RtglBin picker inherit its last-visited folder.
        $fp.SettingsIdentifier = "dhewm3-rtgl-$key"
        $exists = $false
        if (-not [string]::IsNullOrWhiteSpace($current)) {
            $exists = Test-Path -LiteralPath $current -PathType Container
        }
        if ($exists) {
            # SuggestedStartFolder is silently ignored once the user has picked
            # once (it maps to IFileDialog::SetDefaultFolder). SuggestedFolder
            # maps to SetFolder and is always honored, overriding navigation
            # history -- this is what actually sets the initial path every time.
            $fp.SuggestedFolder = $current
            $fp.SuggestedStartFolder = $current
        } else {
            $fp.SuggestedStartLocation = 'ComputerFolder'
        }
        $res = $fp.PickSingleFolderAsync().WaitForCompleted()
        if ($null -eq $res) { return $null }
        return [string]$res.Path
    }
    function Add-Path([StackPanel]$panel, [string]$label, [string]$key) {
        $tb = [TextBox]::new(); $tb.Header = $label; $tb.Text = [string]$c[$key]
        $tb.HorizontalAlignment = 'Stretch'
        $row = [Grid]::new()
        $colText = [ColumnDefinition]::new()
        $colText.Width = [WinUIShell.Microsoft.UI.Xaml.GridLength]::new(1.0, 'Star')
        $colBtn = [ColumnDefinition]::new()
        $colBtn.Width = [WinUIShell.Microsoft.UI.Xaml.GridLength]::new(0.0, 'Auto')
        $row.ColumnDefinitions.Add($colText)
        $row.ColumnDefinitions.Add($colBtn)
        $row.Children.Add($tb)
        $browse = [Button]::new(); $browse.Content = 'Browse...'
        $browse.Margin = [Thickness]::new(8.0, 0.0, 0.0, 0.0)
        $browse.VerticalAlignment = 'Bottom'
        [Grid]::SetColumn($tb, 0)
        [Grid]::SetColumn($browse, 1)
        $row.Children.Add($browse)
        # WinUIShell 0.14.0 marshals callbacks through a runspace pool; captured
        # loop-local variables ($key/$label/$tb) don't survive reliably. Use the
        # AddClick(ScriptBlock, argumentList) overload and pass state explicitly.
        $browse.AddClick({
            param($a)
            $k = [string]$a[0]
            $lbl = [string]$a[1]
            $box = $a[2]
            try {
                $cur = [string]$box.Text
                $picked = Pick-Folder "Select $lbl" $cur $k
                if ($picked) { $box.Text = $picked; $script:Status.Text = "$k = $picked" }
            } catch {
                $script:Status.Text = "Browse failed: $($_.Exception.Message)"
            }
        }, @($key, $label, $tb))
        $panel.Children.Add($row)
        $script:Controls[$key] = $tb
    }

    $script:Controls = @{}
    $script:Status = $null
    $script:ConfigRef = $c
    $script:ToggleControls = @{}

    # --- Status + launch buttons pinned to the top of the UI ---
    $statusHeader = [TextBlock]::new(); $statusHeader.Text = 'Status'; $statusHeader.FontSize = 18.0
    $statusHeader.Margin = [Thickness]::new(0.0, 0.0, 0.0, 2.0)
    $root.Children.Add($statusHeader)
    $status = [TextBlock]::new()
    $status.Text = 'Ready. Validate paths, then Launch.'
    $status.TextWrapping = 'Wrap'
    $root.Children.Add($status)
    $script:Status = $status

    $btnRow = [StackPanel]::new(); $btnRow.Orientation = 'Horizontal'; $btnRow.Spacing = 12
    $validate = [Button]::new(); $validate.Content = 'Validate paths'
    $validate.AddClick({
        $cc = Get-CurrentConfig
        $p = Test-LauncherPaths $cc
        $script:Status.Text = if ($p.Count -eq 0) { 'All path checks passed.' } else { $p -join "`n" }
    })
    $launch = [Button]::new(); $launch.Content = 'Launch'
    $launch.AddClick({
        $cc = Get-CurrentConfig
        Save-Config $cc
        $script:Status.Text = 'Launching... (window stays open; close when done)'
        try { $script:Status.Text = Invoke-Launch $cc }
        catch { $script:Status.Text = "ERROR: $($_.Exception.Message)" }
    })
    $dryBtn = [Button]::new(); $dryBtn.Content = 'Dry run'
    $dryBtn.AddClick({
        $cc = Get-CurrentConfig
        Save-Config $cc
        $script:OldDry = $script:DryRun; $script:DryRun = $true
        try { $script:Status.Text = Invoke-Launch $cc } finally { $script:DryRun = $script:OldDry }
    })
    $btnRow.Children.Add($validate); $btnRow.Children.Add($launch); $btnRow.Children.Add($dryBtn)
    $root.Children.Add($btnRow)

    # --- collapsible settings groups ---
    $pathsGroup = New-Group 'Paths' $true
    Add-Note $pathsGroup 'Stored in launch-config.json (git-ignored). Env overrides: D3RTGL_BIN / D3RTGL_DIR.'
    Add-Path $pathsGroup 'RTGL build dir (dhewm3.exe, base.dll)' 'RtglBin'
    Add-Path $pathsGroup 'Stock bin (SDL2.dll, OpenAL32.dll)' 'StockBin'
    Add-Path $pathsGroup 'Game data (DOOM 3 v1.3.1, not BFG)' 'GameData'
    Add-Path $pathsGroup 'RTGL1 runtime (bin/RTGL1.dll, shaders)' 'RtglDir'
    $argsBox = [TextBox]::new()
    $argsBox.Header = 'Extra engine args (e.g. +map game/mars_city1)'
    $argsBox.Text = [string]$c.ExtraArgs
    $pathsGroup.Children.Add($argsBox)
    $script:Controls['ExtraArgs'] = $argsBox

    $switchGroup = New-Group 'Launch switches' $true
    foreach ($spec in @(
        @{ Key='NativeVulkan'; Label='Native Vulkan present (RenderDoc / A-B)' },
        @{ Key='Fullscreen';   Label='Fullscreen' },
        @{ Key='ViewLog';      Label='Win32 log console (win_viewlog 1)' },
        @{ Key='OverrideCfg';  Label='Override cvars below (off = pinned rtgl-debug.cfg)' },
        @{ Key='DeveloperMode'; Label='RTGL dev/debug panel (RTGL1.json developerMode; needs restart)' }
    )) {
        $sw = [ToggleSwitch]::new(); $sw.Header = $spec.Label; $sw.IsOn = [bool]$c[$spec.Key]
        $switchGroup.Children.Add($sw)
        $script:Controls[$spec.Key] = $sw
    }

    $debugGroup = New-Group 'Debug / feature toggles' $false
    foreach ($o in $script:ToggleOptions) {
        $sw = [ToggleSwitch]::new(); $sw.Header = "$($o.Label)  [$($o.Cvar)]"
        $sw.IsOn = [bool]$c.Cvars[$o.Cvar]
        $debugGroup.Children.Add($sw)
        $script:ToggleControls[$o.Cvar] = $sw
    }

    $win.Content = $sv

    $win.Activate()
    $win.WaitForClosed()
}

function Get-CurrentConfig {
    $c = $script:ConfigRef
    foreach ($k in @('RtglBin','StockBin','GameData','RtglDir','ExtraArgs')) {
        $c[$k] = $script:Controls[$k].Text
    }
    foreach ($k in @('NativeVulkan','Fullscreen','ViewLog','OverrideCfg','DeveloperMode')) {
        $c[$k] = [bool]$script:Controls[$k].IsOn
    }
    foreach ($o in $script:ToggleOptions) { $c.Cvars[$o.Cvar] = [bool]$script:ToggleControls[$o.Cvar].IsOn }
    return $c
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
$config = Read-Config
if ($NoGui) {
    $msg = Invoke-Launch $config
    Write-Output $msg
    if ($msg -like 'FAILED*') { exit 1 }
    exit 0
}
Show-LauncherGui $config
