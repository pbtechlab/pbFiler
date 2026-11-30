param(
    [string]$BuildDirectory = "build",
    [string]$OutputDirectory = "build/dist",
    [string]$Makensis = "${env:ProgramFiles(x86)}\NSIS\makensis.exe"
)
$ErrorActionPreference = "Stop"
$sourceRoot = Split-Path $PSScriptRoot -Parent
$buildRoot = (Resolve-Path -LiteralPath $BuildDirectory).Path
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$outputRoot = (Resolve-Path -LiteralPath $OutputDirectory).Path
if (-not (Test-Path -LiteralPath $Makensis -PathType Leaf)) { throw "Install NSIS 3 or pass -Makensis." }
$stage = Join-Path $buildRoot ("installer-stage-" + [guid]::NewGuid().ToString("N"))
& cmake --install $buildRoot --config Release --prefix $stage
if ($LASTEXITCODE -ne 0) { throw "CMake install failed." }
$versionLine = Get-Content -LiteralPath (Join-Path $sourceRoot "CMakeLists.txt") | Where-Object { $_ -match '^project\(pbFiler VERSION ([0-9]+\.[0-9]+\.[0-9]+)' } | Select-Object -First 1
if ($versionLine -notmatch 'VERSION ([0-9]+\.[0-9]+\.[0-9]+)') { throw "Project version missing." }
$version = $Matches[1]
if ((Get-Item -LiteralPath (Join-Path $stage "pbFiler.exe")).VersionInfo.ProductVersion -ne $version) {
    throw "Build the current Release version before packaging."
}
$files = @(Get-ChildItem -LiteralPath $stage -Recurse -File)
$install = [System.Collections.Generic.List[string]]::new()
$uninstall = [System.Collections.Generic.List[string]]::new()
foreach ($file in $files) {
    $relative = $file.FullName.Substring($stage.Length + 1)
    if ($relative -match '(^|\\)(settings\.json(?:\.bak)?|cache|local|\.env)$') { throw "Unexpected user data in install tree." }
    $directory = Split-Path $relative -Parent
    $install.Add('SetOutPath "$INSTDIR' + $(if ($directory) { '\' + $directory }) + '"')
    $install.Add('File "' + $file.FullName.Replace('$', '$$') + '"')
    $uninstall.Add('Delete "$INSTDIR\' + $relative.Replace('$', '$$') + '"')
}
Get-ChildItem -LiteralPath $stage -Recurse -Directory | Sort-Object { $_.FullName.Length } -Descending | ForEach-Object {
    $uninstall.Add('RMDir "$INSTDIR\' + $_.FullName.Substring($stage.Length + 1).Replace('$', '$$') + '"')
}
$installList = Join-Path $buildRoot "installer-files.nsh"
$uninstallList = Join-Path $buildRoot "uninstaller-files.nsh"
[System.IO.File]::WriteAllLines($installList, $install, [System.Text.UTF8Encoding]::new($false))
[System.IO.File]::WriteAllLines($uninstallList, $uninstall, [System.Text.UTF8Encoding]::new($false))
$output = Join-Path $outputRoot "pbFiler-$version-win-x64-setup.exe"
& $Makensis /INPUTCHARSET UTF8 /V3 "/DAPP_VERSION=$version" "/DSOURCE_ROOT=$sourceRoot" "/DOUTPUT_FILE=$output" "/DINSTALL_FILES=$installList" "/DUNINSTALL_FILES=$uninstallList" (Join-Path $sourceRoot "resources/windows/installer.nsi")
if ($LASTEXITCODE -ne 0) { throw "NSIS packaging failed." }
$hash = (Get-FileHash -LiteralPath $output -Algorithm SHA256).Hash.ToLowerInvariant()
[System.IO.File]::WriteAllText("$output.sha256", "$hash  $([System.IO.Path]::GetFileName($output))`n", [System.Text.UTF8Encoding]::new($false))
Write-Output "Created $output"
